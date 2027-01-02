#include "homebrew/controller.hpp"
#include "homebrew/store_art.hpp"
#include "homebrew/program_icon.hpp"
#include "runtime/kit_version.h"
#include "runtime/publisher_detect.h"
#include "diagnostics/redaction.h"
#include "platform/secret.h"
#include "platform/usb_mount.h"
#include "steam/backend/workshop_listing_service.h"
#include "steam/install_volumes.h"
#include "steam/secret.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <utility>

namespace playden::homebrew {
namespace {
// RuntimeHost names games by runtime number (a Steam game's app ID); 0 stands for no game, as it
// did. For a call: the game's number, given out on first use. Nothing when the runtime has none for
// it (RuntimeHost logs why to the runtime log); the call is then not made. A first number that
// would wait for the runtime worker is not given out: *busy says to ask again later. This is the
// one for the main thread, which never waits for the runtime worker.
std::optional<std::uint32_t> RuntimeApp(RuntimeHost& runtime, const GameId& id, bool* busy) {
  *busy = false;
  if (id == GameId{}) return 0u;
  return runtime.RuntimeNumberFor(id, busy);
}
// For a store's own worker thread, which may wait for the runtime worker (never the main thread).
std::optional<std::uint32_t> RuntimeAppWaiting(RuntimeHost& runtime, const GameId& id) {
  if (id == GameId{}) return 0u;
  return runtime.RuntimeNumberFor(id);
}
// For lookups in a runtime snapshot's number-keyed fields: a game with no number finds nothing there.
std::uint32_t NumberIn(const RuntimeSnapshot& snapshot, const GameId& id) {
  if (const auto app = id.steam_app()) return *app;
  for (const auto& [number, game] : snapshot.runtime_games)
    if (game == id) return number;
  return 0;
}
// The game a number in a runtime snapshot stands for.
GameId GameIn(const RuntimeSnapshot& snapshot, std::uint32_t number) {
  const auto found = snapshot.runtime_games.find(number);
  return found != snapshot.runtime_games.end() ? found->second : GameId::Steam(number);
}
bool IsNumber(const RuntimeSnapshot& snapshot, const std::optional<std::uint32_t>& number, const GameId& id) {
  return number && GameIn(snapshot, *number) == id;
}
std::unique_ptr<stores::Registry> SteamRegistry(steam::AuthBackend& backend, SessionRepository& repository,
                                                LibraryService* library_service, steam::AppDetailsService* app_details,
                                                std::function<void(const std::string&)> auth_log) {
  auto registry = std::make_unique<stores::Registry>();
  registry->Add(std::make_unique<stores::SteamAccount>(backend, repository, std::move(auth_log)));
  if (library_service) registry->Add(std::make_unique<stores::SteamLibrarySource>(*library_service));
  if (app_details) registry->Add(std::make_unique<stores::SteamDetailsSource>(*app_details));
  return registry;
}
}  // namespace
std::string TitleStoreSuffix(Store store) {
  if (store == Store::kLocal) return {};
  return " (" + std::string(Traits(store).name) + ")";
}
Controller::Controller(Simulation& model, stores::Registry& stores, app::PersistenceService* persistence_service,
                       steam::InstallService* installs, steam::CloudService* cloud, RuntimeHost* runtime,
                       std::function<void(const std::string&)> auth_log)
    : model_(model), stores_(stores), installs_(installs), cloud_(cloud), runtime_(runtime), auth_log_(std::move(auth_log)) {
  Start(persistence_service);
}
Controller::Controller(Simulation& model, steam::AuthBackend& backend, SessionRepository& repository,
                       LibraryService* library_service, app::PersistenceService* persistence_service,
                       steam::AppDetailsService* app_details, steam::InstallService* installs,
                       steam::CloudService* cloud, RuntimeHost* runtime,
                       std::function<void(const std::string&)> auth_log)
    : model_(model), owned_stores_(SteamRegistry(backend, repository, library_service, app_details, auth_log)),
      stores_(*owned_stores_), installs_(installs), cloud_(cloud), runtime_(runtime), auth_log_(std::move(auth_log)) {
  Start(persistence_service);
}
void Controller::SetPersistenceLog(std::function<void(const std::string&)> log) {
  persistence_log_ = std::move(log);
  if (persistence_) persistence_->SetLog(persistence_log_);
}

void Controller::Start(app::PersistenceService* persistence_service) {
  if (model_.state().simulation_mode) return;
  app_details_ = stores_.details(Store::kSteam);
  if (auto* steam = stores_.library(Store::kSteam)) {
    library_ = std::make_unique<app::LibraryController>(model_, *steam);
  }
  service_ = stores_.steam_account();
  phase_ = Phase::Restore;
  Update(AuthState::Restoring,{},true);
  if(persistence_service) {
    persistence_=std::make_unique<app::PersistenceController>(model_,*persistence_service);
    persistence_->SetLog(persistence_log_);
  }
  request_ = service_->RestoreSession();
  // Every other store's saved sign-in restores next to Steam's.
  for (auto* account : stores_.accounts())
    if (account && account->store() != Store::kSteam) other_accounts_.push_back({account});
  for (auto& other : other_accounts_) {
    AccountUpdate update;
    update.authentication = AuthState::Restoring;
    UpdateOther(other, std::move(update));
    other.request = other.account->RestoreSession();
    // Refused (its worker is gone): nothing will answer.
    if (!other.request) UpdateOther(other, {});
  }
  // Every other store's library loads now, next to Steam's.
  if (library_)
    for (auto* source : stores_.libraries())
      if (source->store() != Store::kSteam) library_->AddSource(*source);
  if (cloud_)
    // On the Cloud worker, just before a job checks a game: never while its title may run.
    cloud_->SetGate([this](GameId id) {
      {
        std::lock_guard<std::mutex> lock(gate_mutex_);
        if (gate_blocked_.count(id)) return false;
      }
      // Only Steam's games have Cloud saves: another store's game needs no runtime number here.
      if (!CloudCapable(id) || !runtime_) return true;
      bool busy = false;
      const auto app = RuntimeApp(*runtime_, id, &busy);
      return app && runtime_->ActivityNow(*app, std::chrono::seconds(5)) == runtime::NativeActivity::kStopped;
    });
  if (installs_)
    // On the install worker, just before an update puts a game's files in place: never while its title runs
    // or starts, or when the console doesn't answer (kUnknown). The service has locked the game already, and
    // Play checks that lock after marking the game as starting (TickRuntime), so neither slips past the other.
    installs_->SetApplyGate([this](GameId id) {
      using Answer = installs::ApplyAnswer;
      {
        std::lock_guard<std::mutex> lock(gate_mutex_);
        if (gate_blocked_.count(id)) return Answer::kGameRunning;
      }
      if (!runtime_) return Answer::kApply;
      bool busy = false;
      const auto app = RuntimeApp(*runtime_, id, &busy);
      if (!app) return Answer::kUnknown;
      // A console that doesn't answer may take the whole wait each time: asked again only after a longer one.
      switch (runtime_->ActivityNow(*app, std::chrono::seconds(5))) {
        case runtime::NativeActivity::kStopped: return Answer::kApply;
        case runtime::NativeActivity::kUnknown: return Answer::kUnknown;
        default: return Answer::kGameRunning;
      }
    });
}
Controller::~Controller() { Shutdown(); }
bool Controller::HandOverForHome(const GameId& game) {
  if (!runtime_) return false;
  bool busy = false;
  const auto app = RuntimeApp(*runtime_, game, &busy);
  if (!app || *app == 0) return false;
  return runtime_->HandOverForHome(*app, std::chrono::seconds(10));
}

void Controller::Shutdown() {
  if (shut_down_) return;
  shut_down_ = true;
  if (recipe_imports_) recipe_imports_->Close();
  // The model reads recipe objects through the service, which its owner shuts down after this.
  if (community_) {
    model_.SetCommunityRecipeLoader({});
    community_ = nullptr;
  }
  // Preserve a confirmed sign-out queued by the last input frame before exit.
  if (service_)
    for (const auto action : model_.TakeServiceActions()) {
      if (action.store == Store::kSteam && (action == ServiceAction::SignOut || action == ServiceAction::SwitchAccount) &&
          phase_!=Phase::ClearLibrary && phase_!=Phase::ClearOrganization && phase_!=Phase::SignOut) SignOut(false);
      // Turned off just before quitting: the saved token must still go.
      if (action.store == Store::kSteam && action == ServiceAction::StaySignedIn && stay_signed_in_)
        stay_signed_in_(model_.state().stay_signed_in);
      if (action.store != Store::kSteam && action == ServiceAction::SignOut)
        if (auto* other = FindOtherAccount(action.store); other && !other->signing_out) {
          if (other->request) other->account->Cancel(other->request);
          other->request = 0;
          other->signing_out = true;
          other->account->SignOut();
        }
    }
  begin_after_clear_=false;
  // Each step is logged before it starts and with its time after, so a hang shows where it stopped.
  const auto step = [this](const char* name, const auto& work) {
    if (shutdown_log_) shutdown_log_(std::string("shutdown ") + name + " start");
    const auto started = std::chrono::steady_clock::now();
    work();
    if (shutdown_log_)
      shutdown_log_(std::string("shutdown ") + name + " ms=" +
                    std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - started).count()));
  };
  // The server source may inspect the install snapshot for its fallback payload.
  if(download_servers_) step("download-servers", [&] { download_servers_->Shutdown(); });
  if(friends_) step("friends", [&] { friends_->Shutdown(); });
  // Before web access's workers are joined: GOG's phone relay closes, and every other store's account stops, which
  // answers a phone post still waiting for its sign-in (GogAccount::SignInWithCode). A sign-out asked for above
  // still runs.
  for (auto& other : other_accounts_) {
    if (other.request) other.account->Cancel(other.request);
    other.request = 0;
    other.signing_in = false;
  }
  if (gog_relay_) gog_relay_->Close();
  for (auto& other : other_accounts_)
    step(("account-" + std::string(Traits(other.account->store()).key)).c_str(), [&] { other.account->Shutdown(); });
  if(web_) step("web", [&] { web_->Shutdown(); });
  if(library_) step("library", [&] { library_->Shutdown(); library_->Tick(); AdvanceClear(); });
  if(persistence_) step("persistence", [&] { persistence_->FlushAndShutdown(); AdvanceOrganizationClear(); });
  if(app_details_) step("details", [&] { app_details_->Shutdown(); });
  for (auto* details : stores_.details_sources())
    if (details->store() != Store::kSteam && other_details_.count(details->store()))
      step(("details-" + std::string(Traits(details->store()).key)).c_str(), [&] { details->Shutdown(); });
  // A copy or move waiting for the runtime (RuntimeHost::Relocate) stops waiting first, so the
  // install service and the Local store's worker it blocks are joined at once; it resumes at the
  // next start.
  if(runtime_) runtime_->BeginClosing();
  // The install service stops whether or not a Steam account is registered: its Local copy runner
  // calls into the Local store, which the caller destroys after this (host.cpp, ps5.cpp).
  if(installs_) step("installs", [&] { installs_->Shutdown(); });
  if(cloud_) step("cloud", [&] { cloud_->Shutdown(); });
  if(runtime_) step("runtime", [&] {
    // Play on a game waiting for the PS5 quits to Home: the game's start there may lack its sign-in.
    if(model_.state().quit_to_home)
      runtime_->ReportHomeStartsAtQuit(NumberIn(*runtime_->Shared(), model_.state().quit_to_home_game));
    runtime_->Shutdown();
  });
  persistence_.reset();
  library_.reset();
  if (!service_) return;
  service_->Shutdown();
  service_ = nullptr;
  phase_ = Phase::Idle;
  Update(AuthState::SignedOut,{},true);
}
void Controller::Update(AuthState state,const std::string& error,bool clear,const std::string& challenge,
                        SignInStep step,const steam::SteamEvent* prompt,bool storage_full,bool restoring) {
  AccountUpdate update;
  update.authentication = state;
  update.id = clear ? std::string{} : model_.state().account().id;
  update.display_name = clear ? std::string{} : model_.state().account().display_name;
  update.error = error; update.challenge_url = challenge; update.clear_library = clear;
  update.sign_in = step;
  update.storage_full = storage_full;
  update.restoring = restoring;
  if (prompt) {
    update.email_domain = prompt->email_domain;
    update.code_allowed = prompt->code_allowed;
    update.code_is_email = prompt->code_is_email;
    update.code_rejected = prompt->kind == steam::SteamEventKind::kCodeRejected;
  }
  model_.UpdateAccount(std::move(update));
}
void Controller::Begin() { Begin(model_.state().sign_in_password); }
void Controller::Begin(bool password) {
  if (retry_saved_session_) {
    if (phase_ == Phase::Idle) Restore();
    return;
  }
  if (phase_ == Phase::SignOut || phase_==Phase::ClearLibrary || phase_==Phase::ClearOrganization) {
    begin_after_clear_ = true; begin_password_after_clear_ = password; return;
  }
  if(!model_.state().account().id.empty() && established_auth_==AuthState::Offline) { Restore();return; }
  if(!model_.state().account().id.empty() && established_auth_==AuthState::SignedIn) {
    SignOut(true); begin_password_after_clear_ = password; return;
  }
  if(library_) library_->Reset();
  if(persistence_) persistence_->Reset();
  phase_ = Phase::SignIn;
  password_sign_in_ = password;
  if (password) {
    // The form waits for the player; nothing runs until Sign in.
    if (request_) service_->Cancel(request_);
    request_ = 0;
    Update(AuthState::Waiting,{},true,{},SignInStep::Password);
    return;
  }
  request_ = service_->BeginQrSignIn();
  Update(AuthState::Waiting,{},true);
}
void Controller::UseMethod(bool password) {
  if (phase_ != Phase::SignIn) { Begin(password); return; }
  password_sign_in_ = password;
  if (password) {
    if (request_) service_->Cancel(request_);
    request_ = 0;
    Update(AuthState::Waiting,{},!reauthenticating_,{},SignInStep::Password);
  } else {
    request_ = service_->BeginQrSignIn();
    Update(AuthState::Waiting,{},!reauthenticating_);
  }
}
void Controller::BeginPassword() {
  auto credentials = model_.TakeSignInCredentials();
  if (!credentials) return;
  const bool ready = phase_ == Phase::SignIn || (phase_ == Phase::Idle && model_.state().account().id.empty());
  if (!ready || credentials->account_name.empty() || credentials->password.empty()) {
    steam::ZeroizeSecret(credentials->password);
    Update(model_.state().account().authentication == AuthState::Failed ? AuthState::Failed : AuthState::Waiting,
           {},false,{},SignInStep::Password);
    return;
  }
  if (phase_ == Phase::Idle) {
    if(library_) library_->Reset();
    if(persistence_) persistence_->Reset();
  }
  phase_ = Phase::SignIn;
  password_sign_in_ = true;
  request_ = service_->BeginCredentialSignIn(std::move(credentials->account_name), std::move(credentials->password));
  steam::ZeroizeSecret(credentials->password);
  Update(AuthState::Waiting,{},!reauthenticating_,{},SignInStep::Submitting);
}
void Controller::Reauthenticate() {
  if (phase_ != Phase::Idle || model_.state().account().id.empty()) return;
  reauthenticating_ = true;
  phase_ = Phase::SignIn;
  password_sign_in_ = model_.state().sign_in_password;
  if (password_sign_in_) {
    request_ = 0;
    Update(AuthState::Waiting,{},false,{},SignInStep::Password);
    return;
  }
  request_ = service_->BeginQrSignIn();
  Update(AuthState::Waiting);
}
void Controller::Restore(bool quiet) {
  if(library_) library_->Reset();
  phase_=Phase::Restore;request_=service_->RestoreSession();
  // A retry every few seconds that flipped to Restoring and back would move the screen and close
  // the focus of a list opened from it (Installed games on a full console storage).
  if (!quiet) Update(AuthState::Restoring);
}
void Controller::SignOut(bool switch_account) {
  if(phase_==Phase::ClearLibrary || phase_==Phase::ClearOrganization || phase_==Phase::SignOut) return;
  if (download_servers_) download_servers_->Invalidate();
  retry_saved_session_ = false;
  begin_after_clear_ = switch_account;
  begin_password_after_clear_ = model_.state().sign_in_password;
  request_ = 0;
  if(library_) { phase_=Phase::ClearLibrary;library_->Clear(); }
  else BeginOrganizationClear();
  Update(AuthState::SigningOut);
}
void Controller::AdvanceClear() {
  if(phase_!=Phase::ClearLibrary || !library_) return;
  const auto result=library_->TakeClearResult();
  if(!result) return;
  if(*result==steam::LibraryError::kNone) {
    BeginOrganizationClear();
  } else {
    phase_=Phase::Idle;begin_after_clear_=false;
    Update(model_.state().account().id.empty()?AuthState::Failed:established_auth_,
           "Sign-out failed. Your saved library remains. Retry sign-out in Settings.");
  }
}
void Controller::BeginOrganizationClear() {
  if(persistence_) {phase_=Phase::ClearOrganization;persistence_->Clear();}
  else {phase_=Phase::SignOut;service_->SignOut();}
}
void Controller::AdvanceOrganizationClear() {
  if(phase_!=Phase::ClearOrganization || !persistence_) return;
  const auto result=persistence_->TakeClearResult();
  if(!result) return;
  if(*result==StorageError::kNone) {phase_=Phase::SignOut;service_->SignOut();}
  else {
    phase_=Phase::Idle;begin_after_clear_=false;
    Update(model_.state().account().id.empty()?AuthState::Failed:established_auth_,
           "Sign-out failed. Your saved organization remains. Retry sign-out in Settings.");
  }
}
void Controller::Tick() {
  if (!service_) return;
  model_.SetWallClock(std::chrono::duration_cast<std::chrono::seconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
  for (const auto request : model_.TakeServiceActions()) {
    // Another store's account acts through its own driver; a store without one has nothing to act on.
    if (request.store != Store::kSteam) {
      if (auto* other = FindOtherAccount(request.store)) OtherAccountAction(*other, request.action);
      continue;
    }
    switch (request.action) {
      case ServiceAction::BeginQr: Begin(false); break;
      case ServiceAction::Reauthenticate: Reauthenticate(); break;
      case ServiceAction::UsePassword: UseMethod(true); break;
      case ServiceAction::UseQr: UseMethod(false); break;
      case ServiceAction::BeginPassword: BeginPassword(); break;
      case ServiceAction::SubmitCode:
        if (auto code = model_.TakeGuardCode()) {
          if (phase_ == Phase::SignIn && password_sign_in_ && request_) service_->SubmitGuardCode(std::move(*code));
          steam::ZeroizeSecret(*code);
        }
        break;
      case ServiceAction::CancelQr:
        // Stop automatic retries while preserving the need to restore the
        // saved account when the user chooses Connect again.
        retry_saved_session_at_ = std::chrono::steady_clock::time_point::max();
        if (phase_ == Phase::SignIn && reauthenticating_) {
          // Back to the saved sign-in; nothing was cleared.
          service_->Cancel(request_);
          reauthenticating_ = false;
          Restore();
          break;
        }
        if (phase_ == Phase::SignIn && !request_) {
          // The password form, with nothing sent to Steam yet.
          phase_ = Phase::Idle;
          if(library_) library_->Reset();
          if(persistence_) persistence_->Reset();
          Update(AuthState::Cancelled,{},!retry_saved_session_);
          break;
        }
        if (phase_ == Phase::SignIn || phase_ == Phase::Restore) {
          service_->Cancel(request_);
          if(library_) library_->Reset();
          if(persistence_) persistence_->Reset();
          Update(AuthState::Cancelled,{},!retry_saved_session_);
        }
        break;
      case ServiceAction::SignOut: SignOut(false); break;
      case ServiceAction::SwitchAccount: SignOut(true); break;
      case ServiceAction::StaySignedIn:
        if (stay_signed_in_) stay_signed_in_(model_.state().stay_signed_in);
        break;
      case ServiceAction::RefreshLibrary:
        // The EA store left without its account at its restore (the runtime host busy, EA not reached) has no
        // Settings row of its own to retry from: the Library's refresh reads the EA sign-in again.
        if (auto* ea = FindOtherAccount(Store::kEa); ea && !ea->request && !ea->signing_in && !ea->signing_out &&
                                                     (ea->state == AuthState::Failed || ea->state == AuthState::Offline)) {
          if (const auto request = ea->account->Reconnect()) {
            ea->request = request;
            AccountUpdate update;
            update.authentication = AuthState::Restoring;
            update.id = model_.state().account(Store::kEa).id;
            update.display_name = model_.state().account(Store::kEa).display_name;
            UpdateOther(*ea, std::move(update));
          }
        }
        if (phase_ == Phase::Idle && !model_.state().account().id.empty()) {
          if(library_) {
            if(established_auth_==AuthState::Offline || library_->NeedsRenewal()) Restore();
            else library_->Refresh();
          } else model_.UpdateLibrary({{},false,"Library sync is unavailable. Try again later.",
                                        model_.state().library_offline,model_.state().account().cache_available,{}});
        } else if (library_ && model_.state().account().id.empty()) {
          // Without Steam, the other stores' libraries still refresh.
          library_->Refresh();
        }
        break;
    }
  }
  if (retry_saved_session_ && phase_ == Phase::Idle &&
      std::chrono::steady_clock::now() >= retry_saved_session_at_) Restore(true);
  auto mark = std::chrono::steady_clock::now();
  const auto lap = [&](std::size_t index) {
    const auto now = std::chrono::steady_clock::now();
    tick_us_[index] = std::chrono::duration_cast<std::chrono::microseconds>(now - mark).count();
    mark = now;
  };
  for (const auto& event : service_->Pump(16)) Apply(event);
  for (auto& other : other_accounts_) {
    auto events = other.account->PumpEvents(16);
    for (auto& event : events) {
      Apply(other, event);
      platform::ZeroizeSecret(event.user_id);
    }
  }
  lap(0);
  if(library_) { library_->Tick();AdvanceClear(); }
  TickLicenseChanges();
  lap(1);
  if(persistence_) { persistence_->Tick();AdvanceOrganizationClear(); }
  lap(2);
  TickAppDetails();
  TickOtherDetails();
  lap(3);
  TickStoreDetails();
  lap(4);
  TickImports();
  TickInstalls();
  TickDownloadServers();
  TickWorkshop();
  TickFriends();
  TickWebAccess();
  TickGogRelay();
  TickSteamPersona();
  TickSelfUpdate();
  lap(5);
  TickGate();
  TickCloud();
  lap(6);
  // Before the runtime: a Play refused for a missing account asks about a game the model knows is the publisher's.
  TickPublishers();
  TickRuntime();
  TickCommunity();
  TickSharing();
  lap(7);
  TickUninstalls();
  lap(8);
}
namespace {
bool PreparedStore(community::RecipeStore& store) {
  if (store.prepared()) return true;
  std::string ignored;
  return store.Prepare(&ignored);
}
}  // namespace

std::function<std::optional<std::set<std::string>>()> CommunityKeepCallback(std::shared_ptr<CommunityKeepSet> keep) {
  return [keep = std::move(keep)]() -> std::optional<std::set<std::string>> {
    // Not known yet (the runtime is starting, or its install records can't be read): nothing is collected.
    std::lock_guard<std::mutex> lock(keep->mutex);
    return keep->revisions;
  };
}

std::function<std::optional<std::string>(std::string_view)> CommunityRecipeBytes(std::shared_ptr<community::RecipeStore> objects) {
  return [objects = std::move(objects)](std::string_view revision_or_prefix) -> std::optional<std::string> {
    if (!objects || !PreparedStore(*objects)) return std::nullopt;
    if (runtime::IsCommunityRevision(revision_or_prefix)) return objects->ReadObject(revision_or_prefix);
    if (!runtime::IsCommunityRevisionPrefix(revision_or_prefix)) return std::nullopt;
    const auto revision = objects->FindObjectByPrefix(revision_or_prefix);
    return revision ? objects->ReadObject(*revision) : std::nullopt;
  };
}

std::optional<std::set<std::string>> CommunityKeepRevisions(const Simulation& model, const RuntimeSnapshot* runtime,
                                                           bool has_runtime, bool no_runtime_installs) {
  if (!has_runtime) return no_runtime_installs ? model.CommunityChoicesInUse() : std::nullopt;
  if (!runtime || runtime->status != RuntimeHostStatus::kReady || !runtime->installs_known) return std::nullopt;
  auto keep = model.CommunityChoicesInUse();
  if (keep) keep->insert(runtime->community_references.begin(), runtime->community_references.end());
  return keep;
}

void Controller::SetCommunityRecipes(community::CommunityRecipeService* service, std::shared_ptr<CommunityKeepSet> keep,
                                     bool no_runtime_installs) {
  community_ = service;
  community_keep_ = std::move(keep);
  community_no_runtime_installs_ = no_runtime_installs;
  community_revision_ = ~0ull;
  // An object is read once per revision (≤ 16 KB, checked against its hash) and kept by the model.
  if (service)
    model_.SetCommunityRecipeLoader([service](const std::string& revision) { return service->LoadRecipe(revision); });
  else
    model_.SetCommunityRecipeLoader({});
}

void Controller::TickCommunity() {
  if (!community_) return;
  const auto now = std::chrono::steady_clock::now();
  // The Install sheet opened, or every half hour: the service refreshes when its copy is a day old.
  bool refresh = model_.TakeCommunityRefreshRequest();
  if (community_refresh_at_ == std::chrono::steady_clock::time_point{}) community_refresh_at_ = now + std::chrono::minutes(30);
  else if (now >= community_refresh_at_) {
    community_refresh_at_ = now + std::chrono::minutes(30);
    refresh = true;
  }
  if (refresh) community_->RequestRefresh(false);
  const auto snapshot = community_->Snapshot();
  if (snapshot->revision != community_revision_) {
    community_revision_ = snapshot->revision;
    CommunityCatalog catalog;
    catalog.release_tag = snapshot->release_tag;
    catalog.fetched_at = snapshot->fetched_at;
    catalog.votes_generated_at = snapshot->votes_generated_at;
    catalog.refreshing = snapshot->refreshing;
    catalog.last_error = snapshot->last_error;
    catalog.names = snapshot->game_names;
    if (snapshot->compat) {
      auto& list = catalog.compat.emplace();
      for (const auto& [game, listed] : *snapshot->compat) list[game] = CommunityListing{listed.status, listed.reports, listed.notes, listed.retest, listed.fixed_in};
    }
    // By the game they are for: the model gives each library game the recipes of its GameRef (a Steam game's app ID,
    // an imported game's Steam app ID), so a Steam app ID set later finds them without a new catalog.
    for (const auto& [game, summaries] : snapshot->games) {
      auto& offers = catalog.games[game];
      for (const auto& summary : summaries) {
        CommunityRecipeOffer offer;
        offer.id = summary.id;
        offer.title = summary.title;
        offer.status = summary.status;
        offer.author = summary.author;
        offer.contributors = summary.contributors;
        offer.tested_kit = summary.tested_kit;
        offer.min_kit = summary.min_kit;
        offer.tested_firmware = summary.tested_firmware;
        offer.tested_date = summary.tested_date;
        offer.notes = summary.notes;
        offer.revision = summary.revision;
        offer.flags = summary.flags;
        if (summary.votes) {
          offer.has_votes = summary.votes->up + summary.votes->down > 0;
          offer.votes_up = summary.votes->up;
          offer.votes_down = summary.votes->down;
          offer.verified = summary.votes->verified;
          offer.author_account = summary.votes->author == "account";
          offer.author_trusted = offer.author_account && summary.votes->author_trusted;
        }
        offers.push_back(std::move(offer));
      }
    }
    model_.UpdateCommunityCatalog(std::move(catalog));
  }
  // What the cache must keep: the installed games' recipes and every choice (saved or pending). The Mac
  // host never has a runtime, so there are no installed games' records; on the console a missing
  // runtime (no root access, no data folder) means they are unknown: nothing is collected then, nor
  // before the runtime knows its installs, nor when the game settings could not be read.
  if (!community_keep_) return;
  const auto shared = runtime_ ? runtime_->Shared() : nullptr;
  auto keep = CommunityKeepRevisions(model_, shared.get(), runtime_ != nullptr, community_no_runtime_installs_);
  std::lock_guard<std::mutex> lock(community_keep_->mutex);
  // Recipes imported over web access stay until Playden closes, even before a game chooses them. Read under the keep
  // set's lock: an import adds its revision there before it takes that lock, so this never drops one.
  if (keep && recipe_imports_)
    for (const auto& revision : recipe_imports_->Revisions()) keep->insert(revision);
  community_keep_->revisions = std::move(keep);
}

void Controller::TickSharing() {
  if (!sharing_) {
    // Without a service (tests, a build without one) requests have nowhere to go.
    (void)model_.TakeSharingRequests();
    return;
  }
  for (auto& request : model_.TakeSharingRequests()) sharing_->Submit(std::move(request));
  for (const auto& result : sharing_->TakeResults()) model_.ApplySharingResult(result);
  if (const auto revision = sharing_->MemoryRevision(); revision != sharing_memory_revision_) {
    sharing_memory_revision_ = revision;
    if (auto memory = sharing_->Memory()) model_.UpdateVoteMemory(std::move(*memory));
  }
}

std::string Controller::LastTickProfile() const {
  static const char* const kNames[] = {"auth", "library", "persistence", "details", "store", "installs", "cloud", "runtime",
                                       "uninstalls"};
  std::string out;
  for (std::size_t index = 0; index < tick_us_.size(); ++index)
    if (tick_us_[index] >= 1000) out += std::string(out.empty() ? "" : " ") + kNames[index] + "=" + std::to_string(tick_us_[index] / 1000);
  return out;
}
bool Controller::SessionActive(GameId id) const {
  if (!runtime_) return false;
  const auto snapshot_shared = runtime_->Shared();
  const auto& snapshot = *snapshot_shared;
  // Until the runtime has started, a session pending from before a restart is
  // not known yet: no game's saves move.
  if (snapshot.status == RuntimeHostStatus::kStarting) return true;
  if (play_queued_.count(id)) return true;
  if (!snapshot.launch || snapshot.launch->game != id) return false;
  using runtime::LaunchState;
  const auto state = snapshot.launch->state;
  return state == LaunchState::kReadyToHandoff || state == LaunchState::kLaunching || state == LaunchState::kRunning;
}
// An Online game reads its Steam storage (ISteamRemoteStorage files, Cloud names without a root) where Valve's client
// keeps it: userdata/<Steam3 account ID> in the client's folder, not the emulator's folder in the bottle (#1435). The
// Cloud service adds the account it syncs as. Empty for any other game.
std::string Controller::OnlineSteamClientUserdata(GameId id) const {
  if (id.store != Store::kSteam || !runtime_ || !model_.SteamFeaturesOnline(id)) return {};
  const auto folder = runtime_->Shared()->steam_client_folder;
  return folder.empty() ? std::string() : folder + "/userdata";
}

std::optional<steam::CloudLocation> Controller::CloudLocationFor(GameId id, bool for_job) const {
  // A store without Cloud saves has nothing to sync: every request for its games is answered as such.
  if (saves_root_.empty() || !Traits(id.store).cloud_saves) return std::nullopt;
  steam::CloudLocation location{id, {}, saves_root_ + "/" + ToKey(id)};
  if (const auto root = game_roots_.find(id); root != game_roots_.end()) {
    location.game_root = root->second;
    // A prepared game keeps its Windows-folder saves in its private bottle, also while its
    // PS5 title waits for registration: the bottle is complete and the game runs from Home.
    if (runtime_) {
      const auto installs_shared = runtime_->Shared();
      // A title made for another folder (its game moved drives) is about to be replaced: only check.
      for (const auto& view : installs_shared->installs)
        if (view.game == id && (view.state == runtime::PreparationState::kReady || view.awaiting_registration) &&
            (view.install_path.empty() || view.install_path == root->second))
          location.prefix_root = view.prefix_root;
    }
    // Not set up yet (or still being prepared): there is no bottle the game reads, so Cloud only
    // checks. Saves written anywhere else were never seen by the game (Mullet Mad Jack, #72).
    if (location.prefix_root.empty()) location.check_only = true;
    else location.steam_client_userdata = OnlineSteamClientUserdata(id);
    return location;
  }
  // An uninstalled game's kept bottle: no game folder; a job only checks it.
  if (runtime_) {
    const auto kept_bottles_shared = runtime_->Shared();
    for (const auto& kept : kept_bottles_shared->kept_bottles)
      if (kept.game == id && !kept.data_root.empty()) {
        location.prefix_root = kept.data_root + "/library/prefixes/game";
        location.steam_client_userdata = OnlineSteamClientUserdata(id);
        location.check_only = for_job;
        return location;
      }
  }
  return std::nullopt;
}

void Controller::QueueSavesJob(steam::CloudJobKind kind) {
  if (!cloud_ || saves_root_.empty()) return;
  if (cloud_->Snapshot().job.kind != steam::CloudJobKind::kNone) return;
  if (pending_job_ && (pending_job_->kind == kind || kind == steam::CloudJobKind::kQuickCheck)) return;
  PendingJob job;
  job.kind = kind;
  for (const auto& [id, root] : game_roots_)
    if (CloudCapable(id)) job.ids.push_back(id);
  if (runtime_) {
    const auto kept_bottles_shared = runtime_->Shared();
    for (const auto& kept : kept_bottles_shared->kept_bottles)
      if (!game_roots_.count(kept.game) && CloudCapable(kept.game)) job.ids.push_back(kept.game);
  }
  job.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
  pending_job_ = std::move(job);
  if (kind == steam::CloudJobKind::kQuickCheck) last_quick_check_ = std::chrono::steady_clock::now();
  if (runtime_) runtime_->MeasureSaves();
}

void Controller::TickGate() {
  // Games whose sessions Playden knows about, for the gates on the Cloud and install workers.
  std::set<GameId> blocked;
  for (const auto& [id, root] : game_roots_)
    if (SessionActive(id)) blocked.insert(id);
  std::lock_guard<std::mutex> lock(gate_mutex_);
  gate_blocked_ = std::move(blocked);
}
void Controller::TickCloud() {
  if (!cloud_) return;
  if (!cloud_restored_ && !saves_root_.empty()) {
    // The last result of every game, so the Saves tab shows them at once.
    cloud_->Restore(saves_root_);
    cloud_restored_ = true;
  }
  for (const auto id : cloud_->TakeDeferred()) after_play_.insert(id);
  const auto now = std::chrono::steady_clock::now();
  const bool signed_in = model_.state().account().authentication == AuthState::SignedIn;
  auto requests = model_.TakeCloudRequests();
  std::vector<CloudRequest> transfers;
  for (const auto& request : requests) {
    switch (request.kind) {
      case CloudRequestKind::QuickCheck:
        // Opening Saves checks what may have changed, at most every two minutes.
        if (signed_in && (!last_quick_check_ || now - *last_quick_check_ >= std::chrono::minutes(2)))
          QueueSavesJob(steam::CloudJobKind::kQuickCheck);
        else if (runtime_)
          runtime_->MeasureSaves();
        break;
      case CloudRequestKind::SyncAll:
        if (signed_in) QueueSavesJob(steam::CloudJobKind::kSyncAll);
        break;
      case CloudRequestKind::StopJob:
        pending_job_.reset();
        cloud_->StopJob();
        break;
      case CloudRequestKind::RemoveLeftover:
        // The kept bottle and the game's sync state; no PS5 title is involved.
        if (runtime_)
          WithApp(request.game_id, [this](std::uint32_t app) { runtime_->DeleteKeptBottle(app); });
        if (!saves_root_.empty() && CloudCapable(request.game_id))
          cloud_->Forget({request.game_id, {}, saves_root_ + "/" + ToKey(request.game_id)});
        after_play_.erase(request.game_id);
        break;
      default:
        cloud_foreground_[request.game_id] = kNotDispatched;
        transfers.push_back(request);
        break;
    }
  }
  // Once per run, after sign-in and once the runtime knows the games: catch up with
  // sessions started from the PS5 Home screen since Playden last ran.
  const bool auto_sync = model_.state().cloud_saves_auto;
  if (!startup_quick_check_ && auto_sync && signed_in && !saves_root_.empty() &&
      (!runtime_ || runtime_->Shared()->status != RuntimeHostStatus::kStarting)) {
    startup_quick_check_ = true;
    QueueSavesJob(steam::CloudJobKind::kQuickCheck);
  }
  // A session that just ended syncs its saves, as Steam does after play.
  for (auto& [id, issued] : sync_before_play_)
    if (!issued) {
      transfers.push_back({CloudRequestKind::Sync, id});
      cloud_foreground_[id] = kNotDispatched;
      issued = true;
    }
  for (const auto id : uninstalls_.TakeSyncRequests()) {
    transfers.push_back({CloudRequestKind::Sync, id});
    cloud_foreground_[id] = kNotDispatched;
  }
  for (auto it = sync_after_session_.begin(); it != sync_after_session_.end();) {
    if (!auto_sync || !CloudCapable(*it)) {
      it = sync_after_session_.erase(it);  // automatic sync is off: the player syncs from Saves
    } else if (game_roots_.count(*it) && !saves_root_.empty()) {
      transfers.push_back({CloudRequestKind::Sync, *it});
      it = sync_after_session_.erase(it);
    } else {
      ++it;
    }
  }
  // Games that may have been running when a job started sync once they stop; asked again
  // every half minute.
  if (!auto_sync) after_play_.clear();
  std::erase_if(after_play_, [this](const GameId& id) { return !CloudCapable(id); });
  if (!after_play_.empty() && (!after_play_checked_ || now - *after_play_checked_ >= std::chrono::seconds(30))) {
    after_play_checked_ = now;
    for (const auto id : after_play_)
      if (std::none_of(cloud_held_.begin(), cloud_held_.end(), [id](const HeldCloudRequest& held) { return held.request.game_id == id; }))
        transfers.push_back({CloudRequestKind::Sync, id});
  }
  // A game whose store has no Cloud saves never waits for the console: its request is answered at
  // once, as one with nothing to sync.
  std::vector<CloudRequest> confirmed;
  for (const auto& request : transfers) {
    if (CloudCapable(request.game_id)) cloud_held_.push_back({request, false, 0});
    else confirmed.push_back(request);
  }
  // Saves move only once the console confirms the game's own title is stopped,
  // whoever started it (Playden or the PS5 Home screen). Unknown counts as running.
  if (!runtime_) {
    for (const auto& held : cloud_held_) confirmed.push_back(held.request);
    cloud_held_.clear();
  } else {
    const auto runtime_shared = runtime_->Shared();
    const auto& runtime = *runtime_shared;
    std::vector<HeldCloudRequest> waiting;
    for (auto& held : cloud_held_) {
      const auto id = held.request.game_id;
      if (runtime.status == RuntimeHostStatus::kStarting) { waiting.push_back(held); continue; }
      if (!held.asked) {
        bool busy = false;
        const auto app = RuntimeApp(*runtime_, id, &busy);
        if (busy) { waiting.push_back(held); continue; }  // asked again next tick
        held.asked = true;
        held.after = runtime.activity_serial;
        if (app) runtime_->CheckActivity(*app);
        waiting.push_back(held);
        continue;
      }
      const auto answer = runtime.activity.find(NumberIn(runtime, id));
      if (answer == runtime.activity.end() || answer->second.second <= held.after) { waiting.push_back(held); continue; }
      if (answer->second.first == runtime::NativeActivity::kStopped && !SessionActive(id)) {
        confirmed.push_back(held.request);
        continue;
      }
      // Refused: the title runs, or its state is unknown.
      if (cloud_foreground_.erase(id)) model_.NotifyCloudRefused(id);
      if (const auto stopped = uninstalls_.CloudRefused(id); stopped.kind == UninstallAction::Kind::kStop)
        StopUninstall(id, stopped.reason);
      if (sync_before_play_.erase(id)) {
        play_notes_[id] = "The game's PS5 title may still be running. Close it, then press Play.";
        ++play_notes_revision_;
      }
    }
    cloud_held_ = std::move(waiting);
  }
  for (const auto& request : confirmed) {
    after_play_.erase(request.game_id);
    const auto location = CloudLocationFor(request.game_id, false);
    if (!location) {
      // Nothing is there to sync: the request is answered as such.
      if (cloud_foreground_.erase(request.game_id)) model_.NotifyCloudAnswered(request.game_id, CloudStatus::Unsupported);
      // A pre-uninstall check that cannot run goes straight on: nothing is there to sync.
      uninstalls_.CloudSkipped(request.game_id);
      // A pre-play check that cannot run must not leave Play waiting.
      if (sync_before_play_.erase(request.game_id)) {
        play_notes_.erase(request.game_id);
        ++play_notes_revision_;
        plays_ready_.push_back(request.game_id);
      }
      continue;
    }
    // Busy from now on, before Cloud reports it, so Play cannot slip in.
    const bool busy_before = cloud_busy_.count(request.game_id) != 0;
    cloud_busy_.insert(request.game_id);
    if (request.kind == CloudRequestKind::Sync) uninstalls_.SyncDispatched(request.game_id);
    std::uint64_t serial = 0;
    switch (request.kind) {
      case CloudRequestKind::Sync: serial = cloud_->Sync(*location); break;
      case CloudRequestKind::UseLocal: serial = cloud_->Resolve(*location, steam::CloudResolution::kUseLocal, true); break;
      case CloudRequestKind::UseCloud: serial = cloud_->Resolve(*location, steam::CloudResolution::kUseCloud, true); break;
      case CloudRequestKind::ConfirmAccount: serial = cloud_->Resolve(*location, steam::CloudResolution::kAutomatic, true); break;
      case CloudRequestKind::RemoveLocal: serial = cloud_->RemoveLocal(*location); break;
      default: break;
    }
    if (serial == 0) {
      // Cloud took nothing: no transfer runs for the game, and an uninstall waiting on it stops.
      if (!busy_before) cloud_busy_.erase(request.game_id);
      if (request.kind == CloudRequestKind::Sync)
        if (const auto stopped = uninstalls_.SyncRefused(request.game_id); stopped.kind == UninstallAction::Kind::kStop)
          StopUninstall(request.game_id, stopped.reason);
    }
    // The answer is the game's first settled report after this serial.
    if (const auto foreground = cloud_foreground_.find(request.game_id); foreground != cloud_foreground_.end()) {
      if (serial == 0) {
        cloud_foreground_.erase(foreground);
        model_.NotifyCloudRefused(request.game_id);
      } else {
        foreground->second = serial;
      }
    }
  }
  // A job asks the console about every game first; games whose title may run wait.
  if (pending_job_) {
    auto& job = *pending_job_;
    bool answered = true;
    if (runtime_) {
      const auto runtime_shared = runtime_->Shared();
      const auto& runtime = *runtime_shared;
      if (runtime.status == RuntimeHostStatus::kStarting) {
        answered = false;
      } else if (!job.asked) {
        job.asked = true;
        job.after = runtime.activity_serial;
        // The console answers for every game in turn, and right after start-up that takes longer
        // than 8 s. A game left unanswered is synced on its own afterwards, two Steam logons each,
        // so wait long enough for the answers instead (#51).
        job.deadline = now + kJobActivityWait;
        for (const auto& id : job.ids)
          WithApp(id, [this](std::uint32_t app) { runtime_->CheckActivity(app); });
        answered = false;
      } else {
        for (const auto id : job.ids) {
          const auto answer = runtime.activity.find(NumberIn(runtime, id));
          if (answer == runtime.activity.end() || answer->second.second <= job.after) answered = false;
        }
      }
      if (!answered && now >= job.deadline && job.asked) answered = true;  // unanswered ones count as running
      if (answered) {
        std::vector<GameId> stopped;
        for (const auto id : job.ids) {
          const auto answer = runtime.activity.find(NumberIn(runtime, id));
          const bool known = answer != runtime.activity.end() && answer->second.second > job.after;
          if (known && answer->second.first == runtime::NativeActivity::kStopped && !SessionActive(id)) stopped.push_back(id);
          else after_play_.insert(id);
        }
        job.ids = std::move(stopped);
      }
    }
    if (answered) {
      std::vector<steam::CloudLocation> locations;
      // With automatic sync off, the check when Saves opens only looks: saves move when the player
      // chooses Sync or Sync all.
      const bool look_only = job.kind == steam::CloudJobKind::kQuickCheck && !model_.state().cloud_saves_auto;
      for (const auto id : job.ids)
        if (auto location = CloudLocationFor(id, true)) {
          if (look_only) location->check_only = true;
          locations.push_back(*location);
        }
      cloud_->StartJob(job.kind, std::move(locations));
      pending_job_.reset();
    }
  }
  const auto snapshot = cloud_->Snapshot();
  LiveSavesJob job{snapshot.job.kind == steam::CloudJobKind::kSyncAll     ? SavesJobKind::SyncAll
                   : snapshot.job.kind == steam::CloudJobKind::kQuickCheck ? SavesJobKind::QuickCheck
                                                                           : SavesJobKind::None,
                   snapshot.job.done, snapshot.job.total, snapshot.job.current, snapshot.job.stopping};
  if (job.kind != saves_job_.kind || job.done != saves_job_.done || job.total != saves_job_.total ||
      job.current != saves_job_.current || job.stopping != saves_job_.stopping) {
    saves_job_ = job;
    model_.UpdateSavesJob(job);
  }
  if (runtime_) {
    const auto sizes_shared = runtime_->Shared();
    std::map<GameId, std::uint64_t> projected;
    for (const auto& [app, bytes] : sizes_shared->save_bytes) projected.emplace(GameIn(*sizes_shared, app), bytes);
    if (projected != save_sizes_) {
      save_sizes_ = projected;
      model_.UpdateSaveSizes(std::move(projected));
    }
  }
  if (snapshot.revision == cloud_revision_ && after_play_ == after_play_projected_) return;
  cloud_revision_ = snapshot.revision;
  after_play_projected_ = after_play_;
  // Settle Play requests whose Cloud check has finished. Sync marks a game as
  // checking at once, so a finished state seen here is the check's own result.
  const auto settle_uninstall = [this](GameId id, CloudStatus status) {
    const bool waiting = uninstalls_.WaitingForCloud(id);
    const auto action = uninstalls_.CloudSettled(id, status);
    if (action.kind == UninstallAction::Kind::kStop) StopUninstall(id, action.reason);
    else if (waiting && !uninstalls_.WaitingForCloud(id)) ++play_notes_revision_;
  };
  const auto settle = [this, &settle_uninstall](GameId id, CloudStatus status) {
    settle_uninstall(id, status);
    // A choice made after Play stopped for it: the note and the second-Play escape no longer apply.
    if ((status == CloudStatus::Synced || status == CloudStatus::UpToDate) && play_without_sync_.erase(id)) {
      play_notes_.erase(id);
      ++play_notes_revision_;
    }
    const auto pending = sync_before_play_.find(id);
    if (pending == sync_before_play_.end() || !pending->second) return;
    if (status == CloudStatus::Checking || status == CloudStatus::Syncing) return;
    sync_before_play_.erase(pending);
    ++play_notes_revision_;
    switch (status) {
      case CloudStatus::Synced:
      case CloudStatus::UpToDate:
      case CloudStatus::Unsupported:
        play_notes_.erase(id);
        plays_ready_.push_back(id);
        break;
      case CloudStatus::Conflict:
      case CloudStatus::NeedsAccount:
        // Like Steam's "Play anyway": a second Play starts on this console's saves and changes nothing in the Cloud.
        play_notes_[id] = "Choose which Cloud saves to keep, or press Play again to start without syncing.";
        play_without_sync_.insert(id);
        break;
      default:
        play_notes_[id] = "Cloud saves could not be checked. Press Play again to start without syncing.";
        play_without_sync_.insert(id);
        break;
    }
  };
  std::vector<LiveCloudGame> games;
  std::vector<std::pair<GameId, CloudStatus>> answered;
  for (const auto& game : snapshot.games) {
    CloudStatus status = CloudStatus::None;
    switch (game.report.state) {
      case steam::CloudState::kIdle: status = CloudStatus::None; break;
      case steam::CloudState::kChecking: status = CloudStatus::Checking; break;
      case steam::CloudState::kSyncing: status = CloudStatus::Syncing; break;
      case steam::CloudState::kSynced: status = CloudStatus::Synced; break;
      case steam::CloudState::kUpToDate: status = CloudStatus::UpToDate; break;
      case steam::CloudState::kConflict: status = CloudStatus::Conflict; break;
      case steam::CloudState::kNeedsAccount: status = CloudStatus::NeedsAccount; break;
      case steam::CloudState::kUnsupported: status = CloudStatus::Unsupported; break;
      case steam::CloudState::kFailed: status = CloudStatus::Failed; break;
      case steam::CloudState::kWaiting: status = CloudStatus::Waiting; break;
    }
    const auto& report = game.report;
    if (status == CloudStatus::Checking || status == CloudStatus::Syncing) cloud_busy_.insert(game.id);
    else cloud_busy_.erase(game.id);
    cloud_status_[game.id] = status;
    settle(game.id, status);
    LiveCloudGame live{game.id, status, report.message, report.local_files, report.remote_files, report.local_bytes,
                       report.remote_bytes, static_cast<std::int64_t>(report.local_latest),
                       static_cast<std::int64_t>(report.remote_latest)};
    live.first_sync = report.first_sync;
    live.first_overwrite = report.first_overwrite;
    if (report.choices) {
      live.changed_both = report.changed_both;
      live.deleted_here = report.deleted_here;
      live.deleted_in_cloud = report.deleted_in_cloud;
      const auto choice = [](const steam::CloudChoice& value) {
        return SavesChoice{value.downloads, value.uploads, value.local_deletes, value.remote_deletes};
      };
      live.use_local = choice(report.use_local);
      live.use_cloud = choice(report.use_cloud);
      live.choices = true;
    }
    live.last_sync = report.last_sync;
    live.queued = report.queued;
    live.moved_bytes = report.moved_bytes;
    live.total_bytes = report.total_bytes;
    live.downloads = report.downloads;
    live.uploads = report.uploads;
    live.after_play = after_play_.count(game.id) > 0;
    // A result the player asked for may open a dialog; one from a background check never does.
    const auto foreground = cloud_foreground_.find(game.id);
    live.background = foreground == cloud_foreground_.end();
    if (foreground != cloud_foreground_.end() && foreground->second != kNotDispatched && report.serial > foreground->second &&
        status != CloudStatus::Checking && status != CloudStatus::Syncing && status != CloudStatus::None) {
      cloud_foreground_.erase(foreground);
      answered.emplace_back(game.id, status);
    }
    games.push_back(std::move(live));
  }
  model_.UpdateCloud(games);
  for (const auto& [id, status] : answered) model_.NotifyCloudAnswered(id, status);
}
namespace {
// While Playden's own update downloads or waits for a restart, no pack does (UpdateService::CheckPack does nothing).
bool UpdateHoldsPacks(const update::UpdateSnapshot& update) {
  return update.phase == update::UpdatePhase::kDownloading || update.phase == update::UpdatePhase::kUnpacking ||
         update.phase == update::UpdatePhase::kStaged;
}
// Its name in the update service (UpdateConfig::PublisherPack::name).
std::string PublisherPackName(const RuntimePublisherView& view) { return view.name + " pack"; }
// A pack check runs and hasn't failed for this pack: its answer is still to come.
bool PackCheckRuns(const update::UpdateService& service, const update::UpdateSnapshot& update, const std::string& pack) {
  return update.pack_checking && service.Busy() && !update.pack_errors.count(pack);
}
}
void Controller::DropPublisherSignInWait() {
  // A check only this sign-in asked for isn't started once nobody waits for it.
  if (publisher_sign_in_wait_ && publisher_sign_in_wait_->asked_check) pack_check_pending_ = false;
  publisher_sign_in_wait_.reset();
}
void Controller::BeginPublisherSignIn(const RuntimePublisherView& view) {
  DropPublisherSignInWait();
  if (!publisher_accounts_) return;
  const bool page_pending = view.pack_check < publisher_page_check_;
  if (view.pack_ready && !page_pending) {
    // A page that can't be read: the runtime puts the pack's files in place again for the next try.
    if (!publisher_accounts_->Begin(view.publisher, view.name, view.signin_page))
      publisher_page_check_ = runtime_->RefreshPublishers();
    return;
  }
  publisher_accounts_->Cancel();
  PublisherSignInWait wait;
  wait.publisher = view.publisher;
  if (page_pending) {
    wait.pack_check = publisher_page_check_;
  } else if (const auto update = self_update_ ? self_update_->Snapshot() : update::UpdateSnapshot{};
             self_update_ && !UpdateHoldsPacks(update)) {
    wait.downloading = true;
    // A check that is still to answer for this pack is enough: another would start the download again after it.
    if (!pack_check_pending_ && !PackCheckRuns(*self_update_, update, PublisherPackName(view)))
      wait.asked_check = pack_check_pending_ = true;
  } else {
    wait.pack_check = runtime_->RefreshPublishers();
  }
  publisher_sign_in_wait_ = std::move(wait);
}
void Controller::FollowPublisherSignInWait(const RuntimeSnapshot& snapshot) {
  if (!publisher_sign_in_wait_ || !publisher_sign_in_wait_->failed.empty()) return;
  auto& wait = *publisher_sign_in_wait_;
  const auto found = snapshot.publishers.find(wait.publisher);
  if (snapshot.status == RuntimeHostStatus::kUnavailable || snapshot.status == RuntimeHostStatus::kStopped) {
    wait.failed = "The runtime services are unavailable.";
    return;
  }
  if (found == snapshot.publishers.end()) return;
  const auto& view = found->second;
  if (view.pack_ready && view.pack_check >= publisher_page_check_) {
    BeginPublisherSignIn(view);
    return;
  }
  if (wait.downloading) {
    if (pack_check_pending_) return;
    wait.asked_check = false;
    const auto update = self_update_->Snapshot();
    // Only this pack's answer counts: the other publishers' may take many minutes more.
    if (PackCheckRuns(*self_update_, update, PublisherPackName(view))) return;
    if (const auto error = update.pack_errors.find(PublisherPackName(view)); error != update.pack_errors.end())
      wait.download_error = error->second;
    // The runtime looks for it even so (a pack can be there without the download), and says why it can't use it.
    wait.downloading = false;
    wait.pack_check = runtime_->RefreshPublishers();
    return;
  }
  if (view.pack_check < wait.pack_check) return;
  wait.failed = !wait.download_error.empty() ? wait.download_error
      : self_update_ && UpdateHoldsPacks(self_update_->Snapshot())
      ? "The " + PublisherPackName(view) + " can't download until Playden's update is installed. Restart Playden once "
        "it is ready, then sign in."
      : view.pack_message.empty() ? "The " + PublisherPackName(view) + " isn't ready." : view.pack_message;
}
LivePublisherSignIn Controller::PublisherSignInWaitView(const RuntimeSnapshot& snapshot) const {
  const auto& wait = *publisher_sign_in_wait_;
  LivePublisherSignIn view;
  view.slug = runtime::PublisherSlug(wait.publisher);
  if (!wait.failed.empty()) {
    view.state = PublisherSignInState::Failed;
    view.message = wait.failed;
    return view;
  }
  view.state = PublisherSignInState::GettingPack;
  const auto found = snapshot.publishers.find(wait.publisher);
  const auto name = found == snapshot.publishers.end() ? std::string("publisher pack") : PublisherPackName(found->second);
  view.message = "Checking the " + name;
  if (wait.downloading) {
    const auto update = self_update_->Snapshot();
    if (update.pack.name == name && update.pack.phase == update::PackInstallPhase::kDownloading) {
      view.message = "Downloading the " + name;
      if (update.pack.total) view.message += " · " + std::to_string(update.pack.done * 100 / update.pack.total) + "%";
    } else if (update.pack.name == name && update.pack.phase == update::PackInstallPhase::kInstalling) {
      view.message = "Installing the " + name;
    } else if (update.pack_checking && update.pack.phase == update::PackInstallPhase::kDownloading) {
      view.message = "Waiting for the " + update.pack.name + "'s download";
    } else if (update.kit.phase == update::KitInstallPhase::kDownloading ||
               update.kit.phase == update::KitInstallPhase::kUnpacking) {
      // One download at a time runs on the update service's worker.
      view.message = "Waiting for the runtime kit's download";
    }
  } else if (snapshot.preparing_app) {
    // The runtime loads the pack between preparations.
    view.message = "Waiting for a game to finish preparing";
  }
  return view;
}
void Controller::TickPublishers() {
  if (!runtime_) return;
  const auto snapshot_shared = runtime_->Shared();
  const auto& snapshot = *snapshot_shared;
  const auto find = [&](const std::string& slug) -> const RuntimePublisherView* {
    for (const auto& [publisher, view] : snapshot.publishers)
      if (slug == runtime::PublisherSlug(publisher)) return &view;
    return nullptr;
  };
  for (const auto& request : model_.TakePublisherRequests()) {
    if (request.kind == PublisherRequestKind::Cancel) DropPublisherSignInWait();
    const auto* publisher = find(request.slug);
    if (!publisher) continue;
    switch (request.kind) {
      case PublisherRequestKind::SignIn:
        BeginPublisherSignIn(*publisher);
        break;
      case PublisherRequestKind::Cancel:
        if (publisher_accounts_) publisher_accounts_->Cancel();
        break;
      case PublisherRequestKind::SignOut: runtime_->SignOutPublisher(publisher->publisher); break;
    }
  }
  // The screen that waits is gone some other way than Cancel: no page opens that nothing shows.
  if (model_.state().navigation.route != Route::PublisherSignIn) DropPublisherSignInWait();
  FollowPublisherSignInWait(snapshot);
  // A publisher game's details page shows its account: the runtime checks it with the server (when the
  // pack can renew it and it wasn't renewed lately), so an account the server dropped shows as expired.
  auto details = model_.DetailsPublisherCheck();
  if (details != checked_publisher_details_) {
    if (const auto* publisher = details.first.empty() ? nullptr : find(details.first))
      runtime_->CheckPublisher(publisher->publisher);
    checked_publisher_details_ = std::move(details);
  }
  if (const auto ea = snapshot.publishers.find(runtime::Publisher::kEA); ea != snapshot.publishers.end())
    FollowEaPublisher(ea->second);
  LivePublishers live;
  for (const auto& [publisher, view] : snapshot.publishers) {
    LivePublisher item;
    item.slug = runtime::PublisherSlug(publisher);
    item.name = view.name;
    item.short_name = runtime::PublisherName(publisher);
    item.account = view.account == runtime::PublisherAccountState::kSignedIn ? PublisherAccountState::SignedIn
                 : view.account == runtime::PublisherAccountState::kExpired ? PublisherAccountState::Expired
                                                                             : PublisherAccountState::SignedOut;
    item.display = view.display;
    item.obtained_at = static_cast<std::int64_t>(view.obtained_at);
    item.launcher = view.launcher;
    item.paste_signin = view.paste_signin;
    item.needs_account = view.needs_account;
    item.pack_ready = view.pack_ready;
    item.pack_checked = view.pack_checked;
    item.pack_message = view.pack_message;
    // Listed once it matters: the pack can start the publisher's games, a prepared game is the
    // publisher's, or an account is kept (so it can be signed out of).
    item.shown = view.pack_ready || view.account != runtime::PublisherAccountState::kSignedOut;
    for (const auto& install : snapshot.installs)
      if (install.publisher == publisher) {
        item.shown = true;
        live.games[install.game] = item.slug;
        const auto listed_as = install.publisher_listed_as ? install.publisher_listed_as : install.runtime_number;
        if (view.untested_titles.count(listed_as)) live.untested.insert(install.game);
        if (view.listed_titles.count(listed_as)) live.listed.insert(install.game);
      }
    live.publishers.push_back(std::move(item));
  }
  for (const auto& install : snapshot.installs) {
    if (snapshot.publisher_choice_games.count(install.runtime_number)) live.choice.insert(install.game);
    if (snapshot.ea_choice_games.count(install.runtime_number)) live.ea_choice.insert(install.game);
  }
  if (publisher_sign_in_wait_) live.sign_in = PublisherSignInWaitView(snapshot);
  else if (publisher_accounts_) live.sign_in = publisher_accounts_->Current();
  model_.SetPublishers(std::move(live));
}

// Per-game runtime: queue Prepare with the Steam install's location, queue Play,
// and project the runtime host's state for installed games. The worker checks a
// Play request; this thread, the application thread, then starts the title.
// Runs `use` with the game's runtime number. The main thread never waits for the runtime worker: a
// first number that would is asked for again next tick (a game the Local store added or reconciled
// already has one). Nothing runs for a game the runtime has no number for.
void Controller::WithApp(const GameId& id, std::function<void(std::uint32_t)> use) {
  if (!runtime_) return;
  bool busy = false;
  const auto app = RuntimeApp(*runtime_, id, &busy);
  if (busy) { deferred_runtime_.push_back([this, id, use = std::move(use)] { WithApp(id, use); }); return; }
  if (app) use(*app);
}

void Controller::TickRuntime() {
  if (!runtime_) {
    // Without the runtime services no PS5 title can be removed, so nothing is.
    if (model_.TakePlaydenRemovalRequest())
      model_.UpdatePlaydenRemoval(false, "Playden's runtime services aren't running, so its games' PS5 titles can't be removed.");
    return;
  }
  // Calls that waited for the runtime worker (a game's first number) are asked again, in order.
  for (auto& again : std::exchange(deferred_runtime_, {})) again();
  {
    // Playden's play history (#446). A game started from its Home tile while Playden stayed open in the background
    // shows when Playden is back: the wall clock jumped since the last frame (the app was suspended), or a while
    // went by.
    const auto now = std::chrono::system_clock::now();
    if (play_scan_checked_ != std::chrono::system_clock::time_point{} &&
        (now - play_scan_checked_ > std::chrono::seconds(30) || now < play_scan_checked_ ||
         now - play_scan_asked_ > std::chrono::minutes(10))) {
      runtime_->ScanPlayHistory();
      play_scan_asked_ = now;
    }
    if (play_scan_asked_ == std::chrono::system_clock::time_point{}) play_scan_asked_ = now;
    play_scan_checked_ = now;
    const auto history = runtime_->Shared();
    if (history->play_history_serial != play_history_serial_) {
      play_history_serial_ = history->play_history_serial;
      model_.SetPlayHistory(history->play_history);
    }
  }
  {
    // The name each installed game's PS5 title should carry.
    // Keyed by runtime number; a game with none yet has no title to name.
    std::map<std::uint32_t, std::string> names;
    const auto numbers_shared = runtime_->Shared();
    for (const auto& [id, root] : game_roots_)
      for (const auto& game : model_.state().games)
        if (const auto number = NumberIn(*numbers_shared, id); game.id == id && !game.title.empty() && number)
          names[number] = model_.state().title_store_suffix ? game.title + TitleStoreSuffix(id.store) : game.title;
    runtime_->SetTitleNames(std::move(names));
    // What the Steam pages read so far say about Ubisoft Connect, for the games prepared already.
    std::map<std::uint32_t, std::string> store_publishers;
    for (const auto& [id, value] : store_publishers_)
      if (const auto number = NumberIn(*numbers_shared, id)) store_publishers[number] = value;
    runtime_->SetStorePublishers(std::move(store_publishers));
    // And about Denuvo.
    std::map<std::uint32_t, std::string> store_drm;
    for (const auto& [id, value] : store_drm_)
      if (const auto number = NumberIn(*numbers_shared, id)) store_drm[number] = value;
    runtime_->SetStoreDrm(std::move(store_drm));
    // A game prepared before Playden read its page for Denuvo (an older Playden) has its page read now, so DRM system
    // calls = Automatic finds out before its next Play.
    // One game every two seconds, so a long list never fills the queue that the page the player opens goes through.
    if (store_details_ && std::chrono::steady_clock::now() >= store_drm_backfill_at_)
      for (const auto& install : numbers_shared->installs)
        if (install.game.store == Store::kSteam && install.store_drm.empty() && !store_drm_.count(install.game) &&
            store_drm_backfilled_.insert(install.game).second) {
          store_details_->Request(install.game);
          store_drm_backfill_at_ = std::chrono::steady_clock::now() + std::chrono::seconds(2);
          break;
        }
  }
  // A quit to Home waits for the running preparation; the queued ones would be cut off.
  runtime_->HoldPreparations(model_.state().quit_waiting);
  // Queue's Pause all: no queued preparation starts until Resume all. A Prepare or Play asked meanwhile stays queued
  // in the runtime, which the 15 s checks below count as queued, never as lost.
  runtime_->PausePreparations(model_.state().preparation_paused);
  // A drop-folder game's files are opened before each Play and Prepare.
  std::vector<GameId> opened_plays, opened_prepares;
  std::vector<std::pair<GameId, bool>> opened_submits;
  ReleaseDropFolderOpens(opened_plays, opened_prepares, opened_submits);
  for (const auto id : model_.TakeRuntimePrepareRequests())
    if (!HoldForDropFolder(id, DropFolderNext::kPrepare)) RequestPrepare(id);
  for (const auto id : opened_prepares) RequestPrepare(id);
  for (const auto& [id, announce] : opened_submits) {
    // Recreate bottle's wait for its preparation to start counts from now.
    if (const auto pending = recreate_.find(id); pending != recreate_.end())
      pending->second.submitted_at = std::chrono::steady_clock::now();
    SubmitPrepare(id, announce);
  }
  // The latest choice wins: a game Playden still holds back moves first once it is asked for.
  for (const auto id : model_.TakePrepareNextRequests()) {
    bool busy = false;
    const auto app = RuntimeApp(*runtime_, id, &busy);
    if (app && runtime_->PrepareNext(*app)) prepare_next_pending_.reset();
    else prepare_next_pending_ = id;
  }
  // Canceled in Queue before it started: the preparation leaves the runtime's queue, and nothing that waited
  // on it (Play, a download's or an import's prepare, Update runtime) goes ahead. A Recreate bottle whose title
  // is already removed ends there: the game is prepared again from its page.
  // A game whose number is being looked up is asked again on the next pass.
  auto cancels = std::exchange(prepare_cancels_pending_, {});
  for (const auto id : model_.TakePrepareCancels()) cancels.push_back(id);
  for (const auto id : cancels) {
    bool busy = false;
    const auto app = RuntimeApp(*runtime_, id, &busy);
    if (!app && busy) { prepare_cancels_pending_.push_back(id); continue; }
    if (!app || !runtime_->WithdrawPrepare(*app)) continue;
    std::erase(auto_prepare_, id);
    prepare_after_import_.erase(id);
    prepare_after_details_.erase(id);
    play_after_prepare_.erase(id);
    ready_watch_.erase(id);
    runtime_updates_.erase(id);
    if (prepare_next_pending_ == id) prepare_next_pending_.reset();
    if (recreate_.erase(id)) recreate_results_[id] = {false, "Canceled. Press Prepare on the game page to set it up again."};
    ++play_notes_revision_;
  }
  for (const auto& done : model_.TakePreparedDismissals())
    WithApp(done.game_id, [this, done](std::uint32_t app) { runtime_->DismissPrepared(app, done.finished_at); });
  if (model_.TakePreparedClear()) runtime_->ClearPrepared();
  if (model_.TakeRuntimeCleanupRequest()) runtime_->CleanUpRequests();
  if (model_.TakeShareRuntimeRequest()) runtime_->ShareRuntimeFiles();
  for (const auto& id : model_.TakeKeptDeleteRequests()) {
    // The kept data the player saw, so other data kept under the same number since then is left alone.
    std::int64_t kept_at = 0;
    for (const auto& kept : kept_projected_)
      if (kept.game_id == id) kept_at = kept.kept_at;
    WithApp(id, [this, kept_at](std::uint32_t app) { runtime_->DeleteKeptBottle(app, kept_at); });
    force_kept_deletions_ = true;  // the model shows it queued: what the runtime says next replaces that
  }
  for (const auto& id : model_.TakeLeftoverDeleteRequests()) {
    force_leftover_deletions_ = true;  // as for kept data: the runtime's next list replaces the model's own
    std::string error;
    if (!runtime_->DeleteLeftoverTitle(id, &error)) {
      auto deletions = leftover_deletions_projected_;
      std::erase_if(deletions, [&](const LiveLeftoverDelete& deletion) { return deletion.title_id == id; });
      deletions.push_back({id, leftover_names_[id], "", error.empty() ? "The title could not be queued for deletion." : error});
      model_.UpdateLeftoverDeletions(std::move(deletions));
    }
  }
  for (const auto& id : model_.TakeActivityRequests())
    WithApp(id, [this](std::uint32_t app) { runtime_->CheckActivity(app); });
  for (const auto& id : model_.TakeTrophyRequests()) {
    if (const auto app = id.steam_app(); app && *app != 0)
      runtime_->RequestGameTrophies(*app);
  }
  for (const auto id : model_.TakeProgramScanRequests())
    if (const auto root = game_roots_.find(id); root != game_roots_.end())
      WithApp(id, [this, path = root->second](std::uint32_t app) { runtime_->ScanPrograms(app, path); });
  for (const auto& [id, kind] : model_.TakeMaintenanceRequests())
    WithApp(id, [this, id = id, kind = kind](std::uint32_t app) {
      if (kind == MaintenanceKind::UpdateRuntime) {
        if (runtime_updates_.count(id) || recreate_.count(id)) return;
        runtime_updates_[id] = {runtime_->Shared()->prepares_handled, false, std::chrono::steady_clock::now()};
        runtime_update_results_.erase(id);
        recreate_results_.erase(id);
        ++play_notes_revision_;
        // As Play does for such a title: a drop-folder game's files are opened first.
        if (!HoldForDropFolder(id, DropFolderNext::kPrepare)) RequestPrepare(id);
        return;
      }
      if (kind == MaintenanceKind::RecreateBottle) {
        if (recreate_.count(id)) return;
        recreate_[id] = {runtime_->Shared()->removals_handled, false, false, {}, {}};
        recreate_results_.erase(id);
        runtime_update_results_.erase(id);
        runtime_->Remove(app, false);
        ++play_notes_revision_;
        return;
      }
      recreate_results_.erase(id);  // the sheet shows the newest request
      runtime_update_results_.erase(id);
      ++play_notes_revision_;
      runtime_->Maintain(app, kind == MaintenanceKind::ClearShaderCache ? RuntimeMaintenance::kClearShaderCache
                           : kind == MaintenanceKind::Repair ? RuntimeMaintenance::kRepair
                           : kind == MaintenanceKind::BackupSaves ? RuntimeMaintenance::kBackupSaves
                           : kind == MaintenanceKind::RegisterAgain ? RuntimeMaintenance::kRegisterAgain
                           : kind == MaintenanceKind::RepairPublisher ? RuntimeMaintenance::kRepairPublisher
                                                                  : RuntimeMaintenance::kApplySettings);
    });
  // Uninstall Playden (#868): asked for in Settings, or a removal the worker resumed at its start (uninstall.json).
  if (const auto keep_saves = model_.TakePlaydenRemovalRequest()) runtime_->RemovePlayden(*keep_saves);
  {
    const auto removal_shared = runtime_->Shared();
    const auto& removal = *removal_shared;
    if (removal.removing_playden) {
      model_.UpdatePlaydenRemoval(true, {});
    } else if (removal.playden_removals_handled != playden_removals_seen_ && removal.playden_removal) {
      playden_removals_seen_ = removal.playden_removals_handled;
      const auto& outcome = *removal.playden_removal;
      // An outcome first seen as done (a removal resumed at the start that finished between looks) still
      // passes through the progress screen, which a refusal leaves for Settings.
      model_.UpdatePlaydenRemoval(true, {});
      // Stopped before any file went (a game still running, a title that wouldn't go): Playden goes on as before.
      if (!outcome.complete && outcome.failed.empty()) {
        model_.UpdatePlaydenRemoval(false, outcome.message);
      } else {
        std::vector<std::string> notes;
        for (const auto& path : outcome.kept)
          notes.push_back(path.find(".kept") != std::string::npos ? "Kept: saves in " + path
                                                                   : "Kept: your games to import in " + path);
        for (const auto& mount : outcome.disconnected)
          notes.push_back("Not connected: " + mount + ". Delete its playden folder over FTP, or connect it and open Playden again.");
        constexpr std::size_t kNamed = 5;
        for (std::size_t index = 0; index < outcome.failed.size() && index < kNamed; ++index)
          notes.push_back("Left: " + outcome.failed[index]);
        if (outcome.failed.size() > kNamed) notes.push_back("And " + std::to_string(outcome.failed.size() - kNamed) + " more.");
        model_.ShowPlaydenRemoved(outcome.complete, std::move(notes));
      }
    }
  }
  {
    const auto current_shared = runtime_->Shared();
    const auto& current = *current_shared;
    if (current.revision != kept_revision_) {
      kept_revision_ = current.revision;
      if (current.trophies_serial != trophies_serial_) {
        trophies_serial_ = current.trophies_serial;
        std::map<GameId, std::vector<LiveTrophyEntry>> projected;
        for (const auto& [app, entries] : current.trophies) {
          std::vector<LiveTrophyEntry> out;
          out.reserve(entries.size());
          for (const auto& e : entries) {
            LiveTrophyEntry item;
            item.id = e.id;
            item.grade = e.grade;
            item.hidden = e.hidden;
            item.unlocked = e.unlocked;
            item.unlock_time = e.unlock_time;
            item.global_percent = e.global_percent;
            item.api_name = e.api_name;
            item.name = e.name;
            item.detail = e.detail;
            item.icon_url = e.icon_url;
            out.push_back(std::move(item));
          }
          projected[GameId::Steam(app)] = std::move(out);
        }
        std::set<GameId> failed;
        for (const auto app : current.trophies_failed) failed.insert(GameId::Steam(app));
        trophies_projected_ = projected;
        trophies_failed_projected_ = failed;
        model_.UpdateGameTrophies(std::move(projected), std::move(failed));
      }
      std::vector<LiveKeptBottle> kept;
      for (const auto& bottle : current.kept_bottles) kept.push_back({bottle.game, bottle.name, bottle.kept_at, bottle.bytes});
      if (kept != kept_projected_) { kept_projected_ = kept; model_.UpdateKeptBottles(std::move(kept)); }
      // Kept data waiting to be deleted, being deleted, or whose deletion failed, by game.
      for (const auto& bottle : current.kept_bottles) kept_games_by_app_[bottle.runtime_number] = bottle.game;
      std::vector<LiveKeptDelete> kept_deletions;
      const auto add_kept = [&](std::uint32_t app, std::string step, std::string failure) {
        if (const auto game = kept_games_by_app_.find(app); game != kept_games_by_app_.end())
          kept_deletions.push_back({game->second, std::move(step), std::move(failure)});
      };
      if (current.deleting_kept) add_kept(*current.deleting_kept, "Deleting…", "");
      for (const auto app : current.queued_kept_deletes)
        if (current.deleting_kept != app) add_kept(app, "", "");
      for (const auto& [app, error] : current.kept_delete_failures) add_kept(app, "", error);
      if (kept_deletions != kept_deletions_projected_ || force_kept_deletions_) {
        force_kept_deletions_ = false;
        kept_deletions_projected_ = kept_deletions;
        model_.UpdateKeptDeletions(std::move(kept_deletions));
      }
      std::vector<LiveLeftoverTitle> leftovers;
      for (const auto& title : current.leftover_titles) {
        leftovers.push_back({title.title_id, title.name, title.bytes});
        leftover_names_[title.title_id] = title.name;
      }
      if (leftovers != leftovers_projected_) {
        leftovers_projected_ = leftovers;
        model_.UpdateLeftoverTitles(std::move(leftovers));
      }
      std::vector<LiveLeftoverDelete> deletions;
      if (current.deleting_leftover_title) {
        const auto& id = *current.deleting_leftover_title;
        deletions.push_back({id, leftover_names_[id], current.deleting_leftover_step, ""});
      }
      for (const auto& id : current.queued_leftover_deletes)
        if (current.deleting_leftover_title != id) deletions.push_back({id, leftover_names_[id], "", ""});
      for (const auto& [id, error] : current.leftover_delete_failures)
        deletions.push_back({id, leftover_names_[id], "", error});
      if (deletions != leftover_deletions_projected_ || force_leftover_deletions_) {
        force_leftover_deletions_ = false;
        leftover_deletions_projected_ = deletions;
        model_.UpdateLeftoverDeletions(std::move(deletions));
      }
    }
  }
  if (model_.TakeSettingSuggestionShown()) runtime_->SettingSuggestionShown();
  auto plays = model_.TakeRuntimePlayRequests();
  {
    auto programs = model_.TakeRuntimeSetupPrograms();
    auto online = model_.TakeRuntimeOnlineLaunches();
    const auto untested = model_.TakeRuntimeUntestedSeen();
    for (const auto id : plays) {
      // Play past the untested notice: the start the notice held back goes on as it was asked for (its program
      // or Join), and the acknowledgement stays until the runtime gets it (a Cloud check may come first).
      if (untested.count(id)) {
        untested_seen_.insert(id);
        if (const auto held = untested_held_.find(id); held != untested_held_.end()) {
          if (!held->second.first.empty()) setup_programs_[id] = held->second.first;
          if (held->second.second) online_launches_[id] = *held->second.second;
          untested_held_.erase(held);
        }
        continue;
      }
      if (const auto found = programs.find(id); found != programs.end()) setup_programs_[id] = found->second;
      else setup_programs_.erase(id);
      if (const auto found = online.find(id); found != online.end()) online_launches_[id] = std::move(found->second);
      else online_launches_.erase(id);
    }
  }
  // A game whose update is putting its files in place doesn't start (the details page says so).
  if (installs_) std::erase_if(plays, [this](GameId id) { return installs_->Locked(id); });
  std::erase_if(plays, [this](GameId id) { return HoldForDropFolder(id, DropFolderNext::kPlay); });
  plays.insert(plays.end(), opened_plays.begin(), opened_plays.end());
  {
    const auto prepared_shared = runtime_->Shared();
    const auto& prepared = *prepared_shared;
    const bool usable = prepared.status == RuntimeHostStatus::kReady && prepared.kit_available;
    const auto record_of = [&prepared](GameId id) -> const RuntimeInstallView* {
      for (const auto& view : prepared.installs) if (view.game == id) return &view;
      return nullptr;
    };
    const auto ready = [](const RuntimeInstallView* view) {
      return view && view->state == runtime::PreparationState::kReady && !view->recovery_pending &&
             view->title_current && !runtime::AdmissionNeedsRepair(view->admission) && !view->files_changed &&
             view->title_icon_current;
    };
    const auto refusal_of = [&prepared](GameId id) {
      const auto found = prepared.refusals.find(NumberIn(prepared, id));
      return found == prepared.refusals.end() ? std::string{} : found->second;
    };
    // Play on a game that was never prepared prepares it first and starts it; so does a Repair. A title a newer kit
    // left behind updates and stops on a dialog, since the player may only have wanted the update.
    const auto needs_work = [](const RuntimeInstallView* view) {
      return view && view->state == runtime::PreparationState::kReady && !view->recovery_pending &&
             (!view->title_current || runtime::AdmissionNeedsRepair(view->admission) || view->files_changed ||
              !view->title_icon_current);
    };
    // A record left before Ready by an earlier session, with no journal to resume, is what the
    // game page calls "Not prepared": Play prepares it too, instead of asking the launcher.
    const auto unprepared = [](const RuntimeInstallView* view) {
      using runtime::PreparationState;
      return !view || ((view->state == PreparationState::kDownloaded || view->state == PreparationState::kPreparing ||
                        view->state == PreparationState::kRegistering) &&
                       !view->recovery_pending && !view->awaiting_registration);
    };
    // A game installed again on another drive still has the title made for its old folder; Prepare
    // makes it again for the new one.
    const auto moved = [this](const RuntimeInstallView* view) {
      if (view && view->moving) return true;  // a move that stopped part way: Prepare finishes it
      if (!view || view->install_path.empty() || view->recovery_pending) return false;
      const auto root = game_roots_.find(view->game);
      // The same folder on another USB mount is the game's drive changing places, which Prepare only records.
      return root != game_roots_.end() &&
             platform::WithoutUsbMountNumber(root->second) != platform::WithoutUsbMountNumber(view->install_path);
    };
    std::vector<GameId> direct;
    for (const auto id : plays) {
      if (usable && game_roots_.count(id) &&
          (unprepared(record_of(id)) || needs_work(record_of(id)) || moved(record_of(id))) &&
          !play_after_prepare_.count(id)) {
        auto& pending = play_after_prepare_[id];
        if (const auto* view = record_of(id); moved(view))
          pending.words = "Preparing the game on its new drive…";
        else if (needs_work(view)) {
          pending.words = !view->title_current ? "Updating runtime kit…"
                          : runtime::AdmissionNeedsRepair(view->admission) ? "Repairing game setup…"
                          : view->files_changed ? "Setting up the updated game…"
                                                : "Updating the game's icon…";
          pending.stops_when_ready = !view->title_current;
        }
        std::erase(auto_prepare_, id);
        ++play_notes_revision_;
      } else if (!play_after_prepare_.count(id)) {
        direct.push_back(id);
      }
    }
    plays = std::move(direct);
    // Finished downloads join the runtime's preparation queue in the order they finished, never over a
    // game that already has a record. The runtime prepares them one at a time.
    if (prepared.status != RuntimeHostStatus::kStarting)
      for (auto it = auto_prepare_.begin(); it != auto_prepare_.end();) {
        if (!usable || !game_roots_.count(*it) || (record_of(*it) && !moved(record_of(*it)))) {
          it = auto_prepare_.erase(it);
          continue;
        }
        if (cloud_busy_.count(*it)) { ++it; continue; }  // a move waits for saves in transit
        // A copied game whose folder recipe question is still open waits for the answer.
        if (model_.FolderRecipeWaiting(*it)) { ++it; continue; }
        play_after_prepare_.erase(*it);
        if (!HoldForDropFolder(*it, DropFolderNext::kPrepare)) RequestPrepare(*it);  // a drop-folder game's files open first
        it = auto_prepare_.erase(it);
      }
    // An updated game is set up for its new files as soon as nothing uses it, so it also starts the new version from
    // Home; Play does it only when this couldn't. Asked once per update and per Playden start (a refusal waits for
    // Play), and signed in to Steam, after Steam's details for the new content (TickAppDetails asks for them again).
    // Another store's game is set up again from its new install record at once.
    if (usable)
      for (const auto& view : prepared.installs) {
        const auto id = view.game;
        if (!view.files_changed || view.recovery_pending || view.state != runtime::PreparationState::kReady ||
            !game_roots_.count(id) || refresh_asked_.count(id) || play_after_prepare_.count(id) ||
            prepare_after_details_.count(id) || PrepareQueued(prepared, NumberIn(prepared, id)) ||
            IsNumber(prepared, prepared.preparing_app, id) || cloud_busy_.count(id) || SessionActive(id) ||
            (installs_ && installs_->Locked(id)) ||
            (id.store == Store::kSteam && refresh_details_.count(id) &&
             model_.state().account().authentication == AuthState::SignedIn))
          continue;
        refresh_asked_.insert(id);
        RequestPrepare(id);
      }
    // A title still waiting for the PS5 when Playden started is checked once: the
    // player left Playden since, so ShadowMountPlus has usually registered it. The
    // check only asks the console.
    if (usable && !startup_awaiting_known_) {
      startup_awaiting_known_ = true;
      registered_serial_seen_ = prepared.registered_serial;
      for (const auto& view : prepared.installs)
        if (view.awaiting_registration && startup_awaiting_.insert(view.game).second) ++startup_awaiting_revision_;
    }
    // While Playden runs, the runtime asks the mounter about titles waiting for the PS5 (a newer ShadowMountPlus
    // registers them with Playden open): one it finds registered is checked the same way.
    if (usable && prepared.registered_serial != registered_serial_seen_) {
      registered_serial_seen_ = prepared.registered_serial;
      for (const auto& view : prepared.installs)
        if (view.awaiting_registration && prepared.registered_waiting.count(view.runtime_number) &&
            startup_awaiting_.insert(view.game).second)
          ++startup_awaiting_revision_;
    }
    for (auto it = startup_awaiting_.begin(); it != startup_awaiting_.end();) {
      if (prepared.preparing_app) break;
      if (!game_roots_.count(*it)) { ++it; continue; }
      const auto* record = record_of(*it);
      if (record && record->awaiting_registration && !HoldForDropFolder(*it, DropFolderNext::kRegistrationCheck))
        SubmitPrepare(*it, false);
      it = startup_awaiting_.erase(it);
      ++startup_awaiting_revision_;
      break;  // one at a time, after the worker takes it
    }
    // A preparation the player started that ends waiting for the PS5: the game is
    // ready to play once Playden quits to Home, so the model offers that.
    for (auto it = ready_watch_.begin(); it != ready_watch_.end();) {
      const auto id = it->first;
      if (IsNumber(prepared, prepared.preparing_app, id)) { it->second.seen_preparing = true; ++it; continue; }
      // A preparation still queued in the runtime is not lost, however long it waits.
      const bool unseen_too_long = !it->second.seen_preparing && !PrepareQueued(prepared, NumberIn(prepared, id)) &&
          !prepare_after_details_.count(id) &&
          std::chrono::steady_clock::now() - it->second.submitted_at > std::chrono::seconds(15);
      if (!it->second.seen_preparing && !unseen_too_long) { ++it; continue; }
      const auto* record = record_of(id);
      // Announced once the model has the game's new state (after the projection below).
      if (it->second.seen_preparing && record && record->awaiting_registration) {
        ready_notices_.push_back(id);
        // The bottle is complete now and the game will first start from Home, maybe with Playden
        // closed: bring its Cloud saves in while Playden is still open (#50). With automatic sync
        // off, or for a store without Cloud saves, this does nothing (TickCloud drops it).
        if (CloudCapable(id)) sync_after_session_.insert(id);
      }
      it = ready_watch_.erase(it);
    }
    // Recreate bottle: once the title is removed, prepare the game again; it ends when that
    // preparation does (Ready, or waiting for the PS5 to register the new title).
    for (auto it = recreate_.begin(); it != recreate_.end();) {
      const auto id = it->first;
      auto& pending = it->second;
      const auto finish = [&](bool ok, std::string message) {
        recreate_results_[id] = {ok, std::move(message)};
        ++play_notes_revision_;
        it = recreate_.erase(it);
      };
      if (!pending.prepare_submitted) {
        if (prepared.removals_handled <= pending.removals_before || IsNumber(prepared, prepared.removing_app, id)) { ++it; continue; }
        if (const auto failure = prepared.removal_failures.find(NumberIn(prepared, id)); failure != prepared.removal_failures.end()) {
          finish(false, failure->second);
          continue;
        }
        if (record_of(id)) { finish(false, "The PS5 title could not be removed."); continue; }
        pending.prepare_submitted = true;
        pending.refusal = refusal_of(id);
        pending.submitted_at = std::chrono::steady_clock::now();
        if (!HoldForDropFolder(id, DropFolderNext::kRecreate)) {
          SubmitPrepare(id);
        } else if (!drop_folder_opens_.count(id)) {
          finish(false, "Playden is busy. Try again in a moment.");
          continue;
        }
        ++it;
        continue;
      }
      // Its drop folder's files are still being opened (that has a timeout of its own).
      if (drop_folder_opens_.count(id)) { ++it; continue; }
      if (IsNumber(prepared, prepared.preparing_app, id)) { pending.seen_preparing = true; ++it; continue; }
      const bool unseen_too_long = !pending.seen_preparing && !PrepareQueued(prepared, NumberIn(prepared, id)) &&
          std::chrono::steady_clock::now() - pending.submitted_at > std::chrono::seconds(15);
      if (!pending.seen_preparing && !unseen_too_long) { ++it; continue; }
      const auto* record = record_of(id);
      if (record && (ready(record) || record->awaiting_registration))
        finish(true, record->awaiting_registration ? "Bottle recreated. On Home soon, or once you quit Playden."
                                                   : "Bottle recreated with the saves and settings brought back.");
      else
        finish(false, refusal_of(id).empty() ? "The game could not be prepared again; press Prepare on the game page."
                                              : refusal_of(id));
    }
    // Update runtime: done when its preparation ends, with the title on the kit's runtime or with the refusal.
    for (auto it = runtime_updates_.begin(); it != runtime_updates_.end();) {
      const auto id = it->first;
      auto& pending = it->second;
      if (drop_folder_opens_.count(id)) { ++it; continue; }  // its files are still being opened
      if (IsNumber(prepared, prepared.preparing_app, id)) { pending.seen_preparing = true; ++it; continue; }
      const bool queued = PrepareQueued(prepared, NumberIn(prepared, id)) || prepare_after_details_.count(id);
      const bool handled = !queued && prepared.prepares_handled > pending.prepares_handled;
      const bool unseen_too_long = !pending.seen_preparing && !queued && !prepared.preparing_app &&
          std::chrono::steady_clock::now() - pending.submitted_at > std::chrono::seconds(15);
      if (!pending.seen_preparing && !handled && !unseen_too_long) { ++it; continue; }
      const auto* record = record_of(id);
      const auto refusal = refusal_of(id);
      runtime_update_results_[id] = ready(record) ? std::pair<bool, std::string>{true, "Runtime kit updated."}
          : std::pair<bool, std::string>{false, refusal.empty() ? "The runtime kit could not be updated." : refusal};
      ++play_notes_revision_;
      it = runtime_updates_.erase(it);
    }
    for (auto it = play_after_prepare_.begin(); it != play_after_prepare_.end();) {
      const auto id = it->first;
      auto& pending = it->second;
      if (!pending.queued) {
        // A move removes the old title and bottle: saves still in transit finish first.
        if (moved(record_of(id)) && cloud_busy_.count(id)) { ++it; continue; }
        pending.queued = true;
        pending.refusal = refusal_of(id);
        pending.prepares_handled = prepared.prepares_handled;
        pending.queued_at = std::chrono::steady_clock::now();
        RequestPrepare(id);
        ++it;
        continue;
      }
      if (IsNumber(prepared, prepared.preparing_app, id)) { pending.seen_preparing = true; ++it; continue; }
      // A title still made for the game's old folder waits for the preparation that moves it.
      if (ready(record_of(id)) && !moved(record_of(id))) {
        if (pending.stops_when_ready) model_.NotifyRuntimeUpdated(id);
        else plays.push_back(id);
        it = play_after_prepare_.erase(it);
        ++play_notes_revision_;
        continue;
      }
      // Prepare ended without a Ready title, or was refused before it was seen starting:
      // Play says why, so a press never ends with nothing on screen.
      // Another game's preparation finishing says nothing about this one while it is still queued.
      const bool queued = PrepareQueued(prepared, NumberIn(prepared, id)) || prepare_after_details_.count(id);
      const bool handled = !queued && prepared.prepares_handled > pending.prepares_handled && !IsNumber(prepared, prepared.preparing_app, id);
      const bool unseen_too_long = !pending.seen_preparing && !queued && !prepared.preparing_app &&
          std::chrono::steady_clock::now() - pending.queued_at > std::chrono::seconds(15);
      if (pending.seen_preparing || handled || refusal_of(id) != pending.refusal || !game_roots_.count(id) ||
          unseen_too_long) {
        if (game_roots_.count(id) && !record_of(id)) {
          const auto refusal = refusal_of(id);
          model_.NotifyPlayStopped(id, refusal.empty() ? "The game could not be prepared." : refusal);
        } else if (const auto* record = record_of(id); record && !record->awaiting_registration) {
          model_.NotifyPlayStopped(id, !refusal_of(id).empty() ? refusal_of(id)
                                       : !record->failure.empty() ? record->failure
                                                                  : "The game could not be prepared.");
        }
        it = play_after_prepare_.erase(it);
        ++play_notes_revision_;
        continue;
      }
      ++it;
    }
  }
  for (const auto id : plays) {
    if (sync_before_play_.count(id)) continue;
    // Play checks Cloud saves first, as Steam does before a game starts; the
    // game starts once its saves are in step.
    const bool cloud_known = CloudCapable(id) && game_roots_.count(id) && !saves_root_.empty() && model_.state().cloud_saves_auto;
    if (cloud_known && !play_without_sync_.erase(id)) {
      sync_before_play_[id] = false;
      play_notes_[id] = "Checking Cloud saves before starting…";
      ++play_notes_revision_;
      continue;
    }
    play_notes_.erase(id);
    ++play_notes_revision_;
    plays_ready_.push_back(id);
  }
  std::vector<GameId> later;
  for (const auto id : plays_ready_) {
    // Never start a game while its saves are moving; it starts once they stop.
    if (cloud_busy_.count(id)) { later.push_back(id); continue; }
    bool busy = false;
    const auto app = RuntimeApp(*runtime_, id, &busy);
    if (busy) { later.push_back(id); continue; }  // the game's first number waits for the runtime worker
    if (!app) continue;
    // Marked as starting for the install worker's gate first, then the update lock checked: an update that
    // began putting its files in place since Play was pressed stops the game here, and one that asks the
    // gate after this sees the game starting and waits.
    {
      std::lock_guard<std::mutex> lock(gate_mutex_);
      gate_blocked_.insert(id);
    }
    if (installs_ && installs_->Locked(id)) {
      const auto snapshot = installs_->Snapshot();
      const bool moving = std::any_of(snapshot.jobs.begin(), snapshot.jobs.end(), [id](const steam::InstallJobView& job) {
        return job.id == id && job.kind == steam::InstallJobKind::kMove;
      });
      model_.NotifyPlayStopped(id, moving ? "The game is moving to another drive. Play once the move finishes."
                                          : "The game's update is putting its files in place. Play once it finishes.");
      setup_programs_.erase(id);
      online_launches_.erase(id);
      continue;
    }
    play_queued_.insert(id);
    ++plays_requested_;
    const auto program = setup_programs_.find(id);
    const auto online = online_launches_.find(id);
    // Kept in case the runtime holds this start back for the untested notice.
    untested_held_[id] = {program == setup_programs_.end() ? std::string() : program->second,
                          online == online_launches_.end() ? std::nullopt
                                                           : std::optional<playden::runtime::OnlineLaunch>(online->second)};
    runtime_->Play(*app, program == setup_programs_.end() ? std::string() : program->second,
                   online == online_launches_.end() ? playden::runtime::OnlineLaunch{} : std::move(online->second),
                   untested_seen_.erase(id) != 0);
    if (program != setup_programs_.end()) setup_programs_.erase(program);
    if (online != online_launches_.end()) online_launches_.erase(online);
  }
  plays_ready_ = std::move(later);
  {
    const auto current_shared = runtime_->Shared();
    const auto& current = *current_shared;
    if (current.handoff_ready && current.launch && !cloud_busy_.count(current.launch->game)) {
      // This start's settings are published; Playden may not get to run again once the game takes over.
      model_.EndOneSessionLogging(current.launch->game);
      runtime_->Handoff();
    }
  }
  const auto snapshot_shared = runtime_->Shared();
  const auto& snapshot = *snapshot_shared;
  // Queued Plays are settled once the worker has handled every request; their
  // sessions or refusals are then visible.
  if (snapshot.plays_handled >= plays_requested_) {
    // A Play refused because the game's publisher needs the player's account asks to sign in, once; one
    // refused because nobody has tested the game yet says so and offers to play it anyway.
    for (const auto id : play_queued_)
      if (const auto code = snapshot.play_refusal_codes.find(NumberIn(snapshot, id)); code != snapshot.play_refusal_codes.end()) {
        if (code->second == kPlayRefusalPublisherSignIn) model_.NotifyPublisherSignInNeeded(id);
        else if (code->second == kPlayRefusalPublisherUntested) model_.NotifyPublisherUntested(id);
        if (code->second != kPlayRefusalPublisherUntested) untested_held_.erase(id);
      } else {
        untested_held_.erase(id);
      }
    play_queued_.clear();
  }
  if (snapshot.launch) {
    const std::pair<GameId, runtime::LaunchState> current{snapshot.launch->game, snapshot.launch->state};
    // A launch that failed after the handoff: Playden says it couldn't start and offers what to do, instead of asking
    // "Did it start?" (it never syncs or retries updates).
    // A game the publisher hasn't added to the player's account says how to add it instead (#1275).
    if (current.second == runtime::LaunchState::kFailed && last_launch_ != current && snapshot.launch->played_seconds) {
      if (snapshot.launch->code == kLaunchPublisherNotActivated)
        model_.NotifyPublisherNotActivated(current.first, snapshot.launch->message);
      else
        model_.NotifyStartFailed(current.first, snapshot.launch->message);
    }
    if (current.second == runtime::LaunchState::kExited && last_launch_ != current) {
      if (CloudCapable(current.first)) sync_after_session_.insert(current.first);
      // Playden asks how the game ran (the runtime measured the session). played_seconds runs from the
      // handoff to when the runtime noticed the exit, so it includes time Playden was suspended or
      // closed while the game ran: an upper bound. Neither RuntimeLaunchView nor the launch journal
      // records when the game itself ended, so nothing here can narrow it.
      // How long the game itself ran (its session report) tells a Steam CEG program its DRM stopped at once.
      if (snapshot.launch->played_seconds)
        model_.NotifySessionEnded(current.first, *snapshot.launch->played_seconds, snapshot.launch->run_seconds);
      // An update waiting for the game to close tries again now rather than after its wait.
      if (installs_) installs_->RetryWaiting(current.first.store);
    }
    last_launch_ = current;
  }
  const auto announce_ready = [this] {
    for (const auto id : ready_notices_) model_.NotifyReadyToPlay(id);
    ready_notices_.clear();
  };
  {
    // Queue's Preparation section: the runtime's queue in order, then games Playden holds back before
    // asking for them (Steam's launch options, saves in transit, a Play waiting to ask).
    PreparationQueue queue;
    if (snapshot.preparing_app) queue.active = GameIn(snapshot, *snapshot.preparing_app);
    for (const auto app : snapshot.queued_prepares) queue.waiting.push_back(GameIn(snapshot, app));
    const auto add = [&queue](GameId id) {
      if (queue.active != id && std::find(queue.waiting.begin(), queue.waiting.end(), id) == queue.waiting.end())
        queue.waiting.push_back(id);
    };
    for (const auto id : prepare_after_details_) add(id);
    for (const auto id : auto_prepare_) if (game_roots_.count(id)) add(id);
    for (const auto& [id, pending] : play_after_prepare_) if (!pending.queued) add(id);
    if (prepare_next_pending_)
      if (const auto found = std::find(queue.waiting.begin(), queue.waiting.end(), *prepare_next_pending_);
          found != queue.waiting.end())
        std::rotate(queue.waiting.begin(), found, found + 1);
    for (const auto& done : snapshot.prepared)
      if (game_roots_.count(GameIn(snapshot, done.runtime_number))) queue.completed.push_back({GameIn(snapshot, done.runtime_number), done.finished_at});
    for (const auto& [app, refusal] : snapshot.refusals)
      if (const auto id = GameIn(snapshot, app); game_roots_.count(id) && queue.active != id &&
          std::find(queue.waiting.begin(), queue.waiting.end(), id) == queue.waiting.end())
        queue.refused[id] = refusal;
    // Uninstalls in the order they run; only those at work say their step.
    for (const auto id : uninstalls_.Active())
      queue.uninstalls.push_back({id, uninstalls_.Started(id, files_deleting_) ? UninstallStatus(id) : std::string()});
    model_.UpdatePreparationQueue(std::move(queue));
  }
  if (snapshot.revision == runtime_revision_ && install_revision_ == runtime_install_revision_ &&
      locations_revision_ == runtime_locations_revision_ &&
      cloud_revision_ == runtime_cloud_revision_ && play_notes_revision_ == runtime_notes_revision_ &&
      startup_awaiting_revision_ == runtime_awaiting_revision_) {
    announce_ready();
    return;
  }
  runtime_notes_revision_ = play_notes_revision_;
  runtime_awaiting_revision_ = startup_awaiting_revision_;
  runtime_revision_ = snapshot.revision;
  runtime_install_revision_ = install_revision_;
  runtime_locations_revision_ = locations_revision_;
  runtime_cloud_revision_ = cloud_revision_;
  const bool usable = snapshot.status == RuntimeHostStatus::kReady && snapshot.kit_available;
  const auto state = snapshot.status == RuntimeHostStatus::kStarting ? RuntimeState::Checking
                   : snapshot.status == RuntimeHostStatus::kUnavailable ? RuntimeState::Failed
                   : usable ? RuntimeState::Ready : RuntimeState::Unavailable;
  model_.UpdateRuntimeProblem(snapshot.status == RuntimeHostStatus::kUnavailable
                                  ? (snapshot.reason.empty() ? std::string("unknown reason") : snapshot.reason)
                                  : std::string{});
  std::vector<LiveRuntimeGame> games;
  for (const auto& [id, root] : game_roots_) {
    LiveRuntimeGame game; game.game_id = id;
    // The Steam app ID its Steamworks emulator was given, for Game settings' "Steam app ID".
    if (const auto steam_app = snapshot.steamworks_apps.find(NumberIn(snapshot, id)); steam_app != snapshot.steamworks_apps.end()) {
      game.steam_app_id = steam_app->second.app_id;
      game.steam_app_from_game_file = steam_app->second.source == SteamworksAppView::Source::kGameFile;
    }
    const RuntimeInstallView* record = nullptr;
    for (const auto& view : snapshot.installs) if (view.game == id) record = &view;
    const auto refusal = snapshot.refusals.find(NumberIn(snapshot, id));
    game.has_title = record != nullptr;
    if (record) {
      game.failure_code = record->failure_code;
      game.recipe_id = record->recipe_id;
      game.recipe_version = record->recipe_version;
    }
    if (const auto fallback = snapshot.recipe_fallbacks.find(NumberIn(snapshot, id)); fallback != snapshot.recipe_fallbacks.end())
      game.recipe_fallback = fallback->second;
    if (const auto failure = snapshot.recipe_switch_failures.find(NumberIn(snapshot, id));
        failure != snapshot.recipe_switch_failures.end())
      game.recipe_switch_failure = failure->second;
    if (snapshot.status == RuntimeHostStatus::kStarting) {
      game.status = "Checking";
    } else if (snapshot.status != RuntimeHostStatus::kReady) {
      game.status = "Unavailable"; game.detail = snapshot.reason;
    } else if (IsNumber(snapshot, snapshot.removing_app, id)) {
      game.status = "Removing"; game.detail = "Removing the game's PS5 title";
    } else if (IsNumber(snapshot, snapshot.preparing_app, id) && record && record->moving) {
      // Prepare removes the title made for the game's old folder (installed again on another drive).
      game.status = "Preparing"; game.detail = "Removing the PS5 title made for the game's old drive";
    } else if (record && record->moving) {
      // That removal stopped part way: Play or Prepare finishes the move, never an uninstall of the new download.
      game.status = "Needs repair"; game.can_prepare = usable; game.moving = true;
      game.detail = "Play finishes moving the PS5 title to the game's new drive.";
    } else if (record && record->state == runtime::PreparationState::kRemoving) {
      game.status = "Removal incomplete"; game.can_prepare = true;
      game.detail = !record->failure.empty() ? record->failure
                  : record->removal_deletes_saves
                      ? "Retry finishes the uninstall that deletes the game's saves: its PS5 title and saves, then the game."
                      : "Retry finishes removing the PS5 title, then uninstalls the game.";
    } else if (IsNumber(snapshot, snapshot.preparing_app, id)) {
      game.status = "Preparing";
      game.detail = IsNumber(snapshot, snapshot.work_app, id) && !snapshot.work_step.empty()
          ? snapshot.work_step
          : PreparationProgressWords(record != nullptr, record ? record->step : std::string{});
    } else if (record && record->state == runtime::PreparationState::kReady && record->title_missing) {
      game.status = "Needs repair"; game.can_prepare = game.title_missing = usable;
      game.detail = "Its PS5 title was deleted · Recreate the bottle to make it again (saves are kept)";
    } else if (record && record->state == runtime::PreparationState::kReady && !record->recovery_pending &&
               !record->title_current) {
      game.status = "Runtime kit update available"; game.can_prepare = usable;
      game.detail = "Play updates the runtime kit first; the game and its saves stay as they are";
    } else if (record && record->state == runtime::PreparationState::kReady && !record->recovery_pending &&
               runtime::AdmissionNeedsRepair(record->admission)) {
      game.status = "Needs repair"; game.can_prepare = usable;
      game.detail = "Play repairs the game's setup first (" + record->admission + ")";
    } else if (record && record->state == runtime::PreparationState::kReady && !record->recovery_pending) {
      game.status = "Ready"; game.detail = record->title_id; game.ready = true;
    } else if (record && record->awaiting_registration) {
      // Staged and submitted: ShadowMountPlus registers it as soon as Playden quits,
      // so the game is ready to play from Home. Checking only asks the console.
      game.status = "Waiting for the PS5"; game.awaiting_registration = true;
      game.detail = "On Home soon, or once you quit Playden";
      game.can_prepare = usable;
      // Its check is still to come (its files being opened, or queued behind other work): the PS5 has usually added it
      // to Home since Playden last ran, and Finish setup would only quit Playden again (#1449, #1416).
      const auto opening = drop_folder_opens_.find(id);
      game.registration_check = startup_awaiting_.count(id) || PrepareQueued(snapshot, NumberIn(snapshot, id)) ||
                                (opening != drop_folder_opens_.end() && opening->second.registration_check);
      if (game.registration_check) game.detail = "Checking whether the game is on the PS5 Home screen";
    } else if (record && record->recovery_pending &&
               (record->step == "register" || record->step == "await-native" || record->step == "query-native")) {
      // The registration was submitted but not confirmed. Checking only asks the
      // console; an uncertain registration is never submitted again.
      game.status = "Registration pending";
      game.detail = "The console has not confirmed " + record->title_id +
                    " yet. Check again only asks the console; Playden never registers a title twice.";
      game.can_prepare = usable;
    } else if (record && record->recovery_pending) {
      game.status = "Needs recovery";
      game.detail = record->failure.empty() ? "Resume continues the saved preparation." : record->failure;
      game.can_prepare = usable;
    } else if (record && (record->state == runtime::PreparationState::kFailed ||
                          record->state == runtime::PreparationState::kUnavailable)) {
      game.status = "Failed"; game.detail = record->failure; game.can_prepare = usable;
    } else {
      game.status = usable ? "Not prepared" : "No runtime kit";
      game.detail = usable ? "Play prepares it: a private bottle and the game's own PS5 title" : snapshot.kit_reason;
      game.can_prepare = usable;
    }
    // Preparation and its recovery checks require the kit. Keep actions that
    // launch or remove an existing title, and route blocked setup to Settings.
    if (snapshot.status == RuntimeHostStatus::kReady && !usable &&
        (game.status == "Runtime kit update available" || game.status == "Needs repair" ||
         game.status == "Needs recovery" || game.status == "Failed" || game.status == "Registration pending"))
      game.status = "No runtime kit";
    if (refusal != snapshot.refusals.end() && !game.ready) game.detail = refusal->second;
    // A setup left over from an earlier kit: what to do, not the check that failed (or the refusal saying so).
    if (record && record->setup_other_kit && usable &&
        (game.status == "Needs recovery" || game.status == "Failed" || game.status == "Not prepared")) {
      game.setup_other_kit = true;
      game.detail = "Started with an earlier version of the runtime kit · Recreate the bottle to finish (saves are kept)";
    }
    // A refusal is the latest Play's outcome (an accepted Play clears it): an earlier session's end doesn't replace it.
    const bool refused_now = snapshot.play_refusals.count(NumberIn(snapshot, id)) != 0;
    if (auto refused = PlayRefusalFor(snapshot, NumberIn(snapshot, id)); !refused.detail.empty()) {
      game.play_detail = std::move(refused.detail);
      game.play_refusal = std::move(refused.for_player);
    }
    const bool launching = snapshot.launch && snapshot.launch->game == id;
    if (launching) {
      using runtime::LaunchState;
      switch (snapshot.launch->state) {
        case LaunchState::kWaitingForCloud: game.play_status = "Waiting for Cloud"; break;
        case LaunchState::kReadyToHandoff:
        case LaunchState::kLaunching: game.play_status = "Starting…"; break;
        case LaunchState::kRunning: game.play_status = "Playing"; break;
        case LaunchState::kExited:
          if (!refused_now) game.play_detail = "The last session ended.";
          break;
        case LaunchState::kFailed:
          if (refused_now) break;
          game.play_detail = snapshot.launch->message.empty() ? "The game could not start."
                                                              : "Could not start: " + snapshot.launch->message;
          break;
        case LaunchState::kIdle: break;
      }
    }
    // What this game's last run asked for and couldn't start, once its name is known.
    if (const auto hint = snapshot.launcher_hints.find(NumberIn(snapshot, id));
        hint != snapshot.launcher_hints.end() && !launcher_hints_told_.count(hint->first) &&
        model_.NotifyLauncherHint(id, hint->second))
      launcher_hints_told_.insert(hint->first);
    // A setting that fixes what its last run's log shows.
    if (const auto offer = snapshot.setting_suggestions.find(NumberIn(snapshot, id));
        offer != snapshot.setting_suggestions.end() && !setting_suggestions_told_.count(offer->first) &&
        model_.NotifySettingSuggestion(id, offer->second))
      setting_suggestions_told_.insert(offer->first);
    // What the latest Play went ahead without (Microsoft's MFC), unless something newer is said.
    if (const auto notice = snapshot.play_notices.find(NumberIn(snapshot, id));
        notice != snapshot.play_notices.end() && game.play_detail.empty())
      game.play_detail = notice->second;
    // One launch at a time: Play waits while any session is undecided.
    const bool busy = snapshot.launch && (snapshot.launch->state == runtime::LaunchState::kWaitingForCloud ||
                                          snapshot.launch->state == runtime::LaunchState::kReadyToHandoff ||
                                          snapshot.launch->state == runtime::LaunchState::kLaunching ||
                                          snapshot.launch->state == runtime::LaunchState::kRunning);
    // Updating or repairing waits while this game is being started or played, and a queued
    // preparation is not asked for twice.
    if ((launching && busy) || PrepareQueued(snapshot, NumberIn(snapshot, id))) game.can_prepare = false;
    // Queued behind another game's setup, from the runtime's queue or a Play that waits to ask it.
    const auto waiting_play = play_after_prepare_.find(id);
    game.queued = !IsNumber(snapshot, snapshot.preparing_app, id) &&
                  (PrepareQueued(snapshot, NumberIn(snapshot, id)) ||
                   (waiting_play != play_after_prepare_.end() && !waiting_play->second.queued));
    game.can_play = game.ready && !busy && !IsNumber(snapshot, snapshot.preparing_app, id) && !cloud_busy_.count(id) &&
                    play_queued_.empty() && !sync_before_play_.count(id);
    if (const auto note = play_notes_.find(id); note != play_notes_.end() && !launching) game.play_detail = note->second;
    if (sync_before_play_.count(id)) game.play_status = "Checking saves…";
    if (const auto physx = snapshot.physx_needed.find(NumberIn(snapshot, id)); physx != snapshot.physx_needed.end())
      game.physx_needed = physx->second;
    // Play's own work before the launch (a game moved in 0.6 is republished first).
    if (const auto progress = snapshot.play_progress.find(NumberIn(snapshot, id)); progress != snapshot.play_progress.end()) {
      game.play_status = progress->second; game.can_play = false; game.can_prepare = false;
      game.play_work = progress->second;
    }
    if (const auto pending = play_after_prepare_.find(id); pending != play_after_prepare_.end()) {
      game.play_status = pending->second.words; game.can_prepare = false;
    }
    if (auto status = UninstallStatus(id); !status.empty()) {
      game.uninstall_status = std::move(status);
      game.can_play = false; game.can_prepare = false;
    }
    // A retry is in flight: do not republish its previous refusal as a new outcome.
    if (play_queued_.count(id) || sync_before_play_.count(id)) game.play_detail.clear();
    if (game.ready && cloud_busy_.count(id) && game.play_detail.empty()) game.play_detail = "Waiting for Cloud saves to finish.";
    // Preparation and Play may extract a publisher's runtime first: its step and progress show on
    // the Play button.
    if (IsNumber(snapshot, snapshot.work_app, id) && !snapshot.work_step.empty() && game.uninstall_status.empty())
      game.play_status = snapshot.work_step;
    if (snapshot.work_progress && (IsNumber(snapshot, snapshot.preparing_app, id) || IsNumber(snapshot, snapshot.removing_app, id) ||
                                   !game.play_work.empty() || IsNumber(snapshot, snapshot.work_app, id)))
      game.progress = snapshot.work_progress;
    // Game settings and maintenance: the prepared title's state, the console's answer on
    // whether it runs, and the newest maintenance outcome.
    if (record) {
      game.prepared = record->state == runtime::PreparationState::kReady && !record->recovery_pending &&
                      snapshot.status == RuntimeHostStatus::kReady;
      game.settings_revision = record->settings_revision;
      game.launch_entry_id = record->launch_entry_id;
      game.runtime_current = record->runtime_current;
      game.title_kit_version = record->title_kit_version;
      game.save_backups = record->save_backups;
      game.latest_save_backup = record->latest_save_backup;
      // The game's own icon file (a GOG copy's), as its title's icon uses it, falling back to its program's icon;
      // else its program's icon.
      std::string program_path;
      if (auto program = record->launch_path; !program.empty() && !record->install_path.empty()) {
        std::replace(program.begin(), program.end(), '\\', '/');
        program_path = record->install_path + "/" + program;
      }
      if (!record->title_icon_file.empty()) game.program_icon = ProgramIconSource(record->title_icon_file, program_path);
      else if (!program_path.empty()) game.program_icon = ProgramIconSource(program_path);
    }
    if (const auto answer = snapshot.activity.find(NumberIn(snapshot, id)); answer != snapshot.activity.end())
      game.activity = answer->second.first == runtime::NativeActivity::kStopped ? TitleActivity::Stopped
                    : answer->second.first == runtime::NativeActivity::kActive ? TitleActivity::Running
                                                                              : TitleActivity::Unknown;
    if (launching && busy) game.activity = TitleActivity::Running;
    if (const auto found = snapshot.maintenance.find(NumberIn(snapshot, id)); found != snapshot.maintenance.end()) {
      const auto action = found->second.action;
      game.maintenance = action == RuntimeMaintenance::kClearShaderCache ? MaintenanceKind::ClearShaderCache
                       : action == RuntimeMaintenance::kRepair ? MaintenanceKind::Repair
                       : action == RuntimeMaintenance::kBackupSaves ? MaintenanceKind::BackupSaves
                       : action == RuntimeMaintenance::kRegisterAgain ? MaintenanceKind::RegisterAgain
                       : action == RuntimeMaintenance::kRepairPublisher ? MaintenanceKind::RepairPublisher
                                                                    : MaintenanceKind::ApplySettings;
      game.maintenance_running = found->second.running;
      game.maintenance_ok = found->second.ok;
      game.maintenance_message = found->second.message;
    }
    if (recreate_.count(id)) {
      game.maintenance = MaintenanceKind::RecreateBottle;
      game.maintenance_running = true;
      game.maintenance_message.clear();
    } else if (const auto result = recreate_results_.find(id); result != recreate_results_.end() &&
               (!game.maintenance || !game.maintenance_running)) {
      game.maintenance = MaintenanceKind::RecreateBottle;
      game.maintenance_running = false;
      game.maintenance_ok = result->second.first;
      game.maintenance_message = result->second.second;
    }
    if (runtime_updates_.count(id)) {
      game.maintenance = MaintenanceKind::UpdateRuntime;
      game.maintenance_running = true;
      game.maintenance_message.clear();
    } else if (const auto result = runtime_update_results_.find(id); result != runtime_update_results_.end() &&
               (!game.maintenance || !game.maintenance_running)) {
      game.maintenance = MaintenanceKind::UpdateRuntime;
      game.maintenance_running = false;
      game.maintenance_ok = result->second.first;
      game.maintenance_message = result->second.second;
    }
    games.push_back(std::move(game));
  }
  model_.SetGeneratedRecipes(snapshot.generated_recipes);
  {
    std::map<GameId, LiveGameSetup> setups;
    for (const auto& [app, setup] : snapshot.game_setups) {
      auto& live = setups[GameIn(snapshot, app)];
      live.programs = setup.programs;
      live.scanned = setup.scanned;
      live.draft = setup.draft;
      live.refusal_soft = setup.refusal_soft;
      for (const auto& choice : setup.steam_choices) live.steam_choices.push_back({choice.path, choice.helper});
      if (const auto refusal = snapshot.refusals.find(app); refusal != snapshot.refusals.end()) live.refusal = refusal->second;
    }
    model_.SetGameSetups(std::move(setups));
  }
  // Game settings rows follow what the verified kit can apply; no kit applies nothing gated.
  if (snapshot.status != RuntimeHostStatus::kStarting) {
    auto capabilities = snapshot.kit ? snapshot.kit->capabilities : std::vector<std::string>{};
    if (kit_capabilities_ != capabilities) {
      model_.SetKitCapabilities(runtime::KitCapabilitiesFromManifest(capabilities, true));
      kit_capabilities_ = std::move(capabilities);
    }
    // The kit's view, for what community recipes require of it (CommunityRecipeFits).
    const std::string manifest = snapshot.kit ? snapshot.kit->manifest_sha256 : std::string();
    if (!kit_view_sent_ || manifest != kit_view_manifest_) {
      model_.SetKitView(snapshot.kit ? std::optional<runtime::VerifiedKitView>(snapshot.kit->view) : std::nullopt);
      kit_view_sent_ = true;
      kit_view_manifest_ = manifest;
    }
  }
  model_.UpdateRuntime(state, games);
  // Uninstalls that stopped part way, also of games whose files are gone and so have no entry above (#1441).
  {
    std::map<GameId, bool> unfinished;
    for (const auto& view : snapshot.installs)
      if (view.state == runtime::PreparationState::kRemoving && !view.moving)
        unfinished[view.game] = unfinished[view.game] || view.removal_deletes_saves;
    model_.UpdateUnfinishedRemovals(std::move(unfinished));
  }
  model_.UpdateDriveUpdates(snapshot.drive_updates_done, snapshot.drive_updates_total, snapshot.drive_updates_failed);
  model_.SetRuntimeLeftovers(snapshot.leftover_requests);
  model_.SetRuntimeCopies(snapshot.runtime_copies, snapshot.runtime_copy_bytes, snapshot.sharing_runtime,
                          snapshot.runtime_share_ok, snapshot.runtime_share_message, snapshot.runtime_shares_handled);
  LiveKitInfo kit;
  if (snapshot.kit) {
    kit = {snapshot.kit->view.kit_id, snapshot.kit->manifest_sha256, snapshot.kit->expected_manifest_sha256,
           snapshot.kit->prospero_win_revision, snapshot.kit->source_dirty, {}, {}};
    // The artifact is "<wine revision>-kit-<version>"; kits before 0.10 name no version.
    const auto& artifact = snapshot.kit->view.runtime.artifact_revision;
    if (update::KitVersionFromArtifact(artifact)) kit.version = artifact.substr(artifact.find("-kit-") + 5);
  }
  else
    kit.unavailable_reason = snapshot.status == RuntimeHostStatus::kReady ? snapshot.kit_reason : std::string{};
  kit.steam_client = snapshot.steam_client_version;
  model_.SetKitInfo(std::move(kit));
  announce_ready();
}
void Controller::BeginUninstall(GameId id, bool delete_saves) {
  // Only Playden's own installs are uninstalled: a game played in place is never deleted. An imported
  // one leaves the library instead, once its PS5 title is gone (its files stay, its bottle is kept).
  const auto* location = LocationOf(id);
  const bool external = location && !location->managed();
  if (external && !(id.store == Store::kLocal && local_)) return;
  // A moving game finishes or cancels its move first: the install service refuses its uninstall.
  if (installs_) {
    const auto snapshot = installs_->Snapshot();
    if (std::any_of(snapshot.jobs.begin(), snapshot.jobs.end(), [id](const steam::InstallJobView& job) {
          return job.id == id && job.kind == steam::InstallJobKind::kMove;
        })) {
      StopUninstall(id, "The game is moving to another drive. Wait for the move, or cancel it in the Queue.");
      return;
    }
  }
  if (external) delete_saves = false;
  if (!runtime_ && external) { local_->Remove(id.value); return; }
  // Without the runtime there is no PS5 title to remove: the download goes as before.
  if (!runtime_) { if (installs_) installs_->Uninstall(id); return; }
  // A preparation still waiting would make a title for files about to be deleted: it leaves the queue.
  // One already running finishes first (TickUninstalls waits), so its title is removed with the rest.
  // A game with no number yet has nothing queued to withdraw (queuing gives it one).
  {
    bool busy = false;
    if (const auto app = RuntimeApp(*runtime_, id, &busy)) runtime_->WithdrawPrepare(*app);
  }
  std::erase(auto_prepare_, id);
  prepare_after_import_.erase(id);
  prepare_after_details_.erase(id);
  play_after_prepare_.erase(id);
  runtime_updates_.erase(id);
  if (prepare_next_pending_ == id) prepare_next_pending_.reset();
  // Its files are gone (#1167): only its PS5 title goes. A download that finishes meanwhile stays.
  // So is a game whose uninstall stopped part way after its files went (#1441): Uninstall finishes removing its title.
  const auto snapshot = runtime_->Shared();
  const bool removal_left = std::any_of(snapshot->installs.begin(), snapshot->installs.end(), [id](const RuntimeInstallView& view) {
    return view.game == id && view.state == runtime::PreparationState::kRemoving && !view.moving;
  });
  if (!location && (gone_games_.count(id) || removal_left)) title_only_uninstalls_.insert(id);
  else title_only_uninstalls_.erase(id);
  // With automatic sync off, nothing moves to or from Steam Cloud unless the player syncs from Saves.
  if (uninstalls_.Begin(id, delete_saves, CloudCapable(id) && game_roots_.count(id) && !saves_root_.empty() &&
                                              model_.state().cloud_saves_auto))
    ++play_notes_revision_;
}
void Controller::StopUninstall(GameId id, const std::string& reason) {
  ++play_notes_revision_;
  model_.NotifyUninstallStopped(id, reason);
}
std::string Controller::UninstallStatus(GameId id) const {
  const auto step = uninstalls_.Step(id);
  if (!step) return {};
  // Only the uninstalls at work say what they do; the others wait their turn.
  if (!uninstalls_.Started(id, files_deleting_)) return "Waiting to uninstall";
  switch (*step) {
    case UninstallStep::kSync: return "Syncing saves…";
    case UninstallStep::kRemoveTitle: return "Removing PS5 title…";
    case UninstallStep::kRemoveDownload: break;
  }
  // An imported game played from its drive leaves the library; its files stay.
  const auto* location = LocationOf(id);
  return location && !location->managed() ? "Removing from Playden…" : "Deleting files…";
}
void Controller::TickUninstalls() {
  if (!runtime_) return;
  // A status that changed (a sync sent, a title removed) is projected again.
  const auto project = [this] {
    std::vector<std::pair<GameId, std::string>> statuses;
    for (const auto id : uninstalls_.Active()) statuses.emplace_back(id, UninstallStatus(id));
    if (statuses != uninstall_statuses_) {
      uninstall_statuses_ = std::move(statuses);
      ++play_notes_revision_;
    }
  };
  const auto ids = uninstalls_.Active();
  if (ids.empty()) return project();
  const auto snapshot_shared = runtime_->Shared();
  const auto& snapshot = *snapshot_shared;
  if (snapshot.status == RuntimeHostStatus::kStarting) return;
  // In the order they were asked for: the first that can go takes the one title removal at a time.
  for (const auto id : ids) {
    if (IsNumber(snapshot, snapshot.preparing_app, id)) continue;  // its title is removed once the preparation ends
    UninstallFacts facts;
    // Unknown records count as a title: the removal reads them again, and the game's files stay
    // while they can't be read.
    facts.has_title = !snapshot.installs_known ||
                      std::any_of(snapshot.installs.begin(), snapshot.installs.end(),
                                  [id](const RuntimeInstallView& view) { return view.game == id; });
    facts.removing = IsNumber(snapshot, snapshot.removing_app, id);
    facts.removal_started = std::any_of(snapshot.installs.begin(), snapshot.installs.end(), [id](const RuntimeInstallView& view) {
      return view.game == id && view.state == runtime::PreparationState::kRemoving;
    });
    facts.removals_handled = snapshot.removals_handled;
    if (const auto failure = snapshot.removal_failures.find(NumberIn(snapshot, id)); failure != snapshot.removal_failures.end())
      facts.removal_failure = failure->second;
    facts.saves_moving = cloud_busy_.count(id) != 0;
    facts.session_active = SessionActive(id);
    // The install service lists a game as installed no more once it starts deleting it: the
    // uninstall is over once the deletion is too. Without the service there is nothing to wait for.
    const auto* location = LocationOf(id);
    const bool title_only = title_only_uninstalls_.count(id) != 0;
    facts.download_gone = title_only ||
                          (!location && std::find(files_deleting_.begin(), files_deleting_.end(), id) == files_deleting_.end()) ||
                          (location && location->managed() && !installs_);
    // As the install service sees it: a game missing from a drive that is gone can't be deleted.
    facts.drive_absent = location && location->managed() && !location->available && !drives_present_.count(location->volume_id);
    const auto action = uninstalls_.Advance(id, facts);
    switch (action.kind) {
      case UninstallAction::Kind::kNone: break;
      case UninstallAction::Kind::kRemoveTitle:
        WithApp(id, [this, delete_saves = action.delete_saves](std::uint32_t app) { runtime_->Remove(app, delete_saves); });
        ++play_notes_revision_;
        break;
      // The title is gone, so no title points at the files about to be deleted.
      case UninstallAction::Kind::kRemoveDownload:
        if (title_only) {
          // Nothing to delete: the files were gone when the uninstall was asked for.
        } else if (location && !location->managed()) {
          // Its outcome is watched: a refusal stops the uninstall (TickImports).
          if (id.store == Store::kLocal && local_) {
            if (const auto number = local_->Remove(id.value)) {
              import_requests_[number] = {ImportRequestKind::Remove, id};
            } else {
              uninstalls_.Abandon(id);
              StopUninstall(id, "Playden could not take the game out of the library now. Uninstall again to try again.");
            }
          }
        } else if (installs_) {
          installs_->Uninstall(id);
        }
        ++play_notes_revision_;
        break;
      case UninstallAction::Kind::kStop:
        title_only_uninstalls_.erase(id);
        StopUninstall(id, action.reason);
        break;
      case UninstallAction::Kind::kFinished:
        title_only_uninstalls_.erase(id);
        model_.NotifyUninstallFinished(id);
        // The details of the installed game had its DLC for that install only (Steam: its version and language; GOG:
        // its language): the install sheet asks again with every version's and Settings' language's sizes.
        if (id.store == Store::kSteam || Details(id.store)) refresh_details_.insert(id);
        ++play_notes_revision_;
        break;
    }
  }
  project();
}
void Controller::ProjectLocations(const std::vector<steam::InstalledGame>& managed) {
  auto external = external_locations_ ? external_locations_() : std::vector<installs::InstalledLocation>{};
  if (local_)
    for (auto& location : local_->Locations()) external.push_back(std::move(location));
  auto locations = installs::ProjectInstalledLocations(managed, external);
  if (locations != locations_) {
    locations_ = std::move(locations);
    ++locations_revision_;
    // The model's details page offers Play for games played in place too.
    std::vector<LiveExternalGame> games;
    for (const auto& location : locations_)
      if (!location.managed()) games.push_back({location.game, location.volume_id, location.available, location.reason});
    if (games != external_projected_) {
      external_projected_ = games;
      model_.UpdateExternalGames(std::move(games));
    }
    std::map<GameId, std::string> also_on;
    for (const auto& location : locations_)
      if (!location.also_on.empty()) also_on[location.game] = location.also_on;
    model_.UpdateAlsoOnDrives(std::move(also_on));
  }
  game_roots_.clear();
  game_volumes_.clear();
  for (const auto& location : locations_)
    if (location.available && location.reason.empty()) {
      game_roots_[location.game] = location.root;
      game_volumes_[location.game] = location.volume_id;
    }
}
void Controller::TickImports() {
  if (!local_) return;
  // The locations reflect a Local snapshot once one was seen on an earlier tick (TickInstalls projects them).
  const bool locations_known = local_revision_ != 0;
  const auto track = [this](std::uint64_t number, const ImportRequest& request) {
    if (number == 0) return;
    import_requests_[number] = request;
    // Outcomes are kept for the latest requests only: one never answered is dropped with the oldest.
    while (import_requests_.size() > stores::local::LocalLibrarySource::kMaxOutcomes * 2) import_requests_.erase(import_requests_.begin());
  };
  // A copy or move's install record carries the game's runtime number (given out now if it has
  // none); a game set up from its drive folder keeps its PS5 title, which follows the files. A
  // first number is written to the runtime records, which wait while the runtime worker starts up
  // or works through a batch: the request waits here instead, a tick at a time, and the frame
  // goes on.
  const auto transfer_number = [this](const ImportRequest& request, std::uint32_t* number) {
    *number = 0;
    if (!runtime_) return true;
    bool busy = false;
    *number = RuntimeApp(*runtime_, request.game_id, &busy).value_or(0u);
    if (busy) held_import_transfers_.push_back(request);
    return !busy;
  };
  auto requests = std::exchange(held_import_transfers_, {});
  for (auto& request : model_.TakeImportRequests()) requests.push_back(std::move(request));
  for (const auto& request : requests) {
    std::uint32_t number = 0;
    switch (request.kind) {
      case ImportRequestKind::LookForGames: local_->LookForGames(); break;
      case ImportRequestKind::Add: track(local_->Add(request.volume_id, request.folder, request.program), request); break;
      case ImportRequestKind::Remove:
        if (request.game_id.store == Store::kLocal) held_import_removals_.push_back(request.game_id);
        break;
      case ImportRequestKind::CopyIntoPlayden:
        if (request.game_id.store == Store::kLocal && transfer_number(request, &number))
          track(local_->CopyIntoPlayden(request.game_id.value, request.volume_id, number), request);
        break;
      case ImportRequestKind::MoveIntoPlayden:
        if (request.game_id.store == Store::kLocal && transfer_number(request, &number))
          track(local_->MoveIntoPlayden(request.game_id.value, number), request);
        break;
    }
  }
  if (locations_known)
    for (const auto& id : std::exchange(held_import_removals_, {})) {
      // A game with a folder to play from goes like an uninstall: its PS5 title first.
      if (LocationOf(id)) BeginUninstall(id, false);
      else {
        prepare_after_import_.erase(id);
        track(local_->Remove(id.value), {ImportRequestKind::Remove, id});
      }
    }
  // A drive plugged in or out: its games become (un)available and its folders are looked at.
  const auto now = std::chrono::steady_clock::now();
  if (now - local_volumes_checked_at_ >= std::chrono::seconds(5)) {
    local_->CheckVolumes();
    local_volumes_checked_at_ = now;
  }
  const auto snapshot = local_->Snapshot();
  // Requests the store answered: a refusal is said to the player, not only logged.
  for (auto it = import_requests_.begin(); it != import_requests_.end();) {
    const auto outcome = std::find_if(snapshot->outcomes.begin(), snapshot->outcomes.end(),
                                      [&](const stores::local::ImportOutcome& o) { return o.request == it->first; });
    if (outcome == snapshot->outcomes.end()) {
      // An uninstall's removal answered so long ago its outcome scrolled off the list: the game still
      // in the library means it was refused; one gone ends as usual once its location is gone.
      const bool lost = snapshot->outcomes.size() >= stores::local::LocalLibrarySource::kMaxOutcomes &&
                        it->first < snapshot->outcomes.front().request;
      const auto id = it->second.game_id;
      if (lost && it->second.kind == ImportRequestKind::Remove && uninstalls_.Step(id)) {
        if (std::any_of(snapshot->games.begin(), snapshot->games.end(),
                        [&id](const stores::local::ImportEntry& entry) { return GameId::Local(entry.id) == id; })) {
          uninstalls_.Abandon(id);
          StopUninstall(id, "Playden could not take the game out of the library. Uninstall again to try again.");
        }
        it = import_requests_.erase(it);
        continue;
      }
      ++it;
      continue;
    }
    if (!outcome->ok && it->second.kind == ImportRequestKind::Remove && uninstalls_.Step(it->second.game_id)) {
      // An uninstall's last step was refused: the game stays, and the uninstall says why.
      uninstalls_.Abandon(it->second.game_id);
      StopUninstall(it->second.game_id, outcome->message);
    } else if (!outcome->ok) {
      model_.NotifyImportFailed(it->second, outcome->message);
    } else if (it->second.kind == ImportRequestKind::Add && !outcome->id.empty()) {
      const auto game = GameId::Local(outcome->id);
      // A playden/recipe.json in its folder: the player is asked whether to use it (before the program is seeded, so a folder
      // added before is told apart by the settings it brought back), or told why it can't be used.
      if (!outcome->recipe_revision.empty()) model_.OfferFolderRecipe(game, outcome->recipe_revision);
      else if (!outcome->recipe_problem.empty()) model_.NotifyFolderRecipeRefused(it->second, game, outcome->recipe_problem);
      // Title art in its folder that can't be used: a notice, and the title keeps Playden's art for it.
      if (!outcome->art_problems.empty()) model_.NotifyFolderArtRefused(it->second, game, outcome->art_problems);
      // A game just added: the program chosen with it goes into its Game settings.
      model_.SeedGameProgram(game, it->second.program);
      if (it->second.prepare) prepare_after_import_[GameId::Local(outcome->id)] = false;
    } else if (it->second.kind == ImportRequestKind::MoveIntoPlayden) {
      prepare_after_import_[it->second.game_id] = true;
    }
    it = import_requests_.erase(it);
  }
  // Their folder listed, they join the preparation queue as a finished download does (which skips a
  // game already prepared there). One listed that can't play (its drive gone, a name the PS5 can't
  // open) is left for the player.
  for (auto it = prepare_after_import_.begin(); it != prepare_after_import_.end();) {
    // Not before the player said whether to use the recipe in its folder: it would prepare with other settings.
    if (model_.FolderRecipeWaiting(it->first)) { ++it; continue; }
    const auto* location = LocationOf(it->first);
    if (!location || location->managed() != it->second) { ++it; continue; }
    if (game_roots_.count(it->first) && std::find(auto_prepare_.begin(), auto_prepare_.end(), it->first) == auto_prepare_.end())
      auto_prepare_.push_back(it->first);
    it = prepare_after_import_.erase(it);
  }
  // Once imports.json is read: copies that finished or stopped while Playden was closed are settled.
  // A move a restart interrupted is finished then too, once the runtime has started (its PS5 title
  // follows the folder).
  if (!copies_reconciled_ && snapshot->loaded && installs_ &&
      (!runtime_ || runtime_->Shared()->status != RuntimeHostStatus::kStarting)) {
    copies_reconciled_ = true;
    auto* installs = installs_;  // outlives the Local store's worker
    auto* runtime = runtime_;    // so does the runtime host
    local_->Reconcile([installs] { return installs->Snapshot(); }, [installs](const GameId& id) { installs->Cancel(id); },
                      [runtime](const GameId& id) { return runtime ? RuntimeAppWaiting(*runtime, id).value_or(0u) : 0u; });
    local_->SetRuntimeNumber([runtime](const GameId& id) { return runtime ? RuntimeAppWaiting(*runtime, id).value_or(0u) : 0u; });
    // A copy restored at start waited for imports.json: it carries on now.
    installs_->RetryWaiting(Store::kLocal);
  }
  if (snapshot->revision == local_revision_) return;
  local_revision_ = snapshot->revision;
  std::vector<LiveImportCandidate> candidates;
  for (const auto& candidate : snapshot->candidates) {
    LiveImportCandidate live;
    live.volume_id = candidate.volume;
    live.folder = candidate.folder;
    live.path = candidate.path;
    live.title = candidate.title;
    live.ascii_ok = candidate.ascii_ok;
    live.total_bytes = candidate.total_bytes;
    switch (candidate.gap) {
      case stores::local::ScanGap::kNone: live.gap = ImportScanGap::None; break;
      case stores::local::ScanGap::kFailed: live.gap = ImportScanGap::Failed; break;
      case stores::local::ScanGap::kTooManyEntries: live.gap = ImportScanGap::TooManyFiles; break;
      case stores::local::ScanGap::kTooDeep: live.gap = ImportScanGap::TooDeep; break;
      case stores::local::ScanGap::kUnreadable: live.gap = ImportScanGap::Unreadable; break;
    }
    for (const auto& program : candidate.programs) live.programs.push_back({program.path, program.bytes, program.helper});
    if (!candidate.imported_id.empty()) live.imported = GameId::Local(candidate.imported_id);
    candidates.push_back(std::move(live));
  }
  model_.UpdateImportCandidates(std::move(candidates), snapshot->scanning);
  // Added or removed games: the Local library loads again (Steam's is left alone).
  if (snapshot->games_revision != local_games_revision_) {
    local_games_revision_ = snapshot->games_revision;
    std::map<GameId, std::string> programs;
    for (const auto& game : snapshot->games)
      if (!game.program.empty()) programs[GameId::Local(game.id)] = game.program;
    model_.UpdateImportedPrograms(std::move(programs));
    if (library_) library_->Refresh(Store::kLocal);
  }
}
bool Controller::HoldForDropFolder(GameId id, DropFolderNext next) {
  if (id.store != Store::kLocal || !local_) return false;
  const auto* location = LocationOf(id);
  if (!location || location->managed() || !location->available ||
      location->volume_id != stores::local::ImportStore::kDropFolderVolume)
    return false;
  // The player asked: a stop is said, and the game page says what it waits for.
  const bool asked = next == DropFolderNext::kPlay || next == DropFolderNext::kPrepare;
  auto& open = drop_folder_opens_[id];
  if (!open.request) {
    open.request = local_->OpenForPlay(id.value);
    open.started = std::chrono::steady_clock::now();
  }
  if (!open.request) {
    // The Local store is busy: the caller stops (a Recreate bottle loop finishes its own entry).
    drop_folder_opens_.erase(id);
    if (asked) model_.NotifyPlayStopped(id, "Playden is busy. Press Play again in a moment.");
    return true;
  }
  switch (next) {
    case DropFolderNext::kPlay: open.play = true; break;
    case DropFolderNext::kPrepare: open.prepare = true; break;
    case DropFolderNext::kRecreate: open.recreate = true; break;
    case DropFolderNext::kRegistrationCheck:
      open.registration_check = true;
      ++startup_awaiting_revision_;
      break;
  }
  if (asked) {
    play_notes_[id] = "Opening the game's files…";
    ++play_notes_revision_;
  }
  return true;
}
void Controller::ReleaseDropFolderOpens(std::vector<GameId>& plays, std::vector<GameId>& prepares,
                                        std::vector<std::pair<GameId, bool>>& submits) {
  if (drop_folder_opens_.empty() || !local_) return;
  const auto snapshot = local_->Snapshot();
  const auto now = std::chrono::steady_clock::now();
  for (auto it = drop_folder_opens_.begin(); it != drop_folder_opens_.end();) {
    const auto outcome = std::find_if(snapshot->outcomes.begin(), snapshot->outcomes.end(),
                                      [&](const stores::local::ImportOutcome& o) { return o.request == it->second.request; });
    const bool timed_out = outcome == snapshot->outcomes.end() && now - it->second.started >= drop_folder_open_timeout_;
    if (outcome == snapshot->outcomes.end() && !timed_out) { ++it; continue; }
    const auto id = it->first;
    const auto& open = it->second;
    if (play_notes_.erase(id)) ++play_notes_revision_;
    if (timed_out || !outcome->ok) {
      const auto message = timed_out ? std::string("Playden couldn't open the game's folder in time.") : outcome->message;
      if (open.play || open.prepare) model_.NotifyPlayStopped(id, message);
      if (open.recreate) {
        recreate_results_[id] = {false, message};
        recreate_.erase(id);
        ++play_notes_revision_;
      }
      if (open.prepare && runtime_updates_.erase(id)) {
        runtime_update_results_[id] = {false, message};
        ++play_notes_revision_;
      }
    } else if (open.play) {
      plays.push_back(id);  // Play prepares a game that needs it on its own
      if (open.recreate) submits.emplace_back(id, true);
    } else if (open.prepare) {
      prepares.push_back(id);
      if (open.recreate) submits.emplace_back(id, true);
    } else if (open.recreate || open.registration_check) {
      submits.emplace_back(id, open.recreate);
    }
    if (open.registration_check) ++startup_awaiting_revision_;
    it = drop_folder_opens_.erase(it);
  }
}
const installs::InstalledLocation* Controller::LocationOf(GameId id) const {
  for (const auto& location : locations_)
    if (location.game == id) return &location;
  return nullptr;
}
bool Controller::DownloadServerTestAllowed() const {
  if (model_.state().account(Store::kSteam).authentication != AuthState::SignedIn) return false;
  if (std::any_of(model_.state().jobs.begin(), model_.state().jobs.end(), [](const Job& job) {
        return job.state == JobState::Downloading || job.state == JobState::Pausing || job.state == JobState::Verifying;
      })) return false;
  // The install worker may have started since the presentation's last snapshot.
  if (installs_) {
    const auto snapshot = installs_->Snapshot();
    if (std::any_of(snapshot.jobs.begin(), snapshot.jobs.end(), [](const steam::InstallJobView& job) {
          return job.state == steam::InstallJobState::kRunning;
        })) return false;
  }
  return true;
}
void Controller::TickSteamPersona() {
  // Not before the saved choice is known: the default would show an invisible player online.
  if (persistence_ && !model_.PreferencesLoaded()) return;
  // Settings › Accounts › Steam sign-in notice, for the runtime host's next handoffs.
  const bool notice = model_.state().steam_online_notice;
  if (runtime_ && applied_steam_online_notice_ != notice) {
    applied_steam_online_notice_ = notice;
    runtime_->SetSteamOnlineNotice(notice);
  }
  const bool invisible = model_.state().steam_invisible;
  if (applied_steam_invisible_ == invisible) return;
  applied_steam_invisible_ = invisible;
  if (steam_persona_) steam_persona_(invisible);
  if (runtime_) runtime_->SetSteamInvisible(invisible);
}
void Controller::TickWebAccess() {
  if (!web_) return;
  // Not before the saved choice is known: a player who turned it off must not get an open port at each start.
  web_->SetEnabled(model_.state().web_access && (model_.PreferencesLoaded() || !persistence_));
  const auto snapshot = web_->Snapshot();
  LiveWebAccess live;
  switch (snapshot.state) {
    case web::ServiceSnapshot::State::kOff: live.state = "off"; break;
    case web::ServiceSnapshot::State::kStarting: live.state = "starting"; break;
    case web::ServiceSnapshot::State::kOn: live.state = "on"; break;
    case web::ServiceSnapshot::State::kFailed: live.state = "failed"; break;
  }
  live.url = snapshot.url;
  live.port = snapshot.port;
  live.error = snapshot.error;
  live.pairing_code = snapshot.pairing_code;
  live.paired_browsers = snapshot.paired_browsers;
  model_.ApplyLiveWebAccess(live);
  if (model_.TakeForgetWebBrowsers()) web_->ForgetBrowsers();
  TickWebFiles();
  TickRecipeImports();
  // The page's Quit Playden; it waits for a game being prepared.
  if (web_->TakeQuitRequest()) {
    if (shutdown_log_) shutdown_log_("quit requested from web access");
    model_.RequestQuit();
  }
}
void Controller::TickRecipeImports() {
  if (!recipe_imports_) return;
  for (const auto& pending : recipe_imports_->Take()) {
    std::optional<GameId> id;
    if (pending.game.empty()) {
      // From the games list: the game the recipe is for, unless it is being set up (the game's page checks that itself).
      int status = 500;
      std::string message;
      id = model_.GameForRecipe(pending.revision, &status, &message);
      if (!id) {
        recipe_imports_->Answer(pending.ticket, {status, std::move(message)});
        continue;
      }
      if (web_setting_up_.count(ToInstallId(*id))) {
        recipe_imports_->Answer(pending.ticket, {409, "Playden is setting up this game. Try again when it finishes."});
        continue;
      }
    } else {
      id = ParseInstallId(pending.game);
    }
    if (!id) {
      recipe_imports_->Answer(pending.ticket, {404, "No such game."});
      continue;
    }
    auto [status, message] = model_.ImportRecipe(*id, pending.revision);
    recipe_imports_->Answer(pending.ticket, {status, std::move(message), status == 200 ? ToInstallId(*id) : std::string()});
  }
}
void Controller::TickWebFiles() {
  const auto now = std::chrono::steady_clock::now();
  if (now < web_files_next_) return;
  web_files_next_ = now + std::chrono::seconds(1);
  const auto& state = model_.state();
  const auto runtime = runtime_ ? runtime_->Shared() : nullptr;
  web::FileCatalog catalog;
  catalog.known = true;
  std::map<GameId, web::FileGame> games;
  const auto entry = [&](const GameId& id) -> web::FileGame& {
    auto& game = games[id];
    if (!game.id.empty()) return game;
    game.id = ToInstallId(id);
    game.kind = web::FileGameKind(id.store);
    game.app = id.steam_app().value_or(0);
    const auto cloud = state.cloud.find(id);
    game.cloud = CloudCapable(id) && (cloud == state.cloud.end() || cloud->second.status != CloudStatus::Unsupported);
    for (const auto& known : state.games)
      if (known.id == id) {
        game.name = known.title;
        game.last_played = known.last_played;
        break;
      }
    return game;
  };
  for (const auto& location : locations_) {
    auto& game = entry(location.game);
    game.game_folder = location.root;
    game.game_folder_shown = location.root;
    game.drive_absent = !location.available;
    game.drive = location.root.rfind("/mnt/usb", 0) == 0 ? "usb" : location.root.rfind("/mnt/ext", 0) == 0 ? "m2" : "console";
  }
  std::map<std::uint32_t, std::string> names;
  if (runtime) {
    catalog.setting_up = runtime->preparing_app.has_value();
    for (const auto& install : runtime->installs) {
      if (install.prefix_root.empty()) continue;
      auto& game = entry(install.game);
      game.bottle = runtime_->HostFilePath(install.prefix_root);
      game.open_bottle = install.opens_bottle;
    }
    for (const auto& kept : runtime->kept_bottles) {
      if (games.count(kept.game) && !games[kept.game].bottle.empty()) continue;
      auto& game = entry(kept.game);
      game.bottle = runtime_->HostFilePath(kept.data_root + "/library/prefixes/game");
      game.open_bottle = true;  // no title uses a kept bottle, and Playden's start opens it whole
      if (game.name.empty()) game.name = kept.name;
      game.installed = !game.game_folder.empty();
    }
    const auto game_of = [&](std::uint32_t number) -> web::FileGame* {
      for (const auto& install : runtime->installs)
        if (install.runtime_number == number) return &entry(install.game);
      for (const auto& kept : runtime->kept_bottles)
        if (kept.runtime_number == number) return &entry(kept.game);
      return nullptr;
    };
    for (const auto& [number, version] : runtime->physx_needed)
      if (auto* game = game_of(number)) game->physx_needed = version;
    for (const auto& [number, activity] : runtime->activity)
      if (auto* game = game_of(number)) game->running = activity.first == runtime::NativeActivity::kActive;
    if (runtime->preparing_app)
      if (auto* game = game_of(*runtime->preparing_app)) game->setting_up = true;
    // Asking takes the console a moment, so only while the page is in use, and one game a second.
    if (web_->FilesInUse() && !runtime->installs.empty()) {
      web_activity_next_ %= runtime->installs.size();
      runtime_->CheckActivity(runtime->installs[web_activity_next_++].runtime_number);
    }
  }
  web_setting_up_.clear();
  for (const auto& [id, game] : games)
    if (game.setting_up) web_setting_up_.insert(game.id);
  catalog.games.reserve(games.size());
  for (auto& [id, game] : games) {
    if (game.name.empty()) game.name = game.id;
    catalog.games.push_back(std::move(game));
  }
  web_->SetFileCatalog(std::move(catalog));
}

void Controller::TickDownloadServers() {
  const auto requests = model_.TakeDownloadServerRequests();
  if (!download_servers_) return;
  const auto& account = model_.state().account(Store::kSteam);
  if (download_servers_account_ != account.id) {
    download_servers_->Invalidate();
    download_servers_account_ = account.id;
  }
  const bool allowed = DownloadServerTestAllowed();
  if (!allowed) download_servers_->CancelTest();
  for (const auto request : requests) {
    switch (request) {
      case DownloadServerRequest::List: download_servers_->List(); break;
      case DownloadServerRequest::Test:
        if (allowed) download_servers_->Test();
        break;
      case DownloadServerRequest::CancelTest: download_servers_->CancelTest(); break;
    }
  }
  const auto snapshot = download_servers_->Snapshot();
  LiveDownloadServers live;
  switch (snapshot.phase) {
    case steam::DownloadServerSnapshot::Phase::kIdle: live.phase = "idle"; break;
    case steam::DownloadServerSnapshot::Phase::kListing: live.phase = "listing"; break;
    case steam::DownloadServerSnapshot::Phase::kListed: live.phase = "listed"; break;
    case steam::DownloadServerSnapshot::Phase::kListFailed: live.phase = "list-failed"; break;
    case steam::DownloadServerSnapshot::Phase::kTesting: live.phase = "testing"; break;
    case steam::DownloadServerSnapshot::Phase::kTested: live.phase = "tested"; break;
    case steam::DownloadServerSnapshot::Phase::kTestFailed: live.phase = "test-failed"; break;
  }
  for (const auto& server : snapshot.servers)
    live.servers.push_back({server.id, server.name, server.plain_http});
  for (const auto& rate : snapshot.rates)
    live.rates.push_back({rate.id, rate.mb_per_s, rate.failed});
  live.testing_index = snapshot.testing_index;
  live.needs_sign_in = snapshot.needs_sign_in;
  live.needs_installed_game = snapshot.needs_installed_game;
  live.preferred_name = download_servers_->DisplayName(model_.state().download_server);
  if (snapshot.needs_sign_in) live.message = "Sign in to Steam to test servers.";
  else if (snapshot.needs_installed_game) live.message = "Install a game to test servers.";
  if (shown_download_servers_ && requests.empty()) {
    const auto& shown = *shown_download_servers_;
    if (shown.phase == live.phase && shown.testing_index == live.testing_index &&
        shown.needs_sign_in == live.needs_sign_in && shown.needs_installed_game == live.needs_installed_game &&
        shown.preferred_name == live.preferred_name && shown.message == live.message &&
        std::equal(shown.servers.begin(), shown.servers.end(), live.servers.begin(), live.servers.end(),
                   [](const DownloadServerOption& a, const DownloadServerOption& b) {
                     return a.id == b.id && a.name == b.name && a.plain_http == b.plain_http;
                   }) &&
        std::equal(shown.rates.begin(), shown.rates.end(), live.rates.begin(), live.rates.end(),
                   [](const DownloadServerResult& a, const DownloadServerResult& b) {
                     return a.id == b.id && a.mb_per_s == b.mb_per_s && a.failed == b.failed;
                   })) return;
  }
  model_.ApplyLiveDownloadServers(live);
  shown_download_servers_ = std::move(live);
}
namespace {
WorkshopItemAction ModelAction(steam::WorkshopAction action) {
  switch (action) {
    case steam::WorkshopAction::kDownload: return WorkshopItemAction::Download;
    case steam::WorkshopAction::kUpdate: return WorkshopItemAction::Update;
    case steam::WorkshopAction::kKeep: return WorkshopItemAction::Keep;
    case steam::WorkshopAction::kRemove: return WorkshopItemAction::Remove;
    case steam::WorkshopAction::kSkipLegacy: return WorkshopItemAction::SkipLegacy;
    case steam::WorkshopAction::kSkipHandPlaced: return WorkshopItemAction::SkipHandPlaced;
    case steam::WorkshopAction::kSkipOff: return WorkshopItemAction::SkipOff;
  }
  return WorkshopItemAction::Keep;
}

// The sentence the Workshop items sheet shows for a listing that failed.
std::string WorkshopListingText(steam::WorkshopListingError error) {
  switch (error) {
    case steam::WorkshopListingError::kNone: return {};
    case steam::WorkshopListingError::kNoSession: return "Sign in to Steam to see the game's Workshop items.";
    case steam::WorkshopListingError::kNetwork: return "Could not reach Steam. Try again when you are online.";
    case steam::WorkshopListingError::kSteam: return "Steam didn't send the game's Workshop items. Try again later.";
    case steam::WorkshopListingError::kNoBottle: return steam::kWorkshopNoBottle;
    case steam::WorkshopListingError::kStorage: return "Could not read the game's Workshop items on the console.";
  }
  return "Could not get the game's Workshop items.";
}
}  // namespace

void Controller::TickWorkshop() {
  const auto requests = model_.TakeWorkshopRequests();
  if (!workshop_listing_) {
    // Nothing reads them here: the sheet says so instead of waiting.
    for (const auto& game : requests) {
      LiveWorkshopItems listing;
      listing.game_id = game;
      listing.error = "Playden can't list Workshop items here.";
      model_.UpdateWorkshopItems(std::move(listing));
    }
    return;
  }
  // Another account's subscriptions never reach this one's sheet.
  const auto generation = model_.state().account_generation;
  if (generation != workshop_generation_) {
    workshop_listing_->Invalidate();
    workshop_generation_ = generation;
  }
  for (const auto& game : requests) {
    if (const auto app = game.steam_app()) workshop_listing_->Request(*app);
    else {
      LiveWorkshopItems listing;
      listing.game_id = game;
      listing.error = "Only Steam games have Workshop items.";
      model_.UpdateWorkshopItems(std::move(listing));
    }
  }
  for (auto& answer : workshop_listing_->Pump()) {
    LiveWorkshopItems listing;
    listing.game_id = GameId::Steam(answer.app_id);
    listing.error = WorkshopListingText(answer.error);
    listing.saved_off = std::move(answer.saved_off);
    listing.truncated = answer.truncated;
    for (auto& item : answer.items)
      listing.items.push_back({item.id, std::move(item.title), item.file_size, item.subscribed, item.on,
                               ModelAction(item.on_action), ModelAction(item.off_action), item.on_bytes, item.off_bytes});
    model_.UpdateWorkshopItems(std::move(listing));
  }
}

// The model checks a batch against the Queue's size before asking for it.
static_assert(kQueueJobLimit == steam::InstallService::kMaxJobs);
void Controller::TickInstalls() {
  if (!installs_) {
    ProjectLocations({});
    return;
  }
  for (const auto& request : model_.TakeInstallRequests()) {
    if (download_servers_ && (request.kind == InstallRequestKind::Install ||
        request.kind == InstallRequestKind::Resume || request.kind == InstallRequestKind::DownloadNow))
      download_servers_->CancelTest();
    switch (request.kind) {
      case InstallRequestKind::Install: {
        const auto& games = model_.state().games;
        const auto game = std::find_if(games.begin(), games.end(), [&](const Game& value) {
          return value.id == request.game_id;
        });
        // The install sheet's choices; empty ones use the Settings language and the public branch. The chosen
        // version's estimate is reserved, not the public one.
        const auto estimate = request.install_bytes ? request.install_bytes
                              : game == games.end() ? std::nullopt : game->install_bytes;
        installs_->Install(request.game_id, estimate, request.volume_id, {request.language, request.branch, request.excluded_dlc});
        break;
      }
      case InstallRequestKind::Update: {
        // The record's branch and language select. The measured update's changed files are reserved on the game's
        // drive (nothing while unmeasured); the update still checks the room they need before it downloads them.
        if (const auto refused = installs_->Update(request.game_id, {}, request.install_bytes); !refused.empty())
          model_.NotifyUpdateRefused(request.game_id, refused);
        break;
      }
      case InstallRequestKind::ChangeDlc: {
        // Manage DLC: the whole choice replaces the record's, with the record's branch and language. What the DLC turned on
        // install is reserved; the update checks the room its files need again before it downloads them.
        steam::InstallOptions options;
        options.excluded_dlc = request.excluded_dlc;
        options.dlc_choice = true;
        if (const auto refused = installs_->Update(request.game_id, options, request.install_bytes); !refused.empty())
          model_.NotifyUpdateRefused(request.game_id, refused);
        break;
      }
      case InstallRequestKind::ChangeLanguage: {
        // An Epic (#1484) or EA game's language: the new language's files come and the old one's go, with the build the
        // store has now. The update checks the room the new files need before it downloads them.
        steam::InstallOptions options;
        options.language = request.language;
        options.language_choice = true;
        if (const auto refused = installs_->Update(request.game_id, options, request.install_bytes); !refused.empty())
          model_.NotifyUpdateRefused(request.game_id, refused, "Can't change the language");
        break;
      }
      case InstallRequestKind::RestoreDrmPrograms: {
        // The game's Steam CEG programs as the depot has them, with the record's branch and language; nothing reserved
        // (a program or two). Other changed files come too, as with any update.
        steam::InstallOptions options;
        options.restore_drm_programs = true;
        if (const auto refused = installs_->Update(request.game_id, options); !refused.empty())
          model_.NotifyUpdateRefused(request.game_id, refused, "Can't download the program again");
        break;
      }
      case InstallRequestKind::ChangeWorkshop: {
        // Workshop items: the whole choice of items turned off, saved beside the items by the job; nothing is reserved
        // on the game's drive (the items go to its bottle). Online: every item, and the saved choice is left alone.
        const auto refused = request.workshop_all ? installs_->SyncWorkshop(request.game_id, std::nullopt, true)
                                                  : installs_->SyncWorkshop(request.game_id, request.workshop_off);
        if (!refused.empty())
          model_.NotifyUpdateRefused(request.game_id, refused, "Can't change Workshop items");
        break;
      }
      case InstallRequestKind::Move:
        if (const auto refused = installs_->Move(request.game_id, request.volume_id); !refused.empty())
          model_.NotifyMoveRefused(request.game_id, refused);
        break;
      case InstallRequestKind::Pause: installs_->Pause(request.game_id); break;
      case InstallRequestKind::Resume: installs_->Resume(request.game_id); break;
      case InstallRequestKind::DownloadNow: installs_->DownloadNow(request.game_id); break;
      case InstallRequestKind::MoveUp: installs_->MoveQueued(request.game_id, true); break;
      case InstallRequestKind::MoveDown: installs_->MoveQueued(request.game_id, false); break;
      case InstallRequestKind::Cancel: installs_->Cancel(request.game_id); break;
      case InstallRequestKind::Uninstall: BeginUninstall(request.game_id, request.delete_saves); break;
      case InstallRequestKind::SetDefaultVolume: installs_->SetDefaultVolume(request.volume_id); break;
      case InstallRequestKind::DismissCompleted: installs_->DismissCompleted(request.game_id); break;
      case InstallRequestKind::ClearCompleted: installs_->ClearCompleted(); break;
    }
  }
  // An uninstall whose files could not be deleted lists the game again and says why.
  for (const auto& failure : installs_->TakeRemovalFailures()) {
    uninstalls_.Abandon(failure.id);
    StopUninstall(failure.id, failure.reason + " Uninstall the game again to try again.");
  }
  // A registry a crash left empty or cut short forgets installed games that still have their folder and PS5 title:
  // once the titles' records are read, each game a title starts from its Playden folder is listed again.
  if (runtime_ && !registry_reconciled_)
    if (const auto runtime = runtime_->Shared();
        runtime->status == RuntimeHostStatus::kReady && runtime->installs_known) {
      registry_reconciled_ = true;
      std::vector<std::pair<GameId, std::string>> titles;
      for (const auto& view : runtime->installs)
        if (!view.moving) titles.emplace_back(view.game, view.install_path);
      installs_->Recover(titles);
    }
  const auto snapshot = installs_->Snapshot();
  files_deleting_ = snapshot.uninstalling;
  drives_present_.clear();
  for (const auto& volume : snapshot.volumes)
    if (volume.available) drives_present_.insert(volume.id);
  ProjectLocations(snapshot.installed);
  // A game whose files are gone while its PS5 title stays (#1167): Settings lists that title with the leftovers, and
  // the game's page offers Uninstall. Checked again when the titles or the registry change.
  if (runtime_ && registry_reconciled_)
    if (const auto runtime = runtime_->Shared();
        runtime->status == RuntimeHostStatus::kReady && runtime->installs_known) {
      std::vector<std::pair<GameId, std::string>> titles;
      for (const auto& view : runtime->installs)
        if (!view.moving && !view.republish_pending) titles.emplace_back(view.game, view.install_path);
      // What decides it, without a download's progress: the games listed, at work or being deleted, and the drives.
      std::vector<std::string> key;
      for (const auto& game : snapshot.installed) key.push_back("i" + ToKey(game.id) + (game.available ? "+" : "-"));
      for (const auto& job : snapshot.jobs) key.push_back("j" + ToKey(job.id));
      for (const auto& id : snapshot.uninstalling) key.push_back("u" + ToKey(id));
      for (const auto& volume : snapshot.volumes) key.push_back("v" + volume.id + (volume.available ? "+" : "-"));
      // Looked at again now and then too: files can go without Playden (over FTP).
      const auto now = std::chrono::steady_clock::now();
      if (titles != gone_checked_titles_ || key != gone_checked_key_ || now - gone_checked_at_ >= std::chrono::seconds(10)) {
        gone_checked_titles_ = titles;
        gone_checked_key_ = std::move(key);
        gone_checked_at_ = now;
        // A gone game still listed as installed (unavailable) whose title has since been removed from Settings ›
        // Leftover titles: the listing goes too, so the game isn't left installed with no title. An uninstall from the
        // game's page forgets it itself.
        const auto active = uninstalls_.Active();
        // Its folder is checked again first: one put back meanwhile keeps the game listed.
        for (const auto& [id, path] : gone_listed_)
          if (std::none_of(runtime->installs.begin(), runtime->installs.end(),
                           [id](const RuntimeInstallView& view) { return view.game == id; }) &&
              std::find(active.begin(), active.end(), id) == active.end() && !installs_->Gone({{id, path}}).empty())
            installs_->Uninstall(id);
        const auto gone = installs_->Gone(titles);
        gone_listed_.clear();
        for (const auto& [id, path] : titles)
          if (std::find(gone.begin(), gone.end(), id) != gone.end() &&
              std::any_of(snapshot.installed.begin(), snapshot.installed.end(),
                          [id](const auto& game) { return game.id == id && !game.available; }))
            gone_listed_[id] = path;
        std::set<std::string> install_ids;
        std::set<GameId> games;
        // Each record by its own folder: another record of the same game whose folder is there is not gone.
        for (const auto& view : runtime->installs)
          if (!view.moving && !view.republish_pending && std::find(gone.begin(), gone.end(), view.game) != gone.end() &&
              std::none_of(runtime->installs.begin(), runtime->installs.end(), [&](const RuntimeInstallView& other) {
                return other.game == view.game && other.install_path != view.install_path;
              })) {
            install_ids.insert(view.install_id);
            games.insert(view.game);
          }
        runtime_->SetGoneInstalls(std::move(install_ids));
        if (games != gone_games_) {
          gone_games_ = games;
          model_.UpdateGoneGames(std::move(games));
        }
      }
    }
  // The programs each installed game's record names, for Prepare (GOG's play tasks). Steam's come from its app
  // details and an imported game's from Game settings.
  if (!record_launches_revision_ || *record_launches_revision_ != snapshot.revision) {
    record_launches_revision_ = snapshot.revision;
    record_launches_.clear();
    for (const auto& game : snapshot.installed) {
      if (game.id.store == Store::kSteam || game.id.store == Store::kLocal || !game.record ||
          game.record->launches.empty())
        continue;
      auto& launches = record_launches_[game.id];
      for (const auto& launch : game.record->launches)
        launches.push_back({launch.executable, launch.arguments, launch.working_directory, launch.label});
    }
  }
  // A download that finished in this session is prepared next, so the game is ready to play.
  std::set<GameId> downloading, updating, moving;
  for (const auto& job : snapshot.jobs) {
    downloading.insert(job.id);
    if (job.kind == steam::InstallJobKind::kUpdate) updating.insert(job.id);
    if (job.kind == steam::InstallJobKind::kMove) moving.insert(job.id);
  }
  // A move whose destination went away while Playden was closed stays locked until the game's PS5 title record
  // says it starts the game from the folder it is listed in, with nothing pending that could still name the
  // copy: then it can be canceled. A game without a record stays locked too, as a lost record can't be told
  // from no title; connecting the drive again lets the move go on or be canceled.
  if (runtime_)
    if (const auto runtime = runtime_->Shared();
        runtime->status == RuntimeHostStatus::kReady && runtime->installs_known)
      for (const auto& job : snapshot.jobs) {
        if (job.kind != steam::InstallJobKind::kMove || !job.locked || job.state != steam::InstallJobState::kFailed) continue;
        const auto view = std::find_if(runtime->installs.begin(), runtime->installs.end(),
                                       [&job](const RuntimeInstallView& candidate) { return candidate.game == job.id; });
        if (view != runtime->installs.end() && !view->moving && !view->recovery_pending && !view->republish_pending)
          installs_->ReleaseUnreachableMove(job.id, view->install_path);
      }
  for (const auto id : downloading_) {
    if (downloading.count(id) || !game_roots_.count(id)) continue;
    // A move that ended leaves the game prepared as it was: its title followed the copy (RuntimeHost::Relocate).
    if (moving_.count(id)) continue;
    // An update that ended (finished or canceled) leaves the game prepared as it was: Play publishes its
    // settings again and puts Playden's Steam files back over the new ones; one that changed the files first
    // has its launch made again from them. Steam's details for it (the launch options that uses, whether more
    // is to download) are asked for again; a DLC change's can add or take away options that need a DLC (DUSK HD).
    if (updating_.count(id)) {
      refresh_details_.insert(id);
      refresh_asked_.erase(id);
      // A finished update left its marker: the game is set up again for it next (TickRuntime), or by Play first.
      if (runtime_) runtime_->RecheckInstalls();
      continue;
    }
    // A version other than public starts as that branch does: the launch options Steam's details gave before the
    // install were the public branch's. A DLC in the install can add options of its own (DUSK HD). They are asked for
    // again for the installed record, and the preparation waits for them (RequestPrepare).
    const auto installed = std::find_if(snapshot.installed.begin(), snapshot.installed.end(),
                                        [id](const steam::InstalledGame& game) { return game.id == id; });
    if (installed != snapshot.installed.end() && installed->record &&
        ((!installed->record->branch.empty() && installed->record->branch != "public") || installs::HoldsDlc(*installed->record))) {
      launch_options_.erase(id);
      launch_options_reason_.erase(id);
      launches_any_branch_.erase(id);
      refresh_details_.insert(id);
    }
    if (std::find(auto_prepare_.begin(), auto_prepare_.end(), id) == auto_prepare_.end()) auto_prepare_.push_back(id);
  }
  downloading_ = std::move(downloading);
  updating_ = std::move(updating);
  moving_ = std::move(moving);
  if (!snapshot.volumes.empty()) saves_root_ = snapshot.volumes.front().games_root + "/.playden-saves";
  // Free space changes outside Playden too, so volumes refresh every few seconds as well.
  const auto now = std::chrono::steady_clock::now();
  const bool account_changed = model_.state().account_generation != install_generation_;
  const bool space_due = now - volume_refreshed_at_ >= std::chrono::seconds(10);
  const bool licenses_due = licenses_notice_at_ && now >= *licenses_notice_at_;
  if (snapshot.revision == install_revision_ && !account_changed && !space_due && !licenses_due) return;
  {
    std::vector<LiveVolume> volumes;
    // Only attached drives are listed; one Playden can't write to is still attached, and its
    // space is still readable (the query falls back from a missing games folder to the drive).
    for (const auto& volume : snapshot.volumes) {
      LiveVolume live{volume.id, volume.label, true, std::nullopt, std::nullopt, volume.available};
      const auto space = steam::QueryVolumeSpace(volume.games_root);
      if (space) { live.total_bytes = space->total_bytes; live.free_bytes = space->free_bytes; }
      volumes.push_back(std::move(live));
    }
    model_.SetFreeSpaceSupported(steam::VolumeSpaceSupported());
    model_.UpdateVolumes(volumes, snapshot.default_volume_id, snapshot.default_volume_saved);
    volume_refreshed_at_ = now;
  }
  if (snapshot.revision == install_revision_ && !account_changed && !licenses_due) return;
  install_revision_ = snapshot.revision;
  install_generation_ = model_.state().account_generation;
  std::vector<LiveInstallJob> jobs;
  // A license check that takes a while shows as its own step (issue #47); a quick one never shows.
  constexpr auto kLicensesNoticeDelay = std::chrono::seconds(3);
  licenses_notice_at_.reset();
  for (const auto& job : snapshot.jobs) {
    bool checking_licenses = false;
    if (job.state == steam::InstallJobState::kRunning && job.step == steam::InstallStep::kCheckingLicenses) {
      const auto notice_at = job.step_since + kLicensesNoticeDelay;
      checking_licenses = now >= notice_at;
      if (!checking_licenses) licenses_notice_at_ = notice_at;
    }
    JobState state = JobState::Queued;
    switch (job.state) {
      case steam::InstallJobState::kQueued: state = JobState::Queued; break;
      case steam::InstallJobState::kRunning: state = JobState::Downloading; break;
      case steam::InstallJobState::kPaused: state = JobState::Paused; break;
      case steam::InstallJobState::kFailed: state = JobState::Failed; break;
    }
    const bool update = job.kind == steam::InstallJobKind::kUpdate;
    const bool move = job.kind == steam::InstallJobKind::kMove;
    const bool running = job.state == steam::InstallJobState::kRunning;
    LiveInstallJob live{job.id, state, job.done_bytes, job.total_bytes, job.failure, job.volume_id,
                        job.bytes_per_second, job.eta_seconds, job.held_bytes, checking_licenses,
                        state == JobState::Downloading ? job.server_name : std::string(), update, job.locked,
                        update && running && job.step == steam::InstallStep::kCheckingFiles,
                        update && running && (job.step == steam::InstallStep::kApplying || job.locked)};
    live.estimated_bytes = job.estimated_bytes;
    live.dlc_change = job.dlc_change;
    live.workshop_change = job.workshop_change;
    live.program_restore = job.program_restore;
    live.checked_bytes = job.checked_bytes;
    live.check_bytes = job.check_bytes;
    if (move) {
      using Step = LiveInstallJob::MoveStep;
      live.move = true;
      live.from_volume_id = job.from_volume_id;
      live.move_step = job.step == steam::InstallStep::kVerifying   ? Step::Verifying
                       : job.step == steam::InstallStep::kSwitching ? Step::Switching
                       : job.step == steam::InstallStep::kDeletingOld ? Step::DeletingOld
                                                                      : Step::Copying;
      live.checked_files = job.checked_files;
      live.check_files = job.check_files;
    }
    jobs.push_back(std::move(live));
  }
  std::vector<LiveInstalledGame> installed;
  for (const auto& game : snapshot.installed) {
    installed.push_back({game.id, game.install_bytes, game.volume_id, game.available, game.finished_at});
    // An Epic (#1484) or EA game installed in one language's files: the Language sheet starts from it.
    if (game.record) installed.back().language = installs::ChosenLanguage(*game.record);
    if (game.record) ApplyRecordDlc(game.id, *game.record, &installed.back());
  }
  std::vector<LiveCompletedDownload> completed;
  for (const auto& finished : snapshot.completed)
    completed.push_back({finished.id, finished.install_bytes, finished.volume_id, finished.finished_at, finished.update_bytes,
                         finished.updated});
  model_.UpdateInstalls(jobs, installed, completed);
}
// What Manage DLC starts from: the DLC whose depots the install holds, and the ones the player turned off. A Steam
// record says so by its depots' owners, a GOG one by its products (the base game first) and its "excluded" list, an
// Epic one by its selected and excluded DLC (#1483).
void ApplyRecordDlc(const GameId& id, const installs::InstalledRecord& record, LiveInstalledGame* live) {
  const auto add = [](std::vector<GameId>* list, const GameId& dlc) {
    if (std::find(list->begin(), list->end(), dlc) == list->end()) list->push_back(dlc);
  };
  if (id.store == Store::kSteam) {
    live->dlc_known = true;
    for (const auto dlc : record.excluded_dlc)
      if (dlc != 0) add(&live->excluded_dlc, GameId::Steam(dlc));
    for (const auto& depot : record.depots) {
      if (depot.owner == 0 || depot.owner == record.app_id) continue;
      add(&live->installed_dlc, GameId::Steam(depot.owner));
    }
  } else if (record.gog && id.store == Store::kGog) {
    const auto& gog = *record.gog;
    live->dlc_known = true;
    const auto base = id.gog_product();
    for (std::size_t i = 1; i < gog.products.size(); ++i) {
      const auto dlc = GameId::Gog(gog.products[i]);
      if (dlc.valid() && gog.products[i] != base) add(&live->installed_dlc, dlc);
    }
    for (const auto product : gog.excluded) {
      const auto dlc = GameId::Gog(product);
      if (dlc.valid() && product != base) add(&live->excluded_dlc, dlc);
    }
  } else if (record.epic && id.store == Store::kEpic) {
    const auto& epic = *record.epic;
    live->dlc_known = true;
    for (const auto& value : epic.selected_dlc) {
      const auto dlc = GameId::Epic(value);
      if (dlc.valid() && dlc != id) add(&live->installed_dlc, dlc);
    }
    for (const auto& value : epic.excluded_dlc) {
      const auto dlc = GameId::Epic(value);
      if (dlc.valid() && dlc != id) add(&live->excluded_dlc, dlc);
    }
  }
}

void Controller::TickStoreDetails() {
  if (!store_details_) return;
  // The store is public: a game's description is asked for when its details open.
  const auto& navigation = model_.state().navigation;
  // Off the page (the detail ID stays set behind it): the next open of any page asks again. The service still asks an
  // answered game only once, and asks again for one whose store couldn't tell yet.
  const std::optional<GameId> detail = navigation.route == Route::Details ? navigation.detail_id : std::nullopt;
  if (!detail) requested_store_detail_.reset();
  if (detail && detail != requested_store_detail_) {
    requested_store_detail_ = detail;
    store_details_->Request(*detail);
  }
  for (auto& details : store_details_->Pump()) {
    if (details.id.store == Store::kSteam)
      store_publishers_[details.id] =
          runtime::StoreNoticesNamePublisher(runtime::Publisher::kUbisoft, details.account_notice, details.drm_notice)
              ? "ubisoft"
              : "none";
    if (details.id.store == Store::kSteam)
      store_drm_[details.id] = runtime::StoreNoticeNamesDenuvo(details.drm_notice) ? "denuvo" : "none";
    model_.UpdateStoreDetails(details.id, std::move(details.description), std::move(details.genres),
                              std::move(details.controller_support), details.vac, std::move(details.drm_notice),
                              std::move(details.account_notice), details.size_estimate_bytes);
  }
}
void Controller::TickAppDetails() {
  if (!app_details_) {
    // Nothing measures sizes: Steam's figures stand. Nothing checks for updates either.
    for (const auto& check : model_.TakeSizeChecks()) model_.UpdateMeasuredSize(check, false, false, {});
    if (model_.TakeUpdateCheckRequest(Store::kSteam)) model_.FinishUpdateCheck(Store::kSteam, true);
    for (const auto id : model_.TakeUpdateSizeChecks(Store::kSteam)) model_.UpdateMeasuredUpdate(id, false, 0, 0, 0);
    return;
  }
  const auto& state = model_.state();
  const auto generation = state.account_generation;
  if (generation != requested_generation_) {
    app_details_->Invalidate(generation);
    model_.ResetSizeChecks();
    requested_generation_ = generation;
    details_pages_.Clear();
    // What Steam said about its games goes with the account; other stores' stay (TickOtherDetails drops theirs).
    const auto of_steam = [](const auto& entry) { return entry.first.store == Store::kSteam; };
    std::erase_if(launch_options_, of_steam);
    std::erase_if(launch_options_reason_, of_steam);
    std::erase_if(launches_any_branch_, [](const GameId& id) { return id.store == Store::kSteam; });
    steam_install_dirs_.clear();
    // An updated game's setup that waited for these details was never asked of the runtime: it is asked again.
    for (const auto& id : prepare_after_details_) refresh_asked_.erase(id);
    prepare_after_details_.clear();
    requested_language_ = state.content_language;
    reissue_after_language_ = false;
    // Another account: its check, if any, starts over when its screen asks. Only Steam's check ends.
    if (std::exchange(update_check_running_, false)) model_.FinishUpdateCheck(Store::kSteam, true);
  } else if (state.content_language != requested_language_) {
    // Sizes count the depots of the download language. The details worker reads the language when
    // a fetch starts and the host passes the new one on after this tick, so ask again next tick.
    requested_language_ = state.content_language;
    app_details_->Invalidate(generation);
    model_.ResetSizeChecks();
    details_pages_.Leave();
    reissue_after_language_ = true;
    return;
  } else if (reissue_after_language_) {
    reissue_after_language_ = false;
    for (const auto& id : prepare_after_details_) app_details_->Request(id, generation);
    // Download sizes follow the language: a running update check starts again in the new one.
    if (update_check_running_ && !app_details_->CheckInstalled(update_check_ids_, generation)) {
      update_check_running_ = false;
      model_.FinishUpdateCheck(Store::kSteam, true);
    }
  }
  if (state.account().authentication == AuthState::SignedIn) {
    // A finished update: the game's details are asked again (they were answered for the old content). Only Steam's
    // games: another store's are asked by TickOtherDetails, signed in to Steam or not.
    for (auto it = refresh_details_.begin(); it != refresh_details_.end();) {
      const auto id = *it;
      if (id.store != Store::kSteam) { ++it; continue; }
      it = refresh_details_.erase(it);
      launch_options_.erase(id);
      launch_options_reason_.erase(id);
      launches_any_branch_.erase(id);
      if (auto* details = Details(id.store); details && details == app_details_) details->Refresh(id, generation);
    }
    // Updates are checked for the game whose page is open, never the whole library. A library refresh reads the
    // licenses (DLC bought since): that page is checked again.
    const auto read = library_ ? library_->LicensesRead() : 0;
    if (read != licenses_read_ && state.navigation.detail_id && game_roots_.count(*state.navigation.detail_id))
      if (auto* details = Details(state.navigation.detail_id->store); details && details == app_details_)
        details->Refresh(*state.navigation.detail_id, generation, true);
    licenses_read_ = read;
  }
  // The installed games' update check, when the model asks (the screen opened a day after the last one, or
  // Check for updates). It runs behind any page's request and goes on when the screen closes. Signed in, it
  // waits for the library refresh: before it reads the licenses every game would answer "no update" and the
  // saved list would be emptied. With no refresh under way (it failed, or Steam refused it) the check can't
  // run now: it ends as "Couldn't check", and the saved results stay.
  const bool check_waits = state.account().authentication == AuthState::SignedIn &&
                           (!library_ || library_->LicensesGeneration() != generation);
  if (check_waits && (!library_ || !library_->Busy()) && model_.TakeUpdateCheckRequest(Store::kSteam))
    model_.FinishUpdateCheck(Store::kSteam, true);
  if (!check_waits && model_.TakeUpdateCheckRequest(Store::kSteam)) {
    std::vector<GameId> ids;
    for (const auto& [id, root] : game_roots_)
      if (id.steam_app() && Details(id.store) == app_details_) ids.push_back(id);
    if (state.account().authentication != AuthState::SignedIn) {
      model_.FinishUpdateCheck(Store::kSteam, true);  // offline: "Couldn't check", the saved results stay
    } else if (ids.empty()) {
      model_.FinishUpdateCheck(Store::kSteam, false);  // nothing installed from Steam: up to date
    } else if (app_details_->CheckInstalled(ids, generation)) {
      update_check_running_ = true;
      update_check_ids_ = std::move(ids);
      model_.UpdateCheckProgress(Store::kSteam, 0, 0, update_check_ids_.size());
    } else {
      model_.FinishUpdateCheck(Store::kSteam, true);
    }
  }
  // Fetch Steam app info when the player opens a game's details while signed in, ahead of anything queued. An
  // installed game is asked again at each visit: Steam may have a newer version since.
  // Away from a game's page (or its session), the next visit asks again.
  const bool page_open = state.navigation.route == Route::Details || state.navigation.route == Route::Session;
  if (!page_open) details_pages_.Leave();
  if (state.account().authentication == AuthState::SignedIn && page_open && state.navigation.detail_id) {
    const auto id = *state.navigation.detail_id;
    const auto ask = details_pages_.Tick(id, {licenses_read_, game_roots_.count(id) > 0});
    if (ask != DetailsAsk::kNothing) {
      if (auto* details = Details(id.store); details && details == app_details_) {
        if (ask == DetailsAsk::kAgain) details->Refresh(id, generation, true);
        else details->RequestFirst(id, generation);
      }
    }
  }
  for (const auto& details : app_details_->Pump(8)) {
    if (details.account_generation != generation) continue;
    ApplyGameDetails(details, check_waits);
  }
  if (update_check_running_) {
    const auto check = app_details_->CheckProgress();
    if (check.account_generation != generation || check.total == 0) {
      update_check_running_ = false;  // dropped (Invalidate)
      model_.FinishUpdateCheck(Store::kSteam, true);
    } else {
      model_.UpdateCheckProgress(Store::kSteam, check.asked, check.answered, check.total);
      if (check.done()) {
        update_check_running_ = false;
        model_.FinishUpdateCheck(Store::kSteam, check.failed != 0);
      }
    }
  }
  // The install sheet's exact sizes: the chosen version and language, from their manifests.
  const bool signed_in = model_.state().account().authentication == AuthState::SignedIn;
  for (const auto& check : model_.TakeSizeChecks()) {
    auto* details = Details(check.id.store);
    // Steam measures by app ID: a DLC of another store has no place in its request.
    std::vector<std::uint32_t> excluded;
    for (const auto& dlc : check.excluded_dlc)
      if (const auto app = dlc.steam_app()) excluded.push_back(*app);
    // Not queued: as a check that failed, asked again when the sheet opens next.
    if (!signed_in || details != app_details_ || !details->Measure({check.id, check.branch, check.language, false, excluded}, generation))
      model_.UpdateMeasuredSize(check, false, true, {});
  }
  // Updates' sizes: the files that change, from the new manifests and each install's tree. Signed out, they wait
  // for the sign-in.
  if (signed_in) MeasureUpdates(Store::kSteam, generation);
  for (const auto& size : app_details_->PumpMeasured()) {
    if (size.account_generation != generation) continue;
    if (size.request.update) {
      // Measured for a newer update than the one listed: Steam is asked about the game again.
      if (model_.UpdateMeasuredUpdate(size.request.id, size.measured, size.target, size.download_bytes, size.staged_bytes))
        app_details_->Refresh(size.request.id, generation);
      continue;
    }
    // Keyed as the model asked: its DLC by game ID, sorted.
    std::vector<GameId> excluded;
    for (const auto dlc : size.request.excluded_dlc) excluded.push_back(GameId::Steam(dlc));
    std::sort(excluded.begin(), excluded.end());
    model_.UpdateMeasuredSize({size.request.id, size.request.branch, size.request.language, std::move(excluded)}, size.measured,
                              size.failed, {size.install_bytes, size.download_bytes});
  }
}
void Controller::TickOtherDetails() {
  const auto& state = model_.state();
  for (auto* source : stores_.details_sources()) {
    const auto store = source->store();
    if (store == Store::kSteam) continue;
    auto& asked = other_details_[store];
    // A store without accounts answers for everyone; one with them, for the sign-in that asked.
    const auto generation = Traits(store).needs_account ? StoreGeneration(store) : 1;
    if (generation != asked.generation) {
      source->Invalidate(generation);
      asked.generation = generation;
      asked.requested.reset();
      asked.pages.clear();
      // What the earlier sign-in said about this store's games goes with it; other stores' stay.
      const auto of_store = [store](const auto& entry) { return entry.first.store == store; };
      std::erase_if(launch_options_, of_store);
      std::erase_if(launch_options_reason_, of_store);
      std::erase_if(launches_any_branch_, [store](const GameId& id) { return id.store == store; });
      // Its check and its updates' sizes were dropped with it: the check ends as "Couldn't check" (only this
      // store's), and the sizes are asked again.
      if (std::exchange(asked.checking, false)) model_.FinishUpdateCheck(store, true);
      model_.ResetUpdateSizeChecks(store);
    }
    const auto authentication = state.account(store).authentication;
    const bool signed_in = !Traits(store).needs_account || authentication == AuthState::SignedIn;
    const bool usable = signed_in || authentication == AuthState::Offline;
    // A finished update: the game's details are asked again (they were answered for the old content), whether or
    // not Steam is signed in.
    for (auto it = refresh_details_.begin(); it != refresh_details_.end();) {
      const auto id = *it;
      if (id.store != store) { ++it; continue; }
      it = refresh_details_.erase(it);
      launch_options_.erase(id);
      launch_options_reason_.erase(id);
      launches_any_branch_.erase(id);
      if (usable) source->Refresh(id, generation);
    }
    // As Steam's: the page of one of this store's games asks when it opens, and away from it the next visit asks again.
    // Only the page on screen (or its session) asks: Back keeps the page's game, and asking for it on every tick away
    // from the page counted each tick as a new visit (an installed game's: a fetch per tick).
    const bool page_open = state.navigation.route == Route::Details || state.navigation.route == Route::Session;
    if (!page_open) asked.requested.reset();
    if (usable && page_open && state.navigation.detail_id && state.navigation.detail_id->store == store) {
      const auto id = *state.navigation.detail_id;
      // Its library's arrival replaced the game, and what the store said about it: the page asks again (#1439), as
      // Steam's does when its licenses are read.
      const DetailsAsked now{model_.LibraryRevision(store), game_roots_.count(id) > 0};
      const auto last = asked.pages.find(id);
      const auto ask = NextDetailsAsk(last == asked.pages.end() ? std::nullopt : std::optional<DetailsAsked>(last->second), now,
                                      state.navigation.detail_id != asked.requested);
      if (ask != DetailsAsk::kNothing) {
        asked.requested = id;
        asked.pages[id] = now;
        if (ask == DetailsAsk::kAgain) source->Refresh(id, generation, true);
        else source->RequestFirst(id, generation);
      }
    }
    // The store's installed-games update check, when the model asks: on its own sign-in, never waiting for Steam's
    // licenses. Offline or signed out it can't run: "Couldn't check", and the saved results stay.
    if (model_.TakeUpdateCheckRequest(store)) {
      std::vector<GameId> ids;
      for (const auto& [id, root] : game_roots_)
        if (id.store == store) ids.push_back(id);
      if (!signed_in) {
        model_.FinishUpdateCheck(store, true);
      } else if (ids.empty()) {
        model_.FinishUpdateCheck(store, false);  // nothing installed from the store: up to date
      } else if (source->CheckInstalled(ids, generation)) {
        asked.checking = true;
        model_.UpdateCheckProgress(store, 0, 0, ids.size());
      } else {
        model_.FinishUpdateCheck(store, true);
      }
    }
    // Signed in, the answers are what the saved update list keeps; offline, they leave it alone.
    for (const auto& details : source->Pump(8)) {
      if (details.account_generation != generation || details.id.store != store) continue;
      ApplyGameDetails(details, !signed_in);
    }
    if (asked.checking) {
      const auto check = source->CheckProgress();
      if (check.account_generation != generation || check.total == 0) {
        asked.checking = false;  // dropped (Invalidate)
        model_.FinishUpdateCheck(store, true);
      } else {
        model_.UpdateCheckProgress(store, check.asked, check.answered, check.total);
        if (check.done()) {
          asked.checking = false;
          model_.FinishUpdateCheck(store, check.failed != 0);
        }
      }
    }
    // Updates' sizes, signed in (otherwise they wait for the sign-in).
    if (signed_in) MeasureUpdates(store, generation);
    for (const auto& size : source->PumpMeasured()) {
      if (size.account_generation != generation || size.request.id.store != store || !size.request.update) continue;
      // Measured for a newer update than the one listed: the store is asked about the game again.
      if (model_.UpdateMeasuredUpdate(size.request.id, size.measured, size.target, size.download_bytes, size.staged_bytes))
        source->Refresh(size.request.id, generation);
    }
  }
  // A store with an account but no details source can't check or measure anything.
  for (const auto& other : other_accounts_) {
    const auto store = other.account->store();
    if (Details(store)) continue;
    if (model_.TakeUpdateCheckRequest(store)) model_.FinishUpdateCheck(store, true);
    for (const auto id : model_.TakeUpdateSizeChecks(store)) model_.UpdateMeasuredUpdate(id, false, 0, 0, 0);
  }
  // Nothing asks again for a game of a store without a details source (an imported game).
  std::erase_if(refresh_details_, [this](const GameId& id) { return id.store != Store::kSteam && !Details(id.store); });
}
void Controller::MeasureUpdates(Store store, std::uint64_t generation) {
  for (const auto id : model_.TakeUpdateSizeChecks(store)) {
    auto* source = Details(id.store);
    if (!source || !source->Measure({id, {}, {}, true}, generation)) model_.UpdateMeasuredUpdate(id, false, 0, 0, 0);
  }
}
void Controller::ApplyGameDetails(const stores::GameDetails& details, bool check_waits) {
  if (details.available) {
    std::vector<GameVersion> versions;
    for (const auto& version : details.versions) {
      GameVersion game_version{version.name, version.description, version.time_updated, version.build_id,
                               version.download_bytes ? std::optional<std::uint64_t>(version.download_bytes) : std::nullopt,
                               version.install_bytes ? std::optional<std::uint64_t>(version.install_bytes) : std::nullopt, {}};
      for (const auto& size : version.languages)
        game_version.languages.push_back({size.language, size.download_bytes, size.install_bytes});
      versions.push_back(std::move(game_version));
    }
    std::vector<GameDlc> dlc;
    for (const auto& choice : details.dlc)
    {
      dlc.push_back({choice.id, choice.name, choice.download_bytes, choice.install_bytes, choice.free, {}});
      for (const auto& other : choice.other_sizes)
        dlc.back().other_sizes.push_back({other.branch, other.language, other.download_bytes, other.install_bytes, other.optional});
      dlc.back().optional = choice.optional;
    }
    // Why another store's game can't be installed here (GOG: an older download format) shows on its page; Steam's
    // page keeps its own text.
    const bool say_why = !details.windows_installable && details.id.store != Store::kSteam;
    model_.UpdateAppDetails(details.id, details.download_bytes, details.install_bytes, details.windows_installable,
                            details.languages, std::move(dlc), std::move(versions),
                            {details.update.newer, details.update.new_dlc, 0, 0, details.update.target, false}, !check_waits,
                            say_why ? details.reason : std::string());
    if (details.launches_any_branch) launches_any_branch_.insert(details.id);
    else launches_any_branch_.erase(details.id);
    if (!details.install_dir.empty()) steam_install_dirs_[details.id] = details.install_dir;
    launch_options_[details.id] = details.launches;
    launch_options_reason_.erase(details.id);
  } else if (!launch_options_.count(details.id)) {
    launch_options_reason_[details.id] =
        details.reason.empty() ? std::string(Traits(details.id.store).name) + " details are unavailable right now." : details.reason;
  }
  if (prepare_after_details_.erase(details.id) && runtime_) SubmitPrepare(details.id);
}
void Controller::RequestPrepare(GameId id) {
  if (!game_roots_.count(id)) return;
  // Without Steam's launch options yet, ask Steam first; TickAppDetails submits it.
  if (app_details_ && Details(id.store) == app_details_ && !launch_options_.count(id) && !launch_options_reason_.count(id) &&
      model_.state().account().authentication == AuthState::SignedIn) {
    prepare_after_details_.insert(id);
    app_details_->Request(id, model_.state().account_generation);
    return;
  }
  SubmitPrepare(id);
}
void Controller::SubmitPrepare(GameId id, bool announce) {
  const auto root = game_roots_.find(id);
  if (!runtime_ || root == game_roots_.end()) return;
  bool busy = false;
  const auto app = RuntimeApp(*runtime_, id, &busy);
  if (busy) {  // the game's first number waits for the runtime worker: again next tick
    deferred_runtime_.push_back([this, id, announce] { SubmitPrepare(id, announce); });
    return;
  }
  if (!app) return;
  if (announce) ready_watch_[id] = {false, std::chrono::steady_clock::now()};
  else ready_watch_.erase(id);
  // An imported game starts the program chosen when it was added: written into Game settings when
  // it was added, or here before its first preparation if that couldn't be; never over the player's
  // own choice or reset (SeedGameProgram).
  std::string imported_name;
  std::string added_program;
  if (id.store == Store::kLocal && local_) {
    const auto snapshot = local_->Snapshot();
    for (const auto& game : snapshot->games)
      if (game.id == id.value) {
        model_.SeedGameProgram(id, game.program);
        imported_name = game.title;
        added_program = game.program;
      }
  }
  RuntimePrepareRequest request{*app, root->second, game_volumes_[id], {}};
  request.game = id;
  request.added_program = std::move(added_program);
  for (const auto& game : model_.state().games)
    if (game.id == id) {
      request.title_name = game.title;
      request.hero_url = HeroUrl(game);
    }
  // A new import prepares straight away, maybe before the library lists it: Home keeps the name it registers with.
  if (request.title_name.empty()) request.title_name = imported_name;
  if (model_.state().title_store_suffix && !request.title_name.empty()) request.title_name += TitleStoreSuffix(id.store);
  // A GOG, Epic or EA game starts the programs its install record names, signed in or not.
  const auto recorded = (id.store == Store::kGog || id.store == Store::kEpic || id.store == Store::kEa)
                            ? record_launches_.find(id)
                            : record_launches_.end();
  const bool from_record = recorded != record_launches_.end() && !recorded->second.empty();
  if (from_record)
    for (const auto& option : recorded->second)
      request.launches.push_back({"", option.description, option.executable, option.working_directory, option.arguments});
  else if (const auto found = launch_options_.find(id); found != launch_options_.end())
    for (const auto& option : found->second)
      request.launches.push_back({"", option.description, option.executable, option.working_directory, option.arguments});
  request.launches_any_branch = !from_record && launches_any_branch_.count(id) != 0;
  // Steam's launch options and app details are for Steam games only: another store's game starts the
  // programs its install record names, else the program the player picks in Game settings.
  const bool steam = id.store == Store::kSteam;
  if (const auto folder = steam_install_dirs_.find(id); steam && folder != steam_install_dirs_.end())
    request.steam_install_dir = folder->second;
  // Whether its Steam page names Ubisoft Connect (Game settings › Ubisoft Connect = Automatic). Not read yet: asked for
  // now, and the answer reaches the game's record when it comes (SetStorePublishers).
  if (const auto named = store_publishers_.find(id); steam && named != store_publishers_.end())
    request.store_publisher = named->second;
  else if (steam && store_details_)
    store_details_->Request(id);
  // Whether it names Denuvo (Game settings › DRM system calls = Automatic): read with the same page.
  if (const auto drm = store_drm_.find(id); steam && drm != store_drm_.end()) request.store_drm = drm->second;
  if (!steam) {
    if (!from_record) request.launch_reason = "Choose the program that starts this game in Game settings.";
  } else if (const auto reason = launch_options_reason_.find(id); reason != launch_options_reason_.end()) {
    request.launch_reason = "Playden could not read how to start this game from Steam: " + reason->second;
  } else if (!launch_options_.count(id)) {
    request.launch_reason = "Sign in to Steam so Playden can read how to start this game.";
  }
  // After a failed answer, ask Steam again so a later Prepare can use the options.
  if (auto* details = Details(id.store); steam && details && !launch_options_.count(id))
    details->Request(id, model_.state().account_generation);
  runtime_->Prepare(std::move(request));
  if (prepare_next_pending_ == id) {
    runtime_->PrepareNext(*app);
    prepare_next_pending_.reset();
  }
}
Controller::OtherAccount* Controller::FindOtherAccount(Store store) {
  for (auto& other : other_accounts_)
    if (other.account->store() == store) return &other;
  return nullptr;
}
std::uint64_t Controller::StoreGeneration(Store store) const {
  for (const auto& other : other_accounts_)
    if (other.account->store() == store) return other.generation;
  return 0;
}
void Controller::UpdateOther(OtherAccount& other, AccountUpdate update) {
  update.store = other.account->store();
  other.state = update.authentication;
  model_.UpdateAccount(std::move(update));
}
void Controller::OtherAccountAction(OtherAccount& other, ServiceAction action) {
  const auto store = other.account->store();
  switch (action) {
    case ServiceAction::SignOut: {
      if (other.signing_out) break;
      // A restore or sign-in still running is dropped: only the sign-out's answer counts now.
      if (other.request) other.account->Cancel(other.request);
      other.request = 0;
      other.signing_out = true;
      other.account->SignOut();
      const auto& shown = model_.state().account(store);
      AccountUpdate update;
      update.authentication = AuthState::SigningOut;
      update.id = shown.id;
      update.display_name = shown.display_name;
      UpdateOther(other, std::move(update));
      break;
    }
    case ServiceAction::RefreshLibrary:
      // Offline since the restore: the store is asked again first, and its answer loads the library (Apply).
      if (other.established == AuthState::Offline && other.state == AuthState::Offline && !other.request &&
          !other.signing_in && !other.signing_out) {
        if (const auto request = other.account->Reconnect()) {
          other.request = request;
          if (auth_log_)
            auth_log_(std::string("{\"store\":\"") + std::string(Traits(store).key) +
                      "\",\"reconnect\":\"begin\",\"request\":" + std::to_string(request) + "}");
          break;
        }
      }
      if (library_) library_->Refresh(store);
      break;
    case ServiceAction::BeginQr:
      if (store == Store::kGog) BeginGogSignIn(other);
      else if (store == Store::kEpic) BeginEpicSignIn(other);
      break;
    case ServiceAction::CancelQr:
      if (store == Store::kGog) CancelGogSignIn(other);
      else if (store == Store::kEpic) CancelEpicSignIn(other);
      break;
    default:
      // The other sign-in actions are Steam's; another store's own sign-in calls live on its account.
      break;
  }
}
std::string Controller::GogChallengeUrl(const std::string& token) const {
  if (!web_) return {};
  const auto snapshot = web_->Snapshot();
  if (snapshot.state != web::ServiceSnapshot::State::kOn || snapshot.url.empty()) return {};
  return snapshot.url + "gog#" + token;
}
void Controller::BeginGogSignIn(OtherAccount& other) {
  if (other.signing_out) return;
  // A restore or an earlier sign-in still waiting: the new sign-in replaces it.
  if (other.request) other.account->Cancel(other.request);
  other.request = 0;
  other.signing_in = false;
  if (gog_relay_) gog_relay_->Close();
  const auto& shown = model_.state().account(Store::kGog);
  AccountUpdate update;
  update.id = shown.id;
  update.display_name = shown.display_name;
  const auto request = gog_relay_ ? other.account->BeginSignIn() : 0;
  auto token = request ? gog_relay_->Open(request) : std::nullopt;
  if (!token) {
    // No relay, no sign-in from the account, or no randomness for the token.
    if (request) other.account->Cancel(request);
    if (auth_log_) auth_log_("{\"store\":\"gog\",\"sign_in\":\"unavailable\"}");
    update.authentication = AuthState::Failed;
    update.error = "GOG sign-in is unavailable.";
    UpdateOther(other, std::move(update));
    return;
  }
  other.request = request;
  other.signing_in = true;
  if (auth_log_) auth_log_("{\"store\":\"gog\",\"sign_in\":\"begin\",\"request\":" + std::to_string(request) + "}");
  update.authentication = AuthState::Waiting;
  update.challenge_url = GogChallengeUrl(*token);
  platform::ZeroizeSecret(*token);
  UpdateOther(other, std::move(update));
}
void Controller::CancelGogSignIn(OtherAccount& other) {
  // Only a sign-in from the TV, or its failure, ends here: a restore, a sign-out or a sign-in that already
  // answered is left alone.
  if (other.signing_out || (!other.signing_in && other.state != AuthState::Waiting && other.state != AuthState::Failed))
    return;
  if (gog_relay_) gog_relay_->Close();
  if (other.signing_in && other.request) {
    if (auth_log_) auth_log_("{\"store\":\"gog\",\"sign_in\":\"cancel\",\"request\":" + std::to_string(other.request) + "}");
    other.account->Cancel(other.request);
    other.request = 0;
  }
  other.signing_in = false;
  const auto& shown = model_.state().account(Store::kGog);
  AccountUpdate update;
  update.authentication = other.established;
  update.id = shown.id;
  update.display_name = shown.display_name;
  UpdateOther(other, std::move(update));
}
void Controller::BeginEpicSignIn(OtherAccount& other) {
  if (other.signing_out) return;
  if (other.request) other.account->Cancel(other.request);
  other.request = 0;
  other.signing_in = false;
  const auto& shown = model_.state().account(Store::kEpic);
  AccountUpdate update;
  update.id = shown.id;
  update.display_name = shown.display_name;
  const auto request = other.account->BeginSignIn();
  if (!request) {
    if (auth_log_) auth_log_("{\"store\":\"epic\",\"sign_in\":\"unavailable\"}");
    update.authentication = AuthState::Failed;
    update.error = "Epic sign-in is unavailable.";
    UpdateOther(other, std::move(update));
    return;
  }
  other.request = request;
  other.signing_in = true;
  if (auth_log_) auth_log_("{\"store\":\"epic\",\"sign_in\":\"begin\",\"request\":" + std::to_string(request) + "}");
  update.authentication = AuthState::Waiting;
  UpdateOther(other, std::move(update));
}
void Controller::CancelEpicSignIn(OtherAccount& other) {
  if (other.signing_out || (!other.signing_in && other.state != AuthState::Waiting && other.state != AuthState::Failed))
    return;
  if (other.signing_in && other.request) {
    if (auth_log_) auth_log_("{\"store\":\"epic\",\"sign_in\":\"cancel\",\"request\":" + std::to_string(other.request) + "}");
    other.account->Cancel(other.request);
    other.request = 0;
  }
  other.signing_in = false;
  const auto& shown = model_.state().account(Store::kEpic);
  AccountUpdate update;
  update.authentication = other.established;
  update.id = shown.id;
  update.display_name = shown.display_name;
  UpdateOther(other, std::move(update));
}
void Controller::TickGogRelay() {
  auto* other = FindOtherAccount(Store::kGog);
  if (!other || !other->signing_in || !gog_relay_) return;
  auto token = gog_relay_->Token();
  if (!token) {
    // A code is being exchanged, or a sign-in closed the relay and its event is on the way: the code stays.
    const bool expired = gog_relay_->Expired();
    if (!expired && !gog_relay_->Ended()) return;
    // Its time ran out, or a post ended it with no account event to follow (GOG's session changed meanwhile, or no
    // randomness for a new token).
    gog_relay_->Close();
    if (auth_log_)
      auth_log_(std::string("{\"store\":\"gog\",\"sign_in\":\"") + (expired ? "expired" : "ended") +
                "\",\"request\":" + std::to_string(other->request) + "}");
    other->account->Cancel(other->request);
    other->request = 0;
    other->signing_in = false;
    const auto& shown = model_.state().account(Store::kGog);
    AccountUpdate update;
    update.authentication = AuthState::Failed;
    update.id = shown.id;
    update.display_name = shown.display_name;
    update.error = expired ? "The sign-in code expired. Choose Try again for a new one."
                           : "This sign-in has ended. Choose Try again for a new one.";
    UpdateOther(*other, std::move(update));
    return;
  }
  // A failed paste gave a new token, or web access's address changed: the QR code follows.
  auto url = GogChallengeUrl(*token);
  platform::ZeroizeSecret(*token);
  const auto& shown = model_.state().account(Store::kGog);
  if (url == shown.challenge_url && shown.authentication == AuthState::Waiting) return;
  AccountUpdate update;
  update.authentication = AuthState::Waiting;
  update.id = shown.id;
  update.display_name = shown.display_name;
  update.challenge_url = std::move(url);
  UpdateOther(*other, std::move(update));
}
void Controller::Apply(OtherAccount& other, stores::AccountEvent& event) {
  using Kind = stores::AccountEventKind;
  const auto store = other.account->store();
  event.store = store;
  const auto record = diagnostics::AccountRecord(event);
  // While signing out only the sign-out's answer, or its failure, counts (request 0: a canceled restore's late
  // answer is not it); otherwise only the answer to the request waiting (or, with none waiting, an event the
  // account raised itself).
  const bool accepted = other.signing_out
                            ? event.request_id == 0 && (event.kind == Kind::kSignedOut || event.kind == Kind::kFailure)
                            : event.request_id == other.request;
  if (!accepted) {
    if (auth_log_) auth_log_(record + " ignored=" + (other.signing_out ? "signing-out" : "other-request"));
    return;
  }
  if (auth_log_) auth_log_(record);
  // The Library shows `key`'s games for this store from now. EA's sign-in can be replaced under Publishers with no
  // sign-out before: another account's games leave first, so a load that fails doesn't leave them under this one.
  const auto show = [&](std::uint64_t key) {
    if (store == Store::kEa && other.shown_key && other.shown_key != key) model_.ForgetEaGames();
    other.shown_key = key;
  };
  if (event.kind == Kind::kRestoring) {
    // The saved sign-in was read and the store is being asked, which can take most of a minute: its saved library
    // shows meanwhile, so the Queue and Library name its games (#1440). The restore's answer still follows.
    if (library_ && event.account_key) {
      library_->Preload(store, event.account_key);
      if (!other.shown_key) other.shown_key = event.account_key;
    }
    return;
  }
  if (event.kind == Kind::kChallenge) {
    const auto& shown = model_.state().account(store);
    AccountUpdate update;
    update.authentication = AuthState::Waiting;
    update.id = shown.id;
    update.display_name = shown.display_name;
    update.user_code = event.user_code;
    update.verification_uri = event.verification_uri;
    update.challenge_url = event.challenge_url;
    update.corrective_action = event.corrective_action;
    if (event.challenge_seconds > 0) {
      update.challenge_expiry = model_.state().clock_ticks + event.challenge_seconds;
    }
    UpdateOther(other, std::move(update));
    return;
  }
  // The sign-in the player started is over, whatever the answer: its QR code is no longer good.
  const bool answered_sign_in = other.signing_in && event.request_id == other.request;
  if (other.signing_in && gog_relay_ && store == Store::kGog) gog_relay_->Close();
  other.signing_in = false;
  other.request = 0;
  const bool was_signing_out = other.signing_out;
  other.signing_out = false;
  switch (event.kind) {
    case Kind::kChallenge:
    case Kind::kRestoring: break;
    case Kind::kSignedIn:
    case Kind::kOffline: {
      const bool offline = event.kind == Kind::kOffline;
      ++other.generation;
      other.account_key = event.account_key;
      other.established = offline ? AuthState::Offline : AuthState::SignedIn;
      char key[17];
      std::snprintf(key, sizeof key, "%016llx", static_cast<unsigned long long>(event.account_key));
      AccountUpdate update;
      update.authentication = offline ? AuthState::Offline : AuthState::SignedIn;
      update.id = key;
      update.display_name = event.display_name;
      update.from_sign_in = answered_sign_in && !offline;
      UpdateOther(other, std::move(update));
      SetRedactedAccount({std::string(Traits(store).key), event.display_name, event.user_id});
      show(event.account_key);
      if (library_) library_->Activate(store, event.account_key, offline);
      // Its saved update check, from its own file (updates-gog-<account key>.v2), beside Steam's.
      if (persistence_) persistence_->Activate(store, event.account_key);
      // That store's downloads that waited for a sign-in start now.
      if (installs_ && !offline) installs_->RetryWaiting(store);
      break;
    }
    case Kind::kSignedOut:
    case Kind::kExpired: {
      const bool expired = event.kind == Kind::kExpired;
      ++other.generation;
      other.account_key = 0;
      other.established = AuthState::SignedOut;
      // The player's sign-out deletes the saved library while its account is still known (the source runs the
      // clear even though the reset drops its answer); an expiry or a restore with nothing saved keeps it. Done before
      // the account update, whose sign-out text replaces the clear's status.
      if (library_ && was_signing_out && !expired) library_->Clear(store);
      if (library_) library_->Reset(store);
      // Its updates leave the list; their file stays for the next sign-in of the account.
      if (persistence_) persistence_->Reset(store);
      // Expired at startup, before its library was shown: the saved one is shown while the player signs in again.
      if (library_ && expired && event.account_key) {
        show(event.account_key);
        library_->Activate(store, event.account_key, true);
      }
      // The player's sign-out took the games with it (the model forgets them).
      if (was_signing_out && !expired) other.shown_key = 0;
      AccountUpdate update;
      update.authentication = expired ? AuthState::Expired : AuthState::SignedOut;
      if (expired) update.error = event.error;
      UpdateOther(other, std::move(update));
      SetRedactedAccount({std::string(Traits(store).key), {}, {}});
      break;
    }
    case Kind::kFailure: {
      // A restore that failed after its saved library was shown: the games stay, as after an expiry, but no load runs
      // for the account. One that couldn't read the saved sign-in names the account saved last: its saved library is
      // shown, with the store left inactive, so installed games stay listed (#1460) and store actions wait for a
      // sign-in.
      if (library_ && event.restoring) library_->Reset(store);
      if (library_ && event.restoring && event.account_key) {
        show(event.account_key);
        library_->Preload(store, event.account_key);
      }
      const auto& shown = model_.state().account(store);
      AccountUpdate update;
      // A failed sign-out leaves the account signed in, with the reason.
      update.authentication = was_signing_out && other.established != AuthState::SignedOut ? other.established
                                                                                         : AuthState::Failed;
      update.id = shown.id;
      update.display_name = shown.display_name;
      update.error = event.error;
      update.code_expired = event.code_expired;
      update.restoring = event.restoring;
      update.storage_full = event.storage_full;
      UpdateOther(other, std::move(update));
      break;
    }
  }
}
EaPublisherDecision FollowEaPublisherView(const std::optional<EaPublisherSeen>& before, const EaPublisherSeen& now,
                                          bool held, bool busy, bool signing_out) {
  // The store's own sign-out runs: whatever changed is looked at once it ends, so nothing is taken as seen.
  if (signing_out) return {EaPublisherFollow::kNone, before};
  // The first view is what the startup restore read already; after it, another sign-in, an expiry or a sign-out.
  if (before && (before->account != now.account || before->obtained_at != now.obtained_at))
    return {now.account == runtime::PublisherAccountState::kSignedOut ? EaPublisherFollow::kSignOut
                                                                      : EaPublisherFollow::kRestore,
            now};
  // The same sign-in, whose pack just became ready (installed or downloaded while Playden runs): a restore that
  // found no pack answered signed out, so the store reads it again. While a restore still runs (it may have read
  // before the pack was there), the pack isn't taken as seen, so this is looked at again once it answers.
  const bool pack_now_ready = now.pack_ready && (!before || !before->pack_ready);
  if (pack_now_ready && now.account == runtime::PublisherAccountState::kSignedIn && !held) {
    if (!busy) return {EaPublisherFollow::kRestore, now};
    auto unseen = now;
    unseen.pack_ready = false;
    return {EaPublisherFollow::kNone, unseen};
  }
  return {EaPublisherFollow::kNone, now};
}
void Controller::FollowEaPublisher(const RuntimePublisherView& view) {
  auto* other = FindOtherAccount(Store::kEa);
  if (!other) return;
  const EaPublisherSeen seen{view.account, view.obtained_at, view.pack_ready};
  const bool held = other->established == AuthState::SignedIn || other->established == AuthState::Offline;
  const bool busy = other->request || other->signing_in || other->signing_out;
  const auto decision = FollowEaPublisherView(ea_publisher_seen_, seen, held, busy, other->signing_out);
  ea_publisher_seen_ = decision.seen;
  const auto follow = decision.follow;
  if (follow == EaPublisherFollow::kNone) return;
  if (other->request) other->account->Cancel(other->request);
  other->request = 0;
  other->signing_in = false;
  if (follow == EaPublisherFollow::kSignOut) {
    // Signed out under Publishers: the store signs out too, and its saved library goes as after any sign-out. The
    // publisher account is signed out already, and isn't again: a new sign-in may come before the store's worker.
    // Nothing to forget: no account and none of its games shown (a restore that found no pack can show the saved
    // library's, and its key stays saved).
    if (other->established == AuthState::SignedOut && other->state == AuthState::SignedOut && !other->shown_key)
      return;
    AccountUpdate update;
    update.authentication = AuthState::SigningOut;
    update.id = model_.state().account(Store::kEa).id;
    update.display_name = model_.state().account(Store::kEa).display_name;
    UpdateOther(*other, std::move(update));
    other->signing_out = true;
    other->account->ForgetSignIn();
    return;
  }
  // Signed in again (maybe as someone else), expired, or its pack is ready now: the store reads the account again.
  AccountUpdate update;
  update.authentication = AuthState::Restoring;
  UpdateOther(*other, std::move(update));
  other->request = other->account->RestoreSession();
  if (!other->request) UpdateOther(*other, {});
}
void Controller::SetRedactedAccount(web::RedactedAccount account) {
  if (account.name.empty() && account.id.empty()) redacted_accounts_.erase(account.label);
  else redacted_accounts_[account.label] = account;
  web::Redaction redaction;
  for (const auto& entry : redacted_accounts_) redaction.accounts.push_back(entry.second);
  if (web_) web_->SetAccount(redaction);
  if (sharing_) sharing_->SetAccount(std::move(redaction));
}
void Controller::Apply(const steam::SteamEvent& event) {
  const auto ignore = [&](const char* reason) {
    if (auth_log_)
      auth_log_("request=" + std::to_string(event.request_id) + " event=" + steam::EventName(event.kind) +
                " ignored=" + reason + " phase=" + std::to_string(static_cast<int>(phase_)) +
                " current=" + std::to_string(request_));
  };
  if (event.generation < generation_) return ignore("old-generation");
  if (phase_ == Phase::SignOut) {
    if (event.kind != steam::SteamEventKind::kSignedOut && event.kind != steam::SteamEventKind::kFailure)
      return ignore("signing-out");
  } else if (phase_ == Phase::Idle || phase_==Phase::ClearLibrary || phase_==Phase::ClearOrganization) {
    return ignore("phase");
  } else if (event.request_id != request_) {
    return ignore("other-request");
  }
  generation_ = event.generation;
  switch (event.kind) {
    case steam::SteamEventKind::kRestoring:
      // The saved account's saved library, so Steam's games have their names and art while Steam answers (#1440).
      // Only with no Steam account shown yet (Playden just started), and not again on each storage retry.
      if (library_ && phase_ == Phase::Restore && !retry_saved_session_ && event.steam_id &&
          model_.state().account().id.empty())
        library_->Preload(Store::kSteam, event.steam_id);
      break;
    case steam::SteamEventKind::kChallenge:
      if (phase_ == Phase::SignIn) Update(AuthState::Waiting,{},false,event.challenge_url);
      break;
    case steam::SteamEventKind::kAwaitingApproval:
      // QR: the preceding challenge remains on screen; do not erase it.
      if (phase_ == Phase::SignIn && password_sign_in_) Update(AuthState::Waiting,{},false,{},SignInStep::Approval,&event);
      break;
    case steam::SteamEventKind::kNeedsEmailCode:
    case steam::SteamEventKind::kNeedsAuthenticatorCode:
    case steam::SteamEventKind::kCodeRejected:
      if (phase_ == Phase::SignIn && password_sign_in_)
        Update(AuthState::Waiting,{},false,{},
               event.kind == steam::SteamEventKind::kNeedsEmailCode ||
                       (event.kind == steam::SteamEventKind::kCodeRejected && event.code_is_email)
                   ? SignInStep::EmailCode : SignInStep::AuthenticatorCode,
               &event);
      break;
    case steam::SteamEventKind::kOfflineSession:
    case steam::SteamEventKind::kAuthenticated: {
      const bool signed_in = phase_ == Phase::SignIn && event.kind == steam::SteamEventKind::kAuthenticated;
      phase_ = Phase::Idle;
      retry_saved_session_ = false;
      reauthenticating_ = false;
      const bool offline=event.kind==steam::SteamEventKind::kOfflineSession;
      established_auth_=offline?AuthState::Offline:AuthState::SignedIn;
      AccountUpdate update;
      update.authentication = established_auth_;
      update.id = std::to_string(event.steam_id); update.display_name = event.account_name;
      // The games preloaded for this account stay: they are its own (#1440).
      update.clear_library = model_.state().account().id!=update.id &&
                             !(model_.state().account().id.empty() && library_ && library_->Preloaded(Store::kSteam, event.steam_id));
      if(!library_) update.error = "Library sync is unavailable. Try again later.";
      if (signed_in) update.signed_in_with_password = password_sign_in_;
      model_.UpdateAccount(std::move(update));
      if(persistence_) persistence_->Activate(event.steam_id);
      if(runtime_) runtime_->SetSteamAccount(event.account_name, event.steam_id);
      SetRedactedAccount({"steam", event.account_name, event.steam_id ? std::to_string(event.steam_id) : std::string()});
      if(library_) library_->Activate(event.steam_id,offline);
      // Steam downloads that waited for a sign-in start now, not after their wait (up to a minute).
      if(installs_ && !offline) installs_->RetryWaiting(Store::kSteam);
      break;
    }
    case steam::SteamEventKind::kSignedOut: {
      phase_ = Phase::Idle;
      established_auth_=AuthState::SignedOut;
      if(library_) library_->Reset();
      if(persistence_) persistence_->Reset();
      if(runtime_) runtime_->SetSteamAccount({}, 0);
      SetRedactedAccount({"steam", {}, {}});
      const bool begin = begin_after_clear_; begin_after_clear_ = false;
      Update(AuthState::SignedOut,{},true);
      if (begin) Begin(begin_password_after_clear_);
      break;
    }
    case steam::SteamEventKind::kCanceled:
      phase_ = Phase::Idle;
      if (reauthenticating_) { reauthenticating_ = false; Restore(); break; }
      Update(AuthState::Cancelled,{},!retry_saved_session_); break;
    case steam::SteamEventKind::kFailure: {
      if (reauthenticating_ && phase_ == Phase::SignIn && password_sign_in_ && event.error != steam::AuthError::kCanceled) {
        // A refused password (or code) is worth showing: the form stays, and Cancel returns to the saved sign-in.
        request_ = 0;
        Update(AuthState::Failed,diagnostics::AuthMessage(event.error),false,{},SignInStep::Password);
        break;
      }
      if (reauthenticating_ && phase_ == Phase::SignIn) {
        // The new QR sign-in failed or expired: keep using the saved one.
        reauthenticating_ = false;
        phase_ = Phase::Idle;
        Restore();
        break;
      }
      const bool restoring = phase_ == Phase::Restore;
      const bool clearing = phase_ == Phase::SignOut;
      const bool password = phase_ == Phase::SignIn && password_sign_in_;
      phase_ = Phase::Idle; begin_after_clear_ = false;
      if (restoring && event.error == steam::AuthError::kPersistence) {
        // A busy/private storage probe is not a revoked Steam credential. Keep
        // account state, retry the saved session, and never start QR sign-in.
        retry_saved_session_ = true;
        retry_saved_session_at_ = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        // A saved library still being read for this restore would replace the message below (#1440).
        if (library_ && library_->SteamPreloaded()) library_->Reset();
        // A full console storage refuses the refreshed sign-in until games are uninstalled; the query
        // holds back the space the PS5 keeps, so none left means writes fail.
        std::optional<steam::VolumeSpace> space;
        if (installs_) {
          const auto volumes = installs_->Snapshot().volumes;
          if (!volumes.empty()) space = steam::QueryVolumeSpace(volumes.front().games_root, steam::kConsoleSystemReserve);
        }
        if (space && space->free_bytes == 0)
          Update(AuthState::Failed, "Playden can't save your sign-in. Uninstall games to free up space; it signs in again on its own.",
                 false, {}, SignInStep::Qr, nullptr, true, true);
        else
          Update(AuthState::Failed, "Account storage is unavailable. Retrying your saved sign-in…", false, {}, SignInStep::Qr,
                 nullptr, false, true);
        break;
      }
      retry_saved_session_ = false;
      if (!clearing && library_ && library_->SteamPreloaded()) {
        // The saved library shown while restoring goes with the sign-in, its collections and cached state too (#1440).
        model_.UpdateLibrary({{},false,{},false,false,{}});
        model_.UpdateStoreCollections(Store::kSteam,{});
      }
      if(!clearing) { established_auth_=AuthState::SignedOut;if(library_)library_->Reset();if(persistence_)persistence_->Reset(); }
      if (clearing) Update(model_.state().account().id.empty() ? AuthState::Failed : established_auth_,
                           "Sign-out failed. Your saved account remains. Retry sign-out in Settings.");
      else if (restoring && event.error == steam::AuthError::kNoSession) Update(AuthState::SignedOut,{},true);
      else if (restoring && (event.error == steam::AuthError::kRejected || event.error == steam::AuthError::kCredentialsRevoked)) {
        // Steam no longer accepts the saved session: show a new QR code right away
        // instead of a failure the player can only retry. With another store's games to play,
        // Playden stays on Home and says so; Sign in is in Settings.
        if (model_.HasGamesBeyondSteam()) {
          Update(AuthState::SignedOut,"Steam ended your saved sign-in. Sign in again from Settings.",true,{},
                 SignInStep::Qr,nullptr,false,true);
        } else {
          Update(AuthState::SignedOut,{},true);
          Begin();
        }
      }
      else if (event.error == steam::AuthError::kCanceled) Update(AuthState::Cancelled,{},true);
      else if (event.error == steam::AuthError::kExpired) Update(AuthState::Expired,diagnostics::AuthMessage(event.error),true);
      else Update(AuthState::Failed,diagnostics::AuthMessage(event.error),true,{},
                  password ? SignInStep::Password : SignInStep::Qr,nullptr,false,restoring);
      break;
    }
  }
}
void Controller::TickLicenseChanges() {
  if (!license_changes_ || !library_) return;
  const auto changes = license_changes_();
  const auto now = std::chrono::steady_clock::now();
  // Each change restarts the wait, so a burst of license lists makes one refresh.
  if (seen_license_changes_ && changes != *seen_license_changes_) license_refresh_at_ = now + license_refresh_delay_;
  seen_license_changes_ = changes;
  if (!license_refresh_at_) return;
  if (established_auth_ != AuthState::SignedIn || model_.state().account().id.empty()) { license_refresh_at_.reset(); return; }
  // A refresh, sign-in or sign-out in progress: wait for it, then refresh with the new licenses.
  if (now < *license_refresh_at_ || phase_ != Phase::Idle || library_->Busy() || library_->NeedsRenewal()) return;
  license_refresh_at_.reset();
  library_->Refresh();
}
void Controller::TickFriends() {
  if (!friends_) return;
  const auto& account = model_.state().account(Store::kSteam);
  if (friends_account_ != account.id) {
    friends_account_ = account.id;
    friends_->Invalidate();
  }
  friends_->SetWanted(established_auth_ == AuthState::SignedIn && !account.id.empty());
  if (friends_->Revision() == friends_snapshot_.revision) return;
  friends_snapshot_ = friends_->Snapshot();
  std::vector<Friend> people;
  people.reserve(friends_snapshot_.friends.size());
  for (const auto& view : friends_snapshot_.friends)
    people.push_back({view.steam_id, view.name, view.persona_state, view.app_id, view.game_name, view.lobby_id, view.avatar_hash});
  model_.UpdateFriends(std::move(people), friends_snapshot_.connected, friends_snapshot_.needs_sign_in);
}
void Controller::TickSelfUpdate() {
  if (!self_update_) return;
  // The track starts from the saved preference (ps5.cpp); only the Settings toggle or picker changes it, so a
  // preference that hasn't loaded yet can't switch tracks at startup.
  for (const auto& request : model_.TakeSelfUpdateRequests()) {
    if (request == "check") self_update_check_pending_ = true;
    else if (request == "betas-on" || request == "betas-off") {
      self_update_->SetTrack(request == "betas-on" ? update::UpdateTrack::kBeta : update::UpdateTrack::kStable);
      self_update_check_pending_ = true;
    }
    // The Updates picker (nightly-updates): picking a track checks again, even the one in use.
    else if (request == "track-stable" || request == "track-beta" || request == "track-nightly") {
      self_update_->SetTrack(request == "track-nightly" ? update::UpdateTrack::kNightly
                             : request == "track-beta"  ? update::UpdateTrack::kBeta
                                                        : update::UpdateTrack::kStable);
      self_update_check_pending_ = true;
    }
    else if (request == "install") self_update_->Install();
    else if (request == "cancel") self_update_->Cancel();
    else if (request == "restart") self_update_->RequestRestart();
    else if (request == "rollback") self_update_->RequestRollback();
    else if (request == "acknowledge") self_update_->AcknowledgeFinished();
    else if (request == "kit-check") self_update_->CheckKit();
    else if (request == "kit-install") self_update_->InstallKit();
    else if (request == "kit-reinstall") self_update_->ReinstallKit();
    else if (request == "kit-cancel") self_update_->Cancel();
    else if (request == "pack-check") pack_check_pending_ = true;
    // The worker's cancel stops whatever runs: only the pack's own download is cancelled from its job.
    else if (request == "pack-cancel" && self_update_->Snapshot().pack.phase == update::PackInstallPhase::kDownloading)
      self_update_->Cancel();
    else if (request.rfind("skip ", 0) == 0) self_update_skip_pending_ = request.substr(5);
  }
  // A skip waits for the worker like a check: a busy worker would drop it.
  if (!self_update_skip_pending_.empty()) {
    const auto version = update::ParseVersion(self_update_skip_pending_);
    if (!version || self_update_->SkipAvailable(*version)) self_update_skip_pending_.clear();
  }
  // Retain checks across busy downloads and occupied worker queues, including opt-out then cancel.
  if (self_update_check_pending_ && !self_update_->Busy()) {
    self_update_check_pending_ = false;
    self_update_->Check(true);
  }
  // The Rockstar Games pack (feature publisher-pack-download) is looked for once, after the startup update check and
  // before the kit check, which waits for the worker: it needs no kit, so a first run gets it too. It downloads with
  // no offer when it isn't in place.
  if (!pack_check_asked_ && !self_update_->Busy()) {
    pack_check_asked_ = true;
    pack_check_pending_ = false;  // this one answers it
    self_update_->CheckPack();
  }
  // Try again in Settings waits for the worker too: a busy worker would drop it.
  if (pack_check_pending_ && !self_update_->Busy()) {
    pack_check_pending_ = false;
    self_update_->CheckPack();
  }
  // The runtime started without a usable kit (a first run), or with another kit than the one this
  // version was made for: the running version's kit is looked for once, after the startup update
  // check, before sign-in.
  if (!kit_check_asked_ && runtime_ && !self_update_->Busy()) {
    const auto runtime = runtime_->Shared();
    const bool other_kit = runtime->kit && runtime->kit->manifest_sha256 != runtime->kit->expected_manifest_sha256;
    if (runtime->status == RuntimeHostStatus::kReady && (!runtime->kit_available || other_kit)) {
      kit_check_asked_ = true;
      self_update_->CheckKit();
    }
  }
  const auto snapshot = self_update_->Snapshot();
  // Once for each kit install that finished, a reinstall later in the same run included.
  if (snapshot.kit_installs != kit_installs_reloaded_ && runtime_) {
    kit_installs_reloaded_ = snapshot.kit_installs;
    runtime_->ReloadKit();
  }
  // A pack put in place: the runtime looks for it again (as after an upload while Playden runs), also when another
  // publisher's pack failed after it.
  if (snapshot.packs_installed != packs_refreshed_ && runtime_) {
    runtime_->RefreshPublishers();
    packs_refreshed_ = snapshot.packs_installed;
  }
  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
  const bool kit_downloading = snapshot.kit.phase == update::KitInstallPhase::kDownloading;
  const bool pack_downloading = snapshot.pack.phase == update::PackInstallPhase::kDownloading;
  const bool downloading = snapshot.phase == update::UpdatePhase::kDownloading || kit_downloading || pack_downloading;
  // One download at a time runs on the worker.
  const std::string rate_part = kit_downloading ? std::string("kit-only") : pack_downloading ? std::string("pack") : snapshot.part;
  const std::uint64_t rate_done = kit_downloading ? snapshot.kit.done : pack_downloading ? snapshot.pack.done : snapshot.done;
  const std::uint64_t rate_total = kit_downloading ? snapshot.kit.total : pack_downloading ? snapshot.pack.total : snapshot.total;
  if (downloading) {
    if (self_update_rate_part_ != rate_part) {
      self_update_rate_.Reset();
      self_update_rate_part_ = rate_part;
    }
    self_update_rate_.Record(rate_done, now);
  } else if (!self_update_rate_part_.empty()) {
    self_update_rate_.Reset();
    self_update_rate_part_.clear();
  }
  if (snapshot.revision == self_update_revision_ && !downloading) {
    model_.UpdateSelfUpdate(model_.state().self_update);  // lets a waiting prompt show
    return;
  }
  self_update_revision_ = snapshot.revision;
  LiveSelfUpdate live;
  live.phase = update::UpdatePhaseName(snapshot.phase);
  live.current = snapshot.current.ToString();
  live.commit = update::BuildCommit() + (update::BuildHasLocalChanges() && !update::BuildCommit().empty() ? " · local changes" : "");
  live.available = snapshot.available.ToString();
  live.notes = snapshot.notes;
  live.part = snapshot.part;
  live.done = snapshot.done;
  live.total = snapshot.total;
  if (downloading) {
    const auto estimate = self_update_rate_.Estimate(now, rate_done, rate_total);
    live.bytes_per_second = estimate.bytes_per_second;
    live.eta_seconds = estimate.eta_seconds;
  }
  live.download_bytes = snapshot.download_bytes;
  live.kit_needed = snapshot.kit_needed;
  live.user_check = snapshot.user_check;
  live.error = snapshot.error;
  live.previous = snapshot.previous;
  live.notes_url = snapshot.notes_url;
  live.current_notes = snapshot.current_notes;
  live.current_notes_url = snapshot.current_notes_url;
  live.whats_new = snapshot.whats_new;
  live.quiet = snapshot.quiet;
  live.finished_message = snapshot.finished_message;
  live.finished_failed = snapshot.finished_failed;
  live.kit_phase = update::KitInstallPhaseName(snapshot.kit.phase);
  live.kit_replaces = snapshot.kit.replaces;
  live.kit_reinstall = snapshot.kit.reinstall;
  live.kit_reinstalls_done = snapshot.kit_reinstalls_done;
  live.kit_download_bytes = snapshot.kit.download_bytes;
  live.kit_done = snapshot.kit.done;
  live.kit_total = snapshot.kit.total;
  live.kit_error = snapshot.kit.error;
  live.pack_phase = update::PackInstallPhaseName(snapshot.pack.phase);
  live.pack_name = snapshot.pack.name;
  live.pack_done = snapshot.pack.done;
  live.pack_total = snapshot.pack.total;
  live.pack_error = snapshot.pack.error;
  model_.UpdateSelfUpdate(live);
}

}
