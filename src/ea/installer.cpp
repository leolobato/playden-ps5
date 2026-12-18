// SPDX-License-Identifier: GPL-3.0-or-later
#include "ea/installer.h"

#include "ea/install_manifest.h"
#include "steam/secret.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <set>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>

namespace playden::ea {
namespace {

using Outcome = EaInstaller::Outcome;
using Error = Outcome::Error;
using Link = EaInstaller::Link;

constexpr int kPlanVersion = 1;
constexpr char kPlanMagic[] = "ea-plan";
constexpr std::size_t kMaxPlanLineBytes = 64 * 1024;
constexpr std::uint64_t kSmallRunBytes = 8ull * 1024 * 1024;  // the most one request of small files spans
constexpr int kAttemptsWithoutProgress = 5;
constexpr std::uint32_t kRetryPauseMs = 1000;
constexpr std::uint32_t kConnectTimeoutMs = 15'000;
constexpr std::uint32_t kStallTimeoutMs = 60'000;

// --- Small helpers ---------------------------------------------------------------------------------------------

std::string Join(const std::string& root, std::string_view relative) {
  std::string out = root;
  if (!out.empty() && out.back() != '/') out.push_back('/');
  out.append(relative);
  return out;
}

bool MakeDirectory(const std::string& path) {
  if (::mkdir(path.c_str(), 0777) == 0 || errno == EEXIST) {
    struct stat st {};
    return ::lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
  }
  return false;
}

bool MakeRoot(const std::string& root) {
  if (root.empty() || root.front() != '/') return false;
  for (std::size_t slash = root.find('/', 1); slash != std::string::npos; slash = root.find('/', slash + 1))
    if (!MakeDirectory(root.substr(0, slash))) return false;
  return MakeDirectory(root);
}

// The folders above `relative` (and `relative` itself when include_last).
bool MakeFolders(const std::string& root, std::string_view relative, bool include_last) {
  for (std::size_t slash = relative.find('/'); slash != std::string_view::npos; slash = relative.find('/', slash + 1))
    if (!MakeDirectory(Join(root, relative.substr(0, slash)))) return false;
  return !include_last || relative.empty() || MakeDirectory(Join(root, relative));
}

Error FromErrno(int err) { return err == ENOSPC ? Error::kNoSpace : Error::kStorage; }

std::optional<std::uint64_t> FileSize(const std::string& path) {
  struct stat st {};
  if (::lstat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return std::nullopt;
  return static_cast<std::uint64_t>(st.st_size);
}

bool ReadSmallFile(const std::string& path, std::size_t limit, std::string* out) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return false;
  out->clear();
  char buffer[16 * 1024];
  for (;;) {
    const ssize_t n = ::read(fd, buffer, sizeof(buffer));
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0 || out->size() + static_cast<std::size_t>(n) > limit) {
      ::close(fd);
      return n == 0;
    }
    out->append(buffer, static_cast<std::size_t>(n));
  }
}

bool WriteAll(int fd, const void* data, std::size_t size, int* err) {
  const auto* bytes = static_cast<const char*>(data);
  while (size > 0) {
    const ssize_t n = ::write(fd, bytes, size);
    if (n < 0) {
      if (errno == EINTR) continue;
      *err = errno;
      return false;
    }
    bytes += n;
    size -= static_cast<std::size_t>(n);
  }
  return true;
}

bool SyncParent(const std::string& path) {
  const auto slash = path.rfind('/');
  if (slash == std::string::npos) return false;
  const int fd = ::open(slash == 0 ? "/" : path.substr(0, slash).c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  const bool ok = ::fsync(fd) == 0 || errno == EINVAL;  // some file systems don't sync folders
  ::close(fd);
  return ok;
}

// Writes `bytes` to `path` through `path`.tmp, synced, then renamed over it.
bool SaveAtomically(const std::string& path, std::string_view bytes, int* err) {
  const std::string tmp = path + ".tmp";
  ::unlink(tmp.c_str());
  const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
  if (fd < 0) {
    *err = errno;
    return false;
  }
  bool ok = WriteAll(fd, bytes.data(), bytes.size(), err);
  if (ok && ::fsync(fd) != 0) ok = false, *err = errno;
  if (::close(fd) != 0 && ok) ok = false, *err = errno;
  if (ok && ::rename(tmp.c_str(), path.c_str()) != 0) ok = false, *err = errno;
  if (!ok) ::unlink(tmp.c_str());
  return ok && SyncParent(path);
}

void RemoveTree(const std::string& path, int depth = 0) {
  struct stat st {};
  if (::lstat(path.c_str(), &st) != 0) return;
  if (S_ISDIR(st.st_mode) && depth < 16) {
    if (DIR* dir = ::opendir(path.c_str())) {
      std::vector<std::string> names;
      while (const dirent* entry = ::readdir(dir)) {
        const std::string name = entry->d_name;
        if (name != "." && name != "..") names.push_back(name);
      }
      ::closedir(dir);
      for (const auto& name : names) RemoveTree(path + "/" + name, depth + 1);
    }
    ::rmdir(path.c_str());
  } else {
    ::unlink(path.c_str());
  }
}

std::string Hex32(std::uint32_t value) {
  char buffer[9];
  std::snprintf(buffer, sizeof(buffer), "%08x", value);
  return buffer;
}

bool ParseU64(std::string_view text, std::uint64_t* out) {
  if (text.empty() || text.size() > 20) return false;
  std::uint64_t value = 0;
  for (const char c : text) {
    if (c < '0' || c > '9') return false;
    const std::uint64_t digit = static_cast<std::uint64_t>(c - '0');
    if (value > (UINT64_MAX - digit) / 10) return false;
    value = value * 10 + digit;
  }
  *out = value;
  return true;
}

bool ParseHex32(std::string_view text, std::uint32_t* out) {
  if (text.size() != 8) return false;
  std::uint32_t value = 0;
  for (const char c : text) {
    std::uint32_t digit = 0;
    if (c >= '0' && c <= '9') digit = static_cast<std::uint32_t>(c - '0');
    else if (c >= 'a' && c <= 'f') digit = static_cast<std::uint32_t>(c - 'a' + 10);
    else return false;
    value = (value << 4) | digit;
  }
  *out = value;
  return true;
}

std::vector<std::string_view> SplitTabs(std::string_view line) {
  std::vector<std::string_view> fields;
  std::size_t at = 0;
  for (;;) {
    const auto tab = line.find('\t', at);
    fields.push_back(line.substr(at, tab == std::string_view::npos ? std::string_view::npos : tab - at));
    if (tab == std::string_view::npos) return fields;
    at = tab + 1;
  }
}

bool FieldAllowed(std::string_view text) {
  for (const char c : text)
    if (static_cast<unsigned char>(c) < 0x20) return false;
  return true;
}

std::string_view Trimmed(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) text.remove_suffix(1);
  return text;
}

std::string LowerAscii(std::string_view text) {
  std::string out(text);
  for (auto& c : out)
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  return out;
}

// Unlinks the game file `relative` (a plan's or the file list's path) unless the path isn't one a ZIP may name or a
// folder on its way isn't a real folder: a symlink there would lead out of the game folder. False in those cases, so
// nothing else on that path (its empty folders) is touched either.
bool RemoveGameFile(const std::string& root, const std::string& relative) {
  if (!ZipPathAllowed(relative)) return false;
  for (std::size_t slash = relative.find('/'); slash != std::string::npos; slash = relative.find('/', slash + 1)) {
    struct stat st {};
    if (::lstat(Join(root, relative.substr(0, slash)).c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return false;
  }
  ::unlink(Join(root, relative).c_str());
  return true;
}

// After the game file `relative` went: the folders on its way that are now empty, deepest first, up to one that
// `keep` (lower-cased paths) names or that holds something else. A language change leaves no empty folder behind.
void RemoveEmptyFolders(const std::string& root, const std::string& relative, const std::set<std::string>& keep) {
  if (!ZipPathAllowed(relative)) return;
  for (auto slash = relative.rfind('/'); slash != std::string::npos && slash > 0; slash = relative.rfind('/', slash - 1)) {
    const auto folder = relative.substr(0, slash);
    if (keep.count(LowerAscii(folder))) return;
    struct stat st {};
    if (::lstat(Join(root, folder).c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || ::rmdir(Join(root, folder).c_str()) != 0)
      return;
  }
}

// The files a finished install's list (kEaFileListName) names, by their lower-cased path; none without a list, and
// nothing when a list is there but can't be read (then no file of the installed game may be deleted).
std::optional<std::map<std::string, std::string>> ListedFiles(const std::string& root) {
  std::map<std::string, std::string> out;
  std::string text;
  if (!ReadSmallFile(Join(root, kEaFileListName), 64 * 1024 * 1024, &text)) {
    struct stat st {};
    if (::lstat(Join(root, kEaFileListName).c_str(), &st) != 0 && errno == ENOENT) return out;
    return std::nullopt;
  }
  std::size_t start = 0;
  while (start < text.size()) {
    auto end = text.find('\n', start);
    if (end == std::string::npos) end = text.size();
    const std::string_view line(text.data() + start, end - start);
    if (line.size() > 2 && line[0] == 'f' && line[1] == '\t') {
      std::string path(line.substr(2));
      out.emplace(LowerAscii(path), std::move(path));
    }
    start = end + 1;
  }
  return out;
}


class Logger {
 public:
  explicit Logger(const std::function<void(const std::string&)>& log) : log_(log) {}
  void operator()(const char* fmt, ...) const __attribute__((format(printf, 2, 3))) {
    if (!log_) return;
    char buffer[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);
    std::lock_guard<std::mutex> lock(mutex_);
    log_(buffer);
  }

 private:
  const std::function<void(const std::string&)>& log_;
  mutable std::mutex mutex_;
};

// --- Plan --------------------------------------------------------------------------------------------------------

struct PlanFile {
  std::string path;
  ZipMethod method = ZipMethod::kStored;
  std::uint32_t crc32 = 0;
  std::uint64_t compressed_size = 0;
  std::uint64_t size = 0;
  std::uint64_t local_header_offset = 0;
  std::uint64_t next_offset = 0;  // where the ZIP's next entry (or the directory) starts: the end of this one's span

  ZipEntry AsEntry() const {
    ZipEntry entry;
    entry.path = path;
    entry.method = method;
    entry.crc32 = crc32;
    entry.compressed_size = compressed_size;
    entry.size = size;
    entry.local_header_offset = local_header_offset;
    return entry;
  }
};

struct Plan {
  std::string build_id;
  std::string version;
  std::string requested;  // the language asked for
  std::string locale;
  std::string language;
  std::uint64_t zip_size = 0;
  std::uint64_t directory_offset = 0;
  std::uint64_t directory_size = 0;
  std::vector<std::string> folders;
  std::vector<PlanFile> files;
  // Older manifests' <ignore> patterns: the player's files (a config) an update or a language change leaves alone.
  std::vector<std::string> ignores;

  std::uint64_t InstallBytes() const {
    std::uint64_t total = 0;
    for (const auto& file : files) total += file.size;
    return total;
  }
  std::uint64_t DownloadBytes() const {
    std::uint64_t total = 0;
    for (const auto& file : files) total += file.compressed_size;
    return total;
  }
};

std::string FormatPlan(const Plan& plan) {
  std::string out = std::string(kPlanMagic) + "\t" + std::to_string(kPlanVersion) + "\n";
  out += "b\t" + plan.build_id + "\n";
  out += "v\t" + plan.version + "\n";
  out += "l\t" + plan.requested + "\t" + plan.locale + "\t" + plan.language + "\n";
  out += "z\t" + std::to_string(plan.zip_size) + "\t" + std::to_string(plan.directory_offset) + "\t" +
         std::to_string(plan.directory_size) + "\n";
  for (const auto& folder : plan.folders) out += "d\t" + folder + "\n";
  for (const auto& pattern : plan.ignores) out += "i\t" + pattern + "\n";
  for (const auto& file : plan.files) {
    out += "e\t" + std::to_string(static_cast<int>(file.method)) + "\t" + Hex32(file.crc32) + "\t" +
           std::to_string(file.compressed_size) + "\t" + std::to_string(file.size) + "\t" +
           std::to_string(file.local_header_offset) + "\t" + std::to_string(file.next_offset) + "\t" + file.path +
           "\n";
  }
  out += "end\n";
  return out;
}

// A plan that doesn't read back whole (missing "end", a malformed line, another version) is none.
std::optional<Plan> ReadPlan(const std::string& root) {
  std::string text;
  if (!ReadSmallFile(Join(root, kEaPlanPath), 256 * 1024 * 1024, &text)) return std::nullopt;
  Plan plan;
  bool header = false, ended = false;
  std::size_t at = 0;
  while (at < text.size()) {
    const auto newline = text.find('\n', at);
    if (newline == std::string::npos || newline - at > kMaxPlanLineBytes) return std::nullopt;
    const std::string_view line(text.data() + at, newline - at);
    at = newline + 1;
    if (ended) return std::nullopt;
    const auto f = SplitTabs(line);
    if (!header) {
      if (f.size() != 2 || f[0] != kPlanMagic || f[1] != std::to_string(kPlanVersion)) return std::nullopt;
      header = true;
    } else if (f[0] == "b" && f.size() == 2) {
      plan.build_id = std::string(f[1]);
    } else if (f[0] == "v" && f.size() == 2) {
      plan.version = std::string(f[1]);
    } else if (f[0] == "l" && f.size() == 4) {
      plan.requested = std::string(f[1]);
      plan.locale = std::string(f[2]);
      plan.language = std::string(f[3]);
    } else if (f[0] == "z" && f.size() == 4) {
      if (!ParseU64(f[1], &plan.zip_size) || !ParseU64(f[2], &plan.directory_offset) ||
          !ParseU64(f[3], &plan.directory_size))
        return std::nullopt;
    } else if (f[0] == "d" && f.size() == 2) {
      if (!ZipPathAllowed(std::string(f[1]) + "/")) return std::nullopt;
      plan.folders.emplace_back(f[1]);
    } else if (f[0] == "i" && f.size() == 2) {
      plan.ignores.emplace_back(f[1]);
    } else if (f[0] == "e" && f.size() == 8) {
      PlanFile file;
      std::uint64_t method = 0;
      if (!ParseU64(f[1], &method) || (method != 0 && method != 8) || !ParseHex32(f[2], &file.crc32) ||
          !ParseU64(f[3], &file.compressed_size) || !ParseU64(f[4], &file.size) ||
          !ParseU64(f[5], &file.local_header_offset) || !ParseU64(f[6], &file.next_offset) || !ZipPathAllowed(f[7]) ||
          f[7].back() == '/' || file.next_offset > plan.directory_offset ||
          file.next_offset < file.local_header_offset + kZipLocalHeaderBytes + file.compressed_size)
        return std::nullopt;
      file.method = static_cast<ZipMethod>(method);
      file.path = std::string(f[7]);
      plan.files.push_back(std::move(file));
    } else if (f[0] == "end" && f.size() == 1) {
      ended = true;
    } else {
      return std::nullopt;
    }
  }
  if (!ended || plan.build_id.empty() || plan.zip_size == 0) return std::nullopt;
  return plan;
}

// --- Journal -----------------------------------------------------------------------------------------------------

// The journal's verified files: `f\t<index>\t<crc>` adds one, `x\t<index>` drops it. A torn last line is ignored.
std::map<std::size_t, std::uint32_t> ReadJournal(const std::string& root, std::size_t files) {
  std::map<std::size_t, std::uint32_t> verified;
  std::string text;
  if (!ReadSmallFile(Join(root, kEaJournalPath), 64 * 1024 * 1024, &text)) return verified;
  std::size_t at = 0;
  while (at < text.size()) {
    const auto newline = text.find('\n', at);
    if (newline == std::string::npos) break;
    const auto f = SplitTabs(std::string_view(text.data() + at, newline - at));
    at = newline + 1;
    std::uint64_t index = 0;
    std::uint32_t crc = 0;
    if (f.size() == 3 && f[0] == "f" && ParseU64(f[1], &index) && index < files && ParseHex32(f[2], &crc))
      verified[static_cast<std::size_t>(index)] = crc;
    else if (f.size() == 2 && f[0] == "x" && ParseU64(f[1], &index))
      verified.erase(static_cast<std::size_t>(index));
  }
  return verified;
}

// The plan's finished files: the journal's, or every file of a finished install (.playden-ea/done names the plan's
// build), each with its CRC-32.
std::map<std::size_t, std::uint32_t> ReadVerified(const std::string& root, const Plan& plan) {
  std::string done;
  if (ReadSmallFile(Join(root, kEaDonePath), 4096, &done) && done == plan.build_id + "\n") {
    std::map<std::size_t, std::uint32_t> all;
    for (std::size_t index = 0; index < plan.files.size(); ++index) all[index] = plan.files[index].crc32;
    return all;
  }
  return ReadJournal(root, plan.files.size());
}

class Journal {
 public:
  ~Journal() {
    if (fd_ >= 0) ::close(fd_);
  }
  // Opens the journal for appending; `fresh` empties it first. A torn last line is cut off.
  bool Open(const std::string& root, bool fresh, int* err) {
    const auto path = Join(root, kEaJournalPath);
    if (!fresh) {
      std::string text;
      if (ReadSmallFile(path, 64 * 1024 * 1024, &text) && !text.empty() && text.back() != '\n') {
        const auto keep = text.rfind('\n');
        if (::truncate(path.c_str(), keep == std::string::npos ? 0 : static_cast<off_t>(keep + 1)) != 0) {
          *err = errno;
          return false;
        }
      }
    }
    fd_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC | (fresh ? O_TRUNC : 0), 0666);
    if (fd_ < 0) {
      *err = errno;
      return false;
    }
    return true;
  }
  bool Append(const std::string& line, int* err) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto text = line + "\n";
    return WriteAll(fd_, text.data(), text.size(), err) && (::fsync(fd_) == 0 || ((*err = errno), false));
  }

 private:
  int fd_ = -1;
  std::mutex mutex_;
};

// --- Resume points -----------------------------------------------------------------------------------------------

std::string ResumePath(const std::string& root, std::size_t index) {
  return Join(root, kEaResumeDirPath) + "/" + std::to_string(index);
}

std::string PartPath(const std::string& root, const PlanFile& file) { return Join(root, file.path) + kEaPartSuffix; }

// A resume point's file: the entry's data offset (8 bytes), then the encoded point (ea/zip.h).
std::string EncodeResume(std::uint64_t data_start, const ZipEntry& entry, const ZipResumePoint& point) {
  std::string bytes;
  for (int i = 0; i < 8; ++i) bytes.push_back(static_cast<char>((data_start >> (8 * i)) & 0xFF));
  return bytes + EncodeZipResumePoint(entry, point);
}

bool DecodeResume(std::string_view bytes, const PlanFile& file, std::uint64_t* data_start, ZipResumePoint* point) {
  if (bytes.size() < 8) return false;
  std::uint64_t start = 0;
  for (int i = 0; i < 8; ++i) start |= static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[i])) << (8 * i);
  if (start < file.local_header_offset + kZipLocalHeaderBytes || start > file.next_offset ||
      file.next_offset - start < file.compressed_size)
    return false;
  if (!DecodeZipResumePoint(bytes.substr(8), file.AsEntry(), point)) return false;
  *data_start = start;
  return true;
}


// --- Network -----------------------------------------------------------------------------------------------------

struct Stats {
  std::atomic<int> link_fetches{0};
  std::atomic<int> retries{0};
  std::atomic<int> redone_files{0};
  std::atomic<int> resumed_files{0};
  std::atomic<int> kept_files{0};
  std::atomic<int> requests{0};
};

// The download address, shared by the workers: a refusal asks EA for a new one once per generation.
class SharedLink {
 public:
  SharedLink(const EaInstaller::Hooks& hooks, std::string build_id, std::string url, Stats* stats)
      : hooks_(hooks), build_id_(std::move(build_id)), url_(std::move(url)), stats_(stats) {}
  ~SharedLink() { steam::ZeroizeSecret(url_); }
  SharedLink(const SharedLink&) = delete;
  SharedLink& operator=(const SharedLink&) = delete;

  std::string Url(int* generation) {
    std::lock_guard<std::mutex> lock(mutex_);
    *generation = generation_;
    return url_;
  }

  // After a request with the address of `generation` was refused. kOk: try again (a new address, or the one another
  // worker got meanwhile); otherwise the run ends with that.
  Link::Status Refresh(int generation, const std::atomic<bool>& cancel) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (generation != generation_) return Link::Status::kOk;
    if (refreshes_ >= kEaMaxLinkRefreshes) return Link::Status::kProtocol;
    ++refreshes_;
    ++stats_->link_fetches;
    auto link = hooks_.link(build_id_, cancel);
    if (link.status != Link::Status::kOk || link.url.empty()) {
      steam::ZeroizeSecret(link.url);
      return link.status == Link::Status::kOk ? Link::Status::kProtocol : link.status;
    }
    steam::ZeroizeSecret(url_);
    url_ = std::move(link.url);
    ++generation_;
    return Link::Status::kOk;
  }

 private:
  const EaInstaller::Hooks& hooks_;
  std::string build_id_;
  std::mutex mutex_;
  std::string url_;
  int generation_ = 0;
  int refreshes_ = 0;
  Stats* stats_;
};

Error FromLink(Link::Status status) {
  switch (status) {
    case Link::Status::kOk: return Error::kNone;
    case Link::Status::kSignedOut: return Error::kSignedOut;
    case Link::Status::kNetwork: return Error::kNetwork;
    case Link::Status::kNotOwned: return Error::kNotOwned;
    case Link::Status::kNoBuild: return Error::kNoBuild;
    case Link::Status::kProtocol: return Error::kProtocol;
  }
  return Error::kProtocol;
}

bool RefusedAddress(long status) { return status == 401 || status == 403 || status == 410; }
// The ZIP isn't where the address says: the build may have been replaced.
bool MissingRange(long status) { return status == 404 || status == 416; }

steam::HttpRequest RangeRequest(std::string url, std::uint64_t offset, std::uint64_t size) {
  steam::HttpRequest request;
  request.url = std::move(url);
  request.sink_range = std::to_string(offset) + "-" + std::to_string(offset + size - 1);
  request.headers.emplace_back("Range", "bytes=" + request.sink_range);
  request.timeout_ms = 0;
  request.connect_timeout_ms = kConnectTimeoutMs;
  request.stall_timeout_ms = kStallTimeoutMs;
  request.max_response_bytes = static_cast<std::size_t>(size);
  request.sink_status = 206;
  return request;
}

// A range read into memory (the ZIP's first byte, its tail, its directory, installerdata.xml), with the same
// refresh and retry rules as the files: a response that stops early is carried on from where it stopped.
// `zip_size` (optional) gets the ZIP's size from Content-Range.
Error FetchRange(EaInstaller::Hooks& hooks, Transport& transport, SharedLink& link, std::uint64_t offset,
                 std::uint64_t size, const std::atomic<bool>& cancel, Stats& stats, std::string* out,
                 std::uint64_t* zip_size = nullptr) {
  if (size == 0 || size > kMaxZipDirectoryBytes) return Error::kProtocol;
  int attempts = 0;
  bool missing_once = false;
  out->clear();
  if (zip_size) *zip_size = 0;
  for (;;) {
    if (cancel.load()) return Error::kCanceled;
    int generation = 0;
    const std::size_t had = out->size();
    auto request = RangeRequest(link.Url(&generation), offset + had, size - had);
    request.body_sink = [out, size](const std::uint8_t* data, std::size_t n) {
      if (n > size - out->size()) return false;
      out->append(reinterpret_cast<const char*>(data), n);
      return true;
    };
    ++stats.requests;
    const auto response = transport(request, cancel);
    steam::ZeroizeSecret(request.url);
    if (cancel.load() || response.error == steam::HttpError::kCanceled) return Error::kCanceled;
    if (zip_size && *zip_size == 0 && out->size() > had) {
      for (const auto& [name, value] : response.headers) {
        if (LowerAscii(name) != "content-range") continue;
        const auto slash = value.rfind('/');
        if (slash != std::string::npos) ParseU64(Trimmed(std::string_view(value).substr(slash + 1)), zip_size);
      }
      if (*zip_size == 0) return Error::kProtocol;
    }
    if (out->size() == size) return Error::kNone;
    if (out->size() > had) {
      attempts = 0;  // it moved: the next try carries on from here
      ++stats.retries;
      continue;
    }
    const long status = response.status_code;
    if (RefusedAddress(status) || (MissingRange(status) && !missing_once)) {
      missing_once = missing_once || MissingRange(status);
      const auto refreshed = link.Refresh(generation, cancel);
      if (refreshed != Link::Status::kOk) return FromLink(refreshed);
      continue;
    }
    if (MissingRange(status)) return Error::kNoBuild;
    if (++attempts >= kAttemptsWithoutProgress)
      return status == 200 || response.range_mismatch ? Error::kProtocol : Error::kNetwork;
    ++stats.retries;
    hooks.pause(kRetryPauseMs * static_cast<std::uint32_t>(attempts), cancel);
  }
}

// One small entry's data, whole, through ZipEntryReader (installerdata.xml).
Error FetchEntry(EaInstaller::Hooks& hooks, Transport& transport, SharedLink& link, const ZipEntry& entry,
                 std::uint64_t next_offset, const std::atomic<bool>& cancel, Stats& stats, std::string* out) {
  std::string span;
  const auto error = FetchRange(hooks, transport, link, entry.local_header_offset,
                                next_offset - entry.local_header_offset, cancel, stats, &span);
  if (error != Error::kNone) return error;
  std::uint64_t data = 0;
  std::string reason;
  if (!ZipEntryDataOffset(span, entry, next_offset, &data, &reason)) return Error::kProtocol;
  const auto start = data - entry.local_header_offset;
  ZipEntryReader reader(entry);
  out->clear();
  const auto status = reader.Feed(reinterpret_cast<const std::uint8_t*>(span.data() + start),
                                  static_cast<std::size_t>(entry.compressed_size),
                                  [out](const std::uint8_t* bytes, std::size_t n) {
                                    out->append(reinterpret_cast<const char*>(bytes), n);
                                    return true;
                                  });
  if (status != ZipEntryReader::Status::kOk || reader.Finish() != ZipEntryReader::Status::kOk) return Error::kCorrupt;
  return Error::kNone;
}

// The ZIP's directory and, when it has one, its installerdata.xml (kept only when it parses). Without a manifest (or an
// unreadable one) every file installs.
Error ReadBuildDirectory(EaInstaller::Hooks& hooks, Transport& transport, SharedLink& link,
                         const ZipDirectoryLocation& location, const std::atomic<bool>& cancel, Stats& stats,
                         const Logger& log, std::vector<ZipEntry>* entries, std::optional<InstallManifest>* manifest) {
  std::string bytes, reason;
  if (const auto error = FetchRange(hooks, transport, link, location.offset, location.size, cancel, stats, &bytes);
      error != Error::kNone)
    return error;
  if (!ParseZipDirectory(bytes, location, entries, &reason)) {
    log("ea install step=plan result=protocol reason=%s", reason.c_str());
    return Error::kProtocol;
  }
  const ZipEntry* installer = nullptr;
  for (const auto& entry : *entries)
    if (LowerAscii(entry.path) == "__installer/installerdata.xml") installer = &entry;
  if (!installer || installer->size > kMaxInstallManifestBytes) {
    log("ea install step=plan manifest=missing");
    return Error::kNone;
  }
  std::uint64_t next = location.offset;
  for (const auto& entry : *entries)
    if (entry.local_header_offset > installer->local_header_offset) next = std::min(next, entry.local_header_offset);
  std::string xml;
  if (const auto error = FetchEntry(hooks, transport, link, *installer, next, cancel, stats, &xml); error != Error::kNone)
    return error;
  InstallManifest parsed;
  if (ParseInstallManifest(xml, &parsed, &reason)) *manifest = std::move(parsed);
  else log("ea install step=plan manifest=refused reason=%s", reason.c_str());
  return Error::kNone;
}

// --- The download ------------------------------------------------------------------------------------------------

struct Resume {
  std::uint64_t data_start = 0;
  ZipResumePoint point;
};

// Files read in one go: one file, or a run of small files side by side in the ZIP.
struct Job {
  std::vector<std::size_t> files;  // plan indexes, in ZIP order
  std::uint64_t span = 0;
};

struct Shared {
  Shared(EaInstaller::Hooks& hooks_in, const Logger& log_in, const std::string& root_in, const Plan& plan_in,
         SharedLink& link_in, Journal& journal_in, Stats& stats_in, const std::map<std::size_t, Resume>& resumes_in,
         const std::atomic<bool>& cancel_in)
      : hooks(hooks_in), log(log_in), root(root_in), plan(plan_in), link(link_in), journal(journal_in),
        stats(stats_in), resumes(resumes_in), cancel(cancel_in) {}
  // The player's cancel stops every worker at its next block of bytes.
  bool Stopped() {
    if (cancel.load()) stop.store(true);
    return stop.load();
  }
  EaInstaller::Hooks& hooks;
  const Logger& log;
  const std::string& root;
  const Plan& plan;
  SharedLink& link;
  Journal& journal;
  Stats& stats;
  const std::map<std::size_t, Resume>& resumes;
  const std::atomic<bool>& cancel;
  std::atomic<bool> stop{false};
  std::atomic<std::size_t> finished_jobs{0};
  std::atomic<std::uint64_t> done{0};
  std::mutex mutex;
  Error error = Error::kNone;

  void Fail(Error e) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (error == Error::kNone) error = e;
    }
    stop.store(true);
  }
};

// Reads one job's files: a state machine over the bytes of its span, request after request.
class JobReader {
 public:
  JobReader(Shared& shared, Transport& transport, const Job& job) : s_(shared), transport_(transport), job_(job) {}
  ~JobReader() { CloseFile(); }

  Error Run() {
    const auto& first = File(0);
    end_ = s_.plan.files[job_.files.back()].next_offset;
    if (const auto found = s_.resumes.find(job_.files[0]); found != s_.resumes.end() && job_.files.size() == 1) {
      const auto error = ResumeFile(found->second);
      if (error != Error::kNone) return error;
    } else {
      pos_ = first.local_header_offset;
      if (const auto error = BeginFile(); error != Error::kNone) return error;
    }
    int attempts = 0;
    while (k_ < job_.files.size()) {
      if (s_.Stopped()) return Stop(Error::kCanceled);
      const std::uint64_t request_end = std::min(end_, pos_ + s_.hooks.range_bytes);
      const std::uint64_t before = pos_;
      int generation = 0;
      auto request = RangeRequest(s_.link.Url(&generation), pos_, request_end - pos_);
      failure_ = Error::kNone;
      corrupt_ = false;
      request.body_sink = [this](const std::uint8_t* data, std::size_t n) { return Consume(data, n); };
      ++s_.stats.requests;
      const auto response = transport_(request, s_.stop);
      steam::ZeroizeSecret(request.url);
      if (corrupt_) {
        if (const auto error = Redo(); error != Error::kNone) return Stop(error);
        attempts = 0;
        continue;
      }
      if (failure_ != Error::kNone) return Stop(failure_);
      if (s_.Stopped() || response.error == steam::HttpError::kCanceled) return Stop(Error::kCanceled);
      const long status = response.ok() ? response.status_code : 0;
      if (pos_ > before) attempts = 0;
      if (status == 206 && pos_ == request_end) continue;
      if (RefusedAddress(status) || MissingRange(status)) {
        const auto refreshed = s_.link.Refresh(generation, s_.stop);
        if (refreshed != Link::Status::kOk) return Stop(FromLink(refreshed));
        continue;
      }
      // A timeout, a dropped connection, a 5xx or 429, a 200 for the whole file, a 206 for another range, or a body
      // cut short: try again from where the bytes stopped.
      const char* error = !response.ok() ? steam::HttpErrorName(response.error)
                          : response.range_mismatch ? "range"
                                                    : "status";
      if (++attempts >= kAttemptsWithoutProgress) {
        s_.log("ea install step=download result=network status=%ld error=%s", status, error);
        return Stop(status == 200 || response.range_mismatch ? Error::kProtocol : Error::kNetwork);
      }
      ++s_.stats.retries;
      s_.log("ea install step=download result=retry status=%ld error=%s attempt=%d moved=%d", status, error, attempts,
             pos_ > before ? 1 : 0);
      s_.hooks.pause(kRetryPauseMs * static_cast<std::uint32_t>(attempts), s_.stop);
    }
    return Error::kNone;
  }

 private:
  enum class Phase { kHeader, kSkip, kData, kTail };

  const PlanFile& File(std::size_t k) const { return s_.plan.files[job_.files[k]]; }

  Error Storage(int err) {
    failure_ = FromErrno(err);
    return failure_;
  }

  Error OpenPart(bool fresh, std::uint64_t keep) {
    const auto& file = File(k_);
    if (!MakeFolders(s_.root, file.path, false)) return Storage(errno ? errno : EIO);
    const auto part = PartPath(s_.root, file);
    fd_ = ::open(part.c_str(), O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC | (fresh ? O_TRUNC : 0), 0666);
    if (fd_ < 0) return Storage(errno);
    if (!fresh && (::ftruncate(fd_, static_cast<off_t>(keep)) != 0 ||
                   ::lseek(fd_, static_cast<off_t>(keep), SEEK_SET) != static_cast<off_t>(keep)))
      return Storage(errno);
    return Error::kNone;
  }

  void CloseFile() {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
  }

  Error BeginFile() {
    CloseFile();
    reader_ = std::make_unique<ZipEntryReader>(File(k_).AsEntry());
    phase_ = Phase::kHeader;
    header_.clear();
    data_start_ = 0;
    since_point_ = 0;
    redone_ = false;
    ::unlink(ResumePath(s_.root, job_.files[k_]).c_str());
    return OpenPart(true, 0);
  }

  Error ResumeFile(const Resume& resume) {
    k_ = 0;
    reader_ = std::make_unique<ZipEntryReader>(File(0).AsEntry());
    if (!reader_->Restore(resume.point)) {
      pos_ = File(0).local_header_offset;
      return BeginFile();
    }
    if (const auto error = OpenPart(false, resume.point.out); error != Error::kNone) return error;
    data_start_ = resume.data_start;
    pos_ = data_start_ + resume.point.in;
    phase_ = Phase::kData;
    ++s_.stats.resumed_files;
    return Error::kNone;
  }

  // The file being read failed its check: once more from its start, then the run stops.
  Error Redo() {
    const auto& file = File(k_);
    s_.log("ea install step=download result=corrupt redo=%d", redone_ ? 1 : 0);
    if (redone_) return Error::kCorrupt;
    s_.done.fetch_sub(reader_->total_out());
    ++s_.stats.redone_files;
    pos_ = file.local_header_offset;
    if (const auto error = BeginFile(); error != Error::kNone) return error;
    redone_ = true;
    return Error::kNone;
  }

  // Ends the job early: the file being written keeps a resume point when it can.
  Error Stop(Error error) {
    SavePoint();
    CloseFile();
    return error;
  }

  void SavePoint() {
    if (fd_ < 0 || phase_ != Phase::kData || !reader_) return;
    ZipResumePoint point;
    if (!reader_->Save(&point)) return;
    int err = 0;
    if (::fsync(fd_) != 0 ||
        !SaveAtomically(ResumePath(s_.root, job_.files[k_]), EncodeResume(data_start_, File(k_).AsEntry(), point),
                        &err))
      return;
    since_point_ = 0;
  }

  // The file is whole: checked, synced, renamed to its name and named in the journal.
  bool Complete() {
    const auto& file = File(k_);
    const auto status = reader_->Finish();
    if (status == ZipEntryReader::Status::kCrcMismatch || status == ZipEntryReader::Status::kCorrupt ||
        status == ZipEntryReader::Status::kTruncated || status == ZipEntryReader::Status::kTooLarge) {
      corrupt_ = true;
      return false;
    }
    if (status != ZipEntryReader::Status::kOk) return Storage(EIO), false;
    if (::fsync(fd_) != 0) return Storage(errno), false;
    if (::close(fd_) != 0) return fd_ = -1, Storage(errno), false;
    fd_ = -1;
    const auto final_path = Join(s_.root, file.path);
    if (::rename(PartPath(s_.root, file).c_str(), final_path.c_str()) != 0) return Storage(errno), false;
    int err = 0;
    if (!s_.journal.Append("f\t" + std::to_string(job_.files[k_]) + "\t" + Hex32(file.crc32), &err))
      return Storage(err), false;
    ::unlink(ResumePath(s_.root, job_.files[k_]).c_str());
    phase_ = Phase::kTail;
    return true;
  }

  // Moves past a phase that needs no bytes (an empty file's data, a header with no name or extra field).
  bool Settle() {
    const auto& file = File(k_);
    if (phase_ == Phase::kSkip && pos_ == data_start_) phase_ = Phase::kData;
    if (phase_ == Phase::kData && reader_->total_in() == file.compressed_size && !Complete()) return false;
    while (phase_ == Phase::kTail && pos_ == File(k_).next_offset) {
      if (++k_ == job_.files.size()) {
        CloseFile();
        return true;
      }
      if (BeginFile() != Error::kNone) return false;
    }
    return true;
  }

  bool Consume(const std::uint8_t* data, std::size_t n) {
    if (s_.Stopped()) return false;
    while (n > 0) {
      if (k_ >= job_.files.size()) return failure_ = Error::kProtocol, false;
      const auto& file = File(k_);
      std::size_t take = 0;
      switch (phase_) {
        case Phase::kHeader: {
          take = std::min(n, kZipLocalHeaderBytes - header_.size());
          header_.append(reinterpret_cast<const char*>(data), take);
          if (header_.size() == kZipLocalHeaderBytes) {
            std::string reason;
            if (!ZipEntryDataOffset(header_, file.AsEntry(), file.next_offset, &data_start_, &reason)) {
              s_.log("ea install step=download result=protocol reason=%s", reason.c_str());
              return failure_ = Error::kProtocol, false;
            }
            phase_ = Phase::kSkip;
          }
          break;
        }
        case Phase::kSkip:
          take = static_cast<std::size_t>(std::min<std::uint64_t>(n, data_start_ - pos_));
          break;
        case Phase::kData: {
          take = static_cast<std::size_t>(std::min<std::uint64_t>(n, file.compressed_size - reader_->total_in()));
          int write_error = 0;
          std::uint64_t written = 0;
          const auto status = reader_->Feed(data, take, [&](const std::uint8_t* bytes, std::size_t size) {
            if (!WriteAll(fd_, bytes, size, &write_error)) return false;
            written += size;
            return true;
          });
          s_.done.fetch_add(written);
          since_point_ += written;
          if (status == ZipEntryReader::Status::kRefused) return Storage(write_error), false;
          if (status != ZipEntryReader::Status::kOk) return corrupt_ = true, false;
          if (since_point_ >= s_.hooks.resume_every_bytes) SavePoint();
          break;
        }
        case Phase::kTail:
          take = static_cast<std::size_t>(std::min<std::uint64_t>(n, file.next_offset - pos_));
          break;
      }
      data += take;
      n -= take;
      pos_ += take;
      if (!Settle()) return false;
    }
    return true;
  }

  Shared& s_;
  Transport& transport_;
  const Job& job_;
  std::size_t k_ = 0;
  std::uint64_t pos_ = 0;
  std::uint64_t end_ = 0;
  Phase phase_ = Phase::kHeader;
  std::string header_;
  std::uint64_t data_start_ = 0;
  std::uint64_t since_point_ = 0;
  std::unique_ptr<ZipEntryReader> reader_;
  int fd_ = -1;
  bool redone_ = false;
  bool corrupt_ = false;
  Error failure_ = Error::kNone;
};

// Runs `work` on up to `count` threads and waits for them; the number that started (the console may refuse some).
int RunOnThreads(int count, const std::function<void()>& work) {
  std::vector<pthread_t> threads;
  for (int i = 0; i < count; ++i) {
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) break;
    pthread_attr_setstacksize(&attr, kEaWorkerStackBytes);
    pthread_t thread{};
    const bool started = pthread_create(
                             &thread, &attr,
                             +[](void* arg) -> void* {
                               (*static_cast<const std::function<void()>*>(arg))();
                               return nullptr;
                             },
                             const_cast<std::function<void()>*>(&work)) == 0;
    pthread_attr_destroy(&attr);
    if (!started) break;
    threads.push_back(thread);
  }
  for (const auto thread : threads) pthread_join(thread, nullptr);
  return static_cast<int>(threads.size());
}

void DefaultPause(std::uint32_t ms, const std::atomic<bool>& cancel) {
  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  while (!cancel.load() && std::chrono::steady_clock::now() < until)
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
}

// --- Planning ----------------------------------------------------------------------------------------------------

// The plan for a build: its files for the language, each with the end of its span in the ZIP.
Error MakePlan(const std::vector<ZipEntry>& entries, const ZipDirectoryLocation& location, std::uint64_t zip_size,
               const InstallManifest* manifest, const std::string& requested, Plan* plan) {
  plan->zip_size = zip_size;
  plan->directory_offset = location.offset;
  plan->directory_size = location.size;
  plan->requested = requested;
  plan->locale = manifest ? ChooseLocale(*manifest, requested) : std::string();
  plan->language = SteamLanguageFor(plan->locale);
  if (manifest && !manifest->version.empty()) plan->version = manifest->version;
  const InstallManifest none;
  const InstallSelection selector(manifest ? *manifest : none, plan->locale);
  PatternSet deletes;
  if (manifest) {
    for (const auto& pattern : manifest->deletes) deletes.Add(pattern);
    for (const auto& pattern : manifest->ignores)
      if (!pattern.empty() && FieldAllowed(pattern)) plan->ignores.push_back(pattern);
  }

  std::vector<const ZipEntry*> order;
  order.reserve(entries.size());
  for (const auto& entry : entries) order.push_back(&entry);
  std::sort(order.begin(), order.end(),
            [](const ZipEntry* a, const ZipEntry* b) { return a->local_header_offset < b->local_header_offset; });
  std::set<std::string> kept_parents, all_parents;
  const auto parents_of = [](const std::string& path, std::set<std::string>* out) {
    for (std::size_t slash = path.find('/'); slash != std::string::npos; slash = path.find('/', slash + 1))
      out->insert(LowerAscii(path.substr(0, slash)));
  };
  for (std::size_t i = 0; i < order.size(); ++i) {
    const auto& entry = *order[i];
    const std::uint64_t next = i + 1 < order.size() ? order[i + 1]->local_header_offset : location.offset;
    if (next < entry.local_header_offset + kZipLocalHeaderBytes + entry.compressed_size) return Error::kProtocol;
    if (entry.directory()) continue;
    parents_of(entry.path, &all_parents);
    if (!selector.Installs(entry.path) || deletes.Matches(entry.path)) continue;
    parents_of(entry.path, &kept_parents);
    PlanFile file;
    file.path = entry.path;
    file.method = entry.method;
    file.crc32 = entry.crc32;
    file.compressed_size = entry.compressed_size;
    file.size = entry.size;
    file.local_header_offset = entry.local_header_offset;
    file.next_offset = next;
    plan->files.push_back(std::move(file));
  }
  // A folder the ZIP names is made when a kept file is in it, or when it holds no file at all (an empty folder the
  // game expects) and the language keeps it.
  for (const auto* entry : order) {
    if (!entry->directory()) continue;
    const auto folder = entry->path.substr(0, entry->path.size() - 1);
    const auto lower = LowerAscii(folder);
    if (kept_parents.count(lower) || (!all_parents.count(lower) && selector.Installs(folder)))
      plan->folders.push_back(folder);
  }
  return Error::kNone;
}

}  // namespace

EaInstaller::Survey EaInstaller::Measure(const std::string& language, const std::atomic<bool>& cancel) {
  Survey out;
  Stats stats;
  const Logger log(hooks_.log);
  if (!hooks_.make_transport || !hooks_.link) return out;
  ++stats.link_fetches;
  auto first = hooks_.link({}, cancel);
  if (cancel.load()) {
    steam::ZeroizeSecret(first.url);
    out.error = Error::kCanceled;
    return out;
  }
  if (first.status != Link::Status::kOk || first.url.empty() || first.build_id.empty() || !FieldAllowed(first.build_id)) {
    steam::ZeroizeSecret(first.url);
    out.error = first.status == Link::Status::kOk ? Error::kProtocol : FromLink(first.status);
    return out;
  }
  SharedLink link(hooks_, first.build_id, std::move(first.url), &stats);
  out.build_id = first.build_id;
  Transport transport = hooks_.make_transport();
  std::string bytes, reason;
  std::uint64_t zip_size = 0;
  if (const auto error = FetchRange(hooks_, transport, link, 0, 1, cancel, stats, &bytes, &zip_size);
      error != Error::kNone) {
    out.error = error;
    return out;
  }
  const std::uint64_t tail_size = std::min<std::uint64_t>(zip_size, kZipTailBytes);
  if (const auto error = FetchRange(hooks_, transport, link, zip_size - tail_size, tail_size, cancel, stats, &bytes);
      error != Error::kNone) {
    out.error = error;
    return out;
  }
  ZipDirectoryLocation location;
  if (!LocateZipDirectory(bytes, zip_size, &location, &reason)) {
    log("ea install step=measure result=protocol reason=%s", reason.c_str());
    return out;
  }
  std::vector<ZipEntry> entries;
  std::optional<InstallManifest> manifest;
  if (const auto error = ReadBuildDirectory(hooks_, transport, link, location, cancel, stats, log, &entries, &manifest);
      error != Error::kNone) {
    out.error = error;
    return out;
  }
  const auto measure = [&](const std::string& code, Plan* plan) {
    plan->version = first.version;
    return MakePlan(entries, location, zip_size, manifest ? &*manifest : nullptr, code, plan);
  };
  Plan chosen;
  if (measure(language, &chosen) != Error::kNone) return out;
  out.version = chosen.version;
  out.locale = chosen.locale;
  out.download_bytes = chosen.DownloadBytes();
  out.install_bytes = chosen.InstallBytes();
  if (manifest)
    for (const auto& code : ManifestLanguages(*manifest)) {
      Plan each;
      if (measure(code, &each) != Error::kNone) return out;
      out.languages.push_back({code, each.DownloadBytes(), each.InstallBytes()});
    }
  out.error = Error::kNone;
  log("ea install step=measure result=ok files=%zu languages=%zu", entries.size(), out.languages.size());
  return out;
}

namespace {

// The entry of `folder` named `wanted` (lower case) without case, when it is of `type` (S_IFDIR, S_IFREG).
std::optional<std::string> FindEntryNoCase(const std::string& folder, std::string_view wanted, mode_t type) {
  DIR* dir = ::opendir(folder.c_str());
  if (!dir) return std::nullopt;
  std::optional<std::string> found;
  while (const dirent* entry = ::readdir(dir)) {
    const std::string name = entry->d_name;
    if (LowerAscii(name) != wanted) continue;
    struct stat st {};
    if (::lstat((folder + "/" + name).c_str(), &st) == 0 && (st.st_mode & S_IFMT) == type) {
      found = name;
      break;
    }
  }
  ::closedir(dir);
  return found;
}

std::optional<std::string> InstallerFilePath(const std::string& root, std::string_view name) {
  const auto folder = FindEntryNoCase(root, "__installer", S_IFDIR);
  if (!folder) return std::nullopt;
  const auto file = FindEntryNoCase(Join(root, *folder), name, S_IFREG);
  if (!file) return std::nullopt;
  return Join(root, *folder) + "/" + *file;
}

}  // namespace

std::optional<std::string> InstallManifestPath(const std::string& root) {
  return InstallerFilePath(root, "installerdata.xml");
}

std::optional<std::string> TouchupDataPath(const std::string& root) { return InstallerFilePath(root, "touchup.dat"); }

const char* EaInstallErrorName(Error error) {
  switch (error) {
    case Error::kNone: return "ok";
    case Error::kCanceled: return "canceled";
    case Error::kSignedOut: return "signed_out";
    case Error::kNetwork: return "network";
    case Error::kCorrupt: return "corrupt";
    case Error::kNoSpace: return "no_space";
    case Error::kStorage: return "storage";
    case Error::kProtocol: return "protocol";
    case Error::kNoBuild: return "no_build";
    case Error::kNotOwned: return "not_owned";
  }
  return "protocol";
}

EaInstaller::EaInstaller(Hooks hooks) : hooks_(std::move(hooks)) {
  if (!hooks_.pause) hooks_.pause = DefaultPause;
  hooks_.parallel = std::clamp(hooks_.parallel, 1, kEaMaxParallel);
  if (hooks_.range_bytes == 0 || hooks_.range_bytes > kEaRangeBytes) hooks_.range_bytes = kEaRangeBytes;
  if (hooks_.resume_every_bytes == 0) hooks_.resume_every_bytes = kEaResumeEveryBytes;
}

std::optional<std::string> EaInstaller::SavedLanguage(const std::string& root) {
  const auto plan = ReadPlan(root);
  if (!plan) return std::nullopt;
  return plan->requested;
}

std::optional<EaInstaller::Progress> EaInstaller::SavedProgress(const std::string& root) {
  const auto plan = ReadPlan(root);
  if (!plan) return std::nullopt;
  Progress progress;
  progress.total = plan->InstallBytes();
  const auto verified = ReadVerified(root, *plan);
  for (const auto& [index, crc] : verified) progress.done += plan->files[index].size;
  for (std::size_t index = 0; index < plan->files.size(); ++index) {
    if (verified.count(index)) continue;
    std::string bytes;
    Resume resume;
    if (ReadSmallFile(ResumePath(root, index), 1024 * 1024, &bytes) &&
        DecodeResume(bytes, plan->files[index], &resume.data_start, &resume.point))
      progress.done += resume.point.out;
  }
  progress.held = progress.done;
  return progress;
}

EaInstaller::Outcome EaInstaller::Run(const Target& target, const std::atomic<bool>& cancel,
                                      const std::function<void(const Progress&)>& progress) {
  Outcome out;
  Stats stats;
  const Logger log(hooks_.log);
  const auto finish = [&](Error error) {
    out.error = error;
    out.stats.link_fetches = stats.link_fetches.load();
    out.stats.retries = stats.retries.load();
    out.stats.redone_files = stats.redone_files.load();
    out.stats.resumed_files = stats.resumed_files.load();
    out.stats.kept_files = stats.kept_files.load();
    out.stats.requests = stats.requests.load();
    return out;
  };
  const auto& root = target.root;
  if (!hooks_.make_transport || !hooks_.link || !hooks_.free_bytes) return finish(Error::kProtocol);
  if (!MakeRoot(root) || !MakeDirectory(Join(root, kEaDirName)) || !MakeDirectory(Join(root, kEaDownloadDirName)) ||
      !MakeDirectory(Join(root, kEaResumeDirPath)))
    return finish(FromErrno(errno));

  // The live build and its address.
  ++stats.link_fetches;
  auto first = hooks_.link({}, cancel);
  if (cancel.load()) return finish(Error::kCanceled);
  if (first.status != Link::Status::kOk || first.url.empty() || first.build_id.empty() ||
      !FieldAllowed(first.build_id)) {
    steam::ZeroizeSecret(first.url);
    log("ea install step=link result=%s", EaInstallErrorName(FromLink(first.status)));
    return finish(first.status == Link::Status::kOk ? Error::kProtocol : FromLink(first.status));
  }
  SharedLink link(hooks_, first.build_id, std::move(first.url), &stats);
  out.build_id = first.build_id;

  // The ZIP as it is now: its size and the directory's place, read from its tail. A client serves one thread at a
  // time: the plan has its own, as each worker does.
  Transport planner = hooks_.make_transport();
  std::string bytes;
  std::uint64_t zip_size = 0;
  if (const auto error = FetchRange(hooks_, planner, link, 0, 1, cancel, stats, &bytes, &zip_size);
      error != Error::kNone)
    return finish(error);
  const std::uint64_t tail_size = std::min<std::uint64_t>(zip_size, kZipTailBytes);
  if (const auto error = FetchRange(hooks_, planner, link, zip_size - tail_size, tail_size, cancel, stats, &bytes);
      error != Error::kNone)
    return finish(error);
  ZipDirectoryLocation location;
  std::string reason;
  if (!LocateZipDirectory(bytes, zip_size, &location, &reason)) {
    log("ea install step=plan result=protocol reason=%s", reason.c_str());
    return finish(Error::kProtocol);
  }

  auto existing = ReadPlan(root);
  Plan plan;
  bool fresh_journal = false;
  std::vector<std::string> journal_lines;
  if (existing && existing->build_id == first.build_id && existing->zip_size == zip_size &&
      existing->directory_offset == location.offset && existing->directory_size == location.size &&
      existing->requested == target.language) {
    plan = std::move(*existing);
    // A finished install run again: its files go into a new journal, so the run checks and keeps them.
    std::string done;
    if (ReadSmallFile(Join(root, kEaDonePath), 4096, &done)) {
      fresh_journal = true;
      for (const auto& [index, crc] : ReadVerified(root, plan))
        journal_lines.push_back("f\t" + std::to_string(index) + "\t" + Hex32(crc));
    }
  } else {
    std::vector<ZipEntry> entries;
    std::optional<InstallManifest> manifest;
    if (const auto error = ReadBuildDirectory(hooks_, planner, link, location, cancel, stats, log, &entries, &manifest);
        error != Error::kNone)
      return finish(error);
    plan.build_id = first.build_id;
    plan.version = first.version;
    if (const auto error =
            MakePlan(entries, location, zip_size, manifest ? &*manifest : nullptr, target.language, &plan);
        error != Error::kNone) {
      log("ea install step=plan result=protocol reason=overlapping entries");
      return finish(error);
    }
    // A file an older manifest's <ignore> names that is already there (the player's settings, from the install this
    // one replaces) stays as it is: the plan doesn't write it. One the installed build's rules kept but the new
    // manifest no longer names goes into the plan by its own path, so Finish (and a run that resumes this plan) keeps
    // it too; the old rule itself doesn't, or it would hold back game files the new builds add.
    PatternSet manifest_ignores, installed_ignores;
    for (const auto& pattern : plan.ignores) manifest_ignores.Add(pattern);
    if (existing)
      for (const auto& pattern : existing->ignores) installed_ignores.Add(pattern);
    if (!manifest_ignores.empty() || !installed_ignores.empty()) {
      const auto before = plan.files.size();
      std::vector<std::string> carried;
      plan.files.erase(std::remove_if(plan.files.begin(), plan.files.end(),
                                      [&](const PlanFile& file) {
                                        const bool named = manifest_ignores.Matches(file.path);
                                        if (!named && !installed_ignores.Matches(file.path)) return false;
                                        struct stat st {};
                                        if (::lstat(Join(root, file.path).c_str(), &st) != 0 || !S_ISREG(st.st_mode))
                                          return false;
                                        if (!named) carried.push_back("/" + file.path);
                                        return true;
                                      }),
                       plan.files.end());
      // The same for one the new build doesn't have at all: Finish would delete it as the old install's.
      if (existing && !installed_ignores.empty()) {
        std::set<std::string> planned;
        for (const auto& file : plan.files) planned.insert(LowerAscii(file.path));
        for (const auto& path : carried) planned.insert(LowerAscii(path.substr(1)));
        for (const auto& file : existing->files) {
          struct stat st {};
          if (planned.count(LowerAscii(file.path)) || manifest_ignores.Matches(file.path) ||
              !installed_ignores.Matches(file.path) || ::lstat(Join(root, file.path).c_str(), &st) != 0 ||
              !S_ISREG(st.st_mode))
            continue;
          planned.insert(LowerAscii(file.path));
          carried.push_back("/" + file.path);
        }
      }
      plan.ignores.insert(plan.ignores.end(), carried.begin(), carried.end());
      if (plan.files.size() != before) log("ea install step=plan player_files=%zu", before - plan.files.size());
    }
    PatternSet ignored;
    for (const auto& pattern : plan.ignores) ignored.Add(pattern);
    // Keep what an earlier plan finished when the new one has the same file; delete what only the old one had.
    fresh_journal = true;
    if (existing) {
      const auto old_verified = ReadVerified(root, *existing);
      std::unordered_map<std::string, const PlanFile*> finished;
      std::set<std::string> wanted;
      for (const auto& file : plan.files) wanted.insert(LowerAscii(file.path));
      for (const auto& [index, crc] : old_verified) {
        const auto& file = existing->files[index];
        if (FileSize(Join(root, file.path)) == file.size) finished[LowerAscii(file.path)] = &file;
      }
      for (std::size_t index = 0; index < plan.files.size(); ++index) {
        const auto& file = plan.files[index];
        const auto found = finished.find(LowerAscii(file.path));
        if (found == finished.end() || found->second->size != file.size || found->second->crc32 != file.crc32) continue;
        journal_lines.push_back("f\t" + std::to_string(index) + "\t" + Hex32(file.crc32));
        ++stats.kept_files;
      }
      // A file of the installed game stays until the new plan's files are in (a language change that stops for
      // space or the network leaves the game as it was); Finish removes it. A file the old plan wrote that the
      // installed game doesn't list goes now; a file the old plan never wrote isn't its to delete. A file where the
      // new plan needs a folder goes now too, or the new plan could never be written.
      std::set<std::string> new_folders;
      for (const auto& folder : plan.folders) new_folders.insert(LowerAscii(folder));
      for (const auto& file : plan.files)
        for (std::size_t slash = file.path.find('/'); slash != std::string::npos; slash = file.path.find('/', slash + 1))
          new_folders.insert(LowerAscii(file.path.substr(0, slash)));
      const auto listed = ListedFiles(root);
      for (std::size_t index = 0; index < existing->files.size(); ++index) {
        const auto& file = existing->files[index];
        ::unlink(PartPath(root, file).c_str());
        const auto lower = LowerAscii(file.path);
        if (wanted.count(lower)) continue;
        const bool written_by_old_plan = old_verified.count(index) != 0;
        if (new_folders.count(lower) ||
            (listed && !listed->count(lower) && written_by_old_plan && !ignored.Matches(file.path))) {
          if (RemoveGameFile(root, file.path)) RemoveEmptyFolders(root, file.path, new_folders);
        }
      }
      log("ea install step=replan kept=%d old_build=%s", stats.kept_files.load(),
          existing->build_id == plan.build_id ? "same" : "other");
    }
    RemoveTree(Join(root, kEaResumeDirPath));
    if (!MakeDirectory(Join(root, kEaResumeDirPath))) return finish(FromErrno(errno));
    int err = 0;
    if (!SaveAtomically(Join(root, kEaPlanPath), FormatPlan(plan), &err)) return finish(FromErrno(err));
  }
  out.version = plan.version;
  out.locale = plan.locale;
  out.language = plan.language;
  out.install_bytes = plan.InstallBytes();
  out.download_bytes = plan.DownloadBytes();
  out.files = plan.files.size();

  ::unlink(Join(root, kEaDonePath).c_str());
  Journal journal;
  int err = 0;
  if (!journal.Open(root, fresh_journal, &err)) return finish(FromErrno(err));
  for (const auto& line : journal_lines)
    if (!journal.Append(line, &err)) return finish(FromErrno(err));

  // What is on the drive: finished files (still there, at their size), and parts with a resume point.
  // A finished file an <ignore> names that is still there is the player's (settings they changed): kept at any size,
  // or a run of the same build again would write the build's copy over it.
  PatternSet player_files;
  for (const auto& pattern : plan.ignores) player_files.Add(pattern);
  const auto players = [&](const PlanFile& file) {
    struct stat st {};
    return !player_files.empty() && player_files.Matches(file.path) &&
           ::lstat(Join(root, file.path).c_str(), &st) == 0 && S_ISREG(st.st_mode);
  };
  auto verified = ReadJournal(root, plan.files.size());
  for (auto it = verified.begin(); it != verified.end();) {
    const auto& file = plan.files[it->first];
    if (it->second == file.crc32 && (FileSize(Join(root, file.path)) == file.size || players(file))) {
      ++it;
      continue;
    }
    if (!journal.Append("x\t" + std::to_string(it->first), &err)) return finish(FromErrno(err));
    it = verified.erase(it);
  }
  // Also one the journal lost (a run of the same build stopped while it wrote the journal again): it is there, so it's
  // the player's, never downloaded over.
  for (std::size_t index = 0; index < plan.files.size(); ++index) {
    if (verified.count(index) || !players(plan.files[index])) continue;
    if (!journal.Append("f\t" + std::to_string(index) + "\t" + Hex32(plan.files[index].crc32), &err))
      return finish(FromErrno(err));
    verified[index] = plan.files[index].crc32;
  }
  std::map<std::size_t, Resume> resumes;
  std::uint64_t held = 0;
  for (const auto& [index, crc] : verified) held += plan.files[index].size;
  for (std::size_t index = 0; index < plan.files.size(); ++index) {
    if (verified.count(index)) continue;
    const auto& file = plan.files[index];
    const auto point_path = ResumePath(root, index);
    Resume resume;
    if (ReadSmallFile(point_path, 1024 * 1024, &bytes) &&
        DecodeResume(bytes, file, &resume.data_start, &resume.point) &&
        FileSize(PartPath(root, file)).value_or(0) >= resume.point.out) {
      held += resume.point.out;
      resumes.emplace(index, std::move(resume));
      continue;
    }
    ::unlink(point_path.c_str());
    ::unlink(PartPath(root, file).c_str());
  }
  const std::uint64_t total = plan.InstallBytes();
  const std::uint64_t left = total - std::min(total, held);
  log("ea install step=plan result=ok files=%zu install_bytes=%llu download_bytes=%llu locale=%s finished=%zu "
      "resumable=%zu left_bytes=%llu",
      plan.files.size(), static_cast<unsigned long long>(total),
      static_cast<unsigned long long>(plan.DownloadBytes()), plan.locale.empty() ? "all" : plan.locale.c_str(),
      verified.size(), resumes.size(), static_cast<unsigned long long>(left));

  if (left > 0 && hooks_.free_bytes) {
    const auto free = hooks_.free_bytes(root);
    if (free && *free < left + kEaSpaceMargin) {
      log("ea install step=space result=no_space need_mb=%llu free_mb=%llu",
          static_cast<unsigned long long>((left + kEaSpaceMargin) >> 20), static_cast<unsigned long long>(*free >> 20));
      return finish(Error::kNoSpace);
    }
  }

  // The jobs: every file not finished, a run of small neighbours as one, biggest first.
  std::vector<Job> jobs;
  for (std::size_t index = 0; index < plan.files.size(); ++index) {
    if (verified.count(index)) continue;
    const auto& file = plan.files[index];
    const std::uint64_t span = file.next_offset - file.local_header_offset;
    const bool small = file.compressed_size <= kEaSmallFileBytes && !resumes.count(index);
    if (small && !jobs.empty() && jobs.back().span + span <= kSmallRunBytes) {
      auto& job = jobs.back();
      const auto last = job.files.back();
      if (last + 1 == index && plan.files[last].next_offset == file.local_header_offset &&
          plan.files[last].compressed_size <= kEaSmallFileBytes && !resumes.count(job.files.front())) {
        job.files.push_back(index);
        job.span += span;
        continue;
      }
    }
    jobs.push_back({{index}, span});
  }
  std::stable_sort(jobs.begin(), jobs.end(), [](const Job& a, const Job& b) { return a.span > b.span; });

  Shared shared(hooks_, log, root, plan, link, journal, stats, resumes, cancel);
  shared.done.store(held);
  const auto report = [&] {
    if (!progress) return;
    Progress now;
    now.done = std::min(shared.done.load(), total);
    now.total = total;
    now.held = held;
    progress(now);
  };
  report();
  if (!jobs.empty()) {
    std::atomic<std::size_t> next_job{0};
    std::atomic<int> running{0};
    std::mutex wait_mutex;
    std::condition_variable wake;
    const int workers = std::min<int>(hooks_.parallel, static_cast<int>(jobs.size()));
    out.stats.parallel = workers;
    const std::function<void()> work = [&] {
      Transport transport = hooks_.make_transport();
      for (;;) {
        const auto job = next_job.fetch_add(1);
        if (job >= jobs.size() || shared.stop.load()) break;
        JobReader reader(shared, transport, jobs[job]);
        const auto error = reader.Run();
        if (error == Error::kNone) shared.finished_jobs.fetch_add(1);
        else if (!(error == Error::kCanceled && shared.stop.load())) shared.Fail(error);
      }
      std::lock_guard<std::mutex> lock(wait_mutex);
      running.fetch_sub(1);
      wake.notify_all();
    };
    running.store(workers);
    std::thread coordinator([&] {
      std::unique_lock<std::mutex> lock(wait_mutex);
      while (running.load() > 0) {
        wake.wait_for(lock, std::chrono::milliseconds(250));
        if (cancel.load()) shared.stop.store(true);
        lock.unlock();
        report();
        lock.lock();
      }
    });
    const int started = RunOnThreads(workers, work);
    // Workers that never started never count themselves out: the coordinator would wait for them forever.
    if (started < workers) {
      std::lock_guard<std::mutex> lock(wait_mutex);
      running.fetch_sub(workers - started);
      wake.notify_all();
    }
    coordinator.join();
    report();
    if (!started) return finish(Error::kStorage);
    if (shared.error != Error::kNone) {
      log("ea install step=download result=%s", EaInstallErrorName(shared.error));
      return finish(shared.error);
    }
    // A cancel that came once every file was in doesn't undo the install.
    if (shared.finished_jobs.load() != jobs.size()) return finish(Error::kCanceled);
  }

  // Every file is in: the folders, the file list, and no more download state.
  std::set<std::string> folders;
  for (const auto& folder : plan.folders) folders.insert(folder);
  for (const auto& file : plan.files)
    for (std::size_t slash = file.path.find('/'); slash != std::string::npos; slash = file.path.find('/', slash + 1))
      folders.insert(file.path.substr(0, slash));
  std::string list;
  for (const auto& folder : folders) {
    if (!MakeFolders(root, folder, true)) return finish(FromErrno(errno));
    list += "d\t" + folder + "\n";
  }
  for (const auto& file : plan.files) list += "f\t" + file.path + "\n";
  // The files of the install this one replaces that the plan doesn't have (the old language's) go now, apart from
  // the player's files an <ignore> names.
  {
    std::set<std::string> wanted;
    for (const auto& file : plan.files) wanted.insert(LowerAscii(file.path));
    PatternSet ignored;
    for (const auto& pattern : plan.ignores) ignored.Add(pattern);
    std::set<std::string> kept_folders;
    for (const auto& folder : folders) kept_folders.insert(LowerAscii(folder));
    if (const auto listed = ListedFiles(root))
      for (const auto& [lower, path] : *listed)
        if (!wanted.count(lower) && !ignored.Matches(path)) {
          if (RemoveGameFile(root, path)) RemoveEmptyFolders(root, path, kept_folders);
        }
  }
  if (!SaveAtomically(Join(root, kEaFileListName), list, &err) ||
      !SaveAtomically(Join(root, kEaDonePath), plan.build_id + "\n", &err))
    return finish(FromErrno(err));
  RemoveTree(Join(root, kEaDownloadDirName));
  log("ea install step=finish result=ok files=%zu requests=%d retries=%d links=%d resumed=%d redone=%d kept=%d",
      plan.files.size(), stats.requests.load(), stats.retries.load(), stats.link_fetches.load(),
      stats.resumed_files.load(), stats.redone_files.load(), stats.kept_files.load());
  return finish(Error::kNone);
}

}  // namespace playden::ea
