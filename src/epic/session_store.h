// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The shared Epic session on disk: <user root>/epic/session, mode 0600 in an open (<user root>/epic, 0777) folder
// with no symlink in any component.
//
// Playden and every Epic game title's launcher helper read and atomically replace this one file so rotated refresh
// tokens stay in sync across cold Home starts. It never holds an access token. When "Stay signed in" is off, the
// session stays in memory only and any file on disk is deleted.
//
// Format (UTF-8 lines, '\n'-terminated, no control chars, followed by crc32=<8 lowercase hex> over all preceding
// bytes):
//   format=1
//   account_id=<32 lowercase hex>
//   display_name=<1..256 UTF-8 bytes, no control chars>
//   refresh_token=<1..4096 printable ASCII bytes, no whitespace>
//   refresh_expires_at=<unix seconds, int64>
//   generation=<uint64 >= 1>
//   kept=<0|1>
//   crc32=<8 lowercase hex>

#include "platform/storage.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>

namespace playden::epic {

struct StoredSession {
  std::string refresh_token;
  std::int64_t refresh_expires_at = 0;  // Unix seconds (UTC)
  std::string account_id;               // 32 lowercase hex digits
  std::string display_name;             // 1..256 UTF-8 bytes, no control chars
  std::uint64_t generation = 1;
  bool kept = true;

  StoredSession() = default;
  StoredSession(const StoredSession&) = default;
  StoredSession& operator=(const StoredSession&) = default;
  void Wipe();
  ~StoredSession() { Wipe(); }
};

enum class LoadStatus {
  kNone,
  kOk,
  kCorrupt,
  kUnavailable,
};

struct LoadResult {
  LoadStatus status = LoadStatus::kNone;
  StoredSession session;
  bool storage_full = false;
  std::string reason;
  // The mode the session file had when Load set it back to 0600 (opened over FTP, #1460); 0: unchanged.
  unsigned healed_mode = 0;
};

struct SaveResult {
  bool ok = false;
  bool storage_full = false;
  std::string reason;
};

class SessionStore {
 public:
  using Writer = std::function<Result<void>(const Storage& storage, const std::string& name, const Bytes& bytes)>;

  struct Options {
    std::string user_root;  // /data/playden/user on the console
    bool persist = true;    // "Stay signed in"
    Writer write;           // test hook; empty uses Storage::WriteDurable
  };

  explicit SessionStore(Options options);
  ~SessionStore();
  SessionStore(const SessionStore&) = delete;
  SessionStore& operator=(const SessionStore&) = delete;

  // Startup load (prefers in-memory session if already set in this process when persist is off; when persist is on,
  // re-reads disk if a cold title rotated the refresh token while Playden was closed).
  LoadResult Load();
  // Always reads the latest disk copy when persist is on (used right before refreshing so a rotation by a game title
  // is picked up). Falls back to the in-memory session when persist is off.
  LoadResult ReloadBeforeRefresh();

  SaveResult Save(const StoredSession& session);
  SaveResult Clear();
  SaveResult SetPersist(bool persist);
  bool persist() const;

  bool RemoveLeftovers();
  static bool ForgetIfNotPersisted(const std::string& user_root);

 private:
  bool RemoveLeftoversLocked();
  bool RemoveFileLocked();
  SaveResult WriteLocked(const StoredSession& session);
  LoadResult ReadLocked();

  mutable std::mutex mutex_;
  std::string user_root_;
  bool persist_;
  Writer write_;
  bool has_memory_ = false;
  StoredSession memory_;
};

Bytes EncodeSession(const StoredSession& session);
bool DecodeSession(const Bytes& bytes, StoredSession* session);

inline constexpr char kSessionFileName[] = "session";
inline constexpr char kSessionFolderName[] = "epic";
inline constexpr char kSessionLeftoverPrefix[] = ".session.journal-";
inline constexpr char kSessionHelperTempPrefix[] = ".session.tmp";
inline constexpr std::size_t kMaxSessionFileBytes = 16 * 1024;

}  // namespace playden::epic
