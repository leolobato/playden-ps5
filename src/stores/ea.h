// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The EA app's store account. The player signs in once, under Settings › Accounts › Publishers (the EA publisher
// pack's sign-in, kept by the runtime host): this account reads that sign-in, it never holds one of its own. It asks EA
// whom the access token belongs to (ea::FetchTokenInfo) and names the account by a hash of that user ID
// (ea::AccountKey), saved with the sign-in's time so that offline, the right account's saved library still shows.
// It also hands the account's access token to the EA library (EaLibrarySource), renewed through the runtime host.

#include "ea/api.h"
#include "stores/account.h"
#include "stores/ea_library.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace playden::stores {

// The publisher account's sign-in, as the runtime host gives it (RuntimeHost::PublisherAccessToken).
struct EaSignIn {
  enum class Status { kOk, kSignedOut, kExpired, kFailed, kBusy };
  Status status = Status::kSignedOut;
  std::string token;              // the access token, when kOk; wiped by whoever holds it
  std::uint64_t obtained_at = 0;  // the sign-in's time: another value is another sign-in
  std::string display;            // the account's name
};

// The account key of one sign-in, saved so an offline start names the right account.
struct EaSavedKey {
  std::uint64_t obtained_at = 0;
  std::uint64_t key = 0;
};

class EaAccount final : public StoreAccount {
 public:
  struct Options {
    // The sign-in, renewed first when renew is set; on the caller's thread, which may wait for the runtime host until
    // cancel is set.
    std::function<EaSignIn(bool renew, const std::atomic<bool>& cancel)> sign_in;
    ea::Transport transport;  // EA's tokeninfo
    // Signs the publisher account out (RuntimeHost::SignOutPublisher).
    std::function<void()> sign_out;
    std::function<std::optional<EaSavedKey>()> load_key;
    // Saves the key of the current sign-in; {0, 0} forgets it.
    std::function<void(const EaSavedKey&)> save_key;
    // The account whose saved library was written last (0: none), named when nothing else can be (#1460).
    std::function<std::uint64_t()> saved_account;
    std::function<void(const std::string&)> log;  // no tokens, user IDs or names
  };

  explicit EaAccount(Options options);
  ~EaAccount() override;
  EaAccount(const EaAccount&) = delete;
  EaAccount& operator=(const EaAccount&) = delete;

  Store store() const override { return Store::kEa; }
  std::uint64_t RestoreSession() override;
  // Asks EA again after an offline restore.
  std::uint64_t Reconnect() override;
  void Cancel(std::uint64_t request) override;
  void SignOut() override;
  // Signed out under Publishers already: forgets the saved key and answers kSignedOut, without signing the publisher
  // account out again (a new sign-in may have come since).
  void ForgetSignIn() override;
  void Shutdown() override;
  std::vector<AccountEvent> PumpEvents(std::size_t max_events) override;

  // EaLibrarySource's token source: the current sign-in's token and account key. If the player signed in again since
  // the last restore, the account is 0, so the library doesn't take the new sign-in's games for the restored account's.
  EaAccessToken Token(bool renew, const std::atomic<bool>& cancel);

 private:
  enum class Operation { kRestore, kSignOut };
  struct Job {
    Operation operation = Operation::kRestore;
    bool publisher = true;  // kSignOut: sign the publisher account out too
    std::uint64_t request = 0;
    std::shared_ptr<std::atomic<bool>> cancel;
  };

  void Run();
  void Restore(const Job& job);
  void SignOutNow(bool publisher);
  void Emit(AccountEvent event);
  void Log(const std::string& line) const;
  // The key saved for this sign-in, or 0.
  std::uint64_t SavedKeyFor(std::uint64_t obtained_at) const;
  // The sign-in is expired: the event names its saved account, if any.
  void SetExpired(AccountEvent& event, std::uint64_t obtained_at) const;
  // EA or the runtime host didn't answer: offline with this sign-in's saved account when there is one; otherwise the
  // restore failed with `message`, and the account whose library was saved last stays listed (#1460).
  void SetUnreached(AccountEvent& event, std::uint64_t obtained_at, const char* message) const;

  Options options_;
  mutable std::mutex mutex_;
  std::condition_variable wake_;
  std::deque<Job> pending_;
  std::deque<AccountEvent> events_;
  std::uint64_t next_request_ = 0;
  std::uint64_t restore_request_ = 0;
  std::shared_ptr<std::atomic<bool>> restore_cancel_;
  // The restored sign-in (guarded by mutex_): its time and account key; 0 when none.
  std::uint64_t obtained_at_ = 0;
  std::uint64_t account_key_ = 0;
  bool stopping_ = false;
  std::thread worker_;
};

}  // namespace playden::stores
