// SPDX-License-Identifier: GPL-3.0-or-later
// The EA store account over a stub runtime host and a stub tokeninfo: signed out; signed in, named by a hash of the
// EA user ID and saved with the sign-in's time; offline with the saved key; a refused token renewed once, then
// expired; another sign-in than the restored one; sign-out; the token handed to the library. Synthetic tokens, IDs and
// names only.
#include "ea/account_key.h"
#include "stores/ea.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace playden;
using playden::stores::AccountEvent;
using playden::stores::AccountEventKind;
using playden::stores::EaAccessToken;
using playden::stores::EaAccount;
using playden::stores::EaSavedKey;
using playden::stores::EaSignIn;

namespace {

int g_failures = 0;
#define CHECK(x)                                                                    \
  do {                                                                              \
    if (!(x)) {                                                                     \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);    \
      ++g_failures;                                                                 \
    }                                                                               \
  } while (0)

constexpr char kUserId[] = "1000000000001";
constexpr std::uint64_t kSignedInAt = 1760000000;

struct Stub {
  std::mutex mutex;
  // The runtime host.
  EaSignIn::Status status = EaSignIn::Status::kOk;
  EaSignIn::Status renewed_status = EaSignIn::Status::kOk;
  std::uint64_t obtained_at = kSignedInAt;
  int generation = 1;
  int renewals = 0;
  int sign_outs = 0;
  // EA's tokeninfo.
  int refuse = 0;  // answer this many calls 401
  bool down = false;
  int calls = 0;
  std::string user_id = kUserId;
  std::vector<std::string> tokens_sent;
  // The saved key.
  std::optional<EaSavedKey> saved;
  int saves = 0;
  std::uint64_t last_library = 0;
  std::vector<std::string> log;

  EaAccount::Options Options() {
    EaAccount::Options options;
    options.sign_in = [this](bool renew, const std::atomic<bool>&) {
      std::lock_guard<std::mutex> lock(mutex);
      EaSignIn sign_in;
      if (renew) {
        ++renewals;
        ++generation;
      }
      sign_in.status = renew ? renewed_status : status;
      sign_in.obtained_at = obtained_at;
      sign_in.display = "Synthetic Pilot";
      if (sign_in.status == EaSignIn::Status::kOk) sign_in.token = "synthetic-token-" + std::to_string(generation);
      return sign_in;
    };
    options.transport = [this](const steam::HttpRequest& request, const std::atomic<bool>&) {
      std::lock_guard<std::mutex> lock(mutex);
      ++calls;
      for (const auto& [name, value] : request.headers)
        if (name == "access_token") tokens_sent.push_back(value);
      steam::HttpResponse response;
      if (down) {
        response.error = steam::HttpError::kConnectionFailed;
        return response;
      }
      if (refuse > 0) {
        --refuse;
        response.status_code = 401;
        return response;
      }
      response.status_code = 200;
      const std::string body = R"({"user_id":")" + user_id + R"(","expires_in":259200})";
      response.body.assign(body.begin(), body.end());
      return response;
    };
    options.sign_out = [this] {
      std::lock_guard<std::mutex> lock(mutex);
      ++sign_outs;
    };
    options.load_key = [this] {
      std::lock_guard<std::mutex> lock(mutex);
      return saved;
    };
    options.save_key = [this](const EaSavedKey& key) {
      std::lock_guard<std::mutex> lock(mutex);
      ++saves;
      if (key.key == 0) saved.reset();
      else saved = key;
    };
    options.saved_account = [this] {
      std::lock_guard<std::mutex> lock(mutex);
      return last_library;
    };
    options.log = [this](const std::string& line) {
      std::lock_guard<std::mutex> lock(mutex);
      log.push_back(line);
    };
    return options;
  }

  bool Logged(const std::string& text) {
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto& line : log)
      if (line.find(text) != std::string::npos) return true;
    return false;
  }
};

// The events up to the request's answer (anything but kRestoring).
std::vector<AccountEvent> Await(EaAccount& account, std::uint64_t request) {
  std::vector<AccountEvent> events;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (std::chrono::steady_clock::now() < deadline) {
    for (auto& event : account.PumpEvents(16)) {
      const bool last = event.request_id == request && event.kind != AccountEventKind::kRestoring;
      events.push_back(std::move(event));
      if (last) return events;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  std::fprintf(stderr, "timed out waiting for request %llu\n", static_cast<unsigned long long>(request));
  ++g_failures;
  return events;
}

const AccountEvent* Answer(const std::vector<AccountEvent>& events) { return events.empty() ? nullptr : &events.back(); }

void NoSecretsLogged(Stub& stub) {
  CHECK(!stub.Logged("synthetic-token") && !stub.Logged(kUserId) && !stub.Logged("Synthetic Pilot"));
}

void SignedOut() {
  Stub stub;
  stub.status = EaSignIn::Status::kSignedOut;
  EaAccount account(stub.Options());
  const auto events = Await(account, account.RestoreSession());
  const auto* answer = Answer(events);
  CHECK(events.size() == 1 && answer && answer->kind == AccountEventKind::kSignedOut && answer->account_key == 0);
  CHECK(stub.calls == 0);
  const std::atomic<bool> cancel{false};
  CHECK(account.Token(false, cancel).status == EaAccessToken::Status::kSignedOut);
}

void SignsInAndHandsTheTokenToTheLibrary() {
  Stub stub;
  EaAccount account(stub.Options());
  const auto events = Await(account, account.RestoreSession());
  const auto* answer = Answer(events);
  const auto key = ea::AccountKey(kUserId);
  // Nothing saved yet: no kRestoring first.
  CHECK(events.size() == 1 && answer && answer->kind == AccountEventKind::kSignedIn && answer->account_key == key &&
        answer->display_name == "Synthetic Pilot" && answer->user_id.empty());
  CHECK(stub.saved && stub.saved->key == key && stub.saved->obtained_at == kSignedInAt);
  CHECK(stub.tokens_sent == std::vector<std::string>{"synthetic-token-1"});
  CHECK(stub.Logged("ea account restore request=1 result=signed_in"));

  const std::atomic<bool> cancel{false};
  auto token = account.Token(false, cancel);
  CHECK(token.status == EaAccessToken::Status::kOk && token.token == "synthetic-token-1" && token.account == key);
  token = account.Token(true, cancel);
  CHECK(token.status == EaAccessToken::Status::kOk && token.token == "synthetic-token-2" && stub.renewals == 1);
  // A renewal that doesn't reach EA reads as the network; an expired one as expired.
  stub.renewed_status = EaSignIn::Status::kFailed;
  CHECK(account.Token(true, cancel).status == EaAccessToken::Status::kNetwork);
  stub.renewed_status = EaSignIn::Status::kExpired;
  CHECK(account.Token(true, cancel).status == EaAccessToken::Status::kExpired);
  // The player signed in again meanwhile: not this restore's account until it is restored again.
  stub.obtained_at = kSignedInAt + 100;
  token = account.Token(false, cancel);
  CHECK(token.status == EaAccessToken::Status::kOk && token.account == 0);
  const std::atomic<bool> canceled{true};
  CHECK(account.Token(false, canceled).status == EaAccessToken::Status::kCanceled);
  NoSecretsLogged(stub);
}

void OfflineWithTheSavedKey() {
  Stub stub;
  const auto key = ea::AccountKey(kUserId);
  stub.saved = EaSavedKey{kSignedInAt, key};
  stub.down = true;
  EaAccount account(stub.Options());
  const auto request = account.RestoreSession();
  const auto events = Await(account, request);
  CHECK(events.size() == 2 && events[0].kind == AccountEventKind::kRestoring && events[0].account_key == key);
  const auto* answer = Answer(events);
  CHECK(answer && answer->kind == AccountEventKind::kOffline && answer->account_key == key);
  CHECK(stub.Logged("result=tokeninfo_network"));
  // The library reads it as the saved account's.
  const std::atomic<bool> cancel{false};
  CHECK(account.Token(false, cancel).account == key);
  // EA answers again: Reconnect signs in, nothing new to save.
  stub.down = false;
  const auto again = Await(account, account.Reconnect());
  CHECK(Answer(again) && Answer(again)->kind == AccountEventKind::kSignedIn && Answer(again)->account_key == key);
  CHECK(stub.saves == 0);

  // Another sign-in, offline: its key is unknown, so the restore fails and the last library's account stays listed.
  Stub other;
  other.saved = EaSavedKey{kSignedInAt - 1, key};
  other.down = true;
  other.last_library = key;
  EaAccount second(other.Options());
  const auto failed = Await(second, second.RestoreSession());
  const auto* failure = Answer(failed);
  CHECK(failure && failure->kind == AccountEventKind::kFailure && failure->restoring && failure->account_key == key &&
        !failure->error.empty());
  CHECK(second.Token(false, cancel).account == 0);
}

void RefusedTokenIsRenewedOnceThenExpired() {
  {
    Stub stub;
    stub.refuse = 1;
    EaAccount account(stub.Options());
    const auto events = Await(account, account.RestoreSession());
    CHECK(Answer(events) && Answer(events)->kind == AccountEventKind::kSignedIn);
    CHECK(stub.renewals == 1 && stub.tokens_sent.size() == 2 && stub.tokens_sent[1] == "synthetic-token-2");
    CHECK(stub.Logged("result=signed_in renewed=1"));
  }
  {
    Stub stub;
    const auto key = ea::AccountKey(kUserId);
    stub.saved = EaSavedKey{kSignedInAt, key};
    stub.refuse = 2;
    EaAccount account(stub.Options());
    const auto events = Await(account, account.RestoreSession());
    const auto* answer = Answer(events);
    // Expired, naming the saved account so its library stays listed.
    CHECK(answer && answer->kind == AccountEventKind::kExpired && answer->account_key == key && !answer->error.empty());
    CHECK(stub.renewals == 1);
    const std::atomic<bool> cancel{false};
    CHECK(account.Token(false, cancel).account == 0);
  }
  {
    // The runtime host finds the account expired.
    Stub stub;
    stub.status = EaSignIn::Status::kExpired;
    EaAccount account(stub.Options());
    const auto events = Await(account, account.RestoreSession());
    CHECK(Answer(events) && Answer(events)->kind == AccountEventKind::kExpired && Answer(events)->account_key == 0);
    CHECK(stub.calls == 0);
  }
  {
    // The token refused, and the renewal doesn't reach EA: offline with the saved key.
    Stub stub;
    const auto key = ea::AccountKey(kUserId);
    stub.saved = EaSavedKey{kSignedInAt, key};
    stub.refuse = 1;
    stub.renewed_status = EaSignIn::Status::kFailed;
    EaAccount account(stub.Options());
    const auto events = Await(account, account.RestoreSession());
    CHECK(Answer(events) && Answer(events)->kind == AccountEventKind::kOffline && Answer(events)->account_key == key);
  }
}

void SignOut() {
  Stub stub;
  EaAccount account(stub.Options());
  CHECK(Answer(Await(account, account.RestoreSession()))->kind == AccountEventKind::kSignedIn);
  account.SignOut();
  const auto events = Await(account, 0);
  CHECK(Answer(events) && Answer(events)->kind == AccountEventKind::kSignedOut);
  CHECK(stub.sign_outs == 1 && !stub.saved);
  stub.status = EaSignIn::Status::kSignedOut;
  const std::atomic<bool> cancel{false};
  CHECK(account.Token(false, cancel).status == EaAccessToken::Status::kSignedOut);
  account.Shutdown();
  account.Shutdown();
  CHECK(account.RestoreSession() == 0);
  NoSecretsLogged(stub);
}

// Signed out under Publishers already: the store forgets the key and answers signed out, and leaves the publisher
// account alone (a new sign-in may have come since).
void ForgetSignIn() {
  Stub stub;
  EaAccount account(stub.Options());
  CHECK(Answer(Await(account, account.RestoreSession()))->kind == AccountEventKind::kSignedIn);
  CHECK(stub.saved);
  account.ForgetSignIn();
  const auto events = Await(account, 0);
  CHECK(Answer(events) && Answer(events)->kind == AccountEventKind::kSignedOut);
  CHECK(stub.sign_outs == 0 && !stub.saved);
  CHECK(stub.Logged("sign-out publisher=elsewhere"));
}

}  // namespace

int main() {
  SignedOut();
  SignsInAndHandsTheTokenToTheLibrary();
  OfflineWithTheSavedKey();
  RefusedTokenIsRenewedOnceThenExpired();
  SignOut();
  ForgetSignIn();
  if (g_failures) {
    std::fprintf(stderr, "ea_account: %d failure(s)\n", g_failures);
    return 1;
  }
  std::puts("ea_account: ok");
  return 0;
}
