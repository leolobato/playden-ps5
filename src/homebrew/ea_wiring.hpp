#pragma once
// ea_wiring.hpp - The EA app's store in the Mac and PS5 apps, behind the ea_store feature (features.txt): the account,
// read from the EA publisher sign-in the runtime host keeps, the saved library, the library source and the install
// runner.
// Copyright (c) 2026 Playden contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "ea/api.h"
#include "installs/install_service.h"
#include "library/cache.h"
#include "platform/storage.h"
#include "steam/store_details_service.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace playden::stores {
class EaAccount;
class EaDetailsSource;
class EaInstallRunner;
class EaLibrarySource;
class Registry;
struct EaSavedKey;
struct EaSignIn;
}  // namespace playden::stores

namespace playden::homebrew {

class RuntimeHost;
class Simulation;

// The account key file (in the library storage): "<sign-in time> <key>\n", decimal. A hash and a time, no secret.
inline constexpr char kEaAccountKeyFile[] = "ea-account.v1";
std::optional<stores::EaSavedKey> ReadEaAccountKey(const Storage& storage);
// {0, 0} removes it. False when it can't be written.
bool WriteEaAccountKey(const Storage& storage, const stores::EaSavedKey& key);

struct EaWiringConfig {
  bool enabled = false;               // the ea_store feature
  std::string ca_bundle;
  std::string log_directory;          // ea.log
  std::string install_log_directory;  // install.log (empty: log_directory)
  // The language Settings › Downloads chose (a Steam content language code): an install's language when the player
  // picked none.
  std::function<std::string()> content_language;
  // An installed game's record (none: not installed), for its page's sizes: its offer and language.
  std::function<std::optional<installs::InstalledRecord>(const GameId&)> installed_record;
  // Tests: the free space under a path (default: the volume's).
  std::function<std::optional<std::uint64_t>(const std::string& path)> free_bytes;
  Storage* library_storage = nullptr;  // library-ea-<account>.cache and ea-account.v1
  // The EA publisher account, through the runtime host (RuntimeHost::PublisherAccessToken, SignOutPublisher).
  RuntimeHost* runtime = nullptr;
  std::chrono::milliseconds token_timeout{std::chrono::seconds(30)};
  // Tests: the runtime host's answer, and EA's transport.
  std::function<stores::EaSignIn(bool renew, const std::atomic<bool>& cancel)> sign_in;
  std::function<ea::Transport()> transport;
  std::function<std::int64_t()> unix_seconds;
};

class EaServices {
 public:
  EaServices(const EaServices&) = delete;
  EaServices& operator=(const EaServices&) = delete;
  ~EaServices();

  // Hands the account, library and game details to the registry, and turns the EA store on in the model.
  void Register(stores::Registry& registry, Simulation& model);
  stores::EaAccount* account() const { return account_; }
  stores::EaLibrarySource* library() const { return library_; }
  // The install service's runner for EA games (InstallService::Runners); it outlives the service.
  installs::InstallRunner* install_runner() const;
  // Answers the store details service (steam::StoreDetailsService::SetResolver) for EA games: the description and
  // genres of EA's page, asked by the slug the library listed. The service must stop before these services go.
  steam::StoreDetailsService::Resolve StoreDetailsResolver();

 private:
  friend std::unique_ptr<EaServices> MakeEaServices(EaWiringConfig config);
  explicit EaServices(EaWiringConfig config);

  EaWiringConfig config_;
  std::unique_ptr<LibraryCache> cache_;
  std::unique_ptr<stores::EaAccount> owned_account_;
  std::unique_ptr<stores::EaLibrarySource> owned_library_;
  std::unique_ptr<stores::EaInstallRunner> install_runner_;
  std::unique_ptr<stores::EaDetailsSource> owned_details_;
  stores::EaAccount* account_ = nullptr;
  stores::EaLibrarySource* library_ = nullptr;
};

// Nothing when the feature is off, or without storage or a runtime host (unless a test gives sign_in).
std::unique_ptr<EaServices> MakeEaServices(EaWiringConfig config);

}  // namespace playden::homebrew
