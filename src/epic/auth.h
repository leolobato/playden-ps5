// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Epic OAuth: console device-code sign-in traded for a launcherAppClient2 session, token refresh/verify,
// single-use launch exchange codes, and session invalidation.

#include "epic/client_config.h"
#include "epic/http.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>

namespace playden::epic {

inline constexpr std::uint32_t kDefaultAccessExpiresIn = 7200;
inline constexpr std::uint32_t kDefaultRefreshExpiresIn = 28800;
inline constexpr std::uint32_t kRefreshMarginSeconds = 600;

struct Tokens {
  std::string access_token;
  std::uint32_t expires_in = kDefaultAccessExpiresIn;
  std::string refresh_token;
  std::uint32_t refresh_expires = kDefaultRefreshExpiresIn;
  std::string account_id;    // 32 lowercase hex digits
  std::string display_name;  // UTF-8, no control characters

  Tokens() = default;
  Tokens(const Tokens&) = default;
  Tokens& operator=(const Tokens&) = default;
  void Wipe();
  ~Tokens() { Wipe(); }
};

struct DeviceAuthorization {
  std::string user_code;                  // shown on TV
  std::string device_code;                // secret polled by the worker; never sent to UI
  std::string verification_uri;           // e.g. https://www.epicgames.com/activate
  std::string verification_uri_complete;  // QR target
  std::uint32_t expires_in = 600;
  std::uint32_t interval = 10;

  void Wipe();
  ~DeviceAuthorization() { Wipe(); }
};

struct DeviceStartResult {
  enum class Kind { kOk, kNetwork, kRejected, kProtocol };
  Kind kind = Kind::kNetwork;
  long status = 0;
  DeviceAuthorization authorization;
};

struct DevicePollResult {
  enum class Kind {
    kPending,           // authorization_pending / not_found: keep polling
    kSignedIn,          // approved and traded for a launcherAppClient2 session
    kCorrectiveAction,  // player must accept updated terms on the web first
    kExpired,           // device code expired or rejected: offer a new code
    kNetwork,           // transient outage or 429/5xx: back off and keep polling
    kProtocol,          // malformed server payload
  };
  Kind kind = Kind::kNetwork;
  long status = 0;
  std::string continuation_url;  // kCorrectiveAction
  Tokens tokens;                 // kSignedIn
};

struct TokenResult {
  enum class Kind { kOk, kNetwork, kRejected, kCorrectiveAction, kProtocol };
  Kind kind = Kind::kNetwork;
  long status = 0;
  std::string error_code;
  std::string continuation_url;
  Tokens tokens;
};

struct ClientTokenResult {
  enum class Kind { kOk, kNetwork, kRejected, kProtocol };
  Kind kind = Kind::kNetwork;
  long status = 0;
  std::string access_token;
  std::uint32_t expires_in = 14400;

  void Wipe();
  ~ClientTokenResult() { Wipe(); }
};

struct ExchangeCodeResult {
  enum class Kind { kOk, kNetwork, kRejected, kProtocol };
  Kind kind = Kind::kNetwork;
  long status = 0;
  std::string code;
  std::uint32_t expires_in = 300;

  void Wipe();
  ~ExchangeCodeResult() { Wipe(); }
};

bool ValidAccountId(std::string_view id);

DeviceStartResult StartDeviceAuthorization(Transport& transport, const ClientConfig& config,
                                           const std::atomic<bool>& cancel);

// Performs one poll of `device_code`. When approved, creates an exchange code with the console token, redeems it
// with `config.launcher` (`token_type=eg1`), and kills the temporary console session.
DevicePollResult PollDeviceAuthorization(Transport& transport, const ClientConfig& config,
                                         std::string_view device_code, const std::atomic<bool>& cancel);

ClientTokenResult RequestLauncherClientToken(Transport& transport, const ClientConfig& config,
                                             const std::atomic<bool>& cancel);

TokenResult RefreshLauncherSession(Transport& transport, const ClientConfig& config, std::string refresh_token,
                                   const std::atomic<bool>& cancel);

// Checks whether an access token is still accepted by GET /account/api/oauth/verify.
bool VerifyAccessToken(Transport& transport, const ClientConfig& config, std::string_view access_token,
                       const std::atomic<bool>& cancel, bool* network_error = nullptr);

ExchangeCodeResult RequestExchangeCode(Transport& transport, const ClientConfig& config,
                                       std::string_view access_token, const std::atomic<bool>& cancel);

bool KillSession(Transport& transport, const ClientConfig& config, std::string_view access_token,
                 const std::atomic<bool>& cancel);

}  // namespace playden::epic
