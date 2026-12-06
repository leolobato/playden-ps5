// SPDX-License-Identifier: GPL-3.0-or-later
#include "stores/epic.h"

#include "platform/secret.h"

#include <algorithm>
#include <cstdio>
#include <utility>

namespace playden::stores {
namespace {

constexpr std::size_t kMaxEvents = 64;
constexpr std::uint32_t kMaxBackoffSeconds = 30;
constexpr char kExpiredMessage[] = "Epic sign-in expired. Sign in again.";
constexpr char kTermsExpiredMessage[] = "Epic needs you to accept updated terms. Sign in again.";
constexpr char kRestoreFailedMessage[] = "Epic sign-in couldn't be read. Sign in again.";
constexpr char kSignOutFailedMessage[] = "Sign-out failed. Try again.";
constexpr char kDeviceStartFailedMessage[] = "Playden couldn't reach Epic. Check the connection and try again.";
constexpr char kDeviceCodeExpiredMessage[] = "The sign-in code expired. Choose New code for another one.";
constexpr char kDefaultTermsUrl[] = "https://www.epicgames.com/id/login";

const char* RestoreName(epic::RestoreOutcome::Kind kind) {
  switch (kind) {
    case epic::RestoreOutcome::Kind::kNone: return "signed-out";
    case epic::RestoreOutcome::Kind::kStorage: return "failure";
    case epic::RestoreOutcome::Kind::kSignedIn: return "signed-in";
    case epic::RestoreOutcome::Kind::kExpired: return "expired";
    case epic::RestoreOutcome::Kind::kOffline: return "offline";
    case epic::RestoreOutcome::Kind::kCanceled: return "canceled";
  }
  return "unknown";
}

std::string RequestLine(const char* step, std::uint64_t request, const char* result) {
  char line[96];
  std::snprintf(line, sizeof line, "%s request=%llu result=%s", step, static_cast<unsigned long long>(request),
                result);
  return line;
}

}  // namespace

EpicAccount::EpicAccount(epic::Session& session, epic::SessionStore& store)
    : EpicAccount(session, store, Options{}) {}

EpicAccount::EpicAccount(epic::Session& session, epic::SessionStore& store, Options options)
    : session_(session),
      store_(store),
      log_(std::move(options.log)),
      now_(std::move(options.now_seconds)),
      wait_poll_(std::move(options.wait_poll)),
      saved_account_(std::move(options.saved_account)) {
  if (!now_) {
    now_ = [] {
      return static_cast<std::int64_t>(
          std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch())
              .count());
    };
  }
  session_.SetRevokedListener([this](std::uint64_t generation) { Revoked(generation); });
  worker_ = std::thread([this] { Run(); });
}

EpicAccount::~EpicAccount() { Shutdown(); }

void EpicAccount::Log(const std::string& line) const {
  if (log_) log_(line);
}

void EpicAccount::Shutdown() {
  session_.SetRevokedListener({});
  {
    std::unique_lock<std::mutex> lock(mutex_);
    if (stopping_ && !worker_.joinable()) return;
    stopping_ = true;
    if (restore_cancel_) restore_cancel_->store(true);
    if (sign_in_cancel_) sign_in_cancel_->store(true);
    if (running_cancel_) running_cancel_->store(true);
    if (sign_in_epoch_ != 0) {
      session_.EndSignIn(sign_in_epoch_);
      sign_in_epoch_ = 0;
    }
    std::deque<Job> kept;
    for (auto& job : pending_) {
      if (job.operation == Operation::kSignOut || job.operation == Operation::kPersist) kept.push_back(std::move(job));
    }
    pending_.swap(kept);
    wake_.notify_all();
  }
  if (worker_.joinable()) worker_.join();
}

std::uint64_t EpicAccount::RestoreSession() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (stopping_) return 0;
  if (restore_cancel_) restore_cancel_->store(true);
  restore_cancel_ = std::make_shared<std::atomic<bool>>(false);
  Job job;
  job.operation = Operation::kRestore;
  job.request = restore_request_ = ++next_request_;
  job.cancel = restore_cancel_;
  pending_.push_back(std::move(job));
  wake_.notify_all();
  return restore_request_;
}

std::uint64_t EpicAccount::Reconnect() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (stopping_) return 0;
  if (restore_cancel_) restore_cancel_->store(true);
  restore_cancel_ = std::make_shared<std::atomic<bool>>(false);
  Job job;
  job.operation = Operation::kReconnect;
  job.request = restore_request_ = ++next_request_;
  job.cancel = restore_cancel_;
  pending_.push_back(std::move(job));
  wake_.notify_all();
  return restore_request_;
}

std::uint64_t EpicAccount::BeginSignIn() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (stopping_) return 0;
  if (sign_in_cancel_) sign_in_cancel_->store(true);
  pending_.erase(std::remove_if(pending_.begin(), pending_.end(),
                                [](const Job& job) { return job.operation == Operation::kDeviceSignIn; }),
                 pending_.end());
  sign_in_cancel_ = std::make_shared<std::atomic<bool>>(false);
  sign_in_epoch_ = session_.BeginSignIn();
  sign_in_request_ = ++next_request_;
  Job job;
  job.operation = Operation::kDeviceSignIn;
  job.request = sign_in_request_;
  job.epoch = sign_in_epoch_;
  job.cancel = sign_in_cancel_;
  pending_.push_back(std::move(job));
  wake_.notify_all();
  return sign_in_request_;
}

void EpicAccount::Cancel(std::uint64_t request) {
  if (request == 0) return;
  std::lock_guard<std::mutex> lock(mutex_);
  if (request == sign_in_request_) {
    if (sign_in_cancel_) sign_in_cancel_->store(true);
    session_.EndSignIn(sign_in_epoch_);
    sign_in_request_ = 0;
    sign_in_epoch_ = 0;
    wake_.notify_all();
  }
  if (request == restore_request_) {
    if (restore_cancel_) restore_cancel_->store(true);
    restore_request_ = 0;
    wake_.notify_all();
  }
}

void EpicAccount::SignOut() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (stopping_) return;
  if (restore_cancel_) restore_cancel_->store(true);
  restore_request_ = 0;
  if (sign_in_cancel_) sign_in_cancel_->store(true);
  if (sign_in_epoch_ != 0) session_.EndSignIn(sign_in_epoch_);
  sign_in_request_ = 0;
  sign_in_epoch_ = 0;
  Job job;
  job.operation = Operation::kSignOut;
  pending_.push_back(std::move(job));
  wake_.notify_all();
}

std::vector<AccountEvent> EpicAccount::PumpEvents(std::size_t max_events) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<AccountEvent> result;
  while (!events_.empty() && result.size() < max_events) {
    result.push_back(std::move(events_.front()));
    events_.pop_front();
  }
  return result;
}

void EpicAccount::SetPersist(bool persist, std::function<void(const epic::SaveResult&)> done) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (stopping_) return;
  Job job;
  job.operation = Operation::kPersist;
  job.persist = persist;
  job.persisted = std::move(done);
  pending_.push_back(std::move(job));
  wake_.notify_all();
}

bool EpicAccount::WaitBeforePoll(std::uint32_t seconds, const std::atomic<bool>& cancel) {
  if (wait_poll_) return wait_poll_(seconds, cancel);
  std::unique_lock<std::mutex> lock(mutex_);
  wake_.wait_for(lock, std::chrono::seconds(seconds), [this, &cancel] { return stopping_ || cancel.load(); });
  return !stopping_ && !cancel.load();
}

void EpicAccount::Run() {
  for (;;) {
    Job job;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      wake_.wait(lock, [this] { return stopping_ || !pending_.empty(); });
      if (pending_.empty()) return;
      job = std::move(pending_.front());
      pending_.pop_front();
      if (stopping_ && job.operation != Operation::kSignOut && job.operation != Operation::kPersist) continue;
      running_cancel_ = job.cancel;
    }
    switch (job.operation) {
      case Operation::kRestore: Restore(job); break;
      case Operation::kReconnect: ReconnectNow(job); break;
      case Operation::kDeviceSignIn: RunDeviceSignIn(job); break;
      case Operation::kSignOut: SignOutNow(); break;
      case Operation::kPersist: {
        const auto saved = store_.SetPersist(job.persist);
        if (job.persisted) job.persisted(saved);
        break;
      }
    }
    std::lock_guard<std::mutex> lock(mutex_);
    running_cancel_.reset();
  }
}

AccountEvent EpicAccount::Signed(AccountEventKind kind, std::uint64_t request, const epic::Identity& identity) const {
  AccountEvent event;
  event.store = Store::kEpic;
  event.kind = kind;
  event.request_id = request;
  event.generation = identity.generation;
  event.account_key = identity.account_key;
  event.display_name = identity.display_name;
  event.user_id = identity.account_id;
  return event;
}

void EpicAccount::Emit(AccountEvent event) {
  events_.push_back(std::move(event));
  while (events_.size() > kMaxEvents) {
    platform::ZeroizeSecret(events_.front().user_id);
    events_.pop_front();
  }
}

void EpicAccount::Restore(const Job& job) {
  // The saved account first: its saved library shows while the store is asked (#1440).
  const auto outcome = session_.Restore(*job.cancel, [&](std::uint64_t key) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (job.cancel->load() || job.request != restore_request_) return;
    AccountEvent event;
    event.store = Store::kEpic;
    event.kind = AccountEventKind::kRestoring;
    event.request_id = job.request;
    event.account_key = key;
    Emit(std::move(event));
  });
  // The saved sign-in couldn't be read: the account whose library was saved last keeps its games listed, as after an
  // expiry. Looked up here, off the lock (it lists the library folder).
  const std::uint64_t saved_account =
      outcome.kind == epic::RestoreOutcome::Kind::kStorage && saved_account_ ? saved_account_() : 0;
  std::string line;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (outcome.kind == epic::RestoreOutcome::Kind::kCanceled || job.cancel->load() ||
        job.request != restore_request_) {
      Log(RequestLine("restore", job.request, "canceled"));
      return;
    }
    restore_request_ = 0;
    AccountEvent event;
    event.store = Store::kEpic;
    event.request_id = job.request;
    event.generation = outcome.generation;
    switch (outcome.kind) {
      case epic::RestoreOutcome::Kind::kSignedIn:
      case epic::RestoreOutcome::Kind::kOffline: {
        const auto identity = session_.identity();
        const bool offline = outcome.kind == epic::RestoreOutcome::Kind::kOffline;
        if (identity.account_key == 0 || identity.generation != outcome.generation) {
          event.kind = AccountEventKind::kExpired;
          event.generation = identity.generation;
          event.error = kExpiredMessage;
          line = RequestLine("restore", job.request, "expired");
          break;
        }
        event = Signed(offline ? AccountEventKind::kOffline : AccountEventKind::kSignedIn, job.request, identity);
        signed_in_generation_ = identity.generation;
        line = RequestLine("restore", job.request, RestoreName(outcome.kind));
        break;
      }
      case epic::RestoreOutcome::Kind::kNone:
        event.kind = AccountEventKind::kSignedOut;
        line = RequestLine("restore", job.request, RestoreName(outcome.kind));
        break;
      case epic::RestoreOutcome::Kind::kExpired:
        event.kind = AccountEventKind::kExpired;
        event.account_key = outcome.account_key;
        event.corrective_action = outcome.corrective_action;
        event.error = outcome.corrective_action ? kTermsExpiredMessage : kExpiredMessage;
        line = RequestLine("restore", job.request, RestoreName(outcome.kind));
        break;
      case epic::RestoreOutcome::Kind::kStorage:
        event.kind = AccountEventKind::kFailure;
        event.restoring = true;
        event.storage_full = outcome.storage_full;
        event.error = kRestoreFailedMessage;
        event.account_key = saved_account;
        line = RequestLine("restore", job.request, RestoreName(outcome.kind));
        break;
      case epic::RestoreOutcome::Kind::kCanceled: return;
    }
    Emit(std::move(event));
  }
  Log(line);
}

void EpicAccount::ReconnectNow(const Job& job) {
  auto token = session_.Token(*job.cancel);
  const auto status = token.status;
  const auto generation = token.generation;
  token.Wipe();
  std::string line;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (status == epic::AccessToken::Status::kCanceled || job.cancel->load() || job.request != restore_request_) {
      Log(RequestLine("reconnect", job.request, "canceled"));
      return;
    }
    restore_request_ = 0;
    const auto identity = session_.identity();
    const bool usable = (status == epic::AccessToken::Status::kOk || status == epic::AccessToken::Status::kNetwork) &&
                        identity.account_key != 0 && identity.generation == generation;
    AccountEvent event;
    if (usable) {
      const bool online = status == epic::AccessToken::Status::kOk;
      event = Signed(online ? AccountEventKind::kSignedIn : AccountEventKind::kOffline, job.request, identity);
      signed_in_generation_ = identity.generation;
      line = RequestLine("reconnect", job.request, online ? "signed-in" : "offline");
    } else {
      event.store = Store::kEpic;
      event.kind = AccountEventKind::kExpired;
      event.request_id = job.request;
      event.generation = identity.generation;
      event.error = kExpiredMessage;
      line = RequestLine("reconnect", job.request, "expired");
    }
    Emit(std::move(event));
  }
  Log(line);
}

void EpicAccount::RunDeviceSignIn(const Job& job) {
  auto started = session_.StartDeviceSignIn(job.epoch, *job.cancel);
  if (started.kind == epic::DeviceStartOutcome::Kind::kStale || job.cancel->load()) {
    started.authorization.Wipe();
    Log(RequestLine("sign-in", job.request, "canceled"));
    return;
  }
  if (started.kind != epic::DeviceStartOutcome::Kind::kOk) {
    started.authorization.Wipe();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (job.request != sign_in_request_ || job.cancel->load()) return;
      session_.EndSignIn(job.epoch);
      sign_in_request_ = 0;
      sign_in_epoch_ = 0;
      AccountEvent event;
      event.store = Store::kEpic;
      event.kind = AccountEventKind::kFailure;
      event.request_id = job.request;
      event.generation = session_.generation();
      event.error = kDeviceStartFailedMessage;
      Emit(std::move(event));
    }
    Log(RequestLine("sign-in", job.request, "start_failed"));
    return;
  }

  std::string device_code = started.authorization.device_code;
  const std::uint32_t base_interval = std::clamp<std::uint32_t>(started.authorization.interval, 1, kMaxBackoffSeconds);
  const std::uint32_t expires_in = std::max<std::uint32_t>(started.authorization.expires_in, base_interval);
  const std::int64_t deadline = now_() + static_cast<std::int64_t>(expires_in);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (job.request != sign_in_request_ || job.cancel->load()) {
      started.authorization.Wipe();
      platform::ZeroizeSecret(device_code);
      return;
    }
    AccountEvent challenge;
    challenge.store = Store::kEpic;
    challenge.kind = AccountEventKind::kChallenge;
    challenge.request_id = job.request;
    challenge.generation = session_.generation();
    challenge.user_code = started.authorization.user_code;
    challenge.verification_uri = started.authorization.verification_uri;
    challenge.challenge_url = started.authorization.verification_uri_complete.empty()
                                  ? started.authorization.verification_uri
                                  : started.authorization.verification_uri_complete;
    challenge.challenge_seconds = static_cast<std::int64_t>(expires_in);
    Emit(std::move(challenge));
  }
  started.authorization.Wipe();
  Log(RequestLine("sign-in", job.request, "challenge"));

  std::uint32_t wait_s = base_interval;
  while (now_() < deadline) {
    if (!WaitBeforePoll(wait_s, *job.cancel)) {
      platform::ZeroizeSecret(device_code);
      Log(RequestLine("sign-in", job.request, "canceled"));
      return;
    }
    if (now_() >= deadline) break;

    auto polled = session_.PollDeviceSignIn(device_code, job.epoch, *job.cancel);
    switch (polled.kind) {
      case epic::DevicePollOutcome::Kind::kPending:
        wait_s = base_interval;
        continue;
      case epic::DevicePollOutcome::Kind::kNetwork:
        wait_s = std::min<std::uint32_t>(wait_s * 2, kMaxBackoffSeconds);
        Log(RequestLine("sign-in", job.request, "backoff"));
        continue;
      case epic::DevicePollOutcome::Kind::kStale:
        platform::ZeroizeSecret(device_code);
        platform::ZeroizeSecret(polled.display_name);
        Log(RequestLine("sign-in", job.request, "stale"));
        return;
      case epic::DevicePollOutcome::Kind::kCorrectiveAction: {
        platform::ZeroizeSecret(device_code);
        {
          std::lock_guard<std::mutex> lock(mutex_);
          if (job.request != sign_in_request_ || job.cancel->load()) return;
          session_.EndSignIn(job.epoch);
          AccountEvent terms;
          terms.store = Store::kEpic;
          terms.kind = AccountEventKind::kChallenge;
          terms.request_id = job.request;
          terms.generation = session_.generation();
          terms.corrective_action = true;
          terms.challenge_url =
              polled.continuation_url.empty() ? std::string(kDefaultTermsUrl) : std::move(polled.continuation_url);
          Emit(std::move(terms));
        }
        Log(RequestLine("sign-in", job.request, "corrective_action"));
        return;
      }
      case epic::DevicePollOutcome::Kind::kExpired:
        platform::ZeroizeSecret(device_code);
        {
          std::lock_guard<std::mutex> lock(mutex_);
          if (job.request != sign_in_request_ || job.cancel->load()) return;
          session_.EndSignIn(job.epoch);
          sign_in_request_ = 0;
          sign_in_epoch_ = 0;
          AccountEvent expired;
          expired.store = Store::kEpic;
          expired.kind = AccountEventKind::kFailure;
          expired.request_id = job.request;
          expired.generation = session_.generation();
          expired.code_expired = true;
          expired.error = kDeviceCodeExpiredMessage;
          Emit(std::move(expired));
        }
        Log(RequestLine("sign-in", job.request, "expired"));
        return;
      case epic::DevicePollOutcome::Kind::kSignedIn: {
        platform::ZeroizeSecret(device_code);
        platform::ZeroizeSecret(polled.display_name);
        std::string line;
        {
          std::lock_guard<std::mutex> lock(mutex_);
          if (sign_in_request_ == job.request) {
            sign_in_request_ = 0;
            sign_in_epoch_ = 0;
          }
          const auto identity = session_.identity();
          if (identity.account_key == 0 || identity.generation != polled.generation) {
            AccountEvent event;
            event.store = Store::kEpic;
            event.kind = AccountEventKind::kExpired;
            event.request_id = job.request;
            event.generation = identity.generation;
            event.error = kExpiredMessage;
            Emit(std::move(event));
            line = RequestLine("sign-in", job.request, "expired");
          } else {
            Emit(Signed(AccountEventKind::kSignedIn, job.request, identity));
            signed_in_generation_ = identity.generation;
            line = RequestLine("sign-in", job.request, "signed-in");
          }
        }
        Log(line);
        return;
      }
    }
  }

  platform::ZeroizeSecret(device_code);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (job.request != sign_in_request_ || job.cancel->load()) return;
    session_.EndSignIn(job.epoch);
    sign_in_request_ = 0;
    sign_in_epoch_ = 0;
    AccountEvent expired;
    expired.store = Store::kEpic;
    expired.kind = AccountEventKind::kFailure;
    expired.request_id = job.request;
    expired.generation = session_.generation();
    expired.code_expired = true;
    expired.error = kDeviceCodeExpiredMessage;
    Emit(std::move(expired));
  }
  Log(RequestLine("sign-in", job.request, "expired"));
}

void EpicAccount::SignOutNow() {
  const auto cleared = session_.SignOut();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    signed_in_generation_ = 0;
    AccountEvent event;
    event.store = Store::kEpic;
    event.request_id = 0;
    event.generation = session_.generation();
    if (cleared.ok) {
      event.kind = AccountEventKind::kSignedOut;
    } else {
      event.kind = AccountEventKind::kFailure;
      event.storage_full = cleared.storage_full;
      event.error = kSignOutFailedMessage;
    }
    Emit(std::move(event));
  }
  Log(RequestLine("sign-out", 0, cleared.ok ? "signed-out" : "failure"));
}

void EpicAccount::Revoked(std::uint64_t generation) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (generation == 0 || generation != signed_in_generation_) return;
    signed_in_generation_ = 0;
    AccountEvent event;
    event.store = Store::kEpic;
    event.kind = AccountEventKind::kExpired;
    event.request_id = 0;
    event.generation = session_.generation();
    event.error = kExpiredMessage;
    Emit(std::move(event));
  }
  Log(RequestLine("token", 0, "expired"));
}

}  // namespace playden::stores
