// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/auth.h"

#include "epic/hash.h"
#include "platform/secret.h"
#include "steam/backend/json.h"

#include <algorithm>
#include <cstring>

namespace playden::epic {
namespace {

namespace json = steam::json;

constexpr std::uint32_t kAuthTimeoutMs = 15'000;
constexpr std::uint32_t kAuthConnectTimeoutMs = 10'000;
constexpr std::size_t kMaxAuthResponseBytes = 64 * 1024;
constexpr std::uint32_t kMinExpiresIn = 60;
constexpr std::uint32_t kMaxExpiresIn = 365u * 24u * 3600u;

const json::Value* NonEmptyString(const json::Value& obj, std::string_view key) {
  const auto* v = obj.Find(key);
  return v && v->is_string() && !v->text().empty() ? v : nullptr;
}

bool PrintableNoControl(std::string_view text, std::size_t max_bytes) {
  if (text.empty() || text.size() > max_bytes) return false;
  for (const char c : text) {
    const auto u = static_cast<unsigned char>(c);
    if (u < 0x20 || u == 0x7f) return false;
  }
  return true;
}

bool PrintableToken(std::string_view text, std::size_t max_bytes = 16384) {
  if (text.empty() || text.size() > max_bytes) return false;
  for (const char c : text) {
    if (c <= ' ' || c > '~') return false;
  }
  return true;
}

std::uint32_t ClampSeconds(const json::Value* field, std::uint32_t fallback) {
  if (!field || field->is_null() || !field->is_number()) return fallback;
  const auto val = field->AsUint64();
  if (!val) return fallback;
  if (*val < kMinExpiresIn) return kMinExpiresIn;
  if (*val > kMaxExpiresIn) return kMaxExpiresIn;
  return static_cast<std::uint32_t>(*val);
}

steam::HttpResponse PostForm(Transport& transport, const ClientConfig& config, const std::string& url,
                             std::string auth_header,
                             const std::vector<std::pair<std::string_view, std::string_view>>& fields,
                             const std::atomic<bool>& cancel) {
  steam::HttpRequest req;
  req.method = steam::HttpMethod::kPost;
  req.url = url;
  req.timeout_ms = kAuthTimeoutMs;
  req.connect_timeout_ms = kAuthConnectTimeoutMs;
  req.max_response_bytes = kMaxAuthResponseBytes;
  req.headers.emplace_back("User-Agent", config.UserAgent());
  req.headers.emplace_back("Content-Type", "application/x-www-form-urlencoded");
  if (!auth_header.empty()) req.headers.emplace_back("Authorization", std::move(auth_header));

  std::string encoded = EncodeForm(fields);
  req.body.assign(reinterpret_cast<const std::uint8_t*>(encoded.data()),
                  reinterpret_cast<const std::uint8_t*>(encoded.data()) + encoded.size());
  platform::ZeroizeSecret(encoded);

  auto resp = transport(req, cancel);
  for (auto& h : req.headers) platform::ZeroizeSecret(h.second);
  platform::ZeroizeSecret(req.body);
  return resp;
}

TokenResult ParseLauncherTokenResponse(const steam::HttpResponse& resp) {
  TokenResult out;
  if (!resp.ok()) {
    out.kind = TokenResult::Kind::kNetwork;
    return out;
  }
  out.status = resp.status_code;
  if (resp.status_code == 429 || resp.status_code >= 500) {
    out.kind = TokenResult::Kind::kNetwork;
    return out;
  }
  if (resp.status_code != 200) {
    const auto err = ParseEpicError(resp.body);
    out.error_code = err.error_code;
    if (err.is_corrective_action()) {
      out.kind = TokenResult::Kind::kCorrectiveAction;
      out.continuation_url = err.continuation_url.empty() ? "https://www.epicgames.com/id/login" : err.continuation_url;
      return out;
    }
    out.kind = (resp.status_code >= 400 && resp.status_code < 500) ? TokenResult::Kind::kRejected
                                                                   : TokenResult::Kind::kProtocol;
    return out;
  }

  json::Limits limits;
  limits.max_bytes = kMaxAuthResponseBytes;
  limits.max_values = 128;
  limits.max_string_bytes = kMaxAuthResponseBytes;
  const std::string_view text(reinterpret_cast<const char*>(resp.body.data()), resp.body.size());
  const auto parsed = json::Parse(text, limits);
  if (!parsed || !parsed->is_object()) {
    out.kind = TokenResult::Kind::kProtocol;
    return out;
  }

  const auto* access = NonEmptyString(*parsed, "access_token");
  const auto* refresh = NonEmptyString(*parsed, "refresh_token");
  const auto* account = NonEmptyString(*parsed, "account_id");
  if (!access || !refresh || !account || !PrintableToken(access->text()) || !PrintableToken(refresh->text()) ||
      !ValidAccountId(account->text())) {
    out.kind = TokenResult::Kind::kProtocol;
    return out;
  }

  std::string display_name;
  if (const auto* dn = NonEmptyString(*parsed, "displayName")) {
    if (!PrintableNoControl(dn->text(), 256)) {
      out.kind = TokenResult::Kind::kProtocol;
      return out;
    }
    display_name = dn->text();
  } else {
    display_name = "Epic player";
  }

  out.kind = TokenResult::Kind::kOk;
  out.tokens.access_token = access->text();
  out.tokens.expires_in = ClampSeconds(parsed->Find("expires_in"), kDefaultAccessExpiresIn);
  out.tokens.refresh_token = refresh->text();
  out.tokens.refresh_expires = ClampSeconds(parsed->Find("refresh_expires"), kDefaultRefreshExpiresIn);
  out.tokens.account_id = account->text();
  out.tokens.display_name = std::move(display_name);
  return out;
}

ClientTokenResult RequestClientCredentials(Transport& transport, const ClientConfig& config,
                                           const ClientCredentials& client, bool eg1,
                                           const std::atomic<bool>& cancel) {
  ClientTokenResult out;
  const std::string url = "https://" + config.account_host + "/account/api/oauth/token";
  std::vector<std::pair<std::string_view, std::string_view>> fields = {{"grant_type", "client_credentials"}};
  if (eg1) fields.emplace_back("token_type", "eg1");
  auto resp = PostForm(transport, config, url, BasicAuthorization(client), fields, cancel);
  if (!resp.ok()) {
    out.kind = ClientTokenResult::Kind::kNetwork;
    return out;
  }
  out.status = resp.status_code;
  if (resp.status_code == 429 || resp.status_code >= 500) {
    platform::ZeroizeSecret(resp.body);
    out.kind = ClientTokenResult::Kind::kNetwork;
    return out;
  }
  if (resp.status_code != 200) {
    platform::ZeroizeSecret(resp.body);
    out.kind = (resp.status_code >= 400 && resp.status_code < 500) ? ClientTokenResult::Kind::kRejected
                                                                   : ClientTokenResult::Kind::kProtocol;
    return out;
  }

  json::Limits limits;
  limits.max_bytes = kMaxAuthResponseBytes;
  limits.max_values = 64;
  limits.max_string_bytes = kMaxAuthResponseBytes;
  const std::string_view text(reinterpret_cast<const char*>(resp.body.data()), resp.body.size());
  const auto parsed = json::Parse(text, limits);
  const auto* access = parsed && parsed->is_object() ? NonEmptyString(*parsed, "access_token") : nullptr;
  if (!access || !PrintableToken(access->text())) {
    platform::ZeroizeSecret(resp.body);
    out.kind = ClientTokenResult::Kind::kProtocol;
    return out;
  }
  out.kind = ClientTokenResult::Kind::kOk;
  out.access_token = access->text();
  out.expires_in = ClampSeconds(parsed->Find("expires_in"), 14400);
  platform::ZeroizeSecret(resp.body);
  return out;
}

bool EndsWith(std::string_view text, std::string_view suffix) {
  return text.size() >= suffix.size() && text.substr(text.size() - suffix.size()) == suffix;
}

}  // namespace

bool ValidAccountId(std::string_view id) { return IsLowerHex(id, 32); }

void Tokens::Wipe() {
  platform::ZeroizeSecret(access_token);
  platform::ZeroizeSecret(refresh_token);
  platform::ZeroizeSecret(account_id);
  platform::ZeroizeSecret(display_name);
  expires_in = kDefaultAccessExpiresIn;
  refresh_expires = kDefaultRefreshExpiresIn;
}

void DeviceAuthorization::Wipe() {
  platform::ZeroizeSecret(user_code);
  platform::ZeroizeSecret(device_code);
  platform::ZeroizeSecret(verification_uri_complete);
}

void ClientTokenResult::Wipe() { platform::ZeroizeSecret(access_token); }
void ExchangeCodeResult::Wipe() { platform::ZeroizeSecret(code); }

DeviceStartResult StartDeviceAuthorization(Transport& transport, const ClientConfig& config,
                                           const std::atomic<bool>& cancel) {
  DeviceStartResult out;
  auto client_tok = RequestClientCredentials(transport, config, config.device_code, false, cancel);
  if (client_tok.kind != ClientTokenResult::Kind::kOk) {
    out.status = client_tok.status;
    out.kind = client_tok.kind == ClientTokenResult::Kind::kNetwork    ? DeviceStartResult::Kind::kNetwork
               : client_tok.kind == ClientTokenResult::Kind::kRejected ? DeviceStartResult::Kind::kRejected
                                                                       : DeviceStartResult::Kind::kProtocol;
    return out;
  }

  const std::string url = "https://" + config.account_host + "/account/api/oauth/deviceAuthorization";
  auto resp = PostForm(transport, config, url, BearerAuthorization(client_tok.access_token), {{"prompt", "login"}},
                       cancel);
  client_tok.Wipe();
  if (!resp.ok()) {
    out.kind = DeviceStartResult::Kind::kNetwork;
    return out;
  }
  out.status = resp.status_code;
  if (resp.status_code == 429 || resp.status_code >= 500) {
    platform::ZeroizeSecret(resp.body);
    out.kind = DeviceStartResult::Kind::kNetwork;
    return out;
  }
  if (resp.status_code != 200) {
    platform::ZeroizeSecret(resp.body);
    out.kind = (resp.status_code >= 400 && resp.status_code < 500) ? DeviceStartResult::Kind::kRejected
                                                                   : DeviceStartResult::Kind::kProtocol;
    return out;
  }

  json::Limits limits;
  limits.max_bytes = kMaxAuthResponseBytes;
  limits.max_values = 64;
  limits.max_string_bytes = 2048;
  const std::string_view text(reinterpret_cast<const char*>(resp.body.data()), resp.body.size());
  const auto parsed = json::Parse(text, limits);
  if (!parsed || !parsed->is_object()) {
    platform::ZeroizeSecret(resp.body);
    out.kind = DeviceStartResult::Kind::kProtocol;
    return out;
  }

  const auto* user_code = NonEmptyString(*parsed, "user_code");
  const auto* device_code = NonEmptyString(*parsed, "device_code");
  const auto* uri = NonEmptyString(*parsed, "verification_uri");
  const auto* uri_complete = NonEmptyString(*parsed, "verification_uri_complete");
  if (!user_code || !device_code || !uri || !uri_complete || !PrintableToken(user_code->text(), 32) ||
      !PrintableToken(device_code->text(), 512) || !IsAllowedEpicWebUrl(uri->text()) ||
      !IsAllowedEpicWebUrl(uri_complete->text())) {
    platform::ZeroizeSecret(resp.body);
    out.kind = DeviceStartResult::Kind::kProtocol;
    return out;
  }

  std::uint32_t expires_in = 600;
  if (const auto* exp = parsed->Find("expires_in"); exp && exp->is_number()) {
    if (const auto v = exp->AsUint64()) expires_in = static_cast<std::uint32_t>(std::clamp<std::uint64_t>(*v, 30, 3600));
  }
  std::uint32_t interval = 10;
  if (const auto* iv = parsed->Find("interval"); iv && iv->is_number()) {
    if (const auto v = iv->AsUint64()) interval = static_cast<std::uint32_t>(std::clamp<std::uint64_t>(*v, 2, 60));
  }

  out.kind = DeviceStartResult::Kind::kOk;
  out.authorization.user_code = user_code->text();
  out.authorization.device_code = device_code->text();
  out.authorization.verification_uri = uri->text();
  out.authorization.verification_uri_complete = uri_complete->text();
  out.authorization.expires_in = expires_in;
  out.authorization.interval = interval;
  platform::ZeroizeSecret(resp.body);
  return out;
}

DevicePollResult PollDeviceAuthorization(Transport& transport, const ClientConfig& config,
                                         std::string_view device_code, const std::atomic<bool>& cancel) {
  DevicePollResult out;
  if (!PrintableToken(device_code, 512)) {
    out.kind = DevicePollResult::Kind::kProtocol;
    return out;
  }

  const std::string token_url = "https://" + config.account_host + "/account/api/oauth/token";
  auto resp = PostForm(transport, config, token_url, BasicAuthorization(config.device_code),
                       {{"grant_type", "device_code"}, {"device_code", device_code}}, cancel);
  if (!resp.ok()) {
    out.kind = DevicePollResult::Kind::kNetwork;
    return out;
  }
  out.status = resp.status_code;
  if (resp.status_code == 429 || resp.status_code >= 500) {
    platform::ZeroizeSecret(resp.body);
    out.kind = DevicePollResult::Kind::kNetwork;
    return out;
  }

  if (resp.status_code != 200) {
    const auto err = ParseEpicError(resp.body);
    platform::ZeroizeSecret(resp.body);
    if (EndsWith(err.error_code, "authorization_pending") || EndsWith(err.error_code, ".not_found")) {
      out.kind = DevicePollResult::Kind::kPending;
      return out;
    }
    if (err.is_corrective_action()) {
      out.kind = DevicePollResult::Kind::kCorrectiveAction;
      out.continuation_url = err.continuation_url.empty() ? "https://www.epicgames.com/id/login" : err.continuation_url;
      return out;
    }
    out.kind = (resp.status_code >= 400 && resp.status_code < 500) ? DevicePollResult::Kind::kExpired
                                                                   : DevicePollResult::Kind::kProtocol;
    return out;
  }

  json::Limits limits;
  limits.max_bytes = kMaxAuthResponseBytes;
  limits.max_values = 128;
  limits.max_string_bytes = kMaxAuthResponseBytes;
  const std::string_view text(reinterpret_cast<const char*>(resp.body.data()), resp.body.size());
  const auto parsed = json::Parse(text, limits);
  const auto* switch_access = parsed && parsed->is_object() ? NonEmptyString(*parsed, "access_token") : nullptr;
  if (!switch_access || !PrintableToken(switch_access->text())) {
    platform::ZeroizeSecret(resp.body);
    out.kind = DevicePollResult::Kind::kProtocol;
    return out;
  }
  std::string console_token = switch_access->text();
  platform::ZeroizeSecret(resp.body);

  // Trade the console user token for a launcherAppClient2 session via a single-use exchange code, then kill the
  // temporary console session regardless of outcome.
  auto ex = RequestExchangeCode(transport, config, console_token, cancel);
  TokenResult redeemed;
  if (ex.kind == ExchangeCodeResult::Kind::kOk) {
    auto redeem_resp = PostForm(transport, config, token_url, BasicAuthorization(config.launcher),
                                {{"grant_type", "exchange_code"}, {"exchange_code", ex.code}, {"token_type", "eg1"}},
                                cancel);
    ex.Wipe();
    redeemed = ParseLauncherTokenResponse(redeem_resp);
    platform::ZeroizeSecret(redeem_resp.body);
  }
  KillSession(transport, config, console_token, cancel);
  platform::ZeroizeSecret(console_token);

  if (ex.kind != ExchangeCodeResult::Kind::kOk) {
    out.status = ex.status;
    out.kind = ex.kind == ExchangeCodeResult::Kind::kNetwork    ? DevicePollResult::Kind::kNetwork
               : ex.kind == ExchangeCodeResult::Kind::kRejected ? DevicePollResult::Kind::kExpired
                                                                : DevicePollResult::Kind::kProtocol;
    return out;
  }

  out.status = redeemed.status;
  switch (redeemed.kind) {
    case TokenResult::Kind::kOk:
      out.kind = DevicePollResult::Kind::kSignedIn;
      out.tokens = redeemed.tokens;
      redeemed.tokens.Wipe();
      return out;
    case TokenResult::Kind::kCorrectiveAction:
      out.kind = DevicePollResult::Kind::kCorrectiveAction;
      out.continuation_url = std::move(redeemed.continuation_url);
      return out;
    case TokenResult::Kind::kNetwork:
      out.kind = DevicePollResult::Kind::kNetwork;
      return out;
    case TokenResult::Kind::kRejected:
      out.kind = DevicePollResult::Kind::kExpired;
      return out;
    case TokenResult::Kind::kProtocol:
      out.kind = DevicePollResult::Kind::kProtocol;
      return out;
  }
  return out;
}

ClientTokenResult RequestLauncherClientToken(Transport& transport, const ClientConfig& config,
                                             const std::atomic<bool>& cancel) {
  return RequestClientCredentials(transport, config, config.launcher, true, cancel);
}

TokenResult RefreshLauncherSession(Transport& transport, const ClientConfig& config, std::string refresh_token,
                                   const std::atomic<bool>& cancel) {
  if (!PrintableToken(refresh_token)) {
    platform::ZeroizeSecret(refresh_token);
    TokenResult bad;
    bad.kind = TokenResult::Kind::kProtocol;
    return bad;
  }
  const std::string token_url = "https://" + config.account_host + "/account/api/oauth/token";
  auto resp = PostForm(transport, config, token_url, BasicAuthorization(config.launcher),
                       {{"grant_type", "refresh_token"}, {"refresh_token", refresh_token}, {"token_type", "eg1"}},
                       cancel);
  platform::ZeroizeSecret(refresh_token);
  auto result = ParseLauncherTokenResponse(resp);
  platform::ZeroizeSecret(resp.body);
  return result;
}

bool VerifyAccessToken(Transport& transport, const ClientConfig& config, std::string_view access_token,
                       const std::atomic<bool>& cancel, bool* network_error) {
  if (network_error) *network_error = false;
  if (!PrintableToken(access_token)) return false;
  steam::HttpRequest req;
  req.method = steam::HttpMethod::kGet;
  req.url = "https://" + config.account_host + "/account/api/oauth/verify";
  req.timeout_ms = kAuthTimeoutMs;
  req.connect_timeout_ms = kAuthConnectTimeoutMs;
  req.max_response_bytes = kMaxAuthResponseBytes;
  req.headers.emplace_back("User-Agent", config.UserAgent());
  req.headers.emplace_back("Authorization", BearerAuthorization(access_token));
  auto resp = transport(req, cancel);
  for (auto& h : req.headers) platform::ZeroizeSecret(h.second);
  const bool ok = resp.ok() && resp.status_code == 200;
  if (network_error) {
    *network_error = !resp.ok() || resp.status_code == 429 || resp.status_code >= 500;
  }
  platform::ZeroizeSecret(resp.body);
  return ok;
}

ExchangeCodeResult RequestExchangeCode(Transport& transport, const ClientConfig& config,
                                       std::string_view access_token, const std::atomic<bool>& cancel) {
  ExchangeCodeResult out;
  if (!PrintableToken(access_token)) {
    out.kind = ExchangeCodeResult::Kind::kProtocol;
    return out;
  }
  steam::HttpRequest req;
  req.method = steam::HttpMethod::kGet;
  req.url = "https://" + config.account_host + "/account/api/oauth/exchange";
  req.timeout_ms = kAuthTimeoutMs;
  req.connect_timeout_ms = kAuthConnectTimeoutMs;
  req.max_response_bytes = kMaxAuthResponseBytes;
  req.headers.emplace_back("User-Agent", config.UserAgent());
  req.headers.emplace_back("Authorization", BearerAuthorization(access_token));
  auto resp = transport(req, cancel);
  for (auto& h : req.headers) platform::ZeroizeSecret(h.second);

  if (!resp.ok()) {
    out.kind = ExchangeCodeResult::Kind::kNetwork;
    return out;
  }
  out.status = resp.status_code;
  if (resp.status_code == 429 || resp.status_code >= 500) {
    platform::ZeroizeSecret(resp.body);
    out.kind = ExchangeCodeResult::Kind::kNetwork;
    return out;
  }
  if (resp.status_code != 200) {
    platform::ZeroizeSecret(resp.body);
    out.kind = (resp.status_code >= 400 && resp.status_code < 500) ? ExchangeCodeResult::Kind::kRejected
                                                                   : ExchangeCodeResult::Kind::kProtocol;
    return out;
  }

  json::Limits limits;
  limits.max_bytes = kMaxAuthResponseBytes;
  limits.max_values = 32;
  limits.max_string_bytes = 1024;
  const std::string_view text(reinterpret_cast<const char*>(resp.body.data()), resp.body.size());
  const auto parsed = json::Parse(text, limits);
  const auto* code = parsed && parsed->is_object() ? NonEmptyString(*parsed, "code") : nullptr;
  if (!code || !PrintableToken(code->text(), 256)) {
    platform::ZeroizeSecret(resp.body);
    out.kind = ExchangeCodeResult::Kind::kProtocol;
    return out;
  }
  out.kind = ExchangeCodeResult::Kind::kOk;
  out.code = code->text();
  out.expires_in = ClampSeconds(parsed->Find("expiresInSeconds"), 300);
  platform::ZeroizeSecret(resp.body);
  return out;
}

bool KillSession(Transport& transport, const ClientConfig& config, std::string_view access_token,
                 const std::atomic<bool>& cancel) {
  if (!PrintableToken(access_token)) return false;
  steam::HttpRequest req;
  req.method = steam::HttpMethod::kDelete;
  req.url.reserve(96 + access_token.size() * 3);
  req.url += "https://";
  req.url += config.account_host;
  req.url += "/account/api/oauth/sessions/kill/";
  AppendUrlEncoded(req.url, access_token);
  req.timeout_ms = kAuthTimeoutMs;
  req.connect_timeout_ms = kAuthConnectTimeoutMs;
  req.max_response_bytes = kMaxAuthResponseBytes;
  req.headers.emplace_back("User-Agent", config.UserAgent());
  req.headers.emplace_back("Authorization", BearerAuthorization(access_token));
  auto resp = transport(req, cancel);
  platform::ZeroizeSecret(req.url);
  for (auto& h : req.headers) platform::ZeroizeSecret(h.second);
  platform::ZeroizeSecret(resp.body);
  return resp.ok() && (resp.status_code == 200 || resp.status_code == 204);
}

}  // namespace playden::epic
