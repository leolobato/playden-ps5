#pragma once
// epic_wiring.hpp - Epic Games Store in the Mac and PS5 apps, behind features.txt's epic-store line: the shared
// session store, the token owner, the account worker, the saved library, the library source and the details source.
// Copyright (c) 2026 Playden contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/catalog_cache.h"
#include "epic/http.h"
#include "epic/session.h"
#include "epic/session_store.h"
#include "installs/install_record.h"
#include "library/cache.h"
#include "library/collections_cache.h"
#include "platform/storage.h"
#include "steam/store_details_service.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>

namespace playden::installs {
class InstallRunner;
}  // namespace playden::installs
namespace playden::stores {
class EpicAccount;
class EpicDetailsSource;
class EpicInstallRunner;
class EpicLibrarySource;
class Registry;
}  // namespace playden::stores

namespace playden::homebrew {

class Simulation;

struct EpicWiringConfig {
  bool enabled = false;        // features.txt's epic-store line
  bool stay_signed_in = true;  // "Stay signed in" as saved at startup
  bool fetch_remote_config = true;
  std::string user_root;       // absolute, no link: <user root>/epic holds session, client-config and catalog
  std::string ca_bundle;
  std::string log_directory;          // epic.log and auth.log
  std::string install_log_directory;  // install.log (empty: log_directory)
  std::string launcher_exe_path;      // bundled runtime/epic-launch/epic-launch.exe
  Storage* library_storage = nullptr;  // library-epic-<account>.cache and collections-epic-<account>.cache
  std::function<std::string()> content_language;
  std::function<std::optional<std::uint64_t>(const std::string&)> free_bytes;
  std::function<std::map<std::string, epic::InstalledAssetBinding>()> installed_bindings;
  // An installed Epic game's record (none: not installed) and folder, for its update and the update's size; passed to
  // the details source (EpicDetailsSource::SetInstalled, SetInstallRoot). Called on its worker, which the controller's
  // Shutdown joins before the install service stops.
  std::function<std::optional<installs::InstalledRecord>(const GameId&)> installed_record;
  std::function<std::optional<std::string>(const GameId&)> install_root;
  // Tests: each call makes one transport (session, library, then details on its worker).
  std::function<epic::Transport()> transport;
  std::function<std::int64_t()> now_seconds;
  std::function<std::int64_t()> unix_seconds;
  std::function<bool(std::uint32_t, const std::atomic<bool>&)> wait_poll;
};

class EpicServices {
 public:
  EpicServices(const EpicServices&) = delete;
  EpicServices& operator=(const EpicServices&) = delete;
  ~EpicServices();

  void Register(stores::Registry& registry, Simulation& model);
  void SetStaySignedIn(bool stay);

  epic::SessionStore& session_store() { return *store_; }
  epic::Session& session() { return *session_; }
  stores::EpicAccount* account() const { return account_; }
  stores::EpicLibrarySource* library() const { return library_; }
  stores::EpicDetailsSource* details() const { return details_; }
  installs::InstallRunner* install_runner() const;
  // Answers the store details service (steam::StoreDetailsService::SetResolver) for Epic games: what Epic's store page
  // says, asked by the namespace the library listed. The service must stop before these services go.
  steam::StoreDetailsService::Resolve StoreDetailsResolver();

 private:
  friend std::unique_ptr<EpicServices> MakeEpicServices(EpicWiringConfig config);
  explicit EpicServices(EpicWiringConfig config);

  EpicWiringConfig config_;
  std::unique_ptr<epic::SessionStore> store_;
  std::unique_ptr<epic::Session> session_;
  std::unique_ptr<LibraryCache> cache_;
  std::unique_ptr<CollectionsCache> collections_;
  std::unique_ptr<stores::EpicInstallRunner> install_runner_;
  std::unique_ptr<stores::EpicAccount> owned_account_;
  std::unique_ptr<stores::EpicLibrarySource> owned_library_;
  std::unique_ptr<stores::EpicDetailsSource> owned_details_;
  stores::EpicAccount* account_ = nullptr;
  stores::EpicLibrarySource* library_ = nullptr;
  stores::EpicDetailsSource* details_ = nullptr;
};

// When "Stay signed in" is off, any saved Epic session file and temporary leftovers are deleted first even when
// `enabled` is false, so credentials never outlive the setting.
std::unique_ptr<EpicServices> MakeEpicServices(EpicWiringConfig config);

// Settings › Stay signed in changed. With Epic's services running (services non-null) the account moves its session.
// Without them (no epic-store line) a session saved while Epic was on is deleted at once when stay is false, so it
// can't outlive the setting until the next start.
void ApplyEpicStaySignedIn(EpicServices* services, bool stay, const std::string& user_root,
                           const std::string& log_directory);

}  // namespace playden::homebrew
