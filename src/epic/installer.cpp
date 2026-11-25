// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/installer.h"

#include "epic/api.h"
#include "epic/manifest.h"
#include "epic/path_rules.h"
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
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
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
    char buf[320];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    log_(buf);
  }

 private:
  const std::function<void(const std::string&)>& log_;
};

bool SaveBytesAtomically(const std::string& path, const std::uint8_t* data, std::size_t size, Error* out_err) {
  const std::string tmp = path + ".tmp";
  struct stat st {};
  if (::lstat(tmp.c_str(), &st) == 0 && S_ISLNK(st.st_mode)) {
    *out_err = Error::kStorage;
    return false;
  }
  const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0666);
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
  *out_err = Error::kNone;
  return true;
}

std::optional<Bytes> ReadFileBytesBounded(const std::string& path, std::size_t max_bytes) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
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
  const auto raw = ReadFileBytesBounded(list_path, 16 * 1024 * 1024);
  if (!raw) return;
  const std::string_view text(reinterpret_cast<const char*>(raw->data()), raw->size());
  std::size_t at = 0;
  while (at < text.size()) {
    const auto nl = text.find('\n', at);
    const auto end = nl == std::string_view::npos ? text.size() : nl;
    std::string_view line = text.substr(at, end - at);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    at = nl == std::string_view::npos ? text.size() : nl + 1;
    if (line.size() > 2 && (line[0] == 'd' || line[0] == 'f') && line[1] == '\t') {
      const auto rel = line.substr(2);
      if (!IsReservedName(rel.substr(0, rel.find('/')))) paths->Seed(rel, line[0] == 'd');
    }
  }
}

void RemovePlacedFilesFromOldPlan(const std::string& root, const std::string& file_list_path) {
  const auto raw = ReadFileBytesBounded(file_list_path, 16 * 1024 * 1024);
  if (!raw) return;
  const std::string_view text(reinterpret_cast<const char*>(raw->data()), raw->size());
  std::vector<std::string> dirs;
  std::size_t at = 0;
  while (at < text.size()) {
    const auto nl = text.find('\n', at);
    const auto end = nl == std::string_view::npos ? text.size() : nl;
    std::string_view line = text.substr(at, end - at);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    at = nl == std::string_view::npos ? text.size() : nl + 1;
    if (line.size() <= 2 || line[1] != '\t') continue;
    const auto norm = NormalizePath(line.substr(2));
    if (!norm) continue;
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
  for (const auto& d : dirs) (void)::rmdir(d.c_str());
}

bool VerifyFinishedFile(const std::string& path, std::uint64_t expected_size, const Sha1Digest& expected_sha1) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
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

  void ResetPrepared(std::size_t file_index) {
    int fd = -1;
    {
      std::lock_guard<std::mutex> lock(mu_);
      prepared_[file_index] = false;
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

bool BuildPlanEntriesFromManifest(const Manifest& manifest, const std::vector<std::size_t>& selected_indices,
                                  const std::string& source_id, const std::string& seed_list,
                                  std::vector<PlanEntry>* out_entries, PathSet* out_paths) {
  out_entries->clear();
  SeedPathsFromFileList(seed_list, out_paths);

  std::unordered_map<Guid, const ChunkInfo*, GuidHash> chunk_by_guid;
  chunk_by_guid.reserve(manifest.chunks.size());
  for (const auto& ch : manifest.chunks) chunk_by_guid.emplace(ch.guid, &ch);

  // Add selected files to PathSet (last writer wins on duplicate case-folded file paths, matching Steam/GOG).
  struct PlacedFile {
    std::size_t manifest_index = 0;
    std::string canonical_path;
  };
  std::vector<std::optional<PlacedFile>> placed(selected_indices.size());
  std::set<std::string> parent_dirs;

  for (std::size_t pos = 0; pos < selected_indices.size(); ++pos) {
    const std::size_t idx = selected_indices[pos];
    if (idx >= manifest.files.size()) return false;
    const FileEntry& mf = manifest.files[idx];
    const auto added = out_paths->Add(mf.filename, /*is_directory=*/false, !mf.symlink_target.empty(), pos);
    if (!added.ok()) return false;
    if (added.replaced && *added.replaced < placed.size()) placed[*added.replaced].reset();
    placed[pos] = PlacedFile{idx, added.path};

    std::string_view rel = added.path;
    std::size_t slash = rel.find('/');
    while (slash != std::string_view::npos) {
      parent_dirs.emplace(rel.substr(0, slash));
      slash = rel.find('/', slash + 1);
    }
  }

  for (const auto& dir : parent_dirs) {
    PlanEntry d;
    d.directory = true;
    d.path = dir;
    out_entries->push_back(std::move(d));
  }

  for (const auto& item : placed) {
    if (!item) continue;
    const FileEntry& mf = manifest.files[item->manifest_index];
    PlanEntry entry;
    entry.directory = false;
    entry.path = item->canonical_path;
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
    out_entries->push_back(std::move(entry));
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

    // Create <root>/.playden-download first so RemoveManagedInstall always recognizes partial installs.
    const PlanLayout layout = InstallLayout(target.root);
    if (!MakeRoot(target.root) || !MakeDirectory(Join(target.root, kDownloadDirName)) ||
        !MakeDirectory(Join(target.root, kEpicDirName)) || !MakeDirectory(layout.manifest_dir)) {
      out.error = WriteErrorFromErrno(errno);
      return;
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
      log("epic install step=plan result=partner_launcher");
      return;
    }
    if (catalog.requires_ownership_token && !target.allow_ownership_token) {
      tok.Wipe();
      out.error = Error::kOwnershipTokenUnsupported;
      log("epic install step=plan result=ownership_token_unsupported");
      return;
    }

    // 3. Fetch fresh ManifestLocation (CDN base URLs + in-memory chunk encryption keys).
    ManifestLocation location;
    {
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
        out.error = cancel.load() ? Error::kCanceled
                                  : (loc_res.status == ApiStatus::kUnauthorized ? Error::kSignedOut
                                     : loc_res.status == ApiStatus::kNetwork    ? Error::kNetwork
                                                                                : Error::kProtocol);
        return;
      }
      location = std::move(loc_res.location);
    }
    tok.Wipe();

    struct LocationGuard {
      ManifestLocation& loc;
      ~LocationGuard() { loc.WipeSecrets(); }
    } loc_guard{location};

    // 4. Load saved plan on resume (checking build identity) or build a fresh plan.
    PlanHeader header;
    std::vector<PlanEntry> entries;
    bool have_reusable_plan = false;
    {
      struct stat pst {};
      if (::lstat(layout.plan.c_str(), &pst) == 0) {
        if (ReadPlan(layout.plan, &header, &entries) && header.catalog_item_id == asset.catalog_item_id) {
          if (header.manifest_sha1 == location.sha1 && header.build_version == location.build_version) {
            have_reusable_plan = true;
          } else {
            log("epic install step=plan result=build_changed");
            RemovePlacedFilesFromOldPlan(target.root, layout.file_list);
            (void)::unlink(layout.journal.c_str());
            (void)::unlink(layout.plan.c_str());
            header = PlanHeader{};
            entries.clear();
          }
        } else {
          (void)::unlink(layout.journal.c_str());
          (void)::unlink(layout.plan.c_str());
          header = PlanHeader{};
          entries.clear();
        }
      }
    }

    const std::string saved_manifest_path = layout.manifest_dir + "/" + location.sha1;
    std::optional<Bytes> raw_manifest_bytes = ReadFileBytesBounded(saved_manifest_path, kMaxManifestDownloadBytes);
    if (raw_manifest_bytes && Sha1HexOf(raw_manifest_bytes->data(), raw_manifest_bytes->size()) != location.sha1) {
      raw_manifest_bytes.reset();
    }
    if (!raw_manifest_bytes) {
      auto cfg = make_cfg();
      auto dl = DownloadVerifiedManifest(planner_transport, cfg, location, cancel);
      cfg.Wipe();
      if (dl.status != ApiStatus::kOk) {
        out.error = cancel.load() ? Error::kCanceled
                                  : (dl.status == ApiStatus::kNetwork ? Error::kNetwork : Error::kCorrupt);
        return;
      }
      Error save_err = Error::kNone;
      if (!SaveBytesAtomically(saved_manifest_path, dl.bytes.data(), dl.bytes.size(), &save_err)) {
        out.error = save_err;
        return;
      }
      raw_manifest_bytes = std::move(dl.bytes);
    }

    Manifest manifest;
    if (ParseManifest(raw_manifest_bytes->data(), raw_manifest_bytes->size(), location.secrets, &manifest) !=
        ManifestStatus::kOk) {
      out.error = Error::kCorrupt;
      return;
    }
    raw_manifest_bytes.reset();

    PathSet resolved_paths;
    if (!have_reusable_plan) {
      const auto selected =
          SelectManifestFileIndices(manifest, target.use_selected_tags ? &target.selected_tags : nullptr);
      if (!BuildPlanEntriesFromManifest(manifest, selected, asset.catalog_item_id, target.seed_list, &entries,
                                        &resolved_paths)) {
        out.error = Error::kProtocol;
        return;
      }
      std::size_t file_count = 0;
      MeasurePlanTotals(entries, &header.total_install_bytes, &header.total_download_bytes, &file_count);
      header.version = kPlanVersion;
      header.build_version = location.build_version;
      header.manifest_sha1 = location.sha1;
      header.app_name = asset.app_name;
      header.namespace_id = asset.namespace_id;
      header.catalog_item_id = asset.catalog_item_id;

      (void)::unlink(layout.journal.c_str());
      if (!WriteFileListAtomically(layout.file_list, entries, {".playden-epic/epic-launch.exe"}) ||
          !WritePlanAtomically(layout, header, entries)) {
        out.error = WriteErrorFromErrno(errno);
        return;
      }
      log("epic install step=plan result=created files=%zu download=%llu install=%llu", file_count,
          static_cast<unsigned long long>(header.total_download_bytes),
          static_cast<unsigned long long>(header.total_install_bytes));
    } else {
      for (std::size_t i = 0; i < entries.size(); ++i) {
        (void)resolved_paths.Add(entries[i].path, entries[i].directory, /*is_symlink=*/false, i);
      }
      log("epic install step=plan result=resumed entries=%zu", entries.size());
    }

    // Resolve launch executable and optional manifest prerequisite against placed files.
    auto resolved_exe = resolved_paths.ResolveFile(manifest.meta.launch_exe);
    if (!resolved_exe) {
      out.error = Error::kNoBuild;
      log("epic install step=plan result=no_launch_exe");
      return;
    }

    out.build_version = header.build_version;
    out.manifest_sha1 = header.manifest_sha1;
    out.namespace_id = header.namespace_id;
    out.catalog_item_id = header.catalog_item_id;
    out.app_name = header.app_name;
    out.deployment_id = location.deployment_id;
    out.can_run_offline = catalog.can_run_offline;
    out.ownership_token = catalog.requires_ownership_token;
    out.launch_exe = *resolved_exe;
    out.launch_working_dir = ParentRelative(*resolved_exe);
    out.launch_arguments = JoinArguments(manifest.meta.launch_command, catalog.additional_command_line);
    if (!manifest.meta.prereq_path.empty()) {
      if (auto rp = resolved_paths.ResolveFile(manifest.meta.prereq_path)) {
        out.prereq_name = manifest.meta.prereq_name;
        out.prereq_path = *rp;
        out.prereq_args = manifest.meta.prereq_args;
      }
    }
    MeasurePlanTotals(entries, &out.install_bytes, &out.download_bytes, &out.files);

    // The plan and the launch facts are taken: the parsed manifest and the path index go before the download (a
    // 100 GB game's manifest is tens of MB of the console's 128 MiB app heap).
    manifest = Manifest{};
    resolved_paths = PathSet{};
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
      log("epic install step=plan heap=%zu entries=%zu parts=%zu", *plan_heap, entries.size(), parts);
    }

    // 5. Read verified-file journal and confirm each verified file is still intact on disk by lstat size.
    std::vector<bool> verified = ReadVerifiedFileJournal(layout.journal, entries);
    for (std::size_t i = 0; i < entries.size(); ++i) {
      if (entries[i].directory) {
        verified[i] = true;
        continue;
      }
      if (!verified[i]) continue;
      struct stat st {};
      const std::string full = Join(target.root, entries[i].path);
      if (::lstat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
          static_cast<std::uint64_t>(st.st_size) != entries[i].size) {
        verified[i] = false;
      }
    }

    std::uint64_t held_install_bytes = 0;
    std::uint64_t remaining_install_bytes = 0;
    for (std::size_t i = 0; i < entries.size(); ++i) {
      if (entries[i].directory) continue;
      if (verified[i]) {
        held_install_bytes += entries[i].size;
        continue;
      }
      // A partly written copy is truncated and rewritten in place, so the space it already takes counts as free:
      // only the rest of the file is new space. Slices are written at their offsets, so a copy can be sparse: count
      // the blocks it holds, not its length.
      std::uint64_t on_disk = 0;
      struct stat st {};
      if (::lstat(Join(target.root, entries[i].path).c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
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
        log("epic install step=space result=no_space free=%llu need=%llu",
            static_cast<unsigned long long>(free_space),
            static_cast<unsigned long long>(remaining_install_bytes + kEpicSpaceMargin));
        return;
      }
    }

    // Create all directories in the plan (checking lstat so symlinks are refused).
    for (const auto& entry : entries) {
      if (!MakeFolders(target.root, entry.path, entry.directory)) {
        out.error = WriteErrorFromErrno(errno);
        return;
      }
    }

    // Open append-only verified-file journal.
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

    // Finish 0-byte unverified files immediately.
    for (std::size_t i = 0; i < entries.size(); ++i) {
      if (entries[i].directory || verified[i] || !entries[i].parts.empty() || entries[i].size != 0) continue;
      const std::string full = Join(target.root, entries[i].path);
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

    std::mutex location_mu;
    std::vector<std::string> active_base_urls = location.base_urls;
    std::map<std::string, std::string> active_secrets = location.secrets;
    std::uint64_t location_gen = 1;

    const auto refresh_links = [&](std::uint64_t failed_gen) -> Error {
      std::lock_guard<std::mutex> lock(location_mu);
      if (location_gen != failed_gen) return Error::kNone;
      AccessToken rtok;
      if (const Error te = get_token(&rtok); te != Error::kNone) return te;
      ManifestLocationResult refreshed;
      for (int attempt = 0; attempt < 2; ++attempt) {
        auto cfg = make_cfg();
        refreshed = FetchManifestLocation(planner_transport, cfg, asset.namespace_id, asset.catalog_item_id,
                                          asset.app_name, rtok.token, cancel);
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
      if (refreshed.location.sha1 != header.manifest_sha1) {
        refreshed.location.WipeSecrets();
        return Error::kNetwork;
      }
      for (auto& u : active_base_urls) platform::ZeroizeSecret(u);
      for (auto& kv : active_secrets) platform::ZeroizeSecret(kv.second);
      active_base_urls = std::move(refreshed.location.base_urls);
      active_secrets = std::move(refreshed.location.secrets);
      ++location_gen;
      return Error::kNone;
    };

    struct SecretsWiper {
      std::vector<std::string>& urls;
      std::map<std::string, std::string>& map;
      ~SecretsWiper() {
        for (auto& u : urls) platform::ZeroizeSecret(u);
        urls.clear();
        for (auto& kv : map) platform::ZeroizeSecret(kv.second);
        map.clear();
      }
    } secrets_wiper{active_base_urls, active_secrets};

    TargetFilePool file_pool(target.root, entries);

    for (int pass = 0; pass < 2; ++pass) {
      // Build unique-chunk work queue for all currently unverified files.
      std::unordered_map<Guid, std::size_t, GuidHash> work_by_guid;
      std::vector<ChunkWorkItem> work_items;
      std::vector<std::size_t> remaining_parts(entries.size(), 0);
      std::uint64_t need_download_bytes = 0;

      for (std::size_t fi = 0; fi < entries.size(); ++fi) {
        if (entries[fi].directory || verified[fi]) continue;
        file_pool.ResetPrepared(fi);
        remaining_parts[fi] = entries[fi].parts.size();
        for (std::size_t pi = 0; pi < entries[fi].parts.size(); ++pi) {
          const auto& p = entries[fi].parts[pi];
          auto it = work_by_guid.find(p.chunk_guid);
          if (it == work_by_guid.end()) {
            ChunkWorkItem item;
            item.entry_index = static_cast<std::uint32_t>(fi);
            item.part_index = static_cast<std::uint32_t>(pi);
            item.first_file_index = fi;
            item.uses.push_back(ChunkSliceUse{fi, p.file_offset, p.slice_offset, p.slice_size});
            work_by_guid.emplace(p.chunk_guid, work_items.size());
            work_items.push_back(std::move(item));
            need_download_bytes += p.compressed_size;
          } else {
            work_items[it->second].uses.push_back(ChunkSliceUse{fi, p.file_offset, p.slice_offset, p.slice_size});
          }
        }
      }
      work_by_guid = {};  // the queue is built: the index goes before the download

      // Compute already-completed download bytes (unique chunks belonging strictly to verified files).
      const std::uint64_t already_done_download =
          out.download_bytes >= need_download_bytes ? (out.download_bytes - need_download_bytes) : 0;

      if (progress && pass == 0) {
        progress(Progress{already_done_download, out.download_bytes, held_install_bytes});
      }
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
            {
              std::lock_guard<std::mutex> lock(location_mu);
              urls_snap = active_base_urls;
              secrets_snap = active_secrets;
              gen_snap = location_gen;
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
            const Error re = refresh_links(gen_snap);
            if (re != Error::kNone) {
              record_error(re);
              return;
            }
          }

          if (fetched.kind != ChunkFetchResult::Kind::kOk) {
            switch (fetched.kind) {
              case ChunkFetchResult::Kind::kCanceled: record_error(Error::kCanceled); break;
              case ChunkFetchResult::Kind::kCorrupt: record_error(Error::kCorrupt); break;
              case ChunkFetchResult::Kind::kMissingKey: record_error(Error::kProtocol); break;
              // Missing everywhere, or refused even with fresh links: a retry won't fetch it, so the job stops
              // instead of waiting for Epic without end. The chunk's path names no account or key.
              case ChunkFetchResult::Kind::kMissing:
              case ChunkFetchResult::Kind::kExpired:
                log("epic install step=download result=chunk_unavailable kind=%s status=%ld chunk=%s",
                    ChunkFetchKindName(fetched.kind), fetched.http_status, spec.rel_path.c_str());
                record_error(Error::kChunkUnavailable);
                break;
              case ChunkFetchResult::Kind::kNetwork: record_error(Error::kNetwork); break;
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
            {
              std::lock_guard<std::mutex> lock(state_mu);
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
            const std::string full = Join(target.root, entries[fi].path);
            if (!VerifyFinishedFile(full, entries[fi].size, entries[fi].sha1)) {
              std::lock_guard<std::mutex> lock(state_mu);
              corrupt_files.push_back(fi);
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
        log("epic install step=verify result=corrupt files=%zu", corrupt_files.size());
        return;
      }
      out.stats.redone_files += static_cast<int>(corrupt_files.size());
      log("epic install step=verify result=redo files=%zu", corrupt_files.size());
    }

    // Final check that every file in the plan is verified.
    for (std::size_t i = 0; i < entries.size(); ++i) {
      if (!entries[i].directory && !verified[i]) {
        out.error = Error::kCorrupt;
        return;
      }
    }
    if (progress) progress(Progress{out.download_bytes, out.download_bytes, held_install_bytes});
    out.error = Error::kNone;
    log("epic install step=download result=ok files=%zu corrupt_retries=%d stalls=%d links=%d redone=%d", out.files,
        out.stats.corrupt_retries, out.stats.stalls, out.stats.link_fetches, out.stats.redone_files);
    if (const auto end_heap = heap_bytes()) {
      sample_heap();
      log("epic install step=download heap=%zu peak=%zu", *end_heap, peak_heap.load());
    }
  });

  if (!ran) out.error = Error::kNetwork;
  return out;
}

}  // namespace playden::epic
