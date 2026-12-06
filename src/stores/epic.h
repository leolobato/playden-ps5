// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Epic Games Store account worker over epic::Session.
//
// BeginSignIn starts an OAuth device-code authorization on the worker, emits kChallenge with only the user_code,
// activation URL and expiry (never the secret device_code), and polls Epic with interval/backoff until approved,
// canceled, expired, or Epic asks the player to accept updated terms (kChallenge with corrective_action = true).

#include "epic/session.h"
#include "epic/session_store.h"
#include "stores/account.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace playden::stores {

class EpicAccount final : public StoreAccount {
 public:
  struct Options {
    std::function<void(const std::string&)> log;
    std::function<std::int64_t()> now_seconds;
    // Test seam: sleeps up to `seconds` while watching `cancel`; returns false if canceled/stopped.
    std::function<bool(std::uint32_t seconds, const std::atomic<bool>& cancel)> wait_poll;
    // On the worker: the account whose saved library was written last (0: none). A restore that can't read the
    // saved sign-in names it, so that account's games stay listed (#1460).
    std::function<std::uint64_t()> saved_account;
  };

  EpicAccount(epic::Session& session, epic::SessionStore& store);
  EpicAccount(epic::Session& session, epic::SessionStore& store, Options options);
  ~EpicAccount() override;
  EpicAccount(const EpicAccount&) = delete;
  EpicAccount& operator=(const EpicAccount&) = delete;

  Store store() const override { return Store::kEpic; }
  std::uint64_t RestoreSession() override;
  std::uint64_t Reconnect() override;
  std::uint64_t BeginSignIn() override;
  void Cancel(std::uint64_t request) override;
  void SignOut() override;
  std::vector<AccountEvent> PumpEvents(std::size_t max_events) override;

  void SetPersist(bool persist, std::function<void(const epic::SaveResult&)> done = {});
  epic::Session& session() { return session_; }
  void Shutdown() override;

 private:
  enum class Operation { kRestore, kReconnect, kDeviceSignIn, kSignOut, kPersist };

  struct Job {
    Operation operation = Operation::kRestore;
    std::uint64_t request = 0;
    std::uint64_t epoch = 0;
    std::shared_ptr<std::atomic<bool>> cancel;
    bool persist = false;
    std::function<void(const epic::SaveResult&)> persisted;
  };

  void Run();
  void Restore(const Job& job);
  void ReconnectNow(const Job& job);
  void RunDeviceSignIn(const Job& job);
  void SignOutNow();
  void Revoked(std::uint64_t generation);
  bool WaitBeforePoll(std::uint32_t seconds, const std::atomic<bool>& cancel);
  void Emit(AccountEvent event);
  AccountEvent Signed(AccountEventKind kind, std::uint64_t request, const epic::Identity& identity) const;
  void Log(const std::string& line) const;

  epic::Session& session_;
  epic::SessionStore& store_;
  std::function<void(const std::string&)> log_;
  std::function<std::int64_t()> now_;
  std::function<bool(std::uint32_t, const std::atomic<bool>&)> wait_poll_;
  std::function<std::uint64_t()> saved_account_;

  mutable std::mutex mutex_;
  std::condition_variable wake_;
  std::deque<Job> pending_;
  std::deque<AccountEvent> events_;
  std::uint64_t next_request_ = 0;
  std::uint64_t restore_request_ = 0;
  std::shared_ptr<std::atomic<bool>> restore_cancel_;
  std::uint64_t sign_in_request_ = 0;
  std::uint64_t sign_in_epoch_ = 0;
  std::shared_ptr<std::atomic<bool>> sign_in_cancel_;
  std::shared_ptr<std::atomic<bool>> running_cancel_;
  std::uint64_t signed_in_generation_ = 0;
  bool stopping_ = false;
  std::thread worker_;
};

}  // namespace playden::stores
