#pragma once
#include <array>
#include "homebrew/details_ask.hpp"
#include "homebrew/simulation.hpp"
#include "homebrew/uninstall_flow.hpp"
#include "steam/service.h"
#include "app/library_controller.h"
#include "app/persistence_controller.h"
#include "steam/app_details_service.h"
#include "steam/store_details_service.h"
#include "steam/install_service.h"
#include "installs/install_record.h"
#include "installs/installed_location.h"
#include "steam/cloud_service.h"
#include "homebrew/runtime_host.hpp"
#include "homebrew/publisher_accounts.hpp"
#include "stores/registry.h"
#include "stores/steam.h"
#include "stores/local/library_source.h"
#include "steam/download_rate.h"
#include "steam/download_server_service.h"
#include "steam/friends_service.h"
#include "update/update_service.h"
#include "web/service.h"
#include "community/recipe_service.h"
#include "community/recipe_store.h"
#include "homebrew/sharing_service.hpp"
#include "homebrew/web_recipe_imports.hpp"
#include <chrono>
#include <map>
#include <mutex>
#include <memory>
#include <optional>
#include <set>

namespace playden::steam {
class WorkshopListingService;
}

namespace playden::homebrew {
// Manage DLC's starting point from an install record (dlc_known, installed_dlc, excluded_dlc): Steam's depot owners,
// GOG's products and left-out DLC, Epic's selected and excluded DLC. Nothing for a record of another store.
void ApplyRecordDlc(const GameId& id, const installs::InstalledRecord& record, LiveInstalledGame* live);
// The community recipe objects the cache must keep, as the main thread last knew them: the
// recipes installed games use (RuntimeSnapshot::community_references), every saved choice and the
// ones an open Install sheet or switch confirmation holds. Nothing until the runtime is ready with its
// installs known, or when the game settings could not be read. The recipe service's `referenced`
// callback reads it on its worker (CommunityKeepCallback).
struct CommunityKeepSet {
  std::mutex mutex;
  std::optional<std::set<std::string>> revisions;
};
// RecipeServiceConfig::referenced over keep: its revisions once known; until then nothing, so nothing is
// collected.
std::function<std::optional<std::set<std::string>>()> CommunityKeepCallback(std::shared_ptr<CommunityKeepSet> keep);
// What the cache must keep now (CommunityKeepSet::revisions): the model's choices plus the runtime's
// community_references once it is ready and knows its installs. runtime null: no runtime host; then
// the choices alone when no_runtime_installs (the Mac host), else nothing (the console without one).
// Nothing too when the model doesn't know its choices (unreadable game settings).
std::optional<std::set<std::string>> CommunityKeepRevisions(const Simulation& model, const RuntimeSnapshot* runtime,
                                                           bool has_runtime, bool no_runtime_installs);
// RuntimeHostConfig::community_recipe_bytes over that store: a full revision's object, or the object a
// 32-hex prefix names (RecipeStore::FindObjectByPrefix). Runs on the runtime worker; the store's folders are made
// when missing.
std::function<std::optional<std::string>(std::string_view)> CommunityRecipeBytes(std::shared_ptr<community::RecipeStore> objects);
// What the "Store name in PS5 titles" setting adds to a game's title name: " (Steam)"; imported games
// have no store to name.
std::string TitleStoreSuffix(Store store);
// The EA publisher account as the controller last saw it (RuntimeSnapshot::publishers): the EA store's account is it.
struct EaPublisherSeen {
  runtime::PublisherAccountState account = runtime::PublisherAccountState::kSignedOut;
  std::uint64_t obtained_at = 0;  // the sign-in's time
  bool pack_ready = false;        // the pack is loaded, so its sign-in can be read
};
enum class EaPublisherFollow { kNone, kRestore, kSignOut };
struct EaPublisherDecision {
  EaPublisherFollow follow = EaPublisherFollow::kNone;
  std::optional<EaPublisherSeen> seen;  // what to remember as last seen
};
// What the EA store does about the publisher account's view `now`, `before` the one last seen (none at first): another
// sign-in, an expiry or a sign-out is followed; the same sign-in is read again once its pack is ready, when the store
// has no account (`held`: signed in or offline) and nothing runs for it (`busy`), since the read before found no pack.
// A change met while the store is busy is remembered as unseen, so it is followed once the store is free.
EaPublisherDecision FollowEaPublisherView(const std::optional<EaPublisherSeen>& before, const EaPublisherSeen& now,
                                          bool held, bool busy, bool signing_out);
// Main-thread bridge. The backend/repository outlive this object. IO stays on service
// workers; the presentation receives no credential tokens.
class Controller {
 public:
  // The stores' accounts, libraries and details come from the registry, which must hold Steam's account.
  // Every other store's library is merged with Steam's.
  Controller(Simulation& model, stores::Registry& stores, app::PersistenceService* persistence_service = nullptr,
             steam::InstallService* installs = nullptr, steam::CloudService* cloud = nullptr,
             RuntimeHost* runtime = nullptr, std::function<void(const std::string&)> auth_log = {});
  // Steam only: a registry of Steam's account over the backend, and of the given services.
  Controller(Simulation& model, steam::AuthBackend& backend, SessionRepository& repository,
             LibraryService* library_service = nullptr, app::PersistenceService* persistence_service = nullptr,
             steam::AppDetailsService* app_details = nullptr, steam::InstallService* installs = nullptr,
             steam::CloudService* cloud = nullptr, RuntimeHost* runtime = nullptr,
             std::function<void(const std::string&)> auth_log = {});
  ~Controller();
  void Tick();
  // Microseconds each part of the last Tick took, for slow-frame diagnostics.
  std::string LastTickProfile() const;
  // As Playden quits after Finish setup (Simulation::FinishSetupGame): the game gets what Play would hand it before its
  // first start from Home (RuntimeHost::HandOverForHome). Blocks a few seconds at most; false when the runtime didn't
  // answer, or the game has no runtime number.
  bool HandOverForHome(const GameId& game);
  void Shutdown();
  // Steam store descriptions, genres and controller support for the games the player opens.
  void SetStoreDetails(steam::StoreDetailsService* store_details) { store_details_ = store_details; }
  // The server list and measurements run on their own worker; only their public snapshot enters the UI.
  void SetDownloadServers(steam::DownloadServerService* servers) { download_servers_ = servers; }
  // Workshop items (#856): the sheet's listings are read on the service's worker; only plain values (titles, sizes,
  // what a sync would do) reach the UI. Unset: the sheet says Playden can't list them here.
  void SetWorkshopListing(steam::WorkshopListingService* listing) { workshop_listing_ = listing; }
  // Steam friends (online-steam only; otherwise never set): wanted while signed in. The latest snapshot is
  // kept here for the UI; no credentials are in it.
  void SetFriends(steam::FriendsService* friends) { friends_ = friends; }
  const steam::FriendsSnapshot& friends() const { return friends_snapshot_; }
  // The phone sign-in of publisher accounts (Rockstar Games); without it the sign-in screen can't open a page.
  void SetPublisherAccounts(PublisherAccounts* accounts) { publisher_accounts_ = accounts; }
  // Playden's own update: the controller passes the player's requests on and shows its state.
  void SetSelfUpdate(update::UpdateService* self_update) { self_update_ = self_update; }
  // Settings › Web access turns it on and off (once the saved preferences are read); the signed-in account's
  // name and SteamID go to it for redaction. Shutdown stops it.
  void SetWebAccess(web::Service* web) { web_ = web; }
  // GOG's phone sign-in (web access serves its page): a sign-in from the TV opens it with a one-time token, and the
  // QR code the model shows is web access's address with that token after "gog#".
  void SetGogRelay(std::shared_ptr<web::GogRelay> relay) { gog_relay_ = std::move(relay); }
  // Recipe files a paired browser sends: each tick the controller makes their games use them and answers the page.
  // Shutdown closes it, so no server worker waits on a controller that is gone.
  void SetRecipeImports(std::shared_ptr<WebRecipeImports> imports) { recipe_imports_ = std::move(imports); }
  // Community recipes: the catalog reaches the chooser, the Install sheet and a periodic tick ask for
  // a refresh (the service limits itself to one a day), and keep receives what the cache must keep.
  // The service must outlive the controller. no_runtime_installs: this build never has a runtime (the
  // Mac host), so the saved choices are everything in use; otherwise (the console) a missing runtime
  // means its installs are unknown and nothing is collected.
  void SetCommunityRecipes(community::CommunityRecipeService* service, std::shared_ptr<CommunityKeepSet> keep,
                           bool no_runtime_installs = false);
  // Sharing recipes and votes: the model's requests go to the service's worker, its answers and vote
  // memory come back. The service must outlive the controller.
  void SetSharing(SharingService* sharing) { sharing_ = sharing; sharing_memory_revision_ = ~0ull; }
  // Receives one line per shutdown step with how long it took, so a quit that hangs names the step.
  void SetShutdownLog(std::function<void(const std::string&)> log) { shutdown_log_ = std::move(log); }
  // Preferences and organization load/save failures (app::PersistenceController::SetLog). The first loads
  // report on a later Tick, so setting it right after construction still sees them.
  void SetPersistenceLog(std::function<void(const std::string&)> log);
  // The player turned "Stay signed in" on or off: the host moves the Steam session to disk or memory.
  void SetStaySignedIn(std::function<void(bool)> apply) { stay_signed_in_ = std::move(apply); }
  // How the account shows to Steam friends (Friends tab › Appear invisible), once the saved choice is known and at
  // each change: the host passes it to Playden's own Steam session (steam::SetCmPersonaState). The runtime host gets it
  // too, for the Steam host of the next Online game.
  void SetSteamPersona(std::function<void(bool invisible)> apply) {
    steam_persona_ = std::move(apply);
    applied_steam_invisible_.reset();
  }
  // Counts changes to the account's Steam licenses (steam::CmLicenseChanges): the library refreshes
  // once they settle for `delay`, so a game added on another device shows up.
  void SetLicenseChanges(std::function<std::uint64_t()> changes,
                         std::chrono::steady_clock::duration delay = std::chrono::seconds(5)) {
    license_changes_ = std::move(changes);
    license_refresh_delay_ = delay;
  }
  // Games a source plays in place (external locations), asked for on every tick next to the install
  // service's own games, so they are prepared, played and re-checked after a restart like those. They
  // never reach a managed uninstall or the Installed games list. Keep it cheap: it runs on the main thread.
  void SetExternalLocations(std::function<std::vector<installs::InstalledLocation>()> locations) {
    external_locations_ = std::move(locations);
  }
  // The Local store (imported games), registered in the registry as Store::kLocal's library. Its
  // games playing in place become external locations next to SetExternalLocations' ones; the
  // model's import requests (look for games, add, remove) go to it, and removing an imported game
  // removes its PS5 title first, keeping its bottle as kept data. Set before the first Tick.
  void SetLocalLibrary(stores::local::LocalLibrarySource* local) { local_ = local; }
  // The sign-in generation of another store's account: starts at 1 and goes up at each sign-in, offline start,
  // sign-out and expiry, so work asked for under an older one can be dropped. 0 for Steam (its own is the model's
  // account generation) and for a store with no account registered.
  std::uint64_t StoreGeneration(Store store) const;
  // Tests: whether the game's launch options, from its store's details, are known.
  bool KnowsLaunchOptions(const GameId& id) const { return launch_options_.count(id) != 0; }
  // Tests: how long a Play or preparation waits for a drop-folder game's files to be opened.
  void SetDropFolderOpenTimeout(std::chrono::milliseconds timeout) { drop_folder_open_timeout_ = timeout; }
  Controller(const Controller&) = delete;
  Controller& operator=(const Controller&) = delete;
 private:
  enum class Phase { Idle, Restore, SignIn, ClearLibrary, ClearOrganization, SignOut };
  void Start(app::PersistenceService* persistence_service);
  // The store's details source, if it has one.
  stores::DetailsSource* Details(Store store) const { return stores_.details(store); }
  // A new sign-in in the given method; without one, in the method the last sign-in used.
  void Begin();
  void Begin(bool password);
  // The sign-in screen's method changed: a QR sign-in starts, or the password form waits for input.
  void UseMethod(bool password);
  void BeginPassword();
  void SignOut(bool switch_account);
  void Reauthenticate();
  // quiet: an automatic retry keeps the failure on screen instead of showing Restoring.
  void Restore(bool quiet = false);
  void AdvanceClear();
  void BeginOrganizationClear();
  void AdvanceOrganizationClear();
  void Apply(const steam::SteamEvent& event);
  // Every other store's account (GOG): restored at startup next to Steam's, signed out from its own row, and
  // its library loaded for the account that signs in. Steam's sign-in is untouched by it.
  struct OtherAccount {
    stores::StoreAccount* account = nullptr;
    std::uint64_t request = 0;     // the restore or sign-in waiting for its answer; 0 for none
    std::uint64_t generation = 1;  // StoreGeneration
    std::uint64_t account_key = 0;  // the signed-in account's (0: none)
    AuthState state = AuthState::SignedOut;        // as the model last got it
    AuthState established = AuthState::SignedOut;  // SignedIn or Offline while an account is signed in
    bool signing_out = false;      // SignOut asked: only its answer (or a failure) counts until it comes
    bool signing_in = false;       // request is a sign-in the player started (BeginSignIn), not a restore
    // The account whose games the Library shows for this store (its saved library preloaded, or the account
    // signed in); 0 for none. Another account answering a restore takes them out first.
    std::uint64_t shown_key = 0;
  };
  std::vector<OtherAccount> other_accounts_;
  OtherAccount* FindOtherAccount(Store store);
  void OtherAccountAction(OtherAccount& other, ServiceAction action);
  void Apply(OtherAccount& other, stores::AccountEvent& event);
  void UpdateOther(OtherAccount& other, AccountUpdate update);
  // GOG's sign-in from the TV: the relay's QR address follows its token and web access's address.
  std::shared_ptr<web::GogRelay> gog_relay_;
  void BeginGogSignIn(OtherAccount& other);
  void CancelGogSignIn(OtherAccount& other);
  void BeginEpicSignIn(OtherAccount& other);
  void CancelEpicSignIn(OtherAccount& other);
  void TickGogRelay();
  // web access's page address + "gog#" + token; empty while web access is off or has no address.
  std::string GogChallengeUrl(const std::string& token) const;
  void Update(AuthState state, const std::string& error = {}, bool clear = false,
              const std::string& challenge = {}, SignInStep step = SignInStep::Qr,
              const steam::SteamEvent* prompt = nullptr, bool storage_full = false, bool restoring = false);
  void TickAppDetails();
  // Every other store's details (GOG): asked for when one of its games' pages opens while the store can answer,
  // and dropped when they are from an earlier sign-in. A store whose source checks updates (GOG) runs its own
  // update check and measures its updates' sizes, on its own sign-in generation, not Steam's.
  void TickOtherDetails();
  struct OtherDetails {
    std::uint64_t generation = 0;  // StoreGeneration (1 for a store without accounts) the source last had
    std::optional<GameId> requested;
    std::map<GameId, DetailsAsked> pages;  // what each visited page's details were last asked with
    bool checking = false;  // the store's installed-games update check runs on its source
  };
  std::map<Store, OtherDetails> other_details_;
  // One store's details answer, for its own account: the game's sizes and versions in the model, and its launch
  // options for the next preparation. check_waits: Steam's update check still waits for the licenses, so the answer
  // leaves the saved update list alone.
  void ApplyGameDetails(const stores::GameDetails& details, bool check_waits);
  // The store's installed games whose update has no size yet, each sent to its store's details source; one that
  // can't take it (no source, a full queue) leaves the size unknown.
  void MeasureUpdates(Store store, std::uint64_t generation);
  void TickStoreDetails();
  steam::StoreDetailsService* store_details_ = nullptr;
  std::optional<GameId> requested_store_detail_;
  void TickInstalls();
  void TickDownloadServers();
  void TickWorkshop();
  steam::WorkshopListingService* workshop_listing_ = nullptr;
  std::uint64_t workshop_generation_ = 0;  // the account generation the service last had
  bool DownloadServerTestAllowed() const;
  steam::DownloadServerService* download_servers_ = nullptr;
  web::Service* web_ = nullptr;
  void TickWebAccess();
  void TickRecipeImports();
  std::shared_ptr<WebRecipeImports> recipe_imports_;
  std::set<std::string> web_setting_up_;  // the FileGame ids being set up, as TickWebFiles last reported them
  // Reports what the page's Files tab offers, about once a second, and keeps the running games current while it is in use.
  void TickWebFiles();
  std::chrono::steady_clock::time_point web_files_next_{};
  std::size_t web_activity_next_ = 0;  // the next game whose title to ask about
  std::string download_servers_account_;
  std::optional<LiveDownloadServers> shown_download_servers_;
  void TickSelfUpdate();
  void TickLicenseChanges();
  void TickFriends();
  steam::FriendsService* friends_ = nullptr;
  steam::FriendsSnapshot friends_snapshot_;
  std::string friends_account_;
  std::function<void(const std::string&)> shutdown_log_;
  std::function<void(const std::string&)> persistence_log_;
  std::function<void(bool)> stay_signed_in_;
  std::function<void(bool)> steam_persona_;
  std::optional<bool> applied_steam_invisible_;  // what steam_persona_ and the runtime host last got
  std::optional<bool> applied_steam_online_notice_;  // what the runtime host last got (Steam sign-in notice)
  void TickSteamPersona();
  std::function<std::uint64_t()> license_changes_;
  std::chrono::steady_clock::duration license_refresh_delay_{};
  std::optional<std::uint64_t> seen_license_changes_;
  std::optional<std::chrono::steady_clock::time_point> license_refresh_at_;
  update::UpdateService* self_update_ = nullptr;
  bool self_update_check_pending_ = false;
  std::string self_update_skip_pending_;  // the version "Skip this version" named, saved once the worker is free
  std::uint64_t self_update_revision_ = ~0ull;
  steam::DownloadRate self_update_rate_;
  std::string self_update_rate_part_;
  bool kit_check_asked_ = false;  // the runtime started without a kit: CheckKit asked once
  std::uint64_t kit_installs_reloaded_ = 0;  // kit-only installs the runtime was asked to admit (one reload each)
  bool pack_check_asked_ = false;  // the publisher pack was looked for once (CheckPack: nothing when the feature is off)
  bool pack_check_pending_ = false;  // Try again asked for the pack while the worker was busy
  std::uint64_t packs_refreshed_ = 0;  // UpdateSnapshot::packs_installed the runtime was asked to look for again
  void TickCloud();
  void TickRuntime();
  void TickCommunity();
  void TickSharing();
  SharingService* sharing_ = nullptr;
  // The signed-in accounts web access and shared reports redact, by store label ("steam"): one store's sign-out
  // leaves the others'.
  std::map<std::string, web::RedactedAccount> redacted_accounts_;
  // Keeps one store's account (removed when it has no name and no ID) and hands them all to web access and sharing.
  void SetRedactedAccount(web::RedactedAccount account);
  std::uint64_t sharing_memory_revision_ = ~0ull;
  community::CommunityRecipeService* community_ = nullptr;
  std::shared_ptr<CommunityKeepSet> community_keep_;
  bool community_no_runtime_installs_ = false;
  std::uint64_t community_revision_ = ~0ull;
  std::chrono::steady_clock::time_point community_refresh_at_{};
  std::string kit_view_manifest_;  // the kit whose view the model has
  bool kit_view_sent_ = false;
  // Publisher accounts: the player's sign-in and sign-out requests, and the accounts, publisher games
  // and sign-in page projected for Settings, the game page and the sign-in screen.
  void TickPublishers();
  PublisherAccounts* publisher_accounts_ = nullptr;
  // A sign-in asked for before the publisher's pack is loaded: only the pack has its page and can take the sign-in.
  // It waits for the pack's download and then for the runtime to load it, and the page opens by itself.
  struct PublisherSignInWait {
    runtime::Publisher publisher = runtime::Publisher::kRockstar;
    bool downloading = false;       // the self-update service looks for the pack first; then the runtime does
    bool asked_check = false;       // this wait asked for the pack check that is pending
    std::string download_error;     // why the download failed: shown unless the runtime can use a pack all the same
    std::uint64_t pack_check = 0;   // the RefreshPublishers whose answer ends the wait
    std::string failed;             // why the pack can't be used: the wait is over, Try again starts another
  };
  std::optional<PublisherSignInWait> publisher_sign_in_wait_;
  // The RefreshPublishers asked for when a pack's page couldn't be read: until it is done the page is the same one.
  std::uint64_t publisher_page_check_ = 0;
  void DropPublisherSignInWait();
  void BeginPublisherSignIn(const RuntimePublisherView& view);
  void FollowPublisherSignInWait(const RuntimeSnapshot& snapshot);
  LivePublisherSignIn PublisherSignInWaitView(const RuntimeSnapshot& snapshot) const;
  // The publisher game whose details page last asked the runtime to check its account: asked once per opening.
  std::pair<std::string, GameId> checked_publisher_details_;
  // The EA publisher account as last seen: the EA store's account is that account, so a change restores it again, a
  // sign-out signs the store out, and a pack that becomes ready restores a store left without it (TickPublishers).
  std::optional<EaPublisherSeen> ea_publisher_seen_;
  void FollowEaPublisher(const RuntimePublisherView& view);
  Simulation& model_;
  std::unique_ptr<stores::Registry> owned_stores_;
  stores::Registry& stores_;
  stores::DetailsSource* app_details_ = nullptr;  // Steam's
  steam::InstallService* installs_ = nullptr;
  // The install registry was checked against the PS5 titles' records once this session (InstallService::Recover).
  bool registry_reconciled_ = false;
  std::uint64_t install_revision_ = 0;
  std::uint64_t install_generation_ = 0;
  steam::CloudService* cloud_ = nullptr;
  std::uint64_t cloud_revision_ = 0;
  // Every installed game's location, managed and external; the folders of those available now, and
  // their volume ids, are what Prepare, Play and Cloud use.
  std::function<std::vector<installs::InstalledLocation>()> external_locations_;
  std::vector<installs::InstalledLocation> locations_;
  std::uint64_t locations_revision_ = 0;
  std::uint64_t runtime_locations_revision_ = 0;
  void ProjectLocations(const std::vector<steam::InstalledGame>& managed);
  // The Local store: model requests in, candidates and library changes out.
  void TickImports();
  stores::local::LocalLibrarySource* local_ = nullptr;
  std::uint64_t local_revision_ = 0;
  std::uint64_t local_games_revision_ = 0;
  std::chrono::steady_clock::time_point local_volumes_checked_at_{};
  std::vector<LiveExternalGame> external_projected_;
  // Removals asked for before the Local store's first snapshot reached the locations: until then a
  // game's folder (and so its PS5 title's removal first) isn't known.
  std::vector<GameId> held_import_removals_;
  // Copies and moves into Playden whose game's first runtime number waits for the runtime worker
  // (starting up, or in a batch): asked again on the next tick, in order.
  std::vector<ImportRequest> held_import_transfers_;
  // Games added to play in place, or moved into Playden, that join the preparation queue once their
  // folder is listed: true for a move, which waits for Playden's own folder.
  std::map<GameId, bool> prepare_after_import_;
  // Runtime calls whose game's first number waited for the runtime worker: made again on the next
  // tick, in order. The main thread never waits for that worker.
  std::vector<std::function<void()>> deferred_runtime_;
  void WithApp(const GameId& id, std::function<void(std::uint32_t)> use);
  // The player's add, copy, move and removal requests sent to the Local store, by request number,
  // until their outcome: a refusal reaches the model as a notice.
  std::map<std::uint64_t, ImportRequest> import_requests_;
  // Copies into Playden were reconciled with the install service after the first imports.json read.
  bool copies_reconciled_ = false;
  // Play and every preparation of a game playing from the drop folder (the player's Prepare,
  // Recreate bottle, the startup check of a title waiting for the PS5) wait for its files to be
  // opened (LocalLibrarySource::OpenForPlay); a failure stops them with the walk's sentence, and so
  // does an opening with no outcome within the timeout (its outcome may have left the store's list).
  enum class DropFolderNext { kPlay, kPrepare, kRecreate, kRegistrationCheck };
  struct DropFolderOpen {
    std::uint64_t request = 0;
    bool play = false, prepare = false, recreate = false, registration_check = false;
    std::chrono::steady_clock::time_point started;
  };
  std::map<GameId, DropFolderOpen> drop_folder_opens_;
  std::chrono::milliseconds drop_folder_open_timeout_ = std::chrono::seconds(60);
  // True when the request waits (or was stopped) for the drop folder.
  bool HoldForDropFolder(GameId id, DropFolderNext next);
  // Finished openings: their requests go on (into plays, prepares and direct submissions, with
  // their announce flag) or stop.
  void ReleaseDropFolderOpens(std::vector<GameId>& plays, std::vector<GameId>& prepares,
                              std::vector<std::pair<GameId, bool>>& submits);
  const installs::InstalledLocation* LocationOf(GameId id) const;
  // Whether Cloud saves apply to the game: a Cloud service exists and the game's store has them.
  bool CloudCapable(GameId id) const { return cloud_ && Traits(id.store).cloud_saves; }
  std::map<GameId, std::string> game_roots_;  // installed games' folders, for Prepare, Play and Cloud
  std::map<GameId, std::string> game_volumes_;  // installed games' volume ids
  // Steam's Windows launch options per game, from app details. A game Playden ships
  // no recipe for is prepared from them; Prepare waits while they are fetched.
  std::map<GameId, std::vector<steam::LaunchOption>> launch_options_;
  // Games whose Steam options are all for other branches: preparing may ask for the program.
  std::set<GameId> launches_any_branch_;
  // Steam's folder name for each game (installdir), from app details: a preparation records it for the title.
  std::map<GameId, std::string> steam_install_dirs_;
  // What each Steam game's store page says about Ubisoft Connect ("ubisoft" or "none"), once read this run
  // (RuntimePrepareRequest::store_publisher).
  std::map<GameId, std::string> store_publishers_;
  // What each Steam game's store page says about Denuvo ("denuvo" or "none"), once read this run
  // (RuntimePrepareRequest::store_drm).
  std::map<GameId, std::string> store_drm_;
  // The prepared games whose page was asked for to learn about Denuvo, and when the next may be.
  std::set<GameId> store_drm_backfilled_;
  std::chrono::steady_clock::time_point store_drm_backfill_at_{};
  std::map<GameId, std::string> launch_options_reason_;
  // The programs an installed game's own files name (GOG's play tasks), from its install record: Prepare uses them
  // signed out and offline. Refilled from every install snapshot; no sign-in or sign-out touches them.
  std::map<GameId, std::vector<stores::LaunchOption>> record_launches_;
  std::optional<std::uint64_t> record_launches_revision_;  // the install snapshot they were read from
  std::set<GameId> prepare_after_details_;
  // announce: tell the player when this preparation leaves the game ready to play
  // (waiting for the PS5 to register it); the startup check does not.
  // Queues a game's preparation, after asking Steam for its launch options when they are missing.
  void RequestPrepare(GameId id);
  void SubmitPrepare(GameId id, bool announce = true);
  RuntimeHost* runtime_ = nullptr;
  std::uint64_t runtime_revision_ = 0;
  std::uint64_t runtime_install_revision_ = 0;
  std::uint64_t runtime_cloud_revision_ = 0;
  std::string saves_root_;                    // per-game save state folders, on the primary drive
  // Save lifecycle around Play: games whose session just ended sync once their
  // folder is known; games syncing now cannot start.
  std::set<GameId> sync_after_session_;
  std::set<std::uint32_t> launcher_hints_told_;  // each once per Playden start
  std::set<std::uint32_t> setting_suggestions_told_;
  std::set<GameId> cloud_busy_;
  // Play requested but not yet visible in the runtime's launch state.
  std::set<GameId> play_queued_;
  std::uint64_t plays_requested_ = 0;
  // Play checks Cloud saves first: games waiting for that check (true once the
  // sync was issued), games whose check passed and can start, games the player
  // may start without syncing after a failed check, and what Play shows meanwhile.
  std::map<GameId, bool> sync_before_play_;
  std::vector<GameId> plays_ready_;
  // Plays that run a program from the game folder once (Simulation::TakeRuntimeSetupPrograms), until handed to the
  // runtime; a plain Play of the game drops its entry.
  std::map<GameId, std::string> setup_programs_;
  // Plays that ask the online bridge to join a lobby or invite friends (Simulation::TakeRuntimeOnlineLaunches), until
  // handed to the runtime; a Play of the game without one drops its entry.
  std::map<GameId, playden::runtime::OnlineLaunch> online_launches_;
  // Plays the player asked for past the untested notice (Simulation::TakeRuntimeUntestedSeen), until handed to the
  // runtime; a Play of the game without it drops its entry.
  std::set<GameId> untested_seen_;
  // What the latest Play of each game asked for besides the game (its program, its Join or Invite), until its outcome:
  // a Play held back for the untested notice goes on with it once the player says Play.
  std::map<GameId, std::pair<std::string, std::optional<playden::runtime::OnlineLaunch>>> untested_held_;
  std::set<GameId> play_without_sync_;
  // Games are prepared without a button press: once their download finishes (games
  // downloading now, then games waiting to be prepared), and when Play finds one not
  // prepared yet. Play then starts it once it is Ready; the refusal seen when Prepare
  // was queued tells a new refusal from an old one.
  std::set<GameId> downloading_;
  std::set<GameId> updating_;  // the install jobs that are updates of installed games
  std::set<GameId> moving_;    // the install jobs that move installed games to another drive
  // Installed games whose update finished: their store's details (launch options, update state) are asked again,
  // Steam's by TickAppDetails while signed in to Steam, other stores' by TickOtherDetails.
  std::set<GameId> refresh_details_;
  std::uint64_t licenses_read_ = 0;  // app::LibraryController::LicensesRead last seen
  std::vector<GameId> auto_prepare_;  // in the order their downloads (copies, imports) finished
  std::set<GameId> refresh_asked_;  // updated games whose setup for the new files was asked for (TickRuntime)
  std::optional<GameId> prepare_next_pending_;  // Prepare next on a game not in the runtime's queue yet
  std::vector<GameId> prepare_cancels_pending_;  // Cancel in Queue on a game whose number was being looked up
  struct PlayAfterPrepare {
    bool queued = false;
    bool seen_preparing = false;
    std::string refusal;
    std::uint64_t prepares_handled = 0;  // the worker's count when this prepare was queued
    std::chrono::steady_clock::time_point queued_at{};
    bool stops_when_ready = false;  // only the title's kit update was due: the player chooses whether to start it now
    std::string words = "Preparing…";  // what Play says meanwhile: preparing, updating or repairing the runtime
  };
  std::map<GameId, PlayAfterPrepare> play_after_prepare_;
  // Preparations the player started (Play, Prepare, a finished download): when one
  // ends waiting for the PS5, the model asks whether to quit to Home to play it.
  struct ReadyWatch {
    bool seen_preparing = false;
    std::chrono::steady_clock::time_point submitted_at{};
  };
  std::map<GameId, ReadyWatch> ready_watch_;
  std::vector<GameId> ready_notices_;  // ready to play, announced after the next projection
  // Recreate bottle: the PS5 title is removed with its saves kept, then the game is
  // prepared again (which brings the saves back). Results stay for the maintenance sheet.
  struct Recreate {
    std::uint64_t removals_before = 0;
    bool prepare_submitted = false;
    bool seen_preparing = false;
    std::string refusal;  // the game's Prepare refusal when it was submitted
    std::chrono::steady_clock::time_point submitted_at{};
  };
  std::map<GameId, Recreate> recreate_;
  std::uint64_t playden_removals_seen_ = 0;  // RuntimeSnapshot::playden_removals_handled already shown
  std::map<GameId, std::pair<bool, std::string>> recreate_results_;
  // Maintenance › Update runtime: the preparation Play runs first for a title on an older kit's runtime (RunPrepare's
  // update, with its settings republish), without starting the game. Results stay for the maintenance sheet.
  struct RuntimeUpdate {
    std::uint64_t prepares_handled = 0;  // the worker's count when it was asked for
    bool seen_preparing = false;
    std::chrono::steady_clock::time_point submitted_at{};
  };
  std::map<GameId, RuntimeUpdate> runtime_updates_;
  std::map<GameId, std::pair<bool, std::string>> runtime_update_results_;
  // The verified kit's capabilities, which gate Game settings rows.
  std::optional<std::vector<std::string>> kit_capabilities_;
  // Titles waiting for the PS5 when Playden started are checked once (query only).
  bool startup_awaiting_known_ = false;
  std::set<GameId> startup_awaiting_;
  // Changes when startup_awaiting_ does: its games' pages say Checking until their check is queued (#1449).
  std::uint64_t startup_awaiting_revision_ = 0;
  std::uint64_t runtime_awaiting_revision_ = 0;
  // The runtime's registered_serial this controller last acted on.
  std::uint64_t registered_serial_seen_ = 0;
  // Uninstall order: Cloud saves, then the PS5 title, then the download.
  UninstallFlow uninstalls_;
  void BeginUninstall(GameId id, bool delete_saves);
  void StopUninstall(GameId id, const std::string& reason);
  void TickUninstalls();
  // What a game's uninstall does now ("Waiting to uninstall" until its turn); empty without one.
  std::string UninstallStatus(GameId id) const;
  // Games whose files the install service is deleting (it lists them as installed no more), in the
  // order it deletes them, and the drives it has now.
  std::vector<GameId> files_deleting_;
  std::set<std::string> drives_present_;
  // The uninstalls with their status, in order, as last projected.
  std::vector<std::pair<GameId, std::string>> uninstall_statuses_;
  std::uint64_t kept_revision_ = 0;
  std::uint64_t trophies_serial_ = 0;
  std::map<GameId, std::vector<LiveTrophyEntry>> trophies_projected_;
  std::set<GameId> trophies_failed_projected_;
  std::vector<LiveKeptBottle> kept_projected_;
  std::vector<LiveLeftoverTitle> leftovers_projected_;
  // Games whose files are gone while their PS5 title stays (InstallService::Gone), and what that was checked against.
  std::set<GameId> gone_games_;
  std::map<GameId, std::string> gone_listed_;  // of those, the ones the registry still lists (as unavailable), by folder
  std::vector<std::pair<GameId, std::string>> gone_checked_titles_;
  std::vector<std::string> gone_checked_key_;
  std::chrono::steady_clock::time_point gone_checked_at_{};
  // Uninstalls asked for while the game's files were gone: only the PS5 title goes, never a download made since.
  std::set<GameId> title_only_uninstalls_;
  std::vector<LiveLeftoverDelete> leftover_deletions_projected_;
  std::vector<LiveKeptDelete> kept_deletions_projected_;
  bool force_kept_deletions_ = false;
  bool force_leftover_deletions_ = false;  // the model added its own queued rows: send the runtime's next list anyway
  std::map<std::uint32_t, GameId> kept_games_by_app_;  // each kept bottle's game, still known once it is deleted
  std::map<std::string, std::string> leftover_names_;
  std::map<GameId, std::string> play_notes_;
  std::uint64_t play_notes_revision_ = 0;
  std::uint64_t runtime_notes_revision_ = 0;
  std::map<GameId, CloudStatus> cloud_status_;
  // Cloud requests wait for the console to confirm the game's title is stopped:
  // asked once the activity check is queued, answered by a newer serial.
  struct HeldCloudRequest {
    CloudRequest request;
    bool asked = false;
    std::uint64_t after = 0;
  };
  std::vector<HeldCloudRequest> cloud_held_;
  // The Saves tab: its last result restored once; the quick check once per run and when the tab
  // opens (at most every two minutes); jobs wait for the console to say which titles run.
  std::string OnlineSteamClientUserdata(GameId id) const;
  std::optional<steam::CloudLocation> CloudLocationFor(GameId id, bool for_job) const;
  void QueueSavesJob(steam::CloudJobKind kind);
  struct PendingJob {
    steam::CloudJobKind kind = steam::CloudJobKind::kNone;
    std::vector<GameId> ids;
    bool asked = false;
    std::uint64_t after = 0;
    std::chrono::steady_clock::time_point deadline{};
  };
  std::optional<PendingJob> pending_job_;
  bool cloud_restored_ = false;
  bool startup_quick_check_ = false;
  std::optional<std::chrono::steady_clock::time_point> last_quick_check_;
  // Games whose title may have been running when a job started: they sync once it stops.
  std::set<GameId> after_play_;
  std::set<GameId> after_play_projected_;
  std::optional<std::chrono::steady_clock::time_point> after_play_checked_;
  // Games whose next Cloud result answers the player (a dialog may open); others are background.
  // The serial after which the game's next settled report answers the player's request.
  static constexpr std::uint64_t kNotDispatched = ~std::uint64_t{0};
  // How long a Cloud job waits for the console to say which games are stopped.
  static constexpr std::chrono::seconds kJobActivityWait{45};
  std::map<GameId, std::uint64_t> cloud_foreground_;
  void TickGate();
  // Games the gates refuse (sessions Playden knows of), read on the Cloud and install workers.
  std::mutex gate_mutex_;
  std::set<GameId> gate_blocked_;
  LiveSavesJob saves_job_;
  std::map<GameId, std::uint64_t> save_sizes_;
  std::optional<std::pair<GameId, runtime::LaunchState>> last_launch_;
  // Play history (#446): the runtime's last published change, and when TickRuntime last ran and last asked for a scan.
  std::uint64_t play_history_serial_ = 0;
  std::chrono::system_clock::time_point play_scan_checked_{};
  std::chrono::system_clock::time_point play_scan_asked_{};
  // A game whose title may be running: Cloud must not touch its saves.
  bool SessionActive(GameId id) const;
  std::chrono::steady_clock::time_point volume_refreshed_at_{};
  std::optional<std::chrono::steady_clock::time_point> licenses_notice_at_;  // when a license check starts showing
  DetailsPageAsks details_pages_;
  std::uint64_t requested_generation_ = 0;
  bool update_check_running_ = false;  // an installed-games update check the details service runs
  std::vector<GameId> update_check_ids_;  // its games, to start it again after a language change
  // The download language app details were last asked for: sizes follow it, so a change asks again.
  std::string requested_language_;
  bool reissue_after_language_ = false;
  stores::SteamAccount* service_ = nullptr;  // Steam's account, in the registry; null once shut down
  std::function<void(const std::string&)> auth_log_;  // sign-in steps and results (auth.log)
  std::unique_ptr<app::LibraryController> library_;
  std::unique_ptr<app::PersistenceController> persistence_;
  AuthState established_auth_ = AuthState::SignedOut;
  bool retry_saved_session_ = false;
  std::chrono::steady_clock::time_point retry_saved_session_at_{};
  steam::RequestId request_ = 0;
  std::uint64_t generation_ = 0;
  Phase phase_ = Phase::Idle;
  bool shut_down_ = false;  // Shutdown ran
  bool begin_after_clear_ = false;
  // A QR sign-in for an account that is already signed in: its library and organization stay, and
  // a cancel or failure goes back to the saved sign-in.
  bool reauthenticating_ = false;
  // The current sign-in uses the account name and password (the form, or its request).
  bool password_sign_in_ = false;
  bool begin_password_after_clear_ = false;
  std::array<std::int64_t, 9> tick_us_{};
};
}
