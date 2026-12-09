// SPDX-License-Identifier: GPL-3.0-or-later
#include "stores/ea.h"

#include "ea/account_key.h"
#include "platform/secret.h"

#include <utility>

namespace playden::stores {
namespace {

constexpr std::size_t kMaxEvents = 32;
constexpr char kExpiredMessage[] = "EA sign-in expired. Sign in again under Settings › Accounts › Publishers.";
constexpr char kUnreachableMessage[] = "Playden couldn't reach EA. Check the network and try again.";
constexpr char kBusyMessage[] = "Playden is busy. Try again in a moment.";

const char* SignInName(EaSignIn::Status status) {
  switch (status) {
    case EaSignIn::Status::kOk: return "ok";
    case EaSignIn::Status::kSignedOut: return "signed_out";
    case EaSignIn::Status::kExpired: return "expired";
    case EaSignIn::Status::kFailed: return "failed";
    case EaSignIn::Status::kBusy: return "busy";
  }
  return "failed";
}

}  // namespace

EaAccount::EaAccount(Options options) : options_(std::move(options)), worker_([this] { Run(); }) {}

EaAccount::~EaAccount() { Shutdown(); }

void EaAccount::Log(const std::string& line) const {
  if (options_.log) options_.log("ea account " + line);
}

void EaAccount::Emit(AccountEvent event) {
  events_.push_back(std::move(event));
  while (events_.size() > kMaxEvents) events_.pop_front();
}

std::uint64_t EaAccount::RestoreSession() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (stopping_) return 0;
  if (restore_cancel_) restore_cancel_->store(true);
  Job job;
  job.operation = Operation::kRestore;
  job.request = ++next_request_;
  job.cancel = std::make_shared<std::atomic<bool>>(false);
  restore_request_ = job.request;
  restore_cancel_ = job.cancel;
  pending_.push_back(job);
  wake_.notify_all();
  return job.request;
}

std::uint64_t EaAccount::Reconnect() { return RestoreSession(); }

void EaAccount::Cancel(std::uint64_t request) {
  if (request == 0) return;
  std::lock_guard<std::mutex> lock(mutex_);
  if (request != restore_request_) return;
  if (restore_cancel_) restore_cancel_->store(true);
  restore_request_ = 0;
  wake_.notify_all();
}

void EaAccount::SignOut() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (stopping_) return;
  if (restore_cancel_) restore_cancel_->store(true);
  restore_request_ = 0;
  Job job;
  job.operation = Operation::kSignOut;
  pending_.push_back(std::move(job));
  wake_.notify_all();
}

void EaAccount::ForgetSignIn() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (stopping_) return;
  if (restore_cancel_) restore_cancel_->store(true);
  restore_request_ = 0;
  Job job;
  job.operation = Operation::kSignOut;
  job.publisher = false;
  pending_.push_back(std::move(job));
  wake_.notify_all();
}

void EaAccount::Shutdown() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_ && !worker_.joinable()) return;
    stopping_ = true;
    if (restore_cancel_) restore_cancel_->store(true);
    // A sign-out already asked for still runs.
    std::deque<Job> kept;
    for (auto& job : pending_)
      if (job.operation == Operation::kSignOut) kept.push_back(std::move(job));
    pending_.swap(kept);
    wake_.notify_all();
  }
  if (worker_.joinable()) worker_.join();
}

std::vector<AccountEvent> EaAccount::PumpEvents(std::size_t max_events) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<AccountEvent> result;
  while (!events_.empty() && result.size() < max_events) {
    result.push_back(std::move(events_.front()));
    events_.pop_front();
  }
  return result;
}

void EaAccount::Run() {
  for (;;) {
    Job job;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      wake_.wait(lock, [this] { return stopping_ || !pending_.empty(); });
      if (pending_.empty()) return;
      job = std::move(pending_.front());
      pending_.pop_front();
    }
    switch (job.operation) {
      case Operation::kRestore: Restore(job); break;
      case Operation::kSignOut: SignOutNow(job.publisher); break;
    }
  }
}

std::uint64_t EaAccount::SavedKeyFor(std::uint64_t obtained_at) const {
  if (!options_.load_key || obtained_at == 0) return 0;
  const auto saved = options_.load_key();
  return saved && saved->obtained_at == obtained_at ? saved->key : 0;
}

void EaAccount::SetExpired(AccountEvent& event, std::uint64_t obtained_at) const {
  event.kind = AccountEventKind::kExpired;
  event.account_key = SavedKeyFor(obtained_at);
  event.error = kExpiredMessage;
}

void EaAccount::SetUnreached(AccountEvent& event, std::uint64_t obtained_at, const char* message) const {
  if (const auto key = SavedKeyFor(obtained_at)) {
    event.kind = AccountEventKind::kOffline;
    event.account_key = key;
    return;
  }
  event.kind = AccountEventKind::kFailure;
  event.restoring = true;
  event.account_key = options_.saved_account ? options_.saved_account() : 0;
  event.error = message;
}

void EaAccount::Restore(const Job& job) {
  const auto current = [&] {
    std::lock_guard<std::mutex> lock(mutex_);
    return !job.cancel->load() && job.request == restore_request_ && !stopping_;
  };
  // The saved account first: its saved library shows while EA is asked (#1440).
  if (const auto saved = options_.load_key ? options_.load_key() : std::nullopt; saved && saved->key) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!job.cancel->load() && job.request == restore_request_) {
      AccountEvent event;
      event.store = Store::kEa;
      event.kind = AccountEventKind::kRestoring;
      event.request_id = job.request;
      event.account_key = saved->key;
      Emit(std::move(event));
    }
  }

  AccountEvent event;
  event.store = Store::kEa;
  event.request_id = job.request;
  std::string result;
  std::uint64_t obtained_at = 0;
  bool renewed = false;
  for (;;) {
    auto sign_in = options_.sign_in ? options_.sign_in(renewed, *job.cancel) : EaSignIn{};
    if (!current()) {
      platform::ZeroizeSecret(sign_in.token);
      Log("restore request=" + std::to_string(job.request) + " result=canceled");
      return;
    }
    obtained_at = sign_in.obtained_at;
    event.display_name = sign_in.display;
    if (sign_in.status != EaSignIn::Status::kOk) {
      platform::ZeroizeSecret(sign_in.token);
      result = std::string("sign_in_") + SignInName(sign_in.status);
      switch (sign_in.status) {
        case EaSignIn::Status::kSignedOut:
          event.kind = AccountEventKind::kSignedOut;
          event.display_name.clear();
          break;
        case EaSignIn::Status::kExpired: SetExpired(event, obtained_at); break;
        case EaSignIn::Status::kFailed:
        case EaSignIn::Status::kOk: SetUnreached(event, obtained_at, kUnreachableMessage); break;
        case EaSignIn::Status::kBusy: SetUnreached(event, obtained_at, kBusyMessage); break;
      }
      break;
    }
    auto info = ea::FetchTokenInfo(options_.transport, sign_in.token, *job.cancel);
    platform::ZeroizeSecret(sign_in.token);
    if (!current() || info.status == ea::ApiStatus::kCanceled) {
      platform::ZeroizeSecret(info.user_id);
      Log("restore request=" + std::to_string(job.request) + " result=canceled");
      return;
    }
    if (info.status == ea::ApiStatus::kUnauthorized && !renewed) {
      // The access token lapsed (EA's last 72 hours): renewed once through the runtime host, then asked again.
      renewed = true;
      continue;
    }
    if (info.status == ea::ApiStatus::kOk) {
      const auto key = ea::AccountKey(info.user_id);
      platform::ZeroizeSecret(info.user_id);
      if (key == 0) {
        event.kind = AccountEventKind::kFailure;
        event.restoring = true;
        event.error = kUnreachableMessage;
        result = "key_failed";
        break;
      }
      if (options_.save_key && SavedKeyFor(obtained_at) != key) options_.save_key({obtained_at, key});
      event.kind = AccountEventKind::kSignedIn;
      event.account_key = key;
      result = "signed_in";
      break;
    }
    platform::ZeroizeSecret(info.user_id);
    result = std::string("tokeninfo_") + ea::ApiStatusName(info.status) +
             (info.http_status ? " status=" + std::to_string(info.http_status) : std::string());
    // Refused again with a renewed token, the sign-in is no good; any other answer is EA not reached.
    if (info.status == ea::ApiStatus::kUnauthorized) SetExpired(event, obtained_at);
    else SetUnreached(event, obtained_at, kUnreachableMessage);
    break;
  }

  std::lock_guard<std::mutex> lock(mutex_);
  if (job.cancel->load() || job.request != restore_request_) {
    Log("restore request=" + std::to_string(job.request) + " result=canceled");
    return;
  }
  restore_request_ = 0;
  const bool signed_in = event.kind == AccountEventKind::kSignedIn || event.kind == AccountEventKind::kOffline;
  obtained_at_ = signed_in ? obtained_at : 0;
  account_key_ = signed_in ? event.account_key : 0;
  Log("restore request=" + std::to_string(job.request) + " result=" + result + (renewed ? " renewed=1" : ""));
  Emit(std::move(event));
}

void EaAccount::SignOutNow(bool publisher) {
  if (publisher && options_.sign_out) options_.sign_out();
  if (options_.save_key) options_.save_key({});
  std::lock_guard<std::mutex> lock(mutex_);
  obtained_at_ = 0;
  account_key_ = 0;
  Log(publisher ? "sign-out" : "sign-out publisher=elsewhere");
  AccountEvent event;
  event.store = Store::kEa;
  event.kind = AccountEventKind::kSignedOut;
  Emit(std::move(event));
}

EaAccessToken EaAccount::Token(bool renew, const std::atomic<bool>& cancel) {
  EaAccessToken answer;
  if (cancel.load()) {
    answer.status = EaAccessToken::Status::kCanceled;
    return answer;
  }
  auto sign_in = options_.sign_in ? options_.sign_in(renew, cancel) : EaSignIn{};
  if (cancel.load()) {
    platform::ZeroizeSecret(sign_in.token);
    answer.status = EaAccessToken::Status::kCanceled;
    return answer;
  }
  switch (sign_in.status) {
    case EaSignIn::Status::kOk: {
      std::lock_guard<std::mutex> lock(mutex_);
      answer.status = EaAccessToken::Status::kOk;
      // A sign-in other than the restored one has no account yet: the library refuses it.
      answer.account = sign_in.obtained_at == obtained_at_ ? account_key_ : 0;
      answer.token = std::move(sign_in.token);
      break;
    }
    case EaSignIn::Status::kSignedOut: answer.status = EaAccessToken::Status::kSignedOut; break;
    case EaSignIn::Status::kExpired: answer.status = EaAccessToken::Status::kExpired; break;
    case EaSignIn::Status::kFailed:
    case EaSignIn::Status::kBusy: answer.status = EaAccessToken::Status::kNetwork; break;
  }
  platform::ZeroizeSecret(sign_in.token);
  return answer;
}

}  // namespace playden::stores
