// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The Epic session for the whole Playden process: owns the refresh token, the in-memory access token, the merged
// ClientConfig (including any cached or fetched override from builds.playden.club/epic-config.json), and the signed-in
// account's identity. Every Epic worker (account, library, details, installs) asks this Session for an access token.
//
// Shared session synchronization:
// - Right before refreshing, Token() calls store_.ReloadBeforeRefresh() so a rotated refresh token written by a cold
//   PS5 game title (epic-launch.exe) while Playden was closed or suspended is picked up.
// - Generations increase monotonically at every restore, sign-in, sign-out and revocation. Late sign-in polls or
//   refreshes from an older generation or canceled epoch are wiped and dropped without touching the active account.
//
// Log lines name the step and outcome only: never a URL, token, code, display name, account ID or client secret.

#include "epic/auth.h"
#include "epic/client_config.h"
#include "epic/http.h"
#include "epic/session_store.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>

namespace playden::epic {

inline constexpr char kClientConfigFileName[] = "client-config";
inline constexpr std::size_t kMaxClientConfigBytes = 8 * 1024;

struct Identity {
  std::string display_name;       // shown to the player, never logged
  std::string account_id;         // 32 lowercase hex; for redaction and ownership checks only, never logged
  std::uint64_t account_key = 0;  // AccountKey(account_id); 0 when signed out
  std::uint64_t generation = 0;   // Session generation when read

  Identity() = default;
  Identity(const Identity&) = default;
  Identity& operator=(const Identity&) = default;
  void Wipe();
  ~Identity() { Wipe(); }
};

struct RestoreOutcome {
  enum class Kind {
    kNone,      // nothing saved: signed out
    kStorage,   // saved session is unreadable or corrupt
    kSignedIn,  // refreshed; rotated refresh token saved
    kExpired,   // Epic rejected the refresh token or demanded terms acceptance: saved session cleared
    kOffline,   // Epic unreachable: saved session kept in memory; Token() refreshes later
    kCanceled,  // canceled, or another sign-in/sign-out happened meanwhile
  };
  Kind kind = Kind::kNone;
  bool storage_full = false;
  bool corrective_action = false;  // kExpired because Epic requires accepting updated terms
  std::uint64_t generation = 0;
  std::uint64_t account_key = 0;  // kExpired: account whose cached library may stay visible while signing in again
};

struct DeviceStartOutcome {
  enum class Kind {
    kOk,
    kFailed,
    kStale,  // sign-in epoch ended before or during the request
  };
  Kind kind = Kind::kFailed;
  DeviceAuthorization authorization;  // kOk only; caller wipes device_code
};

struct DevicePollOutcome {
  enum class Kind {
    kPending,           // waiting for the player on their phone
    kSignedIn,          // saved (or held in memory) and active
    kCorrectiveAction,  // Epic requires accepting updated terms at continuation_url
    kExpired,           // device code expired or rejected
    kNetwork,           // transient network/5xx/429 error; caller backs off and keeps polling
    kStale,             // sign-in epoch ended (Back, newer sign-in, sign-out): tokens wiped and dropped
  };
  Kind kind = Kind::kNetwork;
  std::string display_name;      // kSignedIn only; never logged
  std::string continuation_url;  // kCorrectiveAction only
  bool storage_full = false;     // kSignedIn when disk save hit ENOSPC
  std::uint64_t generation = 0;
};

struct AccessToken {
  enum class Status {
    kOk,
    kNetwork,    // transient error; session preserved
    kRevoked,    // Epic rejected the refresh token; session cleared
    kSignedOut,  // no session, or ended during refresh
    kCanceled,   // caller's cancel flag set
  };
  Status status = Status::kSignedOut;
  std::string token;             // kOk only; wiped on destruction
  std::uint64_t generation = 0;  // generation the token belongs to

  AccessToken() = default;
  AccessToken(const AccessToken&) = default;
  AccessToken& operator=(const AccessToken&) = default;
  void Wipe();
  ~AccessToken() { Wipe(); }
};

class Session {
 public:
  using Log = std::function<void(const std::string&)>;

  struct Options {
    std::string user_root;                   // optional: caches remote client-config at <user_root>/epic/client-config
    ClientConfig initial_config = ClientConfig::Default();
    bool fetch_remote_config = false;        // when true, fetches initial_config.remote_config_url once fail-open
    std::function<std::int64_t()> now_seconds;   // monotonic clock for access-token TTL
    std::function<std::int64_t()> unix_seconds;  // UTC Unix clock for StoredSession::refresh_expires_at
    Log log;
  };

  Session(SessionStore& store, Transport transport);
  Session(SessionStore& store, Transport transport, Options options);
  ~Session();
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;

  // `on_saved_account` hears the saved account's key once the saved session is read, before Epic is asked (its saved
  // library can show meanwhile).
  RestoreOutcome Restore(const std::atomic<bool>& cancel,
                         const std::function<void(std::uint64_t)>& on_saved_account = {});
  // Waits until the saved session has been looked at: the first Restore ended (whatever it found), or a sign-in or
  // sign-out settled the session first. True when settled; false on `cancel` or after `timeout`. Work that starts with
  // Playden (a queued download) waits here so a session still being restored isn't taken for a sign-out.
  bool WaitSettled(const std::atomic<bool>& cancel, std::chrono::milliseconds timeout);

  std::uint64_t BeginSignIn();
  void EndSignIn(std::uint64_t epoch);
  DeviceStartOutcome StartDeviceSignIn(std::uint64_t epoch, const std::atomic<bool>& cancel);
  DevicePollOutcome PollDeviceSignIn(std::string_view device_code, std::uint64_t epoch,
                                     const std::atomic<bool>& cancel);

  AccessToken Token(const std::atomic<bool>& cancel);
  void InvalidateAccessToken(std::uint64_t generation, std::string_view token);
  ExchangeCodeResult RequestLaunchExchangeCode(const std::atomic<bool>& cancel);

  SaveResult SignOut();

  Identity identity() const;
  ClientConfig config() const;
  std::uint64_t generation() const;
  bool signed_in() const;

  void SetRevokedListener(std::function<void(std::uint64_t)> listener);

 private:
  RestoreOutcome RestoreSession(const std::atomic<bool>& cancel,
                                const std::function<void(std::uint64_t)>& on_saved_account);
  void Settle();
  class Lines;
  void WipeLocked();
  void EnsureClientConfigLoaded(const std::atomic<bool>& cancel, Lines& lines);
  ClientConfig CurrentConfig() const;

  SessionStore& store_;
  Transport transport_;
  std::string user_root_;
  bool fetch_remote_config_ = false;
  std::function<std::int64_t()> now_;
  std::function<std::int64_t()> unix_now_;
  Log log_;

  mutable std::mutex mutex_;
  std::condition_variable refreshed_;
  std::mutex io_mutex_;  // one HTTP call on Session's own transport at a time; never held with mutex_

  ClientConfig config_;
  bool config_loaded_from_disk_ = false;
  bool config_fetched_remote_ = false;

  bool signed_in_ = false;
  bool settled_ = false;  // see WaitSettled; guarded by mutex_, announced on refreshed_
  std::string refresh_token_;
  std::int64_t refresh_expires_at_ = 0;
  std::uint64_t disk_generation_ = 0;
  std::string access_token_;
  std::int64_t expires_at_ = 0;
  Identity identity_;
  std::uint64_t generation_ = 0;
  std::uint64_t next_epoch_ = 0;
  std::uint64_t epoch_ = 0;

  bool refreshing_ = false;
  std::uint64_t refresh_round_ = 0;
  AccessToken::Status last_refresh_ = AccessToken::Status::kOk;
  bool last_refresh_applied_ = false;

  std::mutex listener_mutex_;
  std::function<void(std::uint64_t)> revoked_;
};

}  // namespace playden::epic
