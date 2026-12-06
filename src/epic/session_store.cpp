// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/session_store.h"

#include "epic/auth.h"
#include "epic/hash.h"
#include "platform/directory_walk.h"
#include "platform/managed_directory.h"
#include "platform/ps5/title_allow_list.h"
#include "platform/secret.h"

#include <cerrno>
#include <charconv>
#include <cstdio>
#include <dirent.h>
#include <filesystem>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace playden::epic {
namespace {

namespace fs = std::filesystem;
using platform::DirectoryPolicy;
using platform::ManagedDirectory;
using platform::ZeroizeSecret;

constexpr std::size_t kMaxTokenBytes = 4096;
constexpr std::size_t kMaxDisplayNameBytes = 256;

bool ValidToken(std::string_view token) {
  if (token.empty() || token.size() > kMaxTokenBytes) return false;
  for (const char c : token) {
    if (c <= ' ' || c > '~') return false;
  }
  return true;
}

bool ValidDisplayName(std::string_view name) {
  if (name.empty() || name.size() > kMaxDisplayNameBytes) return false;
  for (const char c : name) {
    const auto u = static_cast<unsigned char>(c);
    if (u < 0x20 || u == 0x7f) return false;
  }
  return true;
}

bool ValidSession(const StoredSession& s) {
  return ValidToken(s.refresh_token) && ValidAccountId(s.account_id) && ValidDisplayName(s.display_name) &&
         s.refresh_expires_at > 0 && s.generation >= 1;
}

bool ParseInt64(std::string_view text, std::int64_t* out) {
  if (text.empty()) return false;
  std::int64_t val = 0;
  const auto* end = text.data() + text.size();
  const auto res = std::from_chars(text.data(), end, val);
  if (res.ec != std::errc{} || res.ptr != end) return false;
  *out = val;
  return true;
}

bool ParseUint64(std::string_view text, std::uint64_t* out) {
  if (text.empty() || text.front() < '0' || text.front() > '9') return false;
  std::uint64_t val = 0;
  const auto* end = text.data() + text.size();
  const auto res = std::from_chars(text.data(), end, val);
  if (res.ec != std::errc{} || res.ptr != end) return false;
  *out = val;
  return true;
}

enum class FolderState { kOpen, kMissing, kUnsafe };

FolderState OpenFolder(const std::string& user_root, bool create, std::optional<ManagedDirectory>* out) {
  const fs::path root(user_root);
  if (user_root.empty() || user_root.find('\0') != std::string::npos || !root.is_absolute() ||
      root.lexically_normal() != root || !root.has_filename()) {
    return FolderState::kUnsafe;
  }
  errno = 0;
  auto user = ManagedDirectory::Open(root, DirectoryPolicy::kApprovedTree);
  if (!user) return errno == ENOENT ? FolderState::kMissing : FolderState::kUnsafe;
  struct stat seen{};
  const bool existed = user->InspectChild(kSessionFolderName, &seen);
  if (!existed) {
    if (errno != ENOENT) return FolderState::kUnsafe;
    if (!create) return FolderState::kMissing;
  }
  auto folder = user->OpenChild(kSessionFolderName, DirectoryPolicy::kOpenTree, create, 0777);
  if (!folder) return FolderState::kUnsafe;
  if (!existed && (!folder->Sync() || !user->Sync())) return FolderState::kUnsafe;
  *out = std::move(folder);
  return FolderState::kOpen;
}

const char* ErrorKind(StorageError error) {
  switch (error) {
    case StorageError::kInvalidPath: return "invalid_path";
    case StorageError::kNotFound: return "not_found";
    case StorageError::kOpenFailed: return "open_failed";
    case StorageError::kReadFailed: return "read_failed";
    case StorageError::kWriteFailed: return "write_failed";
    case StorageError::kRenameFailed: return "rename_failed";
    case StorageError::kInvalidData: return "invalid_data";
    case StorageError::kPermissionFailed: return "permission_failed";
    case StorageError::kRemoveFailed: return "remove_failed";
    case StorageError::kSyncFailed: return "sync_failed";
    case StorageError::kNone: break;
  }
  return "failed";
}

SaveResult Ok() {
  SaveResult r;
  r.ok = true;
  return r;
}

SaveResult Failed(const char* reason) {
  SaveResult r;
  r.reason = reason;
  return r;
}

LoadResult Loaded(LoadStatus status, const char* reason = "") {
  LoadResult r;
  r.status = status;
  r.reason = reason;
  return r;
}

bool RemoveSessionFile(const std::string& user_root) {
  std::optional<ManagedDirectory> folder;
  switch (OpenFolder(user_root, false, &folder)) {
    case FolderState::kMissing: return true;
    case FolderState::kUnsafe: return false;
    case FolderState::kOpen: break;
  }
  struct stat info{};
  if (!folder->InspectChild(kSessionFileName, &info)) return errno == ENOENT;
  if (!S_ISREG(info.st_mode)) return false;
  return folder->RemoveRegularFile(kSessionFileName) && folder->Sync();
}

bool StartsWith(std::string_view text, std::string_view prefix) {
  return text.size() >= prefix.size() && text.substr(0, prefix.size()) == prefix;
}

bool RemoveLeftoverFiles(const std::string& user_root) {
  std::optional<ManagedDirectory> folder;
  switch (OpenFolder(user_root, false, &folder)) {
    case FolderState::kMissing: return true;
    case FolderState::kUnsafe: return false;
    case FolderState::kOpen: break;
  }
  const int walk = platform::OpenDirectoryWalk(folder->path());
  if (walk < 0) return false;
  struct stat walked{}, held{};
  if (::fstat(walk, &walked) != 0 || ::fstat(folder->fd(), &held) != 0 || walked.st_dev != held.st_dev ||
      walked.st_ino != held.st_ino) {
    ::close(walk);
    return false;
  }
  DIR* listing = ::fdopendir(walk);
  if (!listing) {
    ::close(walk);
    return false;
  }
  std::vector<std::string> names;
  bool ok = true;
  for (;;) {
    errno = 0;
    const dirent* entry = ::readdir(listing);
    if (!entry) {
      if (errno != 0) ok = false;
      break;
    }
    const std::string name = entry->d_name;
    if (StartsWith(name, kSessionLeftoverPrefix) || StartsWith(name, kSessionHelperTempPrefix)) {
      names.push_back(name);
    }
  }
  ::closedir(listing);
  bool removed = false;
  for (const auto& name : names) {
    struct stat info{};
    if (!folder->InspectChild(name, &info)) {
      if (errno != ENOENT) ok = false;
      continue;
    }
    if (!S_ISREG(info.st_mode) || !folder->RemoveRegularFile(name)) {
      ok = false;
      continue;
    }
    removed = true;
  }
  if (removed && !folder->Sync()) ok = false;
  return ok;
}

// The session file back to 0600, through a descriptor opened without following a link: only a regular file of this
// user with one link (never someone else's file linked in). False when it is anything else or the change fails.
bool HealSessionMode(const ManagedDirectory& folder) {
  const int fd = folder.OpenRegularFile(kSessionFileName, true);
  if (fd < 0) return false;
  struct stat opened{};
  const bool ok = ::fstat(fd, &opened) == 0 && S_ISREG(opened.st_mode) && opened.st_uid == ::geteuid() &&
                  opened.st_nlink == 1 && ::fchmod(fd, 0600) == 0;
  ::close(fd);
  return ok;
}

}  // namespace

void StoredSession::Wipe() {
  ZeroizeSecret(refresh_token);
  ZeroizeSecret(account_id);
  ZeroizeSecret(display_name);
  refresh_expires_at = 0;
  generation = 1;
  kept = true;
}

Bytes EncodeSession(const StoredSession& session) {
  if (!ValidSession(session)) return {};
  std::string body;
  body.reserve(160 + session.account_id.size() + session.display_name.size() + session.refresh_token.size());
  body += "format=1\n";
  body += "account_id=";
  body += session.account_id;
  body += "\ndisplay_name=";
  body += session.display_name;
  body += "\nrefresh_token=";
  body += session.refresh_token;
  body += "\nrefresh_expires_at=";
  body += std::to_string(session.refresh_expires_at);
  body += "\ngeneration=";
  body += std::to_string(session.generation);
  body += "\nkept=";
  body += session.kept ? "1\n" : "0\n";

  const std::uint32_t crc = Crc32(body.data(), body.size());
  char crc_line[20];
  std::snprintf(crc_line, sizeof(crc_line), "crc32=%08x\n", static_cast<unsigned>(crc));
  body += crc_line;

  Bytes out(body.begin(), body.end());
  ZeroizeSecret(body);
  return out;
}

bool DecodeSession(const Bytes& bytes, StoredSession* session) {
  if (!session || bytes.empty() || bytes.size() > kMaxSessionFileBytes) return false;
  const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  if (text.back() != '\n') return false;

  // Locate the trailing crc32=XXXXXXXX\n line.
  constexpr std::size_t kCrcTailLen = 6 + 8 + 1;  // "crc32=" + 8 hex + "\n"
  if (text.size() <= kCrcTailLen) return false;
  const std::size_t crc_pos = text.size() - kCrcTailLen;
  if (text[crc_pos - 1] != '\n' || text.substr(crc_pos, 6) != "crc32=") return false;
  const std::string_view crc_hex = text.substr(crc_pos + 6, 8);
  if (!IsLowerHex(crc_hex, 8)) return false;
  std::uint32_t expected_crc = 0;
  const auto res = std::from_chars(crc_hex.data(), crc_hex.data() + 8, expected_crc, 16);
  if (res.ec != std::errc{} || res.ptr != crc_hex.data() + 8) return false;
  if (Crc32(bytes.data(), crc_pos) != expected_crc) return false;

  StoredSession decoded;
  bool seen_format = false, seen_account = false, seen_name = false, seen_token = false;
  bool seen_exp = false, seen_gen = false, seen_kept = false;

  std::size_t at = 0;
  while (at < crc_pos) {
    const auto nl = text.find('\n', at);
    if (nl == std::string_view::npos || nl >= crc_pos) return false;
    const std::string_view line = text.substr(at, nl - at);
    at = nl + 1;
    const auto eq = line.find('=');
    if (eq == std::string_view::npos) return false;
    const std::string_view key = line.substr(0, eq);
    const std::string_view val = line.substr(eq + 1);

    if (key == "format") {
      if (seen_format || val != "1") return false;
      seen_format = true;
    } else if (key == "account_id") {
      if (seen_account) return false;
      seen_account = true;
      decoded.account_id.assign(val);
    } else if (key == "display_name") {
      if (seen_name) return false;
      seen_name = true;
      decoded.display_name.assign(val);
    } else if (key == "refresh_token") {
      if (seen_token) return false;
      seen_token = true;
      decoded.refresh_token.assign(val);
    } else if (key == "refresh_expires_at") {
      if (seen_exp || !ParseInt64(val, &decoded.refresh_expires_at)) return false;
      seen_exp = true;
    } else if (key == "generation") {
      if (seen_gen || !ParseUint64(val, &decoded.generation)) return false;
      seen_gen = true;
    } else if (key == "kept") {
      if (seen_kept || (val != "0" && val != "1")) return false;
      seen_kept = true;
      decoded.kept = (val == "1");
    } else {
      return false;
    }
  }

  if (!seen_format || !seen_account || !seen_name || !seen_token || !seen_exp || !seen_gen || !seen_kept ||
      !ValidSession(decoded)) {
    return false;
  }
  session->Wipe();
  *session = decoded;
  return true;
}

SessionStore::SessionStore(Options options)
    : user_root_(std::move(options.user_root)), persist_(options.persist), write_(std::move(options.write)) {
  if (!write_) {
    write_ = [](const Storage& storage, const std::string& name, const Bytes& bytes) {
      return storage.WriteDurable(name, bytes);
    };
  }
}

SessionStore::~SessionStore() = default;

bool SessionStore::persist() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return persist_;
}

bool SessionStore::RemoveLeftovers() {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto uid = ps5::HoldEffectiveUid();
  return RemoveLeftoversLocked();
}

bool SessionStore::RemoveLeftoversLocked() { return RemoveLeftoverFiles(user_root_); }
bool SessionStore::RemoveFileLocked() { return RemoveSessionFile(user_root_); }

LoadResult SessionStore::ReadLocked() {
  std::optional<ManagedDirectory> folder;
  switch (OpenFolder(user_root_, false, &folder)) {
    case FolderState::kMissing: return Loaded(LoadStatus::kNone);
    case FolderState::kUnsafe: return Loaded(LoadStatus::kUnavailable, "folder_unavailable");
    case FolderState::kOpen: break;
  }
  struct stat info{};
  if (!folder->InspectChild(kSessionFileName, &info)) {
    return errno == ENOENT ? Loaded(LoadStatus::kNone) : Loaded(LoadStatus::kUnavailable, "file_unsafe");
  }
  // Only what this store writes: a regular file of this user. A symlink was refused above and is never followed.
  // One link only: never someone else's file linked in.
  if (!S_ISREG(info.st_mode) || info.st_uid != ::geteuid() || info.st_nlink != 1)
    return Loaded(LoadStatus::kUnavailable, "file_unsafe");
  unsigned healed_mode = 0;
  if ((info.st_mode & 07777) != 0600) {
    // Its mode was changed (a chmod over FTP, #1460): set back to 0600, the sign-in is read as usual.
    if (!HealSessionMode(*folder)) return Loaded(LoadStatus::kUnavailable, "file_unsafe");
    healed_mode = static_cast<unsigned>(info.st_mode & 07777);
  }
  if (info.st_size < 0 || static_cast<std::uint64_t>(info.st_size) > kMaxSessionFileBytes) {
    return Loaded(LoadStatus::kCorrupt, "oversized");
  }
  auto read = Storage(folder->path().string()).OpenTree().ReadDurable(kSessionFileName, kMaxSessionFileBytes);
  if (!read.ok()) {
    if (read.error() == StorageError::kNotFound) return Loaded(LoadStatus::kNone);
    return Loaded(LoadStatus::kUnavailable, ErrorKind(read.error()));
  }
  LoadResult result;
  const bool decoded = DecodeSession(read.value(), &result.session);
  ZeroizeSecret(read.value());
  result.healed_mode = healed_mode;
  if (!decoded) {
    result.session.Wipe();
    result.status = LoadStatus::kCorrupt;
    result.reason = "corrupt";
    return result;
  }
  result.status = LoadStatus::kOk;
  return result;
}

LoadResult SessionStore::Load() {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto uid = ps5::HoldEffectiveUid();
  const bool leftovers = RemoveLeftoversLocked();
  if (!persist_) {
    const bool removed = RemoveFileLocked();
    if (has_memory_) {
      LoadResult result;
      result.status = LoadStatus::kOk;
      result.session = memory_;
      return result;
    }
    if (!removed || !leftovers) return Loaded(LoadStatus::kUnavailable, "remove_failed");
    return Loaded(LoadStatus::kNone);
  }
  if (has_memory_) {
    auto disk = ReadLocked();
    if (disk.status == LoadStatus::kOk && disk.session.account_id == memory_.account_id &&
        disk.session.generation > memory_.generation) {
      memory_.Wipe();
      memory_ = disk.session;
      return disk;
    }
    disk.session.Wipe();
    LoadResult result;
    result.status = LoadStatus::kOk;
    result.session = memory_;
    result.healed_mode = disk.healed_mode;
    return result;
  }
  auto result = ReadLocked();
  if (result.status == LoadStatus::kCorrupt) {
    RemoveFileLocked();
    RemoveLeftoversLocked();
  } else if (result.status == LoadStatus::kOk) {
    memory_.Wipe();
    memory_ = result.session;
    has_memory_ = true;
  }
  return result;
}

LoadResult SessionStore::ReloadBeforeRefresh() {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto uid = ps5::HoldEffectiveUid();
  if (!persist_) {
    if (!has_memory_) return Loaded(LoadStatus::kNone);
    LoadResult result;
    result.status = LoadStatus::kOk;
    result.session = memory_;
    return result;
  }
  auto disk = ReadLocked();
  if (disk.status == LoadStatus::kOk) {
    memory_.Wipe();
    memory_ = disk.session;
    has_memory_ = true;
    return disk;
  }
  if (has_memory_) {
    LoadResult result;
    result.status = LoadStatus::kOk;
    result.session = memory_;
    return result;
  }
  return disk;
}

SaveResult SessionStore::WriteLocked(const StoredSession& session) {
  std::optional<ManagedDirectory> folder;
  if (OpenFolder(user_root_, true, &folder) != FolderState::kOpen) return Failed("folder_unavailable");
  StoredSession persisted = session;
  persisted.kept = true;
  Bytes bytes = EncodeSession(persisted);
  persisted.Wipe();
  if (bytes.empty()) return Failed("invalid_session");
  errno = 0;
  const auto written = write_(Storage(folder->path().string()).OpenTree(), kSessionFileName, bytes);
  const int error = errno;
  ZeroizeSecret(bytes);
  if (written.ok()) return Ok();
  SaveResult result = Failed(ErrorKind(written.error()));
  result.storage_full = error == ENOSPC
#ifdef EDQUOT
                        || error == EDQUOT
#endif
      ;
  folder.reset();
  RemoveFileLocked();
  RemoveLeftoversLocked();
  return result;
}

SaveResult SessionStore::Save(const StoredSession& session) {
  if (!ValidSession(session)) return Failed("invalid_session");
  std::lock_guard<std::mutex> lock(mutex_);
  const auto uid = ps5::HoldEffectiveUid();
  memory_.Wipe();
  memory_ = session;
  memory_.kept = persist_;
  has_memory_ = true;
  if (persist_) return WriteLocked(memory_);
  const bool removed = RemoveFileLocked();
  const bool leftovers = RemoveLeftoversLocked();
  return removed && leftovers ? Ok() : Failed("remove_failed");
}

SaveResult SessionStore::Clear() {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto uid = ps5::HoldEffectiveUid();
  memory_.Wipe();
  has_memory_ = false;
  const bool removed = RemoveFileLocked();
  const bool leftovers = RemoveLeftoversLocked();
  return removed && leftovers ? Ok() : Failed("remove_failed");
}

SaveResult SessionStore::SetPersist(bool persist) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto uid = ps5::HoldEffectiveUid();
  const bool was = persist_;
  persist_ = persist;
  if (persist) {
    if (was || !has_memory_) return Ok();
    memory_.kept = true;
    return WriteLocked(memory_);
  }
  if (!has_memory_) {
    auto loaded = ReadLocked();
    if (loaded.status == LoadStatus::kOk) {
      memory_ = loaded.session;
      has_memory_ = true;
    }
  }
  if (has_memory_) memory_.kept = false;
  const bool removed = RemoveFileLocked();
  const bool leftovers = RemoveLeftoversLocked();
  return removed && leftovers ? Ok() : Failed("remove_failed");
}

bool SessionStore::ForgetIfNotPersisted(const std::string& user_root) {
  Options options;
  options.user_root = user_root;
  options.persist = false;
  SessionStore store(std::move(options));
  return store.Clear().ok;
}

}  // namespace playden::epic
