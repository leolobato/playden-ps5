// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/account_key.h"
#include "stores/epic.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <sys/stat.h>

using namespace playden;
using namespace playden::stores;

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

namespace {

constexpr char kAccountA[] = "0f8fad5bd9cb469fa16570867728950e";

steam::HttpResponse Json(long status, std::string_view body) {
  steam::HttpResponse r;
  r.error = steam::HttpError::kNone;
  r.status_code = status;
  r.body.assign(reinterpret_cast<const std::uint8_t*>(body.data()),
                reinterpret_cast<const std::uint8_t*>(body.data()) + body.size());
  return r;
}

std::vector<AccountEvent> WaitEvents(EpicAccount& account, std::size_t count) {
  std::vector<AccountEvent> out;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (out.size() < count && std::chrono::steady_clock::now() < deadline) {
    for (auto& e : account.PumpEvents(16)) out.push_back(std::move(e));
    if (out.size() < count) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(out.size() >= count);
  return out;
}

}  // namespace

int main(int argc, char** argv) {
  CHECK(argc == 2);
  const std::filesystem::path root = std::filesystem::path(argv[1]);
  std::filesystem::remove_all(root);
  std::filesystem::create_directories(root);

  std::atomic<std::int64_t> now_s{1000};
  std::vector<std::uint32_t> poll_waits;
  std::mutex mu;
  int mode = 0;  // 0: pending->network->signed-in, 1: corrective_action, 2: expired

  epic::Transport tx = [&](const steam::HttpRequest& req, const std::atomic<bool>&) {
    std::lock_guard<std::mutex> lk(mu);
    const std::string_view body(reinterpret_cast<const char*>(req.body.data()), req.body.size());
    if (body.find("grant_type=client_credentials") != std::string::npos) {
      return Json(200, R"({"access_token":"sw_tok","expires_in":3600})");
    }
    if (req.url.find("/oauth/deviceAuthorization") != std::string::npos) {
      return Json(
          200,
          R"({"user_code":"CODE7777","device_code":"SECRET_DEVICE_7777","verification_uri":"https://www.epicgames.com/activate","verification_uri_complete":"https://www.epicgames.com/activate?userCode=CODE7777","expires_in":120,"interval":5})");
    }
    if (body.find("grant_type=device_code") != std::string::npos) {
      if (mode == 2) {
        return Json(400, R"({"errorCode":"errors.com.epicgames.account.oauth.invalid_grant"})");
      }
      if (poll_waits.size() == 1 && mode == 0) {
        return Json(400, R"({"errorCode":"errors.com.epicgames.account.oauth.authorization_pending"})");
      }
      if (poll_waits.size() == 2 && mode == 0) {
        steam::HttpResponse net;
        net.error = steam::HttpError::kInitializationFailed;
        return net;
      }
      if (poll_waits.size() == 3 && mode == 0) {
        steam::HttpResponse net;
        net.error = steam::HttpError::kInitializationFailed;
        return net;
      }
      return Json(
          200,
          R"({"access_token":"con_tok","expires_in":3600,"refresh_token":"con_ref","account_id":"0f8fad5bd9cb469fa16570867728950e","displayName":"EpicPlayer"})");
    }
    if (req.url.find("/oauth/exchange") != std::string::npos) {
      return Json(200, R"({"code":"EX_CODE_99","expiresInSeconds":300})");
    }
    if (body.find("grant_type=exchange_code") != std::string::npos) {
      if (mode == 1) {
        return Json(
            400,
            R"({"errorCode":"errors.com.epicgames.account.corrective_action_required","continuationUrl":"https://www.epicgames.com/id/login/eula"})");
      }
      return Json(
          200,
          R"({"access_token":"lnch_tok","expires_in":7200,"refresh_token":"lnch_ref","refresh_expires":28800,"account_id":"0f8fad5bd9cb469fa16570867728950e","displayName":"EpicPlayer"})");
    }
    if (req.url.find("/oauth/sessions/kill/") != std::string::npos) {
      return Json(204, "");
    }
    return Json(500, "{}");
  };

  epic::SessionStore store({root.string(), true, {}});
  epic::Session::Options s_opts;
  s_opts.user_root = root.string();
  s_opts.now_seconds = [&] { return now_s.load(); };
  std::vector<std::string> session_log;
  s_opts.log = [&](const std::string& line) {
    std::lock_guard<std::mutex> lk(mu);
    session_log.push_back(line);
  };
  epic::Session session(store, tx, s_opts);

  EpicAccount::Options a_opts;
  a_opts.now_seconds = [&] { return now_s.load(); };
  a_opts.wait_poll = [&](std::uint32_t seconds, const std::atomic<bool>& cancel) {
    if (cancel.load()) return false;
    std::lock_guard<std::mutex> lk(mu);
    poll_waits.push_back(seconds);
    now_s.fetch_add(seconds);
    return true;
  };
  std::atomic<std::uint64_t> saved_account{0};
  a_opts.saved_account = [&] { return saved_account.load(); };
  EpicAccount account(session, store, a_opts);

  // 1. Challenge -> pending (5s) -> network (backoff 10s, then 20s) -> signed-in!
  const auto req1 = account.BeginSignIn();
  const auto evs1 = WaitEvents(account, 2);
  CHECK(evs1[0].kind == AccountEventKind::kChallenge && evs1[0].request_id == req1);
  CHECK(evs1[0].user_code == "CODE7777");
  CHECK(evs1[0].challenge_url == "https://www.epicgames.com/activate?userCode=CODE7777");
  // Secret device_code never appears in any AccountEvent field!
  CHECK(evs1[0].challenge_url.find("SECRET_DEVICE") == std::string::npos);
  CHECK(evs1[0].verification_uri.find("SECRET_DEVICE") == std::string::npos);
  CHECK(evs1[1].kind == AccountEventKind::kSignedIn && evs1[1].request_id == req1);
  CHECK(evs1[1].account_key == epic::AccountKey(kAccountA));
  {
    std::lock_guard<std::mutex> lk(mu);
    CHECK((poll_waits == std::vector<std::uint32_t>{5, 5, 10, 20}));
  }

  // 1b. A restore of the saved session names its account first, before Epic is asked, so its saved library can show
  // while Epic answers (#1440); never the account ID or name. Epic's answer follows with the same request.
  {
    const auto restore = account.RestoreSession();
    CHECK(restore != 0);
    const auto evs = WaitEvents(account, 2);
    CHECK(evs[0].kind == AccountEventKind::kRestoring && evs[0].request_id == restore);
    CHECK(evs[0].account_key == epic::AccountKey(kAccountA));
    CHECK(evs[0].user_id.empty() && evs[0].display_name.empty());
    // This transport answers the refresh with a 500: offline, with the same request.
    CHECK(evs[1].kind == AccountEventKind::kOffline && evs[1].request_id == restore);
    CHECK(evs[1].account_key == epic::AccountKey(kAccountA));
  }

  // 1c. The saved sign-in's mode was opened over FTP (#1460): set back to 0600, logged, and restored as usual.
  {
    const auto file = root / "epic" / "session";
    CHECK(::chmod(file.c_str(), 0777) == 0);
    const auto restore = account.RestoreSession();
    const auto evs = WaitEvents(account, 2);
    CHECK(evs[0].kind == AccountEventKind::kRestoring && evs[0].request_id == restore);
    CHECK(evs[1].kind == AccountEventKind::kOffline && evs[1].request_id == restore);
    struct stat info{};
    CHECK(::stat(file.c_str(), &info) == 0 && (info.st_mode & 07777) == 0600);
    std::lock_guard<std::mutex> lk(mu);
    bool healed = false;
    for (const auto& line : session_log) healed = healed || line.find("self-heal path=epic/session mode=0777 -> 0600") != std::string::npos;
    CHECK(healed);
  }

  // 2. Corrective-action prompt (updated terms).
  {
    std::lock_guard<std::mutex> lk(mu);
    poll_waits.clear();
    mode = 1;
  }
  const auto req2 = account.BeginSignIn();
  const auto evs2 = WaitEvents(account, 2);
  CHECK(evs2[0].kind == AccountEventKind::kChallenge && !evs2[0].corrective_action);
  CHECK(evs2[1].kind == AccountEventKind::kChallenge && evs2[1].corrective_action);
  CHECK(evs2[1].challenge_url == "https://www.epicgames.com/id/login/eula");

  // 3. Expired device code -> kFailure with code_expired = true.
  {
    std::lock_guard<std::mutex> lk(mu);
    poll_waits.clear();
    mode = 2;
  }
  const auto req3 = account.BeginSignIn();
  const auto evs3 = WaitEvents(account, 2);
  CHECK(evs3[1].kind == AccountEventKind::kFailure && evs3[1].code_expired);

  // 4. Explicit SignOut clears session and emits kSignedOut.
  account.SignOut();
  const auto evs4 = WaitEvents(account, 1);
  CHECK(evs4[0].kind == AccountEventKind::kSignedOut);
  CHECK(!session.signed_in());

  // 5. A saved sign-in that can't be read (a folder in its place): a restoring failure that says so and names the
  // account whose library was saved last, so its games stay listed (#1460).
  {
    std::filesystem::remove_all(root / "epic" / "session");
    std::filesystem::create_directories(root / "epic" / "session");
    saved_account = 4242;
    const auto restore = account.RestoreSession();
    const auto evs = WaitEvents(account, 1);
    CHECK(evs[0].kind == AccountEventKind::kFailure && evs[0].request_id == restore && evs[0].restoring);
    CHECK(evs[0].error == "Epic sign-in couldn't be read. Sign in again.");
    CHECK(evs[0].account_key == 4242);
    std::filesystem::remove_all(root / "epic" / "session");
  }

  account.Shutdown();
  std::filesystem::remove_all(root);
  std::puts("epic_account: ok");
  return 0;
}
