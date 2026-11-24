// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/auth.h"
#include "epic/client_config.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace playden;
using namespace playden::epic;

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

namespace {

steam::HttpResponse JsonResponse(long status, std::string_view body) {
  steam::HttpResponse r;
  r.error = steam::HttpError::kNone;
  r.status_code = status;
  r.body.assign(reinterpret_cast<const std::uint8_t*>(body.data()),
                reinterpret_cast<const std::uint8_t*>(body.data()) + body.size());
  return r;
}

steam::HttpResponse NetworkFailure() {
  steam::HttpResponse r;
  r.error = steam::HttpError::kTimeout;
  return r;
}

std::string BodyText(const steam::HttpRequest& req) {
  return std::string(reinterpret_cast<const char*>(req.body.data()), req.body.size());
}

void TestClientConfigOverride() {
  auto cfg = ClientConfig::Default();
  CHECK(!cfg.launcher.id.empty() && !cfg.device_code.id.empty());
  CHECK(cfg.UserAgent().find(kDefaultEglVersion) != std::string::npos);

  CHECK(!MergeClientConfigOverride("", &cfg));
  CHECK(!MergeClientConfigOverride("{\"format\":2}", &cfg));
  CHECK(!MergeClientConfigOverride("{\"format\":1,\"launcher_client_id\":\"bad space\"}", &cfg));
  CHECK(cfg.launcher.id == kDefaultLauncherClientId);

  CHECK(MergeClientConfigOverride(
      R"({"format":1,"egl_version":"16.0.0-999+++Portal+Release-Live","launcher_client_id":"new_launcher_id","launcher_client_secret":"new_launcher_secret"})",
      &cfg));
  CHECK(cfg.launcher.id == "new_launcher_id" && cfg.launcher.secret == "new_launcher_secret");
  CHECK(cfg.device_code.id == kDefaultDeviceClientId);
  CHECK(cfg.UserAgent().find("16.0.0-999+++Portal+Release-Live") != std::string::npos);
  cfg.Wipe();
}

void TestDeviceAuthorizationFlow() {
  const auto cfg = ClientConfig::Default();
  std::atomic<bool> cancel{false};

  // Start device authorization: client_credentials -> deviceAuthorization.
  int step = 0;
  Transport start_ok = [&](const steam::HttpRequest& req, const std::atomic<bool>&) {
    ++step;
    if (step == 1) {
      CHECK(req.method == steam::HttpMethod::kPost);
      CHECK(BodyText(req) == "grant_type=client_credentials");
      return JsonResponse(200, R"({"access_token":"client_tok_1","expires_in":3600})");
    }
    CHECK(req.url == "https://account-public-service-prod03.ol.epicgames.com/account/api/oauth/deviceAuthorization");
    CHECK(BodyText(req) == "prompt=login");
    return JsonResponse(200,
                        R"({"user_code":"ABCD1234","device_code":"dev_secret_99","verification_uri":"https://www.epicgames.com/activate","verification_uri_complete":"https://www.epicgames.com/activate?userCode=ABCD1234","expires_in":600,"interval":10})");
  };
  auto started = StartDeviceAuthorization(start_ok, cfg, cancel);
  CHECK(started.kind == DeviceStartResult::Kind::kOk);
  CHECK(started.authorization.user_code == "ABCD1234");
  CHECK(started.authorization.device_code == "dev_secret_99");
  CHECK(started.authorization.expires_in == 600 && started.authorization.interval == 10);

  // Reject untrusted verification URI host.
  Transport untrusted_uri = [&](const steam::HttpRequest&, const std::atomic<bool>&) {
    static int call = 0;
    if (++call == 1) return JsonResponse(200, R"({"access_token":"client_tok_1"})");
    return JsonResponse(200,
                        R"({"user_code":"ABCD1234","device_code":"dev_secret_99","verification_uri":"https://evil.example/activate","verification_uri_complete":"https://evil.example/activate?userCode=ABCD1234"})");
  };
  CHECK(StartDeviceAuthorization(untrusted_uri, cfg, cancel).kind == DeviceStartResult::Kind::kProtocol);

  // Pending poll.
  Transport pending = [](const steam::HttpRequest&, const std::atomic<bool>&) {
    return JsonResponse(400, R"({"errorCode":"errors.com.epicgames.account.oauth.authorization_pending"})");
  };
  CHECK(PollDeviceAuthorization(pending, cfg, "dev_secret_99", cancel).kind == DevicePollResult::Kind::kPending);

  // Corrective action required (EULA / privacy policy).
  Transport corrective = [](const steam::HttpRequest&, const std::atomic<bool>&) {
    return JsonResponse(400,
                        R"({"errorCode":"errors.com.epicgames.account.corrective_action_required","continuationUrl":"https://www.epicgames.com/id/login/ corrective?x=1"})");
  };
  // Space in continuationUrl falls back to safe Epic login URL.
  auto corr = PollDeviceAuthorization(corrective, cfg, "dev_secret_99", cancel);
  CHECK(corr.kind == DevicePollResult::Kind::kCorrectiveAction);
  CHECK(corr.continuation_url == "https://www.epicgames.com/id/login");

  // Expired device code.
  Transport expired = [](const steam::HttpRequest&, const std::atomic<bool>&) {
    return JsonResponse(400, R"({"errorCode":"errors.com.epicgames.not_found"})");
  };
  // Note: not_found during polling means still pending on Epic's console flow; invalid_grant means expired.
  CHECK(PollDeviceAuthorization(expired, cfg, "dev_secret_99", cancel).kind == DevicePollResult::Kind::kPending);

  Transport invalid_grant = [](const steam::HttpRequest&, const std::atomic<bool>&) {
    return JsonResponse(400, R"({"errorCode":"errors.com.epicgames.account.oauth.invalid_grant"})");
  };
  CHECK(PollDeviceAuthorization(invalid_grant, cfg, "dev_secret_99", cancel).kind == DevicePollResult::Kind::kExpired);

  // Approved poll: device_code -> exchange -> launcher eg1 token -> DELETE console session.
  int poll_step = 0;
  bool killed_console_session = false;
  Transport approved = [&](const steam::HttpRequest& req, const std::atomic<bool>&) {
    ++poll_step;
    if (poll_step == 1) {
      CHECK(BodyText(req).find("grant_type=device_code") != std::string::npos);
      return JsonResponse(
          200,
          R"({"access_token":"console_access","refresh_token":"console_refresh","account_id":"0123456789abcdef0123456789abcdef","displayName":"PlayerOne"})");
    }
    if (poll_step == 2) {
      CHECK(req.method == steam::HttpMethod::kGet);
      CHECK(req.url.find("/account/api/oauth/exchange") != std::string::npos);
      return JsonResponse(200, R"({"code":"00112233445566778899aabbccddeeff","expiresInSeconds":299})");
    }
    if (poll_step == 3) {
      const auto body = BodyText(req);
      CHECK(body.find("grant_type=exchange_code") != std::string::npos);
      CHECK(body.find("token_type=eg1") != std::string::npos);
      return JsonResponse(
          200,
          R"({"access_token":"eg1~launcher_access","expires_in":7200,"refresh_token":"eg1~launcher_refresh","refresh_expires":31536000,"account_id":"0123456789abcdef0123456789abcdef","displayName":"PlayerOne"})");
    }
    CHECK(req.method == steam::HttpMethod::kDelete);
    CHECK(req.url.find("/account/api/oauth/sessions/kill/console_access") != std::string::npos);
    killed_console_session = true;
    return JsonResponse(204, "");
  };
  auto signed_in = PollDeviceAuthorization(approved, cfg, "dev_secret_99", cancel);
  CHECK(signed_in.kind == DevicePollResult::Kind::kSignedIn && killed_console_session);
  CHECK(signed_in.tokens.account_id == "0123456789abcdef0123456789abcdef");
  CHECK(signed_in.tokens.display_name == "PlayerOne");
  CHECK(signed_in.tokens.refresh_token == "eg1~launcher_refresh");
  CHECK(signed_in.tokens.refresh_expires == 31536000u);
  signed_in.tokens.Wipe();
}

void TestRefreshAndExchange() {
  const auto cfg = ClientConfig::Default();
  std::atomic<bool> cancel{false};

  Transport net_err = [](const steam::HttpRequest&, const std::atomic<bool>&) { return NetworkFailure(); };
  CHECK(RefreshLauncherSession(net_err, cfg, "eg1~old", cancel).kind == TokenResult::Kind::kNetwork);

  Transport rate_limited = [](const steam::HttpRequest&, const std::atomic<bool>&) {
    return JsonResponse(429, R"({"errorCode":"rate_limited"})");
  };
  CHECK(RefreshLauncherSession(rate_limited, cfg, "eg1~old", cancel).kind == TokenResult::Kind::kNetwork);

  Transport rejected = [](const steam::HttpRequest&, const std::atomic<bool>&) {
    return JsonResponse(401, R"({"errorCode":"errors.com.epicgames.account.oauth.invalid_refresh_token"})");
  };
  CHECK(RefreshLauncherSession(rejected, cfg, "eg1~old", cancel).kind == TokenResult::Kind::kRejected);

  Transport refresh_ok = [](const steam::HttpRequest& req, const std::atomic<bool>&) {
    const auto body = BodyText(req);
    CHECK(body.find("grant_type=refresh_token") != std::string::npos);
    CHECK(body.find("token_type=eg1") != std::string::npos);
    return JsonResponse(
        200,
        R"({"access_token":"eg1~new_access","expires_in":7200,"refresh_token":"eg1~new_refresh","refresh_expires":31536000,"account_id":"0123456789abcdef0123456789abcdef","displayName":"PlayerOne"})");
  };
  auto refreshed = RefreshLauncherSession(refresh_ok, cfg, "eg1~old", cancel);
  CHECK(refreshed.kind == TokenResult::Kind::kOk);
  CHECK(refreshed.tokens.refresh_token == "eg1~new_refresh");

  Transport exchange_ok = [](const steam::HttpRequest&, const std::atomic<bool>&) {
    return JsonResponse(200, R"({"code":"abcdef0123456789abcdef0123456789","expiresInSeconds":299})");
  };
  auto ex = RequestExchangeCode(exchange_ok, cfg, "eg1~new_access", cancel);
  CHECK(ex.kind == ExchangeCodeResult::Kind::kOk && ex.code == "abcdef0123456789abcdef0123456789");
}

}  // namespace

int main() {
  TestClientConfigOverride();
  TestDeviceAuthorizationFlow();
  TestRefreshAndExchange();
  std::puts("epic_auth: ok");
  return 0;
}
