// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/installer.h"

#include "epic/api.h"
#include "epic/language_tags.h"
#include "epic/line_reader.h"
#include "epic/manifest.h"
#include "epic/path_rules.h"
#include "epic/update_diff.h"
#include "library/store.h"
#include "platform/owned_heap.h"
#include "platform/secret.h"

#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace playden::epic {
namespace {

using Error = EpicInstaller::Outcome::Error;

constexpr std::size_t kVerifyBufferBytes = 256 * 1024;
constexpr std::size_t kMaxOpenTargetFiles = 24;
constexpr std::size_t kMaxManifestDownloadBytes = 64 * 1024 * 1024;

std::string Join(const std::string& root, std::string_view relative) {
  if (relative.empty()) return root;
  std::string out = root;
  out.push_back('/');
  out.append(relative.data(), relative.size());
  return out;
}

std::string ParentRelative(std::string_view relative) {
  const auto slash = relative.rfind('/');
  return slash == std::string_view::npos ? std::string() : std::string(relative.substr(0, slash));
}

std::string JoinArguments(std::string_view a, std::string_view b) {
  while (!a.empty() && a.front() == ' ') a.remove_prefix(1);
  while (!a.empty() && a.back() == ' ') a.remove_suffix(1);
  while (!b.empty() && b.front() == ' ') b.remove_prefix(1);
  while (!b.empty() && b.back() == ' ') b.remove_suffix(1);
  if (a.empty()) return std::string(b);
  if (b.empty()) return std::string(a);
  std::string out;
  out.reserve(a.size() + 1 + b.size());
  out.append(a);
  out.push_back(' ');
  out.append(b);
  return out;
}

bool ValidRoot(const std::string& root) {
  if (root.size() < 2 || root.front() != '/' || root.back() == '/') return false;
  std::size_t at = 1;
  while (at <= root.size()) {
    const auto slash = root.find('/', at);
    const auto end = slash == std::string::npos ? root.size() : slash;
    const std::string_view comp(root.data() + at, end - at);
    if (comp.empty() || comp == "." || comp == "..") return false;
    if (slash == std::string::npos) break;
    at = slash + 1;
  }
  return true;
}

bool IsRealDirectory(const std::string& path) {
  struct stat st {};
  return ::lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool MakeDirectory(const std::string& path) {
  if (::mkdir(path.c_str(), 0777) != 0 && errno != EEXIST) return false;
  return IsRealDirectory(path);
}

bool MakeRoot(const std::string& root) {
  for (std::size_t slash = root.find('/', 1); slash != std::string::npos; slash = root.find('/', slash + 1)) {
    const auto parent = root.substr(0, slash);
    struct stat st {};
    if (::stat(parent.c_str(), &st) == 0) {
      if (!S_ISDIR(st.st_mode)) return false;
      continue;
    }
    if (::mkdir(parent.c_str(), 0777) != 0 && errno != EEXIST) return false;
  }
  return MakeDirectory(root);
}

bool MakeFolders(const std::string& root, std::string_view relative, bool include_last) {
  std::size_t at = 0;
  for (;;) {
    const auto slash = relative.find('/', at);
    if (slash == std::string_view::npos) break;
    if (!MakeDirectory(Join(root, relative.substr(0, slash)))) return false;
    at = slash + 1;
  }
  return !include_last || relative.empty() || MakeDirectory(Join(root, relative));
}

Error WriteErrorFromErrno(int err) { return err == ENOSPC ? Error::kNoSpace : Error::kStorage; }

bool RunOnStack(std::size_t stack, const std::function<void()>& work) {
  pthread_attr_t attr;
  if (pthread_attr_init(&attr) != 0) return false;
  bool ok = pthread_attr_setstacksize(&attr, stack) == 0;
  pthread_t thread{};
  ok = ok && pthread_create(
                 &thread, &attr,
                 +[](void* arg) -> void* {
                   (*static_cast<const std::function<void()>*>(arg))();
                   return nullptr;
                 },
                 const_cast<std::function<void()>*>(&work)) == 0;
  pthread_attr_destroy(&attr);
  if (ok) pthread_join(thread, nullptr);
  return ok;
}

class Logger {
 public:
  explicit Logger(const std::function<void(const std::string&)>& log) : log_(log) {}
  void operator()(const char* fmt, ...) const __attribute__((format(printf, 2, 3))) {
    if (!log_) return;
    char buf[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    log_(buf);
  }

 private:
  const std::function<void(const std::string&)>& log_;
};

// A new file at `tmp` for an atomic write: whatever had the name goes first (a link of either kind is only unlinked,
// never written through: O_TRUNC on a hard link would empty the file it shares), then O_EXCL makes a fresh one.
int OpenFreshTemp(const std::string& tmp) {
  if (::unlink(tmp.c_str()) != 0 && errno != ENOENT) return -1;
  return ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
}

bool SaveBytesAtomically(const std::string& path, const std::uint8_t* data, std::size_t size, Error* out_err) {
  const std::string tmp = path + ".tmp";
  const int fd = OpenFreshTemp(tmp);
  if (fd < 0) {
    *out_err = WriteErrorFromErrno(errno);
    return false;
  }
  std::size_t off = 0;
  bool ok = true;
  int saved_err = 0;
  while (off < size) {
    const ssize_t n = ::write(fd, data + off, size - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      ok = false;
      saved_err = errno;
      break;
    }
    off += static_cast<std::size_t>(n);
  }
  if (ok && ::fsync(fd) != 0) {
    ok = false;
    saved_err = errno;
  }
  if (::close(fd) != 0 && ok) {
    ok = false;
    saved_err = errno;
  }
  if (!ok || ::rename(tmp.c_str(), path.c_str()) != 0) {
    if (ok) saved_err = errno;
    ::unlink(tmp.c_str());
    *out_err = WriteErrorFromErrno(saved_err);
    return false;
  }
  // The rename is on the drive before anything written after it (an update's "staged" after its "old").
  if (!SyncParentDir(path)) {
    *out_err = Error::kStorage;
    return false;
  }
  *out_err = Error::kNone;
  return true;
}

std::optional<Bytes> ReadFileBytesBounded(const std::string& path, std::size_t max_bytes) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return std::nullopt;
  struct stat st {};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
      static_cast<std::uint64_t>(st.st_size) > max_bytes) {
    ::close(fd);
    return std::nullopt;
  }
  Bytes out(static_cast<std::size_t>(st.st_size));
  std::size_t off = 0;
  while (off < out.size()) {
    const ssize_t n = ::read(fd, out.data() + off, out.size() - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      ::close(fd);
      return std::nullopt;
    }
    if (n == 0) break;
    off += static_cast<std::size_t>(n);
  }
  ::close(fd);
  if (off != out.size()) return std::nullopt;
  return out;
}

void SeedPathsFromFileList(const std::string& list_path, PathSet* paths) {
  if (list_path.empty()) return;
  LineReader reader(list_path);
  std::string line;
  bool complete = false;
  while (reader.Next(&line, &complete)) {
    if (!complete && line.size() > kMaxListLineBytes) continue;
    if (line.size() > 2 && (line[0] == 'd' || line[0] == 'f') && line[1] == '\t') {
      const auto rel = std::string_view(line).substr(2);
      if (!IsReservedName(rel.substr(0, rel.find('/')))) paths->Seed(rel, line[0] == 'd');
    }
  }
}

// Whether every folder from `root` down to `rel`'s parent is a real folder (lstat): nothing is removed through a link,
// which could lead into another game.
bool RealFoldersBelow(const std::string& root, std::string_view rel) {
  struct stat st {};
  if (::lstat(root.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return false;
  for (std::size_t slash = rel.find('/'); slash != std::string_view::npos; slash = rel.find('/', slash + 1)) {
    const std::string folder = Join(root, std::string(rel.substr(0, slash)));
    if (::lstat(folder.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return false;
  }
  return true;
}

// The files and folders the list names, as an earlier plan of this game placed them. Only whole lines count (a torn
// last line could name a shorter path that is someone else's), and never through a linked folder.
void RemovePlacedFilesFromOldPlan(const std::string& root, const std::string& file_list_path) {
  LineReader reader(file_list_path);
  std::vector<std::string> dirs;
  std::string line;
  bool complete = false;
  while (reader.Next(&line, &complete)) {
    if (!complete || line.size() <= 2 || line[1] != '\t') continue;
    const auto norm = NormalizePath(std::string_view(line).substr(2));
    if (!norm || !RealFoldersBelow(root, *norm)) continue;
    const std::string full = Join(root, *norm);
    struct stat st {};
    if (::lstat(full.c_str(), &st) != 0) continue;
    if (line[0] == 'f' && S_ISREG(st.st_mode)) {
      (void)::unlink(full.c_str());
    } else if (line[0] == 'd' && S_ISDIR(st.st_mode)) {
      dirs.push_back(full);
    }
  }
  std::sort(dirs.begin(), dirs.end(), [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
  for (const auto& d : dirs) {
    struct stat st {};
    if (::lstat(d.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && RealFoldersBelow(root, d.substr(root.size() + 1)))
      (void)::rmdir(d.c_str());
  }
}

bool IsRegularFile(const std::string& path) {
  struct stat st {};
  return ::lstat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

// The non-empty complete lines of a text file, for an update's lists; false when it can't be read.
bool ReadLines(const std::string& path, std::vector<std::string>* lines) {
  LineReader reader(path);
  if (!reader.open()) return false;
  std::string line;
  bool complete = false;
  while (reader.Next(&line, &complete)) {
    if (complete && !line.empty()) lines->push_back(line);  // a torn last line is left out
  }
  return !reader.failed();
}

bool SaveTextAtomically(const std::string& path, const std::string& text, Error* out_err) {
  return SaveBytesAtomically(path, reinterpret_cast<const std::uint8_t*>(text.data()), text.size(), out_err);
}

// The language a plan was made for (Target::language), saved beside it before the plan is: "language <code>\n", the
// code empty for every file. Nothing when there is no such file: a plan an older Playden saved, of every file.
std::string PlanLanguagePath(const PlanLayout& layout) { return layout.plan + ".language"; }

std::optional<std::string> ReadPlanLanguage(const PlanLayout& layout) {
  const std::string path = PlanLanguagePath(layout);
  struct stat st {};
  if (::lstat(path.c_str(), &st) != 0 && errno == ENOENT) return std::nullopt;
  const auto bytes = ReadFileBytesBounded(path, 256);
  if (!bytes) return std::string("\n");  // there but unreadable: matches no language, so the plan is made again
  std::string text(bytes->begin(), bytes->end());
  constexpr std::string_view kPrefix = "language ";
  if (text.size() < kPrefix.size() + 1 || text.compare(0, kPrefix.size(), kPrefix) != 0 || text.back() != '\n')
    return std::string("\n");  // damaged: matches no language, so the plan is made again
  return text.substr(kPrefix.size(), text.size() - kPrefix.size() - 1);
}

// Copies a regular file (never through a link) to `path` as SaveBytesAtomically writes it, a piece at a time: a long
// file list is never held whole.
bool CopyFileAtomically(const std::string& from, const std::string& path, Error* out_err) {
  const int in = ::open(from.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
  struct stat st {};
  if (in < 0 || ::fstat(in, &st) != 0 || !S_ISREG(st.st_mode)) {
    if (in >= 0) ::close(in);
    *out_err = Error::kStorage;
    return false;
  }
  const std::string tmp = path + ".tmp";
  const int out = OpenFreshTemp(tmp);
  if (out < 0) {
    ::close(in);
    *out_err = WriteErrorFromErrno(errno);
    return false;
  }
  std::unique_ptr<std::uint8_t[]> buffer(new std::uint8_t[64 * 1024]);
  bool ok = true;
  int saved_err = 0;
  bool read_failed = false;
  for (;;) {
    const ssize_t got = ::read(in, buffer.get(), 64 * 1024);
    if (got < 0 && errno == EINTR) continue;
    if (got < 0) {
      ok = false;
      read_failed = true;
      break;
    }
    if (got == 0) break;
    for (std::size_t off = 0; ok && off < static_cast<std::size_t>(got);) {
      const ssize_t n = ::write(out, buffer.get() + off, static_cast<std::size_t>(got) - off);
      if (n < 0 && errno == EINTR) continue;
      if (n < 0) {
        ok = false;
        saved_err = errno;
      } else {
        off += static_cast<std::size_t>(n);
      }
    }
    if (!ok) break;
  }
  ::close(in);
  if (ok && ::fsync(out) != 0) {
    ok = false;
    saved_err = errno;
  }
  if (::close(out) != 0 && ok) {
    ok = false;
    saved_err = errno;
  }
  if (!ok || ::rename(tmp.c_str(), path.c_str()) != 0) {
    if (ok) saved_err = errno;
    ::unlink(tmp.c_str());
    *out_err = read_failed ? Error::kStorage : WriteErrorFromErrno(saved_err);
    return false;
  }
  // The rename is on the drive before anything written after it (an update's "staged" after its "old").
  if (!SyncParentDir(path)) {
    *out_err = Error::kStorage;
    return false;
  }
  *out_err = Error::kNone;
  return true;
}

// Each file-list line ("f\t<path>", "d\t<path>") of `lists` (a list that isn't there adds nothing; a torn last line is
// left out), once, written to `path` as SaveBytesAtomically writes it. Two passes over the lists, so only 16 bytes per
// line are held (a hash and its place), never the lines: a game of 500,000 files has a million of them. Two different
// lines with one 64-bit hash would keep only the first; an uninstall's walk still removes a file its list leaves out.
bool SaveListUnionAtomically(const std::vector<std::string>& lists, const std::string& path, Error* out_err) {
  const auto is_entry = [](const std::string& line) {
    return line.size() > 2 && (line[0] == 'f' || line[0] == 'd') && line[1] == '\t';
  };
  // Calls `take` with each entry line of every list in order; false when a list that is there can't be read.
  const auto each_line = [&lists, &is_entry](const auto& take) {
    std::string line;
    bool complete = false;
    for (const auto& list : lists) {
      if (!IsRegularFile(list)) continue;
      LineReader reader(list);
      if (!reader.open()) return false;
      while (reader.Next(&line, &complete))
        if (complete && is_entry(line)) take(line);
      if (reader.failed()) return false;
    }
    return true;
  };
  const auto hash = [](const std::string& line) {
    std::uint64_t h = 1469598103934665603ull;  // FNV-1a
    for (const unsigned char c : line) h = (h ^ c) * 1099511628211ull;
    return h;
  };
  std::vector<bool> keep;
  std::uint64_t digest = 0;  // every line's hash, summed: the second pass must see the same lines
  {
    std::vector<std::pair<std::uint64_t, std::size_t>> seen;
    if (!each_line([&](const std::string& line) {
          seen.emplace_back(hash(line), seen.size());
          digest += seen.back().first;
        })) {
      *out_err = Error::kStorage;
      return false;
    }
    std::sort(seen.begin(), seen.end());
    keep.assign(seen.size(), false);
    for (std::size_t i = 0; i < seen.size(); ++i)
      if (i == 0 || seen[i].first != seen[i - 1].first) keep[seen[i].second] = true;
  }
  const std::string tmp = path + ".tmp";
  const int fd = OpenFreshTemp(tmp);
  if (fd < 0) {
    *out_err = WriteErrorFromErrno(errno);
    return false;
  }
  std::string pending;
  int saved_err = 0;
  bool write_ok = true;
  const auto flush = [&]() {
    for (std::size_t off = 0; write_ok && off < pending.size();) {
      const ssize_t n = ::write(fd, pending.data() + off, pending.size() - off);
      if (n < 0 && errno == EINTR) continue;
      if (n < 0) {
        write_ok = false;
        saved_err = errno;
      } else {
        off += static_cast<std::size_t>(n);
      }
    }
    pending.clear();
  };
  std::size_t index = 0;
  std::uint64_t second_digest = 0;
  bool read_ok = each_line([&](const std::string& line) {
    second_digest += hash(line);
    if (index < keep.size() && keep[index]) {
      pending += line;
      pending += '\n';
      if (pending.size() >= 64 * 1024) flush();
    }
    ++index;
  });
  // A list that changed between the passes (an edit over FTP) would pair the first pass's choices with other lines:
  // the job fails and the next run writes the list again.
  read_ok = read_ok && index == keep.size() && second_digest == digest;
  flush();
  bool ok = read_ok && write_ok;
  if (ok && ::fsync(fd) != 0) {
    ok = false;
    saved_err = errno;
  }
  if (::close(fd) != 0 && ok) {
    ok = false;
    saved_err = errno;
  }
  if (!ok || ::rename(tmp.c_str(), path.c_str()) != 0) {
    if (ok) saved_err = errno;
    ::unlink(tmp.c_str());
    *out_err = read_ok ? WriteErrorFromErrno(saved_err) : Error::kStorage;
    return false;
  }
  // The rename is on the drive before anything written after it (an update's "staged" after its "old").
  if (!SyncParentDir(path)) {
    *out_err = Error::kStorage;
    return false;
  }
  *out_err = Error::kNone;
  return true;
}

// The files an update staged so far, by the staged list (the console's readdir is unreliable), then their folders;
// the list, the journal and the update's plan go too, so the next run plans and stages afresh. The installed game is
// never touched.
void DropStagedUpdate(const std::string& work, const PlanLayout& layout) {
  const std::string staging = Join(work, kUpdateStagingName);
  // Whether the staging folder and every folder above <staging>/<path> are real folders (lstat): nothing is removed
  // through a link, which could lead into another game.
  const auto real_folders = [&staging](const std::string& path) {
    struct stat info {};
    for (auto folder = path; ; folder = ParentRelative(folder)) {
      const auto full = folder.empty() ? staging : Join(staging, folder);
      if (::lstat(full.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) return false;
      if (folder.empty()) return true;
    }
  };
  std::vector<std::string> staged;
  if (ReadLines(Join(work, kUpdateStagedName), &staged)) {
    std::vector<std::string> folders;
    for (const auto& path : staged) {
      const auto norm = NormalizePath(path);
      if (!norm || *norm != path || !real_folders(ParentRelative(path))) continue;
      (void)::unlink(Join(staging, path).c_str());
      for (auto parent = ParentRelative(path); !parent.empty(); parent = ParentRelative(parent)) folders.push_back(parent);
    }
    std::sort(folders.begin(), folders.end(),
              [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
    for (const auto& folder : folders)
      if (real_folders(ParentRelative(folder))) (void)::rmdir(Join(staging, folder).c_str());
  }
  (void)::unlink(Join(work, kUpdateStagedName).c_str());
  (void)::unlink(layout.journal.c_str());
  (void)::unlink(layout.plan.c_str());
}

bool VerifyFinishedFile(const std::string& path, std::uint64_t expected_size, const Sha1Digest& expected_sha1) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return false;
  struct stat st {};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
      static_cast<std::uint64_t>(st.st_size) != expected_size) {
    ::close(fd);
    return false;
  }
  std::unique_ptr<std::uint8_t[]> buf(new std::uint8_t[kVerifyBufferBytes]);
  Sha1 hasher;
  std::uint64_t total = 0;
  bool ok = true;
  while (total < expected_size) {
    const ssize_t n = ::read(fd, buf.get(), kVerifyBufferBytes);
    if (n < 0) {
      if (errno == EINTR) continue;
      ok = false;
      break;
    }
    if (n == 0) {
      ok = false;
      break;
    }
    hasher.Update(buf.get(), static_cast<std::size_t>(n));
    total += static_cast<std::uint64_t>(n);
  }
  ::close(fd);
  if (!ok || total != expected_size) return false;
  return hasher.FinalBytes() == expected_sha1;
}

mode_t ModeForTargetFile(const PlanEntry& entry) {
  if ((entry.flags & 0x04u) != 0) return 0777;
  if (entry.path.size() >= 4) {
    const std::string tail = FoldCase(std::string_view(entry.path).substr(entry.path.size() - 4));
    if (tail == ".exe" || tail == ".dll" || tail == ".bat" || tail == ".cmd") return 0777;
  }
  return 0666;
}

bool WriteAllPwrite(int fd, const std::uint8_t* data, std::size_t size, std::uint64_t offset, int* out_errno) {
  std::size_t done = 0;
  while (done < size) {
    const ssize_t n = ::pwrite(fd, data + done, size - done, static_cast<off_t>(offset + done));
    if (n < 0) {
      if (errno == EINTR) continue;
      *out_errno = errno;
      return false;
    }
    if (n == 0) {
      *out_errno = EIO;
      return false;
    }
    done += static_cast<std::size_t>(n);
  }
  *out_errno = 0;
  return true;
}

// Thread-safe bounded pool of open target file descriptors so PS5 open-fd budgets stay small.
class TargetFilePool {
 public:
  TargetFilePool(const std::string& root, const std::vector<PlanEntry>& entries)
      : root_(root), entries_(entries), prepared_(entries.size(), false) {}

  ~TargetFilePool() { CloseAll(); }

  bool WriteSlice(std::size_t file_index, std::uint64_t file_offset, const std::uint8_t* data, std::size_t size,
                  Error* out_err) {
    int fd = -1;
    bool close_after = false;
    {
      std::lock_guard<std::mutex> lock(mu_);
      fd = AcquireLocked(file_index, out_err);
      if (fd < 0) return false;
      ++pins_[file_index];
    }
    int write_err = 0;
    const bool ok = WriteAllPwrite(fd, data, size, file_offset, &write_err);
    {
      std::lock_guard<std::mutex> lock(mu_);
      const auto it = pins_.find(file_index);
      if (it != pins_.end() && --it->second == 0) {
        pins_.erase(it);
        if (evict_when_unpinned_.count(file_index)) {
          evict_when_unpinned_.erase(file_index);
          const auto fd_it = open_fds_.find(file_index);
          if (fd_it != open_fds_.end()) {
            close_after = true;
            open_fds_.erase(fd_it);
          }
        }
      }
    }
    if (close_after) (void)::close(fd);
    if (!ok) {
      *out_err = WriteErrorFromErrno(write_err);
      return false;
    }
    return true;
  }

  bool SyncAndCloseFile(std::size_t file_index, Error* out_err) {
    int fd = -1;
    {
      std::lock_guard<std::mutex> lock(mu_);
      const auto it = open_fds_.find(file_index);
      if (it != open_fds_.end()) {
        fd = it->second;
        open_fds_.erase(it);
      }
      lru_.erase(std::remove(lru_.begin(), lru_.end(), file_index), lru_.end());
      evict_when_unpinned_.erase(file_index);
    }
    if (fd < 0) {
      const std::string full = Join(root_, entries_[file_index].path);
      fd = ::open(full.c_str(), O_WRONLY | O_NOFOLLOW | O_CLOEXEC);
      if (fd < 0) {
        *out_err = WriteErrorFromErrno(errno);
        return false;
      }
    }
    int saved_err = 0;
    bool ok = ::fsync(fd) == 0;
    if (!ok) saved_err = errno;
    if (::close(fd) != 0 && ok) {
      ok = false;
      saved_err = errno;
    }
    if (!ok) {
      *out_err = WriteErrorFromErrno(saved_err);
      return false;
    }
    return true;
  }

  // The next open of the file truncates it, unless `keep` (a resume keeps parts already in it).
  void ResetPrepared(std::size_t file_index, bool keep) {
    int fd = -1;
    {
      std::lock_guard<std::mutex> lock(mu_);
      prepared_[file_index] = keep;
      const auto it = open_fds_.find(file_index);
      if (it != open_fds_.end()) {
        fd = it->second;
        open_fds_.erase(it);
      }
      lru_.erase(std::remove(lru_.begin(), lru_.end(), file_index), lru_.end());
    }
    if (fd >= 0) (void)::close(fd);
  }

  void CloseAll() {
    std::unordered_map<std::size_t, int> fds;
    {
      std::lock_guard<std::mutex> lock(mu_);
      fds.swap(open_fds_);
      lru_.clear();
      evict_when_unpinned_.clear();
    }
    for (const auto& [_, fd] : fds) (void)::close(fd);
  }

 private:
  int AcquireLocked(std::size_t file_index, Error* out_err) {
    const auto found = open_fds_.find(file_index);
    if (found != open_fds_.end()) {
      lru_.erase(std::remove(lru_.begin(), lru_.end(), file_index), lru_.end());
      lru_.push_back(file_index);
      return found->second;
    }

    while (open_fds_.size() >= kMaxOpenTargetFiles && !lru_.empty()) {
      std::size_t victim = lru_.front();
      lru_.pop_front();
      const auto v_it = open_fds_.find(victim);
      if (v_it == open_fds_.end()) continue;
      if (pins_.count(victim)) {
        evict_when_unpinned_.insert(victim);
        continue;
      }
      (void)::close(v_it->second);
      open_fds_.erase(v_it);
      break;
    }

    const PlanEntry& entry = entries_[file_index];
    const std::string full = Join(root_, entry.path);
    struct stat st {};
    if (::lstat(full.c_str(), &st) == 0 && !S_ISREG(st.st_mode)) {
      *out_err = Error::kStorage;
      return -1;
    }
    const mode_t mode = ModeForTargetFile(entry);
    const int flags = O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC | (prepared_[file_index] ? 0 : O_TRUNC);
    const int fd = ::open(full.c_str(), flags, mode);
    if (fd < 0) {
      *out_err = WriteErrorFromErrno(errno);
      return -1;
    }
    (void)::fchmod(fd, mode);
    prepared_[file_index] = true;
    open_fds_[file_index] = fd;
    lru_.push_back(file_index);
    return fd;
  }

  const std::string& root_;
  const std::vector<PlanEntry>& entries_;
  std::mutex mu_;
  std::vector<bool> prepared_;
  std::unordered_map<std::size_t, int> open_fds_;
  std::unordered_map<std::size_t, int> pins_;
  std::unordered_set<std::size_t> evict_when_unpinned_;
  std::deque<std::size_t> lru_;
};

struct ChunkSliceUse {
  std::size_t file_index = 0;
  std::uint32_t part_index = 0;
  std::uint64_t file_offset = 0;
  std::uint32_t slice_offset = 0;
  std::uint32_t slice_size = 0;
};

// One unique chunk of a download pass: where it is in the plan (its fetch spec is built when a worker takes it, so a
// pass doesn't hold a path and a key string per chunk) and the slices that use it.
struct ChunkWorkItem {
  std::uint32_t entry_index = 0;
  std::uint32_t part_index = 0;
  std::vector<ChunkSliceUse> uses;
  std::size_t first_file_index = 0;
};

ChunkFetchSpec FetchSpecFor(const PlanEntry& entry, const PlanPart& part) {
  ChunkFetchSpec spec;
  spec.guid = part.chunk_guid;
  spec.expected_sha1 = part.chunk_sha1;
  spec.rel_path = PlanChunkPath(entry, part);
  spec.compressed_size = part.compressed_size;
  spec.window_size = part.window_size;
  if (!part.secret_guid.is_zero()) spec.secret_guid_hex = part.secret_guid.ToUpperHex();
  return spec;
}

// Merges the selected files of one manifest after another into one plan (the base game's, then each DLC's, #1483),
// one manifest at a time so only one is held: a later manifest's file at a path an earlier one placed (case-folded)
// replaces it, as a later file in one manifest does (last writer wins, matching Steam/GOG).
class PlanBuilder {
 public:
  explicit PlanBuilder(PathSet* paths) : paths_(paths) {}

  bool Add(const Manifest& manifest, const std::vector<std::size_t>& selected_indices, const std::string& source_id) {
    std::unordered_map<Guid, const ChunkInfo*, GuidHash> chunk_by_guid;
    chunk_by_guid.reserve(manifest.chunks.size());
    for (const auto& ch : manifest.chunks) chunk_by_guid.emplace(ch.guid, &ch);

    for (const std::size_t idx : selected_indices) {
      if (idx >= manifest.files.size()) return false;
      const FileEntry& mf = manifest.files[idx];
      const std::size_t at = files_.size();
      const auto added = paths_->Add(mf.filename, /*is_directory=*/false, !mf.symlink_target.empty(), at);
      if (!added.ok()) return false;
      if (added.replaced && *added.replaced < files_.size()) files_[*added.replaced].reset();

      PlanEntry entry;
      entry.directory = false;
      entry.path = added.path;
      entry.size = mf.file_size;
      entry.sha1 = mf.sha1;
      entry.flags = mf.flags;
      entry.feature_level = manifest.meta.feature_level;
      entry.source_id = source_id;
      entry.parts.reserve(mf.chunk_parts.size());
      std::uint64_t offset = 0;
      for (const auto& part : mf.chunk_parts) {
        const auto ch_it = chunk_by_guid.find(part.guid);
        if (ch_it == chunk_by_guid.end()) return false;
        const ChunkInfo* ch = ch_it->second;
        if (part.offset > ch->window_size || part.size > ch->window_size - part.offset) return false;
        if (offset > mf.file_size || part.size > mf.file_size - offset) return false;

        PlanPart pp;
        pp.chunk_guid = ch->guid;
        pp.secret_guid = ch->secret_guid;
        pp.chunk_sha1 = ch->sha1;
        pp.rolling_hash = ch->rolling_hash;
        pp.group_number = ch->group_number;
        pp.compressed_size = ch->file_size;
        pp.window_size = ch->window_size;
        pp.slice_offset = part.offset;
        pp.slice_size = part.size;
        pp.file_offset = offset;
        entry.parts.push_back(pp);
        offset += part.size;
      }
      if (offset != mf.file_size) return false;
      files_.push_back(std::move(entry));
    }
    return true;
  }

  // The plan's entries: every folder the placed files need (sorted), then the files in the order they were placed.
  void Finish(std::vector<PlanEntry>* out_entries) {
    out_entries->clear();
    std::set<std::string> parent_dirs;
    for (const auto& file : files_) {
      if (!file) continue;
      std::string_view rel = file->path;
      for (std::size_t slash = rel.find('/'); slash != std::string_view::npos; slash = rel.find('/', slash + 1))
        parent_dirs.emplace(rel.substr(0, slash));
    }
    for (const auto& dir : parent_dirs) {
      PlanEntry d;
      d.directory = true;
      d.path = dir;
      out_entries->push_back(std::move(d));
    }
    for (auto& file : files_)
      if (file) out_entries->push_back(std::move(*file));
    files_.clear();
  }

 private:
  PathSet* paths_;
  std::vector<std::optional<PlanEntry>> files_;
};

// What a resume keeps of an earlier run of the same plan (#1469): the files written in full, and the parts of the files
// that were being written, each checked on the drive against the SHA-1 its journal line gives.
struct ResumeState {
  std::vector<bool> wanted;    // the files this job writes (an update: the staged ones); folders count as wanted
  std::vector<bool> verified;  // folders and files not wanted count as verified: nothing to download
  // Per file not yet verified: one flag per part, set for the parts kept. Only files with a kept part are here.
  std::map<std::size_t, std::vector<bool>> kept;
  // Files an `f` line names whose copy no longer has their size: written again from the start, after an `x` line.
  std::vector<std::size_t> invalidated;
  std::uint64_t verified_bytes = 0;  // the wanted files written in full
  std::size_t verified_files = 0;
  std::uint64_t kept_bytes = 0;  // the kept parts' slices
  std::size_t kept_parts = 0;
  std::size_t dropped_parts = 0;   // journaled, but no longer on the drive as written
  std::uint64_t dropped_bytes = 0;  // bytes the unfinished files hold on the drive beyond the kept parts
  long long check_ms = 0;
};

// Whether the slice the part names is on the drive (fd, a regular file of `file_size` bytes) with SHA-1 `expected`.
bool SliceOnDrive(int fd, std::uint64_t file_size, const PlanPart& part, const Sha1Digest& expected, std::uint8_t* buf) {
  if (part.file_offset > file_size || part.slice_size > file_size - part.file_offset) return false;
  // A slice that is the whole chunk is the chunk's own SHA-1: a line naming another digest isn't this plan's.
  if (part.slice_offset == 0 && part.slice_size == part.window_size && expected != part.chunk_sha1) return false;
  Sha1 hasher;
  std::uint64_t at = part.file_offset;
  std::uint64_t left = part.slice_size;
  while (left > 0) {
    const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(left, kVerifyBufferBytes));
    const ssize_t n = ::pread(fd, buf, want, static_cast<off_t>(at));
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    hasher.Update(buf, static_cast<std::size_t>(n));
    at += static_cast<std::uint64_t>(n);
    left -= static_cast<std::uint64_t>(n);
  }
  return hasher.FinalBytes() == expected;
}

// A file written in full must still have its size on the drive (lstat): one that doesn't is written again. Run again
// right before the download, as the drive can change while Epic is asked for the links (FTP, another tool).
void RecheckVerified(const std::string& write_root, const std::vector<PlanEntry>& entries, ResumeState* st) {
  st->verified_bytes = 0;
  st->verified_files = 0;
  for (std::size_t i = 0; i < entries.size(); ++i) {
    if (entries[i].directory || !st->wanted[i] || !st->verified[i]) continue;
    struct stat info {};
    const std::string full = Join(write_root, entries[i].path);
    if (::lstat(full.c_str(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_size < 0 ||
        static_cast<std::uint64_t>(info.st_size) != entries[i].size) {
      st->verified[i] = false;
      st->invalidated.push_back(i);
      continue;
    }
    st->verified_bytes += entries[i].size;
    ++st->verified_files;
  }
}

// Reads the journal and checks what it names against the drive: a verified file must still have its size, and a kept
// part must still hold the bytes its line hashed. Reads back only the parts of unfinished files (the files that were
// being written), never the finished ones. Without `read_back` the parts are taken on the journal's word: an estimate
// for the Queue before the session is ready, never what a download keeps. False when canceled.
bool LoadResume(const std::string& journal_path, const std::string& write_root, const std::vector<PlanEntry>& entries,
                std::vector<bool> wanted, bool update, bool read_back, const std::atomic<bool>& cancel,
                ResumeState* out) {
  const auto start = std::chrono::steady_clock::now();
  ResumeJournal journal = ReadResumeJournal(journal_path, entries);
  ResumeState st;
  st.wanted = std::move(wanted);
  st.verified = std::move(journal.verified);
  RecheckVerified(write_root, entries, &st);
  // Folders, and an update's unchanged files: nothing to download.
  for (std::size_t i = 0; i < entries.size(); ++i)
    if (entries[i].directory || !st.wanted[i]) st.verified[i] = true;
  std::unique_ptr<std::uint8_t[]> buf;
  for (std::size_t at = 0; at < journal.parts.size();) {
    const std::size_t fi = journal.parts[at].first.file;
    std::size_t end = at;
    while (end < journal.parts.size() && journal.parts[end].first.file == fi) ++end;
    const auto& entry = entries[fi];
    if (st.verified[fi]) {
      at = end;
      continue;
    }
    if (cancel.load()) return false;
    int fd = -1;
    struct stat info {};
    bool usable = !read_back;
    if (read_back) {
      fd = ::open(Join(write_root, entry.path).c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
      // A copy longer than the file is written again from the start: what lies past its end would stay.
      usable = fd >= 0 && ::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size >= 0 &&
               static_cast<std::uint64_t>(info.st_size) <= entry.size;
      if (usable && !buf) buf.reset(new std::uint8_t[kVerifyBufferBytes]);
    }
    std::vector<bool> flags;
    for (std::size_t k = at; k < end; ++k) {
      const PlanPart& part = entry.parts[journal.parts[k].first.part];
      if (usable && (!read_back || SliceOnDrive(fd, static_cast<std::uint64_t>(info.st_size), part,
                                                journal.parts[k].second, buf.get()))) {
        if (flags.empty()) flags.assign(entry.parts.size(), false);
        flags[journal.parts[k].first.part] = true;
        st.kept_bytes += part.slice_size;
        ++st.kept_parts;
      } else {
        ++st.dropped_parts;
      }
      if (cancel.load()) {
        if (fd >= 0) ::close(fd);
        return false;
      }
    }
    if (fd >= 0) ::close(fd);
    if (!flags.empty()) st.kept.emplace(fi, std::move(flags));
    at = end;
  }
  journal = ResumeJournal{};
  for (std::size_t i = 0; read_back && i < entries.size(); ++i) {
    if (entries[i].directory || st.verified[i]) continue;
    // What the unfinished copy holds on the drive (a copy can be sparse: its blocks, not its length), less what is kept.
    struct stat info {};
    if (::lstat(Join(write_root, entries[i].path).c_str(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_size <= 0)
      continue;
    const std::uint64_t on_disk = std::min<std::uint64_t>(
        {static_cast<std::uint64_t>(info.st_size), static_cast<std::uint64_t>(info.st_blocks) * 512u, entries[i].size});
    std::uint64_t kept = 0;
    if (const auto it = st.kept.find(i); it != st.kept.end())
      for (std::size_t pi = 0; pi < it->second.size(); ++pi)
        if (it->second[pi]) kept += entries[i].parts[pi].slice_size;
    st.dropped_bytes += on_disk - std::min(on_disk, kept);
  }
  st.check_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
  *out = std::move(st);
  return true;
}

// The bytes the job holds on the drive now: the wanted files written in full and the kept parts.
std::uint64_t HeldBytes(const std::vector<PlanEntry>& entries, const ResumeState& st, const std::vector<bool>& verified,
                        const std::vector<bool>& wanted, bool update) {
  std::uint64_t held = 0;
  for (std::size_t i = 0; i < entries.size(); ++i)
    if (!entries[i].directory && verified[i] && (!update || wanted[i])) held += entries[i].size;
  for (const auto& [fi, flags] : st.kept)
    if (!verified[fi])
      for (std::size_t pi = 0; pi < flags.size(); ++pi)
        if (flags[pi]) held += entries[fi].parts[pi].slice_size;
  return held;
}

bool PartKept(const ResumeState& st, std::size_t file, std::size_t part) {
  const auto it = st.kept.find(file);
  return it != st.kept.end() && it->second[part];
}

// The download bytes still to fetch: each chunk once, when a slice of it is in a file not verified and isn't kept.
std::uint64_t NeedDownloadBytes(const std::vector<PlanEntry>& entries, const ResumeState& st) {
  std::unordered_set<Guid, GuidHash> counted;
  std::uint64_t need = 0;
  for (std::size_t fi = 0; fi < entries.size(); ++fi) {
    if (entries[fi].directory || st.verified[fi]) continue;
    for (std::size_t pi = 0; pi < entries[fi].parts.size(); ++pi) {
      const auto& part = entries[fi].parts[pi];
      if (!PartKept(st, fi, pi) && counted.insert(part.chunk_guid).second) need += part.compressed_size;
    }
  }
  return need;
}

// An update's files to download: those its staged list names, with the download bytes of their chunks (each once).
bool ReadStagedWanted(const std::string& staged_path, const std::vector<PlanEntry>& entries, std::vector<bool>* wanted,
                      std::uint64_t* download_bytes, std::uint64_t* staged_files, std::uint64_t* staged_bytes) {
  std::vector<std::string> staged_lines;
  if (!ReadLines(staged_path, &staged_lines)) return false;
  std::unordered_set<std::string> staged(std::make_move_iterator(staged_lines.begin()),
                                         std::make_move_iterator(staged_lines.end()));
  staged_lines = {};
  std::unordered_set<Guid, GuidHash> counted;
  wanted->assign(entries.size(), false);
  *download_bytes = *staged_files = *staged_bytes = 0;
  for (std::size_t i = 0; i < entries.size(); ++i) {
    (*wanted)[i] = !entries[i].directory && staged.count(entries[i].path) > 0;
    if (!(*wanted)[i]) continue;
    ++*staged_files;
    *staged_bytes += entries[i].size;
    for (const auto& part : entries[i].parts)
      if (counted.insert(part.chunk_guid).second) *download_bytes += part.compressed_size;
  }
  return true;
}

void MeasurePlanTotals(const std::vector<PlanEntry>& entries, std::uint64_t* out_install, std::uint64_t* out_download,
                       std::size_t* out_files) {
  std::uint64_t install = 0;
  std::uint64_t download = 0;
  std::size_t files = 0;
  std::unordered_set<std::string> seen_chunks;
  for (const auto& e : entries) {
    if (e.directory) continue;
    ++files;
    install += e.size;
    for (const auto& p : e.parts) {
      if (seen_chunks.insert(p.chunk_guid.ToUpperHex()).second) download += p.compressed_size;
    }
  }
  *out_install = install;
  *out_download = download;
  *out_files = files;
}

}  // namespace

EpicInstaller::EpicInstaller(Hooks hooks) : hooks_(std::move(hooks)) {}

std::optional<std::string> EpicInstaller::SavedLanguage(const Target& target) {
  if (!ValidRoot(target.root)) return std::nullopt;
  return ReadPlanLanguage(target.update ? UpdateLayout(target.root) : InstallLayout(target.root));
}

std::optional<EpicInstaller::Progress> EpicInstaller::SavedProgress(const Target& target) {
  if (!IsEpicValue(target.catalog_item_id) || !ValidRoot(target.root)) return std::nullopt;
  const PlanLayout layout = target.update ? UpdateLayout(target.root) : InstallLayout(target.root);
  const std::string work = Join(target.root, kUpdateDirName);
  const std::string write_root = target.update ? Join(work, kUpdateStagingName) : target.root;
  if (!IsRegularFile(layout.plan)) return std::nullopt;
  PlanHeader header;
  std::vector<PlanEntry> entries;
  if (!ReadPlan(layout.plan, &header, &entries) || header.catalog_item_id != target.catalog_item_id)
    return std::nullopt;
  std::vector<bool> wanted(entries.size(), true);
  std::uint64_t total = header.total_download_bytes;
  if (target.update) {
    std::uint64_t files = 0, bytes = 0;
    const std::string staged_path = Join(work, kUpdateStagedName);
    if (!IsRegularFile(staged_path) || !ReadStagedWanted(staged_path, entries, &wanted, &total, &files, &bytes))
      return std::nullopt;
  }
  const std::atomic<bool> no_cancel{false};
  ResumeState resume;
  if (!LoadResume(layout.journal, write_root, entries, std::move(wanted), target.update, /*read_back=*/false, no_cancel,
                  &resume))
    return std::nullopt;
  const std::uint64_t need = NeedDownloadBytes(entries, resume);
  return Progress{total >= need ? total - need : 0, total, resume.verified_bytes + resume.kept_bytes};
}

EpicInstaller::Outcome EpicInstaller::Run(const Target& target, const std::atomic<bool>& cancel,
                                          const std::function<void(const Progress&)>& progress) {
  Outcome out;
  const Logger log(hooks_.log);
  if (!IsEpicValue(target.catalog_item_id) || !ValidRoot(target.root) || !hooks_.make_transport || !hooks_.token) {
    out.error = Error::kProtocol;
    return out;
  }

  const bool ran = RunOnStack(kPlannerStackBytes, [&] {
    if (cancel.load()) {
      out.error = Error::kCanceled;
      return;
    }

    const bool update = target.update;
    const char* const job_kind = update ? "update" : "install";
    const PlanLayout layout = update ? UpdateLayout(target.root) : InstallLayout(target.root);
    const std::string work = Join(target.root, kUpdateDirName);
    // Where the downloaded files go: the game's folder, or for an update its staging folder beside the game.
    const std::string write_root = update ? Join(work, kUpdateStagingName) : target.root;
    if (update) {
      // The installed game's folder is never made here: a drive that is gone fails, and nothing is made in its place.
      if (!IsRealDirectory(target.root) || !IsRegularFile(Join(target.root, kInstallRecordName))) {
        out.error = Error::kStorage;
        log("epic update step=plan result=no_game");
        return;
      }
      if (!MakeDirectory(work) || !MakeDirectory(Join(work, "epic")) || !MakeDirectory(layout.manifest_dir) ||
          !MakeDirectory(write_root)) {
        out.error = WriteErrorFromErrno(errno);
        return;
      }
    } else if (!MakeRoot(target.root) || !MakeDirectory(Join(target.root, kDownloadDirName)) ||
               !MakeDirectory(Join(target.root, kEpicDirName)) || !MakeDirectory(layout.manifest_dir)) {
      // <root>/.playden-download first so RemoveManagedInstall always recognizes partial installs.
      out.error = WriteErrorFromErrno(errno);
      return;
    }

    // A resume's saved plan and journal are read before Epic is asked anything, so the Queue shows what an earlier run
    // kept from the first moment instead of nothing until the links and the manifest come (#1469). Step 4 takes the
    // plan only if Epic still names its build; otherwise what is read here goes.
    PlanHeader saved_header;
    std::vector<PlanEntry> saved_entries;
    bool saved_plan_exists = false;
    bool saved_plan_read = false;
    std::optional<ResumeState> early_resume;
    bool reported_early = false;
    // What was reported early goes from the drive with the plan: the Queue's space reservation mustn't count it.
    const auto retract_early = [&] {
      early_resume.reset();
      if (reported_early && progress) progress(Progress{0, 0, 0});
      reported_early = false;
    };
    {
      struct stat pst {};
      if (::lstat(layout.plan.c_str(), &pst) == 0) {
        saved_plan_exists = true;
        saved_plan_read = ReadPlan(layout.plan, &saved_header, &saved_entries);
      }
    }
    if (saved_plan_read && saved_header.catalog_item_id == target.catalog_item_id) {
      std::vector<bool> wanted(saved_entries.size(), true);
      std::uint64_t total = saved_header.total_download_bytes;
      std::uint64_t staged_files = 0, staged_bytes = 0;
      // An update knows its files once its staged list is written; before that it has nothing to resume.
      const std::string staged_path = Join(work, kUpdateStagedName);
      const bool known = !update || (IsRegularFile(staged_path) &&
                                     ReadStagedWanted(staged_path, saved_entries, &wanted, &total, &staged_files,
                                                      &staged_bytes));
      if (known) {
        ResumeState resume;
        if (!LoadResume(layout.journal, write_root, saved_entries, std::move(wanted), update, /*read_back=*/true, cancel,
                        &resume)) {
          out.error = Error::kCanceled;
          return;
        }
        if (progress) {
          const std::uint64_t need = NeedDownloadBytes(saved_entries, resume);
          progress(Progress{total >= need ? total - need : 0, total, resume.verified_bytes + resume.kept_bytes});
          reported_early = true;
        }
        early_resume = std::move(resume);
      }
    }

    Transport planner_transport = hooks_.make_transport();
    if (!planner_transport) {
      out.error = Error::kNetwork;
      return;
    }

    const auto get_token = [&](AccessToken* tok_out) -> Error {
      *tok_out = hooks_.token(cancel);
      if (tok_out->status == AccessToken::Status::kOk) return Error::kNone;
      if (tok_out->status == AccessToken::Status::kCanceled || cancel.load()) return Error::kCanceled;
      return tok_out->status == AccessToken::Status::kNetwork ? Error::kNetwork : Error::kSignedOut;
    };

    AccessToken tok;
    if (const Error te = get_token(&tok); te != Error::kNone) {
      out.error = te;
      return;
    }
    if (hooks_.account_id) out.installed_account_id = hooks_.account_id();

    const auto make_cfg = [&] { return hooks_.config ? hooks_.config() : ClientConfig::Default(); };

    // 1. Fetch owned Windows assets (with one token-invalidation retry on 401).
    AssetsResult assets;
    for (int attempt = 0; attempt < 2; ++attempt) {
      auto cfg = make_cfg();
      assets = FetchWindowsAssets(planner_transport, cfg, tok.token, cancel);
      cfg.Wipe();
      if (assets.status == ApiStatus::kUnauthorized && attempt == 0 && hooks_.invalidate) {
        hooks_.invalidate(tok.generation, tok.token);
        tok.Wipe();
        if (const Error te = get_token(&tok); te != Error::kNone) {
          out.error = te;
          return;
        }
        if (hooks_.account_id) out.installed_account_id = hooks_.account_id();
        continue;
      }
      break;
    }
    if (assets.status != ApiStatus::kOk) {
      tok.Wipe();
      out.error = cancel.load() ? Error::kCanceled
                                : (assets.status == ApiStatus::kUnauthorized ? Error::kSignedOut
                                   : assets.status == ApiStatus::kNetwork    ? Error::kNetwork
                                                                             : Error::kProtocol);
      return;
    }

    const Asset* matched_asset = nullptr;
    for (const auto& a : assets.assets) {
      if (a.catalog_item_id == target.catalog_item_id) {
        matched_asset = &a;
        break;
      }
    }
    if (!matched_asset) {
      tok.Wipe();
      out.error = Error::kNotOwned;
      return;
    }
    const Asset asset = *matched_asset;

    // 2. Fetch catalog item metadata (checking partner launcher & ownership-token requirement BEFORE downloading).
    CatalogItem catalog;
    {
      auto cfg = make_cfg();
      auto cat_res =
          FetchCatalogItem(planner_transport, cfg, asset.namespace_id, asset.catalog_item_id, tok.token, "US", "en-US", cancel);
      cfg.Wipe();
      if (cat_res.status == ApiStatus::kNotFound) {
        tok.Wipe();
        out.error = Error::kNoBuild;
        return;
      }
      if (cat_res.status != ApiStatus::kOk) {
        tok.Wipe();
        out.error = cancel.load() ? Error::kCanceled
                                  : (cat_res.status == ApiStatus::kUnauthorized ? Error::kSignedOut
                                     : cat_res.status == ApiStatus::kNetwork    ? Error::kNetwork
                                                                                : Error::kProtocol);
        return;
      }
      catalog = std::move(cat_res.item);
    }

    if (!catalog.third_party_store.empty()) {
      tok.Wipe();
      out.error = Error::kPartnerLauncher;
      log("epic %s step=plan result=partner_launcher", job_kind);
      return;
    }

    const auto api_error = [&](ApiStatus status) {
      return cancel.load() ? Error::kCanceled
                           : (status == ApiStatus::kUnauthorized ? Error::kSignedOut
                              : status == ApiStatus::kNetwork    ? Error::kNetwork
                                                                 : Error::kProtocol);
    };

    // 3. Fetch fresh ManifestLocation (CDN base URLs + in-memory chunk encryption keys), the base game's, then each owned
    // DLC's (#1483). sources[0] is the base game; sources[1 + i] is dlc_ids[i].
    struct Source {
      Asset asset;
      ManifestLocation location;
    };
    std::vector<std::unique_ptr<Source>> sources;
    // Every source's keys are wiped however the run ends, a DLC failing after the base game's location came included.
    struct LocationGuard {
      std::vector<std::unique_ptr<Source>>& sources;
      ~LocationGuard() {
        for (auto& source : sources) source->location.WipeSecrets();
      }
    } loc_guard{sources};
    {
      auto base = std::make_unique<Source>();
      base->asset = asset;
      auto cfg = make_cfg();
      auto loc_res = FetchManifestLocation(planner_transport, cfg, asset.namespace_id, asset.catalog_item_id,
                                           asset.app_name, tok.token, cancel);
      cfg.Wipe();
      ++out.stats.link_fetches;
      if (loc_res.status == ApiStatus::kNotFound) {
        tok.Wipe();
        out.error = Error::kNoBuild;
        return;
      }
      if (loc_res.status != ApiStatus::kOk) {
        tok.Wipe();
        out.error = api_error(loc_res.status);
        return;
      }
      base->location = std::move(loc_res.location);
      sources.push_back(std::move(base));
    }
    // The DLC the game's list leaves out, by their own catalog items' main game. Epic not answering for one stops the run
    // like a DLC's location does; one Epic doesn't describe is not this game's.
    std::vector<std::string> known_dlc = target.known_dlc;
    for (const auto& candidate : UnlistedDlcCandidates(catalog, asset.namespace_id, assets.assets)) {
      if (std::find(known_dlc.begin(), known_dlc.end(), candidate.catalog_item_id) != known_dlc.end()) continue;
      auto cfg = make_cfg();
      auto item = FetchCatalogItem(planner_transport, cfg, candidate.namespace_id, candidate.catalog_item_id, tok.token,
                                   "US", "en-US", cancel);
      cfg.Wipe();
      if (item.status == ApiStatus::kNotFound) continue;
      if (item.status != ApiStatus::kOk) {
        tok.Wipe();
        out.error = api_error(item.status);
        log("epic %s step=plan result=dlc_catalog_failed", job_kind);
        return;
      }
      if (IsDlcOf(item.item, catalog)) known_dlc.push_back(candidate.catalog_item_id);
    }
    std::vector<PlanSource> dlc_ids;
    for (const auto& dlc_asset : OwnedDlcAssets(catalog, assets.assets, target.excluded_dlc, known_dlc)) {
      auto cfg = make_cfg();
      auto loc_res = FetchManifestLocation(planner_transport, cfg, dlc_asset.namespace_id, dlc_asset.catalog_item_id,
                                           dlc_asset.app_name, tok.token, cancel);
      cfg.Wipe();
      ++out.stats.link_fetches;
      // A DLC the install doesn't hold yet that Epic refuses (no live build, a refusal that isn't the network) is left out, so it can't keep the game from installing; one it holds stops the run below.
      const bool held = std::find(target.known_dlc.begin(), target.known_dlc.end(), dlc_asset.catalog_item_id) !=
                        target.known_dlc.end();
      // (401 or 403 right after the base game's location came with the same token: the DLC's entitlement.)
      if (loc_res.status == ApiStatus::kNotFound ||
          (!held && (loc_res.status == ApiStatus::kProtocol || loc_res.status == ApiStatus::kUnauthorized))) {
        loc_res.location.WipeSecrets();
        ++out.dlc_skipped;
        continue;
      }
      if (loc_res.status != ApiStatus::kOk) {
        tok.Wipe();
        out.error = api_error(loc_res.status);
        log("epic %s step=plan result=dlc_location_failed", job_kind);
        return;
      }
      auto source = std::make_unique<Source>();
      source->asset = dlc_asset;
      source->location = std::move(loc_res.location);
      PlanSource id;
      id.catalog_item_id = dlc_asset.catalog_item_id;
      id.app_name = dlc_asset.app_name;
      id.namespace_id = dlc_asset.namespace_id;
      id.build_version = source->location.build_version;
      id.manifest_sha1 = source->location.sha1;
      if (!IsValidPlanSource(id) && !held) {  // a build the plan and the record couldn't name
        ++out.dlc_skipped;
        log("epic %s step=plan result=dlc_location_invalid", job_kind);
        continue;  // `source` wipes its keys as it goes
      }
      if (!IsValidPlanSource(id)) {
        tok.Wipe();
        out.error = Error::kProtocol;
        log("epic %s step=plan result=dlc_location_invalid", job_kind);
        return;
      }
      dlc_ids.push_back(std::move(id));
      sources.push_back(std::move(source));
    }
    tok.Wipe();
    // A DLC the install holds and the player didn't turn off must be in the plan: one the account no longer has an asset
    // or a build of (another account signed in, Epic withdrew it) stops the update instead of deleting its files.
    for (const auto& held : target.known_dlc) {
      if (std::find(target.excluded_dlc.begin(), target.excluded_dlc.end(), held) != target.excluded_dlc.end()) continue;
      const bool planned = std::any_of(dlc_ids.begin(), dlc_ids.end(),
                                       [&](const PlanSource& s) { return s.catalog_item_id == held; });
      if (!planned) {
        out.error = Error::kDlcUnavailable;
        log("epic %s step=plan result=dlc_unavailable", job_kind);
        return;
      }
    }
    const ManifestLocation& location = sources.front()->location;


    // 4. Load saved plan on resume (checking build identity) or build a fresh plan.
    PlanHeader header;
    std::vector<PlanEntry> entries;
    bool have_reusable_plan = false;
    // The language the plan selects files in: the one asked for, or a reused plan's own.
    std::string planned_language = target.language;
    {
      if (saved_plan_exists) {
        const bool plan_read = saved_plan_read;
        header = std::move(saved_header);
        entries = std::move(saved_entries);
        // Another language's plan has other files: it goes as another build's would. An older Playden's plan (no
        // language saved) is of every file and is kept whatever is asked.
        const auto plan_language = ReadPlanLanguage(layout);
        const bool same_language = !plan_language || *plan_language == target.language;
        if (plan_read && header.catalog_item_id == asset.catalog_item_id) {
          if (header.manifest_sha1 == location.sha1 && header.build_version == location.build_version &&
              header.dlc == dlc_ids && same_language) {
            have_reusable_plan = true;
            planned_language = plan_language.value_or(std::string());
          } else {
            log("epic %s step=plan result=%s", job_kind, same_language ? "build_changed" : "language_changed");
            // An update's staged files go, never the installed game's.
            if (update) DropStagedUpdate(work, layout);
            else RemovePlacedFilesFromOldPlan(target.root, layout.file_list);
            (void)::unlink(layout.journal.c_str());
            (void)::unlink(layout.plan.c_str());
            header = PlanHeader{};
            entries.clear();
            retract_early();
          }
        } else {
          if (update) DropStagedUpdate(work, layout);
          // A plan that doesn't read (an older Playden's format, or damaged) is of an unknown build: what it placed
          // goes, or a file only that build had would stay behind, absent from the new file list. A readable plan of
          // another game is never this one's to remove.
          else if (!plan_read) {
            // Only when nothing says it is another game's: a header that still reads names its game.
            const auto old_header = ReadPlanHeader(layout.plan);
            if (!old_header || old_header->catalog_item_id == asset.catalog_item_id)
              RemovePlacedFilesFromOldPlan(target.root, layout.file_list);
          }
          (void)::unlink(layout.journal.c_str());
          (void)::unlink(layout.plan.c_str());
          header = PlanHeader{};
          entries.clear();
          retract_early();
        }
      }
    }

    // A source's manifest: the saved copy when its SHA-1 still matches, else downloaded and saved. Parsed one at a time.
    const auto load_manifest = [&](const ManifestLocation& loc, Manifest* parsed) -> bool {
      const std::string saved_manifest_path = layout.manifest_dir + "/" + loc.sha1;
      std::optional<Bytes> raw_manifest_bytes = ReadFileBytesBounded(saved_manifest_path, kMaxManifestDownloadBytes);
      if (raw_manifest_bytes && Sha1HexOf(raw_manifest_bytes->data(), raw_manifest_bytes->size()) != loc.sha1) {
        raw_manifest_bytes.reset();
      }
      if (!raw_manifest_bytes) {
        auto cfg = make_cfg();
        auto dl = DownloadVerifiedManifest(planner_transport, cfg, loc, cancel);
        cfg.Wipe();
        if (dl.status != ApiStatus::kOk) {
          out.error = cancel.load() ? Error::kCanceled
                                    : (dl.status == ApiStatus::kNetwork ? Error::kNetwork : Error::kCorrupt);
          if (out.error == Error::kCorrupt)
            log("epic %s step=manifest result=corrupt status=%ld", job_kind, dl.http_status);
          return false;
        }
        Error save_err = Error::kNone;
        if (!SaveBytesAtomically(saved_manifest_path, dl.bytes.data(), dl.bytes.size(), &save_err)) {
          out.error = save_err;
          return false;
        }
        raw_manifest_bytes = std::move(dl.bytes);
      }
      std::string manifest_reason;
      if (ParseManifest(raw_manifest_bytes->data(), raw_manifest_bytes->size(), loc.secrets, parsed, &manifest_reason) !=
          ManifestStatus::kOk) {
        out.error = Error::kCorrupt;
        log("epic %s step=manifest result=unreadable reason=%s", job_kind, manifest_reason.c_str());
        return false;
      }
      return true;
    };

    // The base game's manifest gives the launch facts and the language's files (epic/language_tags.h); only its meta
    // and that selection are kept once the plan is made.
    ManifestMeta base_meta;
    LanguageSelection selection;
    PathSet resolved_paths;
    {
      Manifest manifest;
      if (!load_manifest(location, &manifest)) return;
      base_meta = manifest.meta;
      selection = SelectLanguage(manifest, planned_language);
      if (!have_reusable_plan) {
        // An update keeps the spelling the installed files have on the drive.
        const std::string seed_list = update ? Join(target.root, kFileListName) : target.seed_list;
        if (update) {
          // A staged list names the files of the plan it was made from.
          (void)::unlink(Join(work, kUpdateStagedName).c_str());
        }
        SeedPathsFromFileList(seed_list, &resolved_paths);
        PlanBuilder builder(&resolved_paths);
        // The base game's files: a language's, else the tags asked for, else every file. A DLC's are every file (or the
        // tags asked for): its tags are its own.
        const std::vector<std::string>* tags = target.use_selected_tags ? &target.selected_tags : nullptr;
        const std::vector<std::string>* base_tags = selection.by_language ? &selection.tags : tags;
        if (!builder.Add(manifest, SelectManifestFileIndices(manifest, base_tags), asset.catalog_item_id)) {
          out.error = Error::kProtocol;
          return;
        }
        // The parsed base manifest goes before the next one is read (a 100 GB game's is tens of MB of the console's
        // 128 MiB app heap).
        manifest = Manifest{};
        for (std::size_t i = 0; i < dlc_ids.size(); ++i) {
          Manifest dlc_manifest;
          if (!load_manifest(sources[i + 1]->location, &dlc_manifest)) return;
          if (!builder.Add(dlc_manifest, SelectManifestFileIndices(dlc_manifest, tags), dlc_ids[i].catalog_item_id)) {
            out.error = Error::kProtocol;
            log("epic %s step=plan result=dlc_unplaceable", job_kind);
            return;
          }
        }
        builder.Finish(&entries);
        std::size_t file_count = 0;
        MeasurePlanTotals(entries, &header.total_install_bytes, &header.total_download_bytes, &file_count);
        header.version = kPlanVersion;
        header.build_version = location.build_version;
        header.manifest_sha1 = location.sha1;
        header.app_name = asset.app_name;
        header.namespace_id = asset.namespace_id;
        header.catalog_item_id = asset.catalog_item_id;
        header.dlc = dlc_ids;

        (void)::unlink(layout.journal.c_str());
        retract_early();
        // The plan's language first: a plan is never on the drive without it.
        Error language_err = Error::kNone;
        if (!SaveTextAtomically(PlanLanguagePath(layout), "language " + planned_language + "\n", &language_err)) {
          out.error = language_err;
          return;
        }
        if (!WriteFileListAtomically(layout.file_list, entries, {".playden-epic/epic-launch.exe"}) ||
            !WritePlanAtomically(layout, header, entries)) {
          out.error = WriteErrorFromErrno(errno);
          return;
        }
        log("epic %s step=plan result=created files=%zu download=%llu install=%llu dlc=%zu dlc_skipped=%zu", job_kind,
            file_count, static_cast<unsigned long long>(header.total_download_bytes),
            static_cast<unsigned long long>(header.total_install_bytes), dlc_ids.size(), out.dlc_skipped);
      } else {
        for (std::size_t i = 0; i < entries.size(); ++i) {
          (void)resolved_paths.Add(entries[i].path, entries[i].directory, /*is_symlink=*/false, i);
        }
        log("epic %s step=plan result=resumed entries=%zu dlc=%zu", job_kind, entries.size(), header.dlc.size());
      }
    }

    // Resolve launch executable and optional manifest prerequisite against placed files.
    auto resolved_exe = resolved_paths.ResolveFile(selection.launch_exe);
    if (!resolved_exe) {
      out.error = Error::kNoBuild;
      log("epic %s step=plan result=no_launch_exe", job_kind);
      return;
    }

    out.build_version = header.build_version;
    out.manifest_sha1 = header.manifest_sha1;
    out.namespace_id = header.namespace_id;
    out.catalog_item_id = header.catalog_item_id;
    out.app_name = header.app_name;
    out.dlc = header.dlc;
    out.deployment_id = location.deployment_id;
    out.can_run_offline = catalog.can_run_offline;
    out.ownership_token = catalog.requires_ownership_token;
    out.launch_exe = *resolved_exe;
    out.by_language = selection.by_language;
    out.language = selection.language;
    out.install_tags = selection.tags;
    out.launch_working_dir = ParentRelative(*resolved_exe);
    out.launch_arguments = JoinArguments(base_meta.launch_command, catalog.additional_command_line);
    if (!base_meta.prereq_path.empty()) {
      if (auto rp = resolved_paths.ResolveFile(base_meta.prereq_path)) {
        out.prereq_name = base_meta.prereq_name;
        out.prereq_path = *rp;
        out.prereq_args = base_meta.prereq_args;
      }
    }
    MeasurePlanTotals(entries, &out.install_bytes, &out.download_bytes, &out.files);

    // The plan and the launch facts are taken: the path index goes before the download.
    base_meta = ManifestMeta{};
    resolved_paths = PathSet{};

    // An update downloads only the files that changed (epic/update_diff.h); an install, every file.
    std::vector<bool> wanted(entries.size(), true);
    if (update) {
      const std::string staged_path = Join(work, kUpdateStagedName);
      if (!IsRegularFile(staged_path)) {
        // old, paths, then staged last: once staged exists the lists are complete and it is the update's.
        Error save_err = Error::kNone;
        {
          const std::string live_list = Join(target.root, kFileListName);
          const bool copied = IsRegularFile(live_list)
                                  ? CopyFileAtomically(live_list, Join(work, kUpdateOldName), &save_err)
                                  : SaveTextAtomically(Join(work, kUpdateOldName), std::string(), &save_err);
          if (!copied) {
            out.error = save_err;
            return;
          }
        }
        if (!SaveListUnionAtomically({Join(work, kUpdatePathsName), Join(work, kUpdateOldName), layout.file_list},
                                     Join(work, kUpdatePathsName), &save_err)) {
          out.error = save_err;
          return;
        }
        const InstalledFiles installed(target.root);
        std::unordered_set<std::string> kept;
        std::string staged_text;
        for (const auto& entry : entries) {
          if (cancel.load()) {
            out.error = Error::kCanceled;
            return;
          }
          if (entry.directory) continue;
          kept.insert(FoldCase(entry.path));
          if (!installed.Unchanged(entry.path, entry.size, entry.sha1)) staged_text += entry.path + "\n";
        }
        out.removed_files = installed.Removed(kept);
        out.hashed_files = installed.hashed();
        if (!SaveTextAtomically(staged_path, staged_text, &save_err)) {
          out.error = save_err;
          return;
        }
        log("epic update step=diff result=ok removed=%llu hashed=%llu plan=%d",
            static_cast<unsigned long long>(out.removed_files), static_cast<unsigned long long>(out.hashed_files),
            installed.from_plan() ? 1 : 0);
      }
      if (!ReadStagedWanted(staged_path, entries, &wanted, &out.download_bytes, &out.staged_files,
                            &out.staged_bytes)) {
        out.error = Error::kStorage;
        return;
      }
    }

    const auto heap_bytes = hooks_.heap_bytes ? hooks_.heap_bytes : std::function<std::optional<std::size_t>()>(
                                                                        [] { return platform::OwnedHeapLiveBytes(); });
    const std::optional<std::size_t> plan_heap = heap_bytes();
    std::atomic<std::size_t> peak_heap{plan_heap.value_or(0)};
    const auto sample_heap = [&] {
      const auto now = heap_bytes();
      if (!now) return;
      std::size_t seen = peak_heap.load(std::memory_order_relaxed);
      while (*now > seen && !peak_heap.compare_exchange_weak(seen, *now, std::memory_order_relaxed)) {}
    };
    if (plan_heap) {
      std::size_t parts = 0;
      for (const auto& entry : entries) parts += entry.parts.size();
      log("epic %s step=plan heap=%zu entries=%zu parts=%zu", job_kind, *plan_heap, entries.size(), parts);
    }

    // 5. What an earlier run of this plan kept: the files written in full (still their size on the drive), and the
    // checked parts of the files it was writing (read before Epic was asked anything, when the plan was there).
    ResumeState resume;
    if (early_resume && early_resume->wanted == wanted) {
      resume = std::move(*early_resume);
      // The drive may have changed while Epic was asked for the links: a file written in full must still be.
      RecheckVerified(write_root, entries, &resume);
    } else if (!LoadResume(layout.journal, write_root, entries, wanted, update, /*read_back=*/true, cancel, &resume)) {
      out.error = Error::kCanceled;
      return;
    }
    early_resume.reset();
    resume.wanted = {};
    std::vector<bool>& verified = resume.verified;
    if (have_reusable_plan) {
      log("epic %s step=resume kept=%llu kept_files=%zu kept_parts=%zu dropped=%llu dropped_parts=%zu check_ms=%lld",
          job_kind, static_cast<unsigned long long>(resume.verified_bytes + resume.kept_bytes), resume.verified_files,
          resume.kept_parts, static_cast<unsigned long long>(resume.dropped_bytes), resume.dropped_parts,
          resume.check_ms);
    }

    std::uint64_t held_install_bytes = resume.kept_bytes;  // the kept parts of files not finished yet, and below the rest
    std::uint64_t held_when_done = 0;  // every file this job writes, once written
    std::uint64_t remaining_install_bytes = 0;
    for (std::size_t i = 0; i < entries.size(); ++i) {
      if (entries[i].directory) continue;
      if (!update || wanted[i]) held_when_done += entries[i].size;
      if (verified[i]) {
        // An update holds the files it staged; its unchanged files are the installed game's, outside its estimate.
        if (!update || wanted[i]) held_install_bytes += entries[i].size;
        continue;
      }
      // A partly written copy is written in place (from its kept parts, or truncated when it has none), so the space it
      // already takes counts as free: only the rest of the file is new space. Slices are written at their offsets, so a
      // copy can be sparse: count the blocks it holds, not its length.
      std::uint64_t on_disk = 0;
      struct stat st {};
      if (::lstat(Join(write_root, entries[i].path).c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
          st.st_blocks > 0) {
        on_disk = std::min<std::uint64_t>({static_cast<std::uint64_t>(st.st_size),
                                           static_cast<std::uint64_t>(st.st_blocks) * 512u, entries[i].size});
      }
      remaining_install_bytes += entries[i].size - on_disk;
    }

    if (remaining_install_bytes > 0 && hooks_.free_bytes) {
      const std::uint64_t free_space = hooks_.free_bytes(target.root);
      if (free_space < remaining_install_bytes || free_space - remaining_install_bytes < kEpicSpaceMargin) {
        out.error = Error::kNoSpace;
        log("epic %s step=space result=no_space free=%llu need=%llu", job_kind,
            static_cast<unsigned long long>(free_space),
            static_cast<unsigned long long>(remaining_install_bytes + kEpicSpaceMargin));
        return;
      }
    }

    // Create all directories in the plan (checking lstat so symlinks are refused); an update's staging folder gets only
    // the folders its staged files need.
    for (std::size_t i = 0; i < entries.size(); ++i) {
      const auto& entry = entries[i];
      if (update && (entry.directory || !wanted[i])) continue;
      if (!MakeFolders(write_root, entry.path, entry.directory)) {
        out.error = WriteErrorFromErrno(errno);
        return;
      }
    }

    // Open the append-only journal, without a torn last line (it would swallow the first line this run appends).
    if (!TrimTornJournalTail(layout.journal)) {
      out.error = Error::kStorage;
      return;
    }
    struct stat jst {};
    if (::lstat(layout.journal.c_str(), &jst) == 0 && !S_ISREG(jst.st_mode)) {
      out.error = Error::kStorage;
      return;
    }
    const int journal_fd = ::open(layout.journal.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0666);
    if (journal_fd < 0) {
      out.error = WriteErrorFromErrno(errno);
      return;
    }
    std::FILE* journal_fp = ::fdopen(journal_fd, "ab");
    if (!journal_fp) {
      const int err = errno;
      ::close(journal_fd);
      out.error = WriteErrorFromErrno(err);
      return;
    }
    struct JournalGuard {
      std::FILE* fp = nullptr;
      ~JournalGuard() {
        if (fp) std::fclose(fp);
      }
    } journal_guard{journal_fp};
    // A file whose copy changed after its `f` line is written again: its `f` line must not certify the new copy.
    for (const std::size_t fi : resume.invalidated) {
      if (!AppendDroppedFileJournal(journal_fp, journal_fd, fi)) {
        out.error = WriteErrorFromErrno(errno);
        return;
      }
    }
    resume.invalidated = {};

    // Finish 0-byte unverified files immediately.
    for (std::size_t i = 0; i < entries.size(); ++i) {
      if (entries[i].directory || verified[i] || !entries[i].parts.empty() || entries[i].size != 0) continue;
      const std::string full = Join(write_root, entries[i].path);
      struct stat st {};
      if (::lstat(full.c_str(), &st) == 0 && !S_ISREG(st.st_mode)) {
        out.error = Error::kStorage;
        return;
      }
      const mode_t mode = ModeForTargetFile(entries[i]);
      const int fd = ::open(full.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, mode);
      if (fd < 0) {
        out.error = WriteErrorFromErrno(errno);
        return;
      }
      (void)::fchmod(fd, mode);
      const bool synced = ::fsync(fd) == 0;
      const int sync_err = errno;
      ::close(fd);
      if (!synced) {
        out.error = WriteErrorFromErrno(sync_err);
        return;
      }
      if (!VerifyFinishedFile(full, 0, entries[i].sha1)) {
        out.error = Error::kCorrupt;
        log("epic %s step=verify result=corrupt file=%zu size=0", job_kind, i);
        return;
      }
      if (!AppendVerifiedFileJournal(journal_fp, journal_fd, i, 0, entries[i].sha1)) {
        out.error = WriteErrorFromErrno(errno);
        return;
      }
      verified[i] = true;
    }

    // Run up to 2 passes (second pass only if a finished file failed whole-file SHA-1 once).
    const int worker_count = std::clamp(hooks_.parallel, 1, kMaxParallel);
    out.stats.parallel = worker_count;
    const ChunkPause pause_fn = hooks_.pause ? hooks_.pause : ChunkPause(DefaultChunkPause);

    // Each source's CDN links and keys (the base game's, then each DLC's in the header's order), refreshed per source.
    // A file's source is its entry's source_id (empty in a plan made before DLC: the base game).
    struct ActiveLinks {
      std::vector<std::string> base_urls;
      std::map<std::string, std::string> secrets;
      std::uint64_t gen = 1;
    };
    std::mutex location_mu;
    std::vector<ActiveLinks> active(sources.size());
    for (std::size_t i = 0; i < sources.size(); ++i) {
      active[i].base_urls = sources[i]->location.base_urls;
      active[i].secrets = sources[i]->location.secrets;
    }
    std::vector<std::uint16_t> entry_source(entries.size(), 0);
    for (std::size_t i = 0; i < entries.size(); ++i) {
      const auto& id = entries[i].source_id;
      if (id.empty() || id == header.catalog_item_id) continue;
      for (std::size_t d = 0; d < header.dlc.size(); ++d) {
        if (header.dlc[d].catalog_item_id == id) {
          entry_source[i] = static_cast<std::uint16_t>(d + 1);
          break;
        }
      }
    }

    const auto refresh_links = [&](std::size_t source, std::uint64_t failed_gen) -> Error {
      std::lock_guard<std::mutex> lock(location_mu);
      if (active[source].gen != failed_gen) return Error::kNone;
      const Asset& source_asset = sources[source]->asset;
      const std::string& expected_sha1 = source == 0 ? header.manifest_sha1 : header.dlc[source - 1].manifest_sha1;
      AccessToken rtok;
      if (const Error te = get_token(&rtok); te != Error::kNone) return te;
      ManifestLocationResult refreshed;
      for (int attempt = 0; attempt < 2; ++attempt) {
        auto cfg = make_cfg();
        refreshed = FetchManifestLocation(planner_transport, cfg, source_asset.namespace_id,
                                          source_asset.catalog_item_id, source_asset.app_name, rtok.token, cancel);
        cfg.Wipe();
        ++out.stats.link_fetches;
        if (refreshed.status == ApiStatus::kUnauthorized && attempt == 0 && hooks_.invalidate) {
          hooks_.invalidate(rtok.generation, rtok.token);
          rtok.Wipe();
          if (const Error te = get_token(&rtok); te != Error::kNone) return te;
          continue;
        }
        break;
      }
      rtok.Wipe();
      if (refreshed.status != ApiStatus::kOk) {
        return cancel.load() ? Error::kCanceled
                             : (refreshed.status == ApiStatus::kUnauthorized ? Error::kSignedOut : Error::kNetwork);
      }
      if (refreshed.location.sha1 != expected_sha1) {
        refreshed.location.WipeSecrets();
        return Error::kNetwork;
      }
      for (auto& u : active[source].base_urls) platform::ZeroizeSecret(u);
      for (auto& kv : active[source].secrets) platform::ZeroizeSecret(kv.second);
      active[source].base_urls = std::move(refreshed.location.base_urls);
      active[source].secrets = std::move(refreshed.location.secrets);
      ++active[source].gen;
      return Error::kNone;
    };

    struct SecretsWiper {
      std::vector<ActiveLinks>& links;
      ~SecretsWiper() {
        for (auto& l : links) {
          for (auto& u : l.base_urls) platform::ZeroizeSecret(u);
          l.base_urls.clear();
          for (auto& kv : l.secrets) platform::ZeroizeSecret(kv.second);
          l.secrets.clear();
        }
      }
    } secrets_wiper{active};

    TargetFilePool file_pool(write_root, entries);

    for (int pass = 0; pass < 2; ++pass) {
      // A file with every part kept but no `f` line (Playden closed between its last slice and its check) is checked
      // now: no slice of it would come to finish it. One that fails is written again from the start.
      for (auto it = resume.kept.begin(); it != resume.kept.end();) {
        const std::size_t fi = it->first;
        if (!verified[fi] && std::find(it->second.begin(), it->second.end(), false) != it->second.end()) {
          ++it;
          continue;
        }
        if (!verified[fi]) {
          // On the drive before its `f` line, as a file finished by a download is.
          Error sync_err = Error::kNone;
          if (!file_pool.SyncAndCloseFile(fi, &sync_err)) {
            out.error = sync_err;
            return;
          }
          if (VerifyFinishedFile(Join(write_root, entries[fi].path), entries[fi].size, entries[fi].sha1)) {
            if (!AppendVerifiedFileJournal(journal_fp, journal_fd, fi, entries[fi].size, entries[fi].sha1)) {
              out.error = WriteErrorFromErrno(errno);
              return;
            }
            verified[fi] = true;
          } else {
            if (!AppendDroppedFileJournal(journal_fp, journal_fd, fi)) {
              out.error = WriteErrorFromErrno(errno);
              return;
            }
            ++out.stats.redone_files;
            log("epic %s step=verify result=redo_kept file=%zu", job_kind, fi);
          }
        }
        it = resume.kept.erase(it);
      }

      // Build unique-chunk work queue for all currently unverified files.
      std::unordered_map<Guid, std::size_t, GuidHash> work_by_guid;
      std::vector<ChunkWorkItem> work_items;
      std::vector<std::size_t> remaining_parts(entries.size(), 0);
      std::uint64_t need_download_bytes = 0;

      for (std::size_t fi = 0; fi < entries.size(); ++fi) {
        if (entries[fi].directory || verified[fi]) continue;
        // A file with kept parts is written in place; any other is truncated first.
        const auto kept = resume.kept.find(fi);
        file_pool.ResetPrepared(fi, kept != resume.kept.end());
        for (std::size_t pi = 0; pi < entries[fi].parts.size(); ++pi) {
          if (kept != resume.kept.end() && kept->second[pi]) continue;
          ++remaining_parts[fi];
          const auto& p = entries[fi].parts[pi];
          auto it = work_by_guid.find(p.chunk_guid);
          if (it == work_by_guid.end()) {
            ChunkWorkItem item;
            item.entry_index = static_cast<std::uint32_t>(fi);
            item.part_index = static_cast<std::uint32_t>(pi);
            item.first_file_index = fi;
            item.uses.push_back(ChunkSliceUse{fi, static_cast<std::uint32_t>(pi), p.file_offset, p.slice_offset, p.slice_size});
            work_by_guid.emplace(p.chunk_guid, work_items.size());
            work_items.push_back(std::move(item));
            need_download_bytes += p.compressed_size;
          } else {
            work_items[it->second].uses.push_back(ChunkSliceUse{fi, static_cast<std::uint32_t>(pi), p.file_offset, p.slice_offset, p.slice_size});
          }
        }
      }
      work_by_guid = {};  // the queue is built: the index goes before the download

      // Compute already-completed download bytes (unique chunks belonging strictly to verified files).
      const std::uint64_t already_done_download =
          out.download_bytes >= need_download_bytes ? (out.download_bytes - need_download_bytes) : 0;

      // Each pass: a redo truncates the files it writes again, so they no longer hold their kept parts.
      held_install_bytes = HeldBytes(entries, resume, verified, wanted, update);
      if (progress) progress(Progress{already_done_download, out.download_bytes, held_install_bytes});
      if (work_items.empty()) {
        out.error = Error::kNone;
        break;
      }

      std::sort(work_items.begin(), work_items.end(), [](const ChunkWorkItem& a, const ChunkWorkItem& b) {
        return a.first_file_index < b.first_file_index;
      });

      std::atomic<std::size_t> next_job{0};
      std::atomic<bool> stop_workers{false};
      std::mutex state_mu;
      Error pass_error = Error::kNone;
      std::uint64_t downloaded_so_far = already_done_download;
      std::vector<std::size_t> corrupt_files;

      const auto record_error = [&](Error err) {
        std::lock_guard<std::mutex> lock(state_mu);
        if (pass_error == Error::kNone) pass_error = err;
        stop_workers.store(true);
      };

      struct WorkerCtx {
        const std::function<void()>* fn = nullptr;
      };
      const std::function<void()> worker_body = [&] {
        Transport worker_transport = hooks_.make_transport();
        if (!worker_transport) {
          record_error(Error::kNetwork);
          return;
        }
        std::atomic<bool> worker_cancel{false};
        for (;;) {
          if (cancel.load()) {
            record_error(Error::kCanceled);
            return;
          }
          if (stop_workers.load()) return;
          const std::size_t idx = next_job.fetch_add(1);
          if (idx >= work_items.size()) return;
          const ChunkWorkItem& job = work_items[idx];
          const PlanEntry& job_entry = entries[job.entry_index];
          const ChunkFetchSpec spec = FetchSpecFor(job_entry, job_entry.parts[job.part_index]);

          ChunkFetchResult fetched;
          for (int refresh_try = 0; refresh_try <= kMaxLinkRefreshesPerChunk; ++refresh_try) {
            std::vector<std::string> urls_snap;
            std::map<std::string, std::string> secrets_snap;
            std::uint64_t gen_snap = 0;
            const std::size_t source = entry_source[job.entry_index];
            {
              std::lock_guard<std::mutex> lock(location_mu);
              urls_snap = active[source].base_urls;
              secrets_snap = active[source].secrets;
              gen_snap = active[source].gen;
            }
            fetched = FetchAndDecodeChunk(worker_transport, urls_snap, spec, secrets_snap, pause_fn, cancel);
            for (auto& u : urls_snap) platform::ZeroizeSecret(u);
            for (auto& kv : secrets_snap) platform::ZeroizeSecret(kv.second);

            {
              std::lock_guard<std::mutex> lock(state_mu);
              out.stats.corrupt_retries += fetched.corrupt_attempts;
              out.stats.stalls += fetched.stalls;
            }
            if (fetched.kind != ChunkFetchResult::Kind::kExpired || refresh_try == kMaxLinkRefreshesPerChunk) break;
            const Error re = refresh_links(entry_source[job.entry_index], gen_snap);
            if (re != Error::kNone) {
              record_error(re);
              return;
            }
          }

          if (fetched.kind != ChunkFetchResult::Kind::kOk) {
            switch (fetched.kind) {
              case ChunkFetchResult::Kind::kCanceled: record_error(Error::kCanceled); break;
              // Every attempt failed a check: the log names the chunk (its path names no account or key) and the
              // check its last answer failed.
              case ChunkFetchResult::Kind::kCorrupt:
                log("epic %s step=download result=chunk_corrupt chunk=%s attempts=%d corrupt=%d stalls=%d "
                    "endpoint=%s check=%s last=%s",
                    job_kind, spec.rel_path.c_str(), fetched.attempts, fetched.corrupt_attempts, fetched.stalls,
                    fetched.corrupt_endpoint.c_str(), fetched.corrupt_check.c_str(),
                    fetched.last_failure.empty() ? "-" : fetched.last_failure.c_str());
                record_error(Error::kCorrupt);
                break;
              case ChunkFetchResult::Kind::kMissingKey: record_error(Error::kProtocol); break;
              // Missing everywhere, or refused even with fresh links: a retry won't fetch it, so the job stops
              // instead of waiting for Epic without end. The chunk's path names no account or key.
              case ChunkFetchResult::Kind::kMissing:
              case ChunkFetchResult::Kind::kExpired:
                log("epic %s step=download result=chunk_unavailable kind=%s status=%ld chunk=%s", job_kind,
                    ChunkFetchKindName(fetched.kind), fetched.http_status, spec.rel_path.c_str());
                record_error(Error::kChunkUnavailable);
                break;
              case ChunkFetchResult::Kind::kNetwork:
                log("epic %s step=download result=chunk_network chunk=%s attempts=%d corrupt=%d stalls=%d "
                    "endpoint=%s last=%s check=%s",
                    job_kind, spec.rel_path.c_str(), fetched.attempts, fetched.corrupt_attempts, fetched.stalls,
                    fetched.endpoint_label.c_str(), fetched.last_failure.c_str(),
                    fetched.corrupt_check.empty() ? "-" : fetched.corrupt_check.c_str());
                record_error(Error::kNetwork);
                break;
              case ChunkFetchResult::Kind::kOk: break;
            }
            return;
          }

          if (hooks_.endpoint && !fetched.endpoint_label.empty()) hooks_.endpoint(fetched.endpoint_label.c_str());
          sample_heap();  // the chunk's bytes are held now: the busiest moment for this worker

          // Write every slice referencing this chunk into its target file.
          std::vector<std::size_t> finished_now;
          for (const auto& use : job.uses) {
            if (use.slice_offset > fetched.plain.size() || use.slice_size > fetched.plain.size() - use.slice_offset) {
              log("epic %s step=download result=slice_outside chunk=%s plain=%zu offset=%u size=%u", job_kind,
                  spec.rel_path.c_str(), fetched.plain.size(), use.slice_offset, use.slice_size);
              platform::ZeroizeSecret(fetched.plain);
              record_error(Error::kCorrupt);
              return;
            }
            Error werr = Error::kNone;
            if (!file_pool.WriteSlice(use.file_index, use.file_offset, fetched.plain.data() + use.slice_offset,
                                      use.slice_size, &werr)) {
              platform::ZeroizeSecret(fetched.plain);
              record_error(werr);
              return;
            }
            // The slice's journal line carries its SHA-1, for a resume to check it on the drive before keeping it: a
            // slice that is the whole chunk has the chunk's, already checked.
            const PlanPart& written = entries[use.file_index].parts[use.part_index];
            const Sha1Digest slice_sha1 =
                use.slice_offset == 0 && use.slice_size == written.window_size && fetched.plain.size() == written.window_size
                    ? written.chunk_sha1
                    : Sha1Of(fetched.plain.data() + use.slice_offset, use.slice_size);
            {
              std::lock_guard<std::mutex> lock(state_mu);
              if (!AppendPartJournal(journal_fp, use.file_index, use.part_index, slice_sha1)) {
                if (pass_error == Error::kNone) pass_error = WriteErrorFromErrno(errno);
                stop_workers.store(true);
                platform::ZeroizeSecret(fetched.plain);
                return;
              }
              if (remaining_parts[use.file_index] > 0 && --remaining_parts[use.file_index] == 0) {
                finished_now.push_back(use.file_index);
              }
            }
          }
          platform::ZeroizeSecret(fetched.plain);

          // Verify whole-file SHA-1 + fsync + commit journal for any file whose final slice just landed.
          for (const std::size_t fi : finished_now) {
            Error sync_err = Error::kNone;
            if (!file_pool.SyncAndCloseFile(fi, &sync_err)) {
              record_error(sync_err);
              return;
            }
            const std::string full = Join(write_root, entries[fi].path);
            if (!VerifyFinishedFile(full, entries[fi].size, entries[fi].sha1)) {
              std::lock_guard<std::mutex> lock(state_mu);
              corrupt_files.push_back(fi);
              // Written again from the start, in this run's redo or the next run: its parts no longer count.
              if (!AppendDroppedFileJournal(journal_fp, journal_fd, fi)) {
                if (pass_error == Error::kNone) pass_error = WriteErrorFromErrno(errno);
                stop_workers.store(true);
                return;
              }
              continue;
            }
            {
              std::lock_guard<std::mutex> lock(state_mu);
              if (!AppendVerifiedFileJournal(journal_fp, journal_fd, fi, entries[fi].size, entries[fi].sha1)) {
                pass_error = WriteErrorFromErrno(errno);
                stop_workers.store(true);
                return;
              }
              verified[fi] = true;
            }
          }

          std::uint64_t report_done = 0;
          {
            std::lock_guard<std::mutex> lock(state_mu);
            downloaded_so_far = std::min(out.download_bytes, downloaded_so_far + spec.compressed_size);
            report_done = downloaded_so_far;
          }
          if (progress) progress(Progress{report_done, out.download_bytes, held_install_bytes});
        }
      };

      const int spawn_count = static_cast<int>(std::min<std::size_t>(worker_count, work_items.size()));
      std::vector<pthread_t> threads;
      threads.reserve(spawn_count);
      WorkerCtx ctx{&worker_body};
      for (int w = 0; w < spawn_count; ++w) {
        pthread_attr_t attr;
        if (pthread_attr_init(&attr) != 0) break;
        pthread_attr_setstacksize(&attr, kWorkerStackBytes);
        pthread_t th{};
        if (pthread_create(
                &th, &attr,
                +[](void* arg) -> void* {
                  (*static_cast<WorkerCtx*>(arg)->fn)();
                  return nullptr;
                },
                &ctx) == 0) {
          threads.push_back(th);
        }
        pthread_attr_destroy(&attr);
      }
      if (threads.empty()) {
        out.error = Error::kNetwork;
        return;
      }
      for (pthread_t th : threads) pthread_join(th, nullptr);
      file_pool.CloseAll();

      if (pass_error != Error::kNone) {
        out.error = cancel.load() && pass_error != Error::kNoSpace ? Error::kCanceled : pass_error;
        return;
      }
      if (corrupt_files.empty()) {
        out.error = Error::kNone;
        break;
      }
      if (pass == 1) {
        out.error = Error::kCorrupt;
        log("epic %s step=verify result=corrupt files=%zu", job_kind, corrupt_files.size());
        return;
      }
      // The redo writes each corrupt file from the start (its `x` line is written): its kept parts no longer count.
      for (const std::size_t fi : corrupt_files) resume.kept.erase(fi);
      out.stats.redone_files += static_cast<int>(corrupt_files.size());
      log("epic %s step=verify result=redo files=%zu", job_kind, corrupt_files.size());
    }

    // Final check that every file in the plan is verified.
    for (std::size_t i = 0; i < entries.size(); ++i) {
      if (!entries[i].directory && !verified[i]) {
        out.error = Error::kCorrupt;
        log("epic %s step=verify result=unverified file=%zu", job_kind, i);
        return;
      }
    }
    // Written in full: an update that waits for the game to close holds all it staged, which free space already counts.
    if (progress) progress(Progress{out.download_bytes, out.download_bytes, held_when_done});
    out.error = Error::kNone;
    log("epic %s step=download result=ok files=%zu corrupt_retries=%d stalls=%d links=%d redone=%d", job_kind, out.files,
        out.stats.corrupt_retries, out.stats.stalls, out.stats.link_fetches, out.stats.redone_files);
    if (const auto end_heap = heap_bytes()) {
      sample_heap();
      log("epic %s step=download heap=%zu peak=%zu", job_kind, *end_heap, peak_heap.load());
    }
  });

  if (!ran) out.error = Error::kNetwork;
  return out;
}

}  // namespace playden::epic
