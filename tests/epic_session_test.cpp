// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/account_key.h"
#include "epic/session.h"
#include "epic/session_store.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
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

constexpr char kAccountA[] = "0f8fad5bd9cb469fa16570867728950e";
constexpr char kAccountB[] = "7c9e6679742540de944be07fc1f90ae7";

steam::HttpResponse Json(long status, std::string_view body) {
  steam::HttpResponse r;
  r.error = steam::HttpError::kNone;
  r.status_code = status;
  r.body.assign(reinterpret_cast<const std::uint8_t*>(body.data()),
                reinterpret_cast<const std::uint8_t*>(body.data()) + body.size());
  return r;
}

steam::HttpResponse NetworkDown() {
  steam::HttpResponse r;
  r.error = steam::HttpError::kInitializationFailed;
  return r;
}

std::string_view Body(const steam::HttpRequest& req) {
  return {reinterpret_cast<const char*>(req.body.data()), req.body.size()};
}

std::string TokenJson(std::string_view access, std::string_view refresh, std::string_view account,
                      std::string_view name, int expires_in = 7200) {
  return std::string("{\"access_token\":\"") + std::string(access) + "\",\"expires_in\":" +
         std::to_string(expires_in) + ",\"refresh_token\":\"" + std::string(refresh) +
         "\",\"refresh_expires\":28800,\"account_id\":\"" + std::string(account) + "\",\"displayName\":\"" +
         std::string(name) + "\"}";
}

}  // namespace

int main(int argc, char** argv) {
  CHECK(argc == 2);
  const std::filesystem::path root = std::filesystem::path(argv[1]);
  std::filesystem::remove_all(root);
  std::filesystem::create_directories(root);

  std::int64_t mono_now = 1000;
  std::int64_t unix_now = 1'700'000'000;
  std::vector<std::string> logs;
  std::mutex log_mu;
  const auto log_fn = [&](const std::string& line) {
    std::lock_guard<std::mutex> lk(log_mu);
    logs.push_back(line);
  };

  const std::atomic<bool> no_cancel{false};

  // 1. Restore with nothing saved -> kNone.
  {
    SessionStore store({root.string(), true, {}});
    Session::Options opts;
    opts.user_root = root.string();
    opts.now_seconds = [&] { return mono_now; };
    opts.unix_seconds = [&] { return unix_now; };
    opts.log = log_fn;
    Session session(store, [](const steam::HttpRequest&, const std::atomic<bool>&) { return NetworkDown(); }, opts);
    // Not settled before the first restore: a wait times out, and a canceled wait returns at once.
    CHECK(!session.WaitSettled(no_cancel, std::chrono::milliseconds(30)));
    const std::atomic<bool> canceled{true};
    CHECK(!session.WaitSettled(canceled, std::chrono::seconds(10)));
    // A wait started before the restore ends when it does, whatever it found (here: nothing saved).
    std::atomic<bool> waited{false};
    std::thread waiter([&] { waited = session.WaitSettled(no_cancel, std::chrono::seconds(10)); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const auto out = session.Restore(no_cancel);
    waiter.join();
    CHECK(waited.load());
    CHECK(out.kind == RestoreOutcome::Kind::kNone && !session.signed_in());
    CHECK(session.WaitSettled(no_cancel, std::chrono::milliseconds(0)));
  }
  // A sign-out settles a session nothing restored.
  {
    SessionStore store({root.string(), true, {}});
    Session session(store, [](const steam::HttpRequest&, const std::atomic<bool>&) { return NetworkDown(); });
    CHECK(!session.WaitSettled(no_cancel, std::chrono::milliseconds(0)));
    (void)session.SignOut();
    CHECK(session.WaitSettled(no_cancel, std::chrono::milliseconds(0)));
  }

  // 2. Device sign-in + remote client-config override cached at 0600 + late canceled poll dropped & killed.
  {
    int killed_sessions = 0;
    int poll_step = 0;
    SessionStore store({root.string(), true, {}});
    Session::Options opts;
    opts.user_root = root.string();
    opts.fetch_remote_config = true;
    opts.now_seconds = [&] { return mono_now; };
    opts.unix_seconds = [&] { return unix_now; };
    opts.log = log_fn;

    Transport tx = [&](const steam::HttpRequest& req, const std::atomic<bool>&) {
      const auto body = Body(req);
      if (req.url == kRemoteConfigUrl) {
        return Json(200, R"({"format":1,"egl_version":"16.0.0-custom+++Portal+Release-Live"})");
      }
      if (req.url.find("/oauth/token") != std::string::npos && body.find("client_credentials") != std::string::npos) {
        return Json(200, R"({"access_token":"switch_client_tok","expires_in":3600})");
      }
      if (req.url.find("/oauth/deviceAuthorization") != std::string::npos) {
        return Json(200,
                    R"({"user_code":"USER9999","device_code":"SECRET_DEV_CODE","verification_uri":"https://www.epicgames.com/activate","verification_uri_complete":"https://www.epicgames.com/activate?userCode=USER9999","expires_in":600,"interval":5})");
      }
      if (req.url.find("grant_type=device_code") != std::string::npos ||
          body.find("grant_type=device_code") != std::string::npos) {
        ++poll_step;
        if (poll_step == 1) {
          return Json(400, R"({"errorCode":"errors.com.epicgames.account.oauth.authorization_pending"})");
        }
        return Json(200, TokenJson("console_tok", "console_ref", kAccountA, "PlayerA"));
      }
      if (req.url.find("/oauth/exchange") != std::string::npos) {
        return Json(200, R"({"code":"EXCHANGE_SECRET_1","expiresInSeconds":300})");
      }
      if (body.find("grant_type=exchange_code") != std::string::npos) {
        const bool second = poll_step > 2;
        return Json(200, second ? TokenJson("acc_b", "ref_b_secret", kAccountB, "PlayerB")
                                : TokenJson("acc_a_1", "ref_a_1_secret", kAccountA, "PlayerA"));
      }
      if (req.url.find("/oauth/sessions/kill/") != std::string::npos) {
        if (req.url.find("acc_b") != std::string::npos) ++killed_sessions;
        return Json(204, "");
      }
      return NetworkDown();
    };

    Session session(store, tx, opts);
    const auto epoch1 = session.BeginSignIn();
    auto dev = session.StartDeviceSignIn(epoch1, no_cancel);
    CHECK(dev.kind == DeviceStartOutcome::Kind::kOk && dev.authorization.user_code == "USER9999");
    CHECK(session.config().egl_version == "16.0.0-custom+++Portal+Release-Live");

    // Verify cached client-config is 0600 on disk.
    struct stat st{};
    CHECK(::stat((root / "epic" / "client-config").c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);

    CHECK(session.PollDeviceSignIn(dev.authorization.device_code, epoch1, no_cancel).kind ==
          DevicePollOutcome::Kind::kPending);
    const auto signed_in = session.PollDeviceSignIn(dev.authorization.device_code, epoch1, no_cancel);
    CHECK(signed_in.kind == DevicePollOutcome::Kind::kSignedIn && session.signed_in());
    CHECK(session.identity().account_key == AccountKey(kAccountA));

    // Start a second sign-in, cancel it (EndSignIn), then simulate late approval: must drop & kill orphan session,
    // leaving PlayerA intact!
    const auto epoch2 = session.BeginSignIn();
    session.EndSignIn(epoch2);
    poll_step = 3;
    const auto stale = session.PollDeviceSignIn("LATE_DEV_CODE", epoch2, no_cancel);
    CHECK(stale.kind == DevicePollOutcome::Kind::kStale);
    CHECK(session.identity().account_key == AccountKey(kAccountA));
    CHECK(session.identity().display_name == "PlayerA");
  }

  // 3. Restart restore (offline then online), two refreshes back to back, and external cold-title token rotation!
  {
    int refresh_calls = 0;
    std::string expected_refresh = "ref_a_1_secret";
    bool offline = true;

    SessionStore store({root.string(), true, {}});
    Session::Options opts;
    opts.user_root = root.string();
    opts.now_seconds = [&] { return mono_now; };
    opts.unix_seconds = [&] { return unix_now; };
    opts.log = log_fn;

    Transport tx = [&](const steam::HttpRequest& req, const std::atomic<bool>&) {
      if (offline) return NetworkDown();
      const auto body = Body(req);
      if (body.find("grant_type=refresh_token") != std::string::npos) {
        ++refresh_calls;
        if (body.find(expected_refresh) == std::string::npos) {
          return Json(400, R"({"errorCode":"errors.com.epicgames.account.oauth.invalid_refresh"})");
        }
        const std::string next_ref = "ref_rot_" + std::to_string(refresh_calls);
        expected_refresh = next_ref;
        return Json(200, TokenJson("acc_rot_" + std::to_string(refresh_calls), next_ref, kAccountA, "PlayerA", 7200));
      }
      return NetworkDown();
    };

    Session session(store, tx, opts);
    const auto off = session.Restore(no_cancel);
    CHECK(off.kind == RestoreOutcome::Kind::kOffline && session.signed_in());

    offline = false;
    // First Token() refreshes; immediate second Token() reuses cached access token without refreshing again.
    auto t1 = session.Token(no_cancel);
    CHECK(t1.status == AccessToken::Status::kOk && refresh_calls == 1);
    auto t2 = session.Token(no_cancel);
    CHECK(t2.status == AccessToken::Status::kOk && refresh_calls == 1 && t2.token == t1.token);

    // Advance clock near expiry -> second refresh runs back-to-back cleanly.
    mono_now += 7000;
    auto t3 = session.Token(no_cancel);
    CHECK(t3.status == AccessToken::Status::kOk && refresh_calls == 2);

    // Simulate epic-launch.exe rotating <user_root>/epic/session while Playden was suspended.
    {
      SessionStore external({root.string(), true, {}});
      auto disk = external.Load();
      CHECK(disk.status == LoadStatus::kOk);
      disk.session.refresh_token = "ref_from_cold_title";
      disk.session.generation += 1;
      CHECK(external.Save(disk.session).ok);
      expected_refresh = "ref_from_cold_title";
    }
    session.InvalidateAccessToken(t3.generation, t3.token);
    auto t4 = session.Token(no_cancel);
    CHECK(t4.status == AccessToken::Status::kOk && refresh_calls == 3);

    // Rejected refresh clears the session and fires the revoked listener once.
    expected_refresh = "revoked_on_server";
    std::uint64_t revoked_gen = 0;
    session.SetRevokedListener([&](std::uint64_t g) { revoked_gen = g; });
    session.InvalidateAccessToken(t4.generation, t4.token);
    auto t5 = session.Token(no_cancel);
    CHECK(t5.status == AccessToken::Status::kRevoked && !session.signed_in());
    CHECK(revoked_gen == t4.generation);
    CHECK(store.Load().status == LoadStatus::kNone);
  }

  // Verify no secret, account ID, display name or code ever entered epic.log.
  for (const auto& line : logs) {
    CHECK(line.find("SECRET") == std::string::npos);
    CHECK(line.find("ref_") == std::string::npos);
    CHECK(line.find("acc_") == std::string::npos);
    CHECK(line.find("PlayerA") == std::string::npos);
    CHECK(line.find(kAccountA) == std::string::npos);
    CHECK(line.find("USER9999") == std::string::npos);
  }

  std::filesystem::remove_all(root);
  std::puts("epic_session: ok");
  return 0;
}
