// simulation.hpp - Renderer-neutral deterministic Playden UI simulation.
// Copyright (c) 2026 Playden contributors
// SPDX-License-Identifier: MIT
#pragma once

#include "app/preferences.h"
#include "community/api_client.h"
#include "community/share_decision.h"
#include "community/vote_state.h"
#include "library/organization.h"
#include "library/update_check.h"
#include "library/play_history.h"
#include "library/model.h"
#include "homebrew/layout_editor.hpp"
#include "runtime/controller_layout.h"
#include "runtime/game_settings.h"
#include "steam/backend/content_language.h"
#include "runtime/kit_version.h"
#include "runtime/my_presets.h"
#include "runtime/my_templates.h"
#include "runtime/online_session.h"
#include "runtime/package_installer.h"
#include "runtime/recipe_choice.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <string>
#include <vector>

namespace playden::homebrew {

using GameId = playden::GameId;

enum class Route { Startup, SignIn, Home, Library, Downloads, Settings, Details, Session, Saves, SaveDetails, ManageGames, Friends, PublisherSignIn, Trophies };
// The tab bar's routes, left to right: Home, Library, Queue, Saves, then Friends with online-steam
// (runtime::OnlineSteamEnabled), then Settings.
std::vector<Route> TabRoutes();
// A tab's place in TabRoutes; 0 (Home) for a route that is not a tab.
int TabIndex(Route route);
// Manage installed games: one tab per batch action. Each has its own list and selection.
enum class ManageTab { Updates, Runtimes, Move, Uninstall };
enum class ModelMode { Simulation, Live };
// UsePassword/UseQr switch the sign-in screen's method; BeginPassword and SubmitCode carry the form's
// secrets, which the controller takes with TakeSignInCredentials and TakeGuardCode.
enum class ServiceAction { BeginQr, CancelQr, SignOut, SwitchAccount, RefreshLibrary, Reauthenticate,
                           UsePassword, UseQr, BeginPassword, SubmitCode, StaySignedIn };
// A service action for one store's account. The sign-in actions (QR, password, Steam Guard code) are Steam's.
struct ServiceRequest {
    ServiceAction action = ServiceAction::BeginQr;
    Store store = Store::kSteam;
};
inline bool operator==(const ServiceRequest& request, ServiceAction action) { return request.action == action; }
inline bool operator!=(const ServiceRequest& request, ServiceAction action) { return request.action != action; }
enum class AuthState { SignedOut, Restoring, Waiting, Expired, Failed, Cancelled, Syncing, SigningOut, SignedIn, Offline };
enum class DownloadServerRequest { List, Test, CancelTest };
// The controller projects the download-server service here; no credentials or Steam backend types enter the UI.
struct DownloadServerOption {
    std::string id;
    std::string name;
    bool plain_http = false;
};
struct DownloadServerResult {
    std::string id;
    double mb_per_s = 0;
    bool failed = false;
};
struct LiveDownloadServers {
    std::string phase = "idle";  // idle, listing, listed, list-failed, testing, tested, test-failed
    std::vector<DownloadServerOption> servers;
    std::vector<DownloadServerResult> rates;
    std::size_t testing_index = 0;
    bool needs_sign_in = false;
    bool needs_installed_game = false;
    std::string preferred_name;  // the stored choice's display name, even when absent from this list
    std::string message;  // user-facing explanation, supplied by the controller
};
// Web access as the controller reports it (web::Service): the page's address for the QR, or why it isn't open.
struct LiveWebAccess {
    std::string state = "off";  // off, starting, on, failed
    std::string url;            // on: http://<address>:<port>/, empty when the address is unknown
    std::uint16_t port = 0;
    std::string error;          // failed: why
    std::string pairing_code;   // a browser asked to pair: the code to show now; empty when none
    std::size_t paired_browsers = 0;  // browsers paired now, remembered or not (also while web access is off)
    bool operator==(const LiveWebAccess&) const = default;
};
enum class JobState { Queued, Downloading, Pausing, Paused, Verifying, Downloaded, Failed, Cancelled, Interrupted };
enum class JobStage { Download, Verify, Install, Uninstall };
enum class SessionState { Idle, Preparing, Launching, Running, Stopping, Failed, Crashed };
enum class RuntimeState { Unavailable, Checking, Ready, Failed };
enum class LogState { Loading, Ready, Failed };
// Update: an installed game's update (or DLC bought since), from its details page. Move: an installed game to
// another drive (volume_id). ChangeDlc: an installed game's DLC from Manage DLC, as an update with excluded_dlc.
// ChangeWorkshop: an installed Steam game's Workshop items (#856), with workshop_off.
// RestoreDrmPrograms: an installed Steam CEG game's programs downloaded again, as an update (InstallOptions::
// restore_drm_programs), from Maintenance or the dialog after a start that quit at once.
// A Steam CEG game that quit within this many seconds of getting going (its title's session report) is offered its
// program again. A stopped CEG check quits about 8 seconds in; a player who quits that soon is asked too. DeathSpank quit
// from its menu right after it appeared ran 28 seconds, so the limit stays well under that.
inline constexpr double kDrmQuickExitSeconds = 15;
enum class InstallRequestKind { Install, Pause, Resume, DownloadNow, MoveUp, MoveDown, Cancel, Uninstall, SetDefaultVolume,
                                DismissCompleted, ClearCompleted, Update, Move, ChangeDlc, ChangeWorkshop,
                                RestoreDrmPrograms, ChangeLanguage };
struct InstallRequest {
    InstallRequestKind kind = InstallRequestKind::Install;
    GameId game_id;
    std::string volume_id;  // SetDefaultVolume, Move: the drive; Install: this install's drive (empty: the default)
    bool delete_saves = false;  // Uninstall only: also delete the game's kept saves and settings
    // Install: the content language chosen in the install sheet for this install (empty: the Settings
    // download language), and the branch (empty: public). ChangeLanguage: the language an Epic or EA game changes to.
    std::string language;
    std::string branch;
    // Install: the install-size estimate of the chosen version (the game's when Steam gives none for it),
    // which the install service reserves on the drive; empty: unknown. ChangeDlc: what the DLC turned on install.
    // Update: the measured update's changed files (GameUpdate::staged_bytes), reserved on the game's drive.
    std::optional<std::uint64_t> install_bytes;
    // Install: the DLC turned off in the install sheet, sorted. ChangeDlc: every DLC the game is to leave out, sorted.
    std::vector<GameId> excluded_dlc;
    // ChangeWorkshop: every Workshop item the player turned off, sorted (the whole choice, saved beside the items).
    std::vector<std::uint64_t> workshop_off;
    // ChangeWorkshop in Online: Steam installs every subscription, so every item is on for the job and the choice
    // saved for Offline emulation stays as it is (workshop_off is not sent).
    bool workshop_all = false;
};
// Game maintenance the details page offers (simulated in fixture mode). RepairPublisher takes a
// publisher's files out of the game folder and places them again (publisher games only).
enum class MaintenanceKind { ApplySettings, ClearShaderCache, Repair, BackupSaves, RecreateBottle, UpdateRuntime, RegisterAgain, RepairPublisher };
// Whether a game's PS5 title runs now, as the console last answered.
enum class TitleActivity { Unknown, Stopped, Running };
// Live install state projected from the real install service.
// The stored download server choice that races the servers when a download starts.
inline constexpr const char* kFastestDownloadServer = "fastest";
// "Fastly · 18.2 MB/s · ~3 min left": the server's name comes first when there is a rate.
std::string FormatDownloadRate(std::optional<std::uint64_t> bytes_per_second, std::optional<int> eta_seconds,
                               const std::string& server_name = {});
// The jobs the install service's Queue holds at once (installs::InstallService::kMaxJobs).
inline constexpr std::size_t kQueueJobLimit = 64;
struct LiveInstallJob {
    GameId game_id;
    JobState state = JobState::Queued;
    std::uint64_t done_bytes = 0;
    std::uint64_t total_bytes = 0;
    std::string failure;
    std::string volume_id;
    std::optional<std::uint64_t> bytes_per_second;
    std::optional<int> eta_seconds;
    std::uint64_t held_bytes = 0;  // installed bytes already on the drive
    bool checking_licenses = false;  // a slow Steam license check before the download starts
    std::string server_name;  // while downloading: the download server's display name
    bool update = false;          // an installed game's update, not an install
    bool locked = false;          // the update is putting its files in place: the game can't be played
    bool checking_files = false;  // while running: the update hashes the installed files
    bool applying = false;        // while running: the update puts its files in place
    // A move to another drive (volume_id) from from_volume_id; while running, what it is doing. locked: its
    // title may already use the copy, or it is deleting the old folder, so it can't be paused or canceled.
    bool move = false;
    std::string from_volume_id;
    enum class MoveStep { Copying, Verifying, Switching, DeletingOld } move_step = MoveStep::Copying;
    // While the move checks its copy: the files checked so far, of how many (0 of 0: no count).
    std::uint64_t checked_files = 0;
    std::uint64_t check_files = 0;
    std::optional<std::uint64_t> estimated_bytes;  // what the job was asked with, DLC choice included
    bool dlc_change = false;  // an update that changes the game's DLC (Manage DLC)
    bool workshop_change = false;  // an update of the game's Workshop items only, not of the game
    bool program_restore = false;  // an update that downloads the game's Steam DRM programs again
    // checking_files: the installed bytes checked so far, of how many (0 of 0: not known).
    std::uint64_t checked_bytes = 0;
    std::uint64_t check_bytes = 0;
};
struct LiveInstalledGame {
    GameId game_id;
    std::uint64_t install_bytes = 0;
    std::string volume_id;
    bool available = true;  // false while the game's drive is absent
    std::int64_t finished_at = 0;  // when it was installed (Unix seconds; a move keeps it), 0 unknown
    // From its install record (dlc_known): the DLC whose depots it holds, and the DLC the player turned off.
    bool dlc_known = false;
    std::vector<GameId> installed_dlc;
    std::vector<GameId> excluded_dlc;
    // An Epic game installed in one language's files (#1484): that language, as Steam names it; empty otherwise.
    std::string language;
};
// Workshop items (#856): what a sync does to one item with it on and with it off (steam::WorkshopAction).
enum class WorkshopItemAction { Download, Update, Keep, Remove, SkipLegacy, SkipHandPlaced, SkipOff };
struct LiveWorkshopItem {
    std::uint64_t id = 0;
    std::string title;
    std::uint64_t file_size = 0;
    bool subscribed = true;  // false: Playden holds it, the player unsubscribed
    bool on = true;          // the saved choice
    WorkshopItemAction on_action = WorkshopItemAction::Keep;
    WorkshopItemAction off_action = WorkshopItemAction::SkipOff;
    std::uint64_t on_bytes = 0;   // what that action downloads (Download, Update) or frees (Remove)
    std::uint64_t off_bytes = 0;
};
// One game's Workshop items as the listing worker read them, or why it couldn't (a sentence for the player).
struct LiveWorkshopItems {
    GameId game_id;
    std::string error;
    std::vector<LiveWorkshopItem> items;   // subscriptions in Steam's order, then items held but unsubscribed
    std::vector<std::uint64_t> saved_off;  // the saved choice, sorted
    bool truncated = false;
};
// A recent finished download, listed in Downloads after the queue.
struct LiveCompletedDownload {
    GameId game_id;
    std::uint64_t install_bytes = 0;
    std::string volume_id;
    std::int64_t finished_at = 0;  // Unix seconds
    std::uint64_t update_bytes = 0;  // an update: what it downloaded; 0 for an install
    bool update = false;  // an update, also one that downloaded nothing (a DLC removed)
};
// A drive the real install service can use. Space is absent when the platform cannot report it.
struct LiveVolume {
    std::string id;
    std::string label;
    bool available = true;   // the drive is attached
    std::optional<std::uint64_t> total_bytes;
    std::optional<std::uint64_t> free_bytes;
    bool writable = true;    // Playden can make its games folder there
};
// The runtime kit in use, for Settings › System › About. Every field is empty when no kit is usable.
struct LiveKitInfo {
    std::string kit_id;
    std::string manifest_sha256;
    std::string expected_manifest_sha256;  // the kit this build was tested with
    std::string prospero_win_revision;     // what the kit's PS5 titles were built from
    bool source_dirty = false;             // built from uncommitted changes
    std::string unavailable_reason;        // why no kit is in use
    std::string version;                   // "0.13", from its runtime's artifact name; empty for older kits
    std::string steam_client;              // Valve's Steam client version installed for Online games; empty when none
};
// Live: Playden's own update (update/update_service.h), projected for Settings, Downloads and prompts.
struct LiveSelfUpdate {
    std::string phase = "idle";  // idle, checking, up-to-date, available, downloading, unpacking, staged, failed
    std::string current;         // "0.2.0"
    std::string commit;          // the commit this build was made from, when known
    std::string available;       // the newer version, when known
    std::string notes;
    std::string part;            // "kit" or "app" while downloading or unpacking
    std::uint64_t done = 0;
    std::uint64_t total = 0;
    std::optional<std::uint64_t> bytes_per_second;
    std::optional<int> eta_seconds;
    std::uint64_t download_bytes = 0;
    bool kit_needed = false;
    bool user_check = false;     // the last check was asked for in Settings
    std::string error;
    std::string previous;        // the version "go back" restores; empty when none is kept
    std::string notes_url;       // the available release's page
    std::string current_notes;   // the running version's release notes, when Playden updated to it
    std::string current_notes_url;
    bool whats_new = false;      // the previous run updated Playden: show its release notes once
    bool quiet = false;          // the available version is one the player went back from: no dialog
    std::string finished_message;  // the previous run's update result, shown once
    bool finished_failed = false;
    // The kit-only install (first run, or a kit that isn't this version's): idle, checking, not-needed,
    // unavailable, available, downloading, unpacking, installed, failed.
    std::string kit_phase = "idle";
    bool kit_reinstall = false;  // the kit phases report Reinstall runtime kit, not a missing kit
    std::uint64_t kit_reinstalls_done = 0;  // Reinstall runtime kit runs that ended: each outcome is told once
    bool kit_replaces = false;   // another kit is installed: this one replaces it
    std::uint64_t kit_download_bytes = 0;
    std::uint64_t kit_done = 0;
    std::uint64_t kit_total = 0;
    std::string kit_error;
    // The publisher packs' download (feature publisher-pack-download; never offered, it just runs), one pack after
    // another: idle (feature off, or not looked for yet), not-needed, downloading, installing, installed, failed.
    std::string pack_phase = "idle";
    std::string pack_name;  // the pack it is about, such as the Ubisoft Connect pack; empty: a publisher pack
    std::uint64_t pack_done = 0;
    std::uint64_t pack_total = 0;
    std::string pack_error;
};
// Live: publisher accounts (Rockstar Games) for games that start through their publisher, projected
// from the runtime host. The credential itself never reaches the UI.
enum class PublisherAccountState { SignedOut, SignedIn, Expired };
struct LivePublisher {
    std::string slug;        // "rockstar": its row and action keys
    std::string name;        // "Rockstar Games"
    std::string short_name;  // "Rockstar": "Repair Rockstar files"
    PublisherAccountState account = PublisherAccountState::SignedOut;
    std::string display;           // the account's name, when signed in or expired
    std::int64_t obtained_at = 0;  // Unix time of the sign-in
    // Settings lists it: the publisher pack can start its games, a prepared game is its, or an
    // account is kept on the console.
    bool shown = false;
    // Its games start beside the publisher's launcher, which Steam features = Online leaves out.
    bool launcher = false;
    // Its sign-in page asks the player to copy what the publisher shows and paste it (the TV says so).
    bool paste_signin = false;
    // Its games need an account with the publisher; false: they start without one (Ubisoft Connect, offline).
    bool needs_account = true;
    bool pack_ready = false;  // its pack is loaded: LivePublishers::untested is known
    bool pack_checked = false;  // the runtime looked for the pack
    std::string pack_message;   // why the pack can't be used, once checked
    bool operator==(const LivePublisher&) const = default;
};
// The phone sign-in screen, from its one-time page (runtime/phone_relay.h).
// GettingPack: the publisher's pack, which has the page, is still being downloaded or loaded.
enum class PublisherSignInState { Idle, Starting, GettingPack, Waiting, Connected, Checking, SignedIn, Refused, Expired, NoNetwork, Failed };
struct LivePublisherSignIn {
    std::string slug;
    PublisherSignInState state = PublisherSignInState::Idle;
    std::string address;          // the page, shown as a QR code and typed from the screen
    std::int64_t expires_at = 0;  // Unix time the code stops working
    std::string display;          // SignedIn: the account's name
    std::string message;          // Refused and Failed: why; GettingPack: what Playden is doing
    bool operator==(const LivePublisherSignIn&) const = default;
};
struct LivePublishers {
    std::vector<LivePublisher> publishers;
    std::map<GameId, std::string> games;  // prepared games that start through their publisher: its slug
    std::set<GameId> listed;              // of those, the ones the publisher pack lists (Play may start them)
    std::set<GameId> untested;            // of those, the ones the publisher pack marks as not tested yet
    std::set<GameId> choice;              // Steam games with Ubisoft Connect's loader: Game settings shows its row
    std::set<GameId> ea_choice;           // EA games (any store): Game settings shows the EA app row
    LivePublisherSignIn sign_in;
    bool operator==(const LivePublishers&) const = default;
};
// What the player asked of a publisher account: open the sign-in page, close it, or sign out.
enum class PublisherRequestKind { SignIn, Cancel, SignOut };
struct PublisherRequest {
    PublisherRequestKind kind = PublisherRequestKind::SignIn;
    std::string slug;
    bool operator==(const PublisherRequest&) const = default;
};
// Live: what Game settings needs to choose a game's program, projected from the runtime host.
// A program a Steam launch option names, as a path in the game folder.
struct LaunchProgram {
    std::string path;
    bool helper = false;  // an installer or tool (the import rules)
};

struct LiveGameSetup {
    std::vector<playden::runtime::GameProgram> programs;  // the game folder's Windows programs
    bool scanned = false;
    // A game Playden could not prepare: the recipe the sheet starts from, whether a choice in
    // Game settings can get past the refusal, and the refusal itself.
    std::optional<playden::runtime::GameRecipe> draft;
    bool refusal_soft = false;
    std::string refusal;
    // Steam's options are all for other branches and more than one program is in the folder:
    // setting up waits for the player's choice (the Play row and a sheet ask).
    std::vector<LaunchProgram> steam_choices;
};
// Live per-game runtime (private bottle and PS5 title) state, projected from the runtime host.
struct LiveRuntimeGame {
    GameId game_id;
    std::string status;   // short value, e.g. "Not prepared", "Preparing", "Ready"
    std::string detail;   // why, or what happens next
    bool can_prepare = false;
    bool ready = false;
    // Play: whether it can start now, and the current or last launch.
    bool can_play = false;
    std::string play_status;  // e.g. "Starting…", "Playing"; empty when idle
    std::string play_detail;  // the last launch's outcome or refusal
    // A refused Play's reason when Playden's own check wrote it for the player (play_detail is then
    // "Could not start: " and this); empty when the reason is technical and stays in the logs.
    std::string play_refusal;
    // Uninstall removes the game's PS5 title first; has_title says there is one.
    bool has_title = false;
    std::string uninstall_status;  // e.g. "Syncing saves…", "Removing PS5 title…"; empty when idle
    // How far the current copy or deletion is (0–1); absent when it cannot be measured.
    std::optional<float> progress;
    std::string play_work;  // Play's own work before the launch, for Setup ("Installing PhysX…")
    std::optional<std::string> physx_needed;  // the PhysX engine the bottle lacks: its version, empty when unknown
    // Prepared and waiting for the PS5 to register its title, which it does once Playden
    // quits: the game is ready to play from Home, and Play quits there.
    bool awaiting_registration = false;
    // While it waits: Playden is about to ask the PS5 whether it is on Home already (at startup, or once ShadowMountPlus
    // lists it). Play says Checking until the answer, instead of Finish setup.
    bool registration_check = false;
    // The title runs the installed kit's runtime (false while a Ready title waits for Update): settings only the
    // newer runtime takes, such as 120 Hz output, can be chosen before but apply only then.
    bool runtime_current = true;
    // While it waits: the kit its title was made with, when known. What that kit already had applies now.
    std::optional<runtime::KitVersion> title_kit_version;
    // Its setup stopped before Ready and left a PS5 title or bottle made with an earlier kit: Try again
    // can't finish it, Recreate bottle does (RuntimeInstallView::setup_other_kit).
    bool setup_other_kit = false;
    // Its PS5 title was deleted outside Playden (RuntimeInstallView::title_missing): Recreate bottle makes it again.
    bool title_missing = false;
    bool needs_recreate() const { return setup_other_kit || title_missing; }
    // A move stopped part way: "Needs repair", but only Play finishes it.
    bool moving = false;
    // Has a prepared title (Ready, perhaps with an update or repair to make): its Game
    // settings and maintenance apply to it.
    bool prepared = false;
    // The settings revision its PS5 title publishes and the launch entry it was made for.
    std::uint64_t settings_revision = 0;
    std::string launch_entry_id;
    TitleActivity activity = TitleActivity::Unknown;
    // The newest maintenance request and its outcome.
    std::optional<MaintenanceKind> maintenance;
    bool maintenance_running = false;
    bool maintenance_ok = false;
    std::string maintenance_message;
    // Save backups kept for the game and when the newest was made (Unix time).
    std::size_t save_backups = 0;
    std::int64_t latest_save_backup = 0;
    std::string failure_code;  // Recorded preparation failure; detail remains available in diagnostics.
    // Its setup waits for another game's to finish: Playden sets up one game at a time.
    bool queued = false;
    // Another store's game that uses Steamworks: the Steam app ID it was set up with, and whether that
    // came from the game's own steam_appid.txt (which wins over the one in Game settings).
    std::uint32_t steam_app_id = 0;
    bool steam_app_from_game_file = false;
    // The artwork source of the icon inside the program its title starts (homebrew/program_icon.hpp), shown
    // where the game has no cover art; empty before it is prepared.
    std::string program_icon;
    // Community recipes: the recipe its title plays under (RuntimeInstallView::recipe_id and
    // recipe_version, a community recipe's first 32 hex of its revision), why the wanted community
    // recipe was not used at the last preparation (RuntimeSnapshot::recipe_fallbacks), and a switch
    // that did not finish ("The switch didn't finish: …", RuntimeSnapshot::recipe_switch_failures).
    std::string recipe_id;
    std::string recipe_version;
    std::string recipe_fallback;
    std::string recipe_switch_failure;
};
// Live: a community recipe the chooser offers for a game (community::RecipeSummary, projected).
struct CommunityRecipeOffer {
    std::string id;  // community-<store>-<key>-<slug>
    std::string title, status, author;
    std::vector<std::string> contributors;
    std::string tested_kit, min_kit, tested_firmware, tested_date, notes;
    std::string revision;            // sha256 of the file (64 hex)
    std::vector<std::string> flags;  // what changes how the game starts (runtime::CommunityRecipeFlags)
    bool has_votes = false;          // the API had votes for this revision
    std::uint32_t votes_up = 0, votes_down = 0;
    bool verified = false;           // marked Verified, or shared by a trusted account (summary.json)
    bool author_account = false;     // the author is a Playden account, not only a typed name
    bool author_trusted = false;     // that account is trusted: a star by the name (summary.json author_trusted)
    bool operator==(const CommunityRecipeOffer&) const = default;
};
// What the chooser and Game settings call a recipe: its title, or for one shared without a title "Recipe from
// <author>", and "Recipe from the community" when it has no author either. The title itself stays empty.
inline std::string CommunityRecipeLabel(const std::string& title, const std::string& author) {
    if (!title.empty()) return title;
    return author.empty() ? std::string("Recipe from the community") : "Recipe from " + author;
}
inline std::string CommunityRecipeLabel(const CommunityRecipeOffer& offer) { return CommunityRecipeLabel(offer.title, offer.author); }

// Live: the community recipes Playden has (community::RecipeSnapshot, projected), by the game they are for. A library
// game gets those of its GameRef (Simulation::community_ref: a Steam game's app ID, an imported game's Steam app ID).
// Search by name (the chooser's "Search recipes by game name…") finds any game here that has recipes, by its name.
// A game of the community's compatibility list: how it is listed ("works", "partial", "broken" or "refused"), how
// many players confirmed a game listed as Works, and the list's notes for it (empty: none). retest: a fix shipped and
// the list wants the game tried again, in the Playden release fixed_in (empty: not said).
struct CommunityListing {
    std::string status;
    std::uint32_t reports = 0;
    std::string notes;
    bool retest = false;
    std::string fixed_in;
    bool operator==(const CommunityListing&) const = default;
};
struct CommunityCatalog {
    std::map<GameRef, std::vector<CommunityRecipeOffer>> games;
    // The compatibility list. Nothing: Playden doesn't have it (yet), which isn't "this game is not listed".
    std::optional<std::map<GameRef, CommunityListing>> compat;
    std::map<GameRef, std::string> names;  // each game's name as the release's index has it
    std::string release_tag;      // empty: no copy yet
    std::int64_t fetched_at = 0;  // the copy's last successful refresh (Unix seconds)
    std::int64_t votes_generated_at = 0;  // when the API made the vote totals (Unix seconds); 0 unknown
    bool refreshing = false;
    std::string last_error;       // the last refresh's failure; empty after a success
    bool operator==(const CommunityCatalog&) const = default;
};
// A game the chooser's search found (Simulation::SearchRecipeGames): one with community recipes whose name matches.
struct RecipeSearchResult {
    GameRef game;
    std::string name;
    std::size_t recipes = 0;
    bool operator==(const RecipeSearchResult&) const = default;
};
// "Steam", "Epic", "GOG" or "Imported", for a recipe's store.
std::string RecipeStoreLabel(std::string_view store);
// Sharing recipes and voting (community recipes, plan Phases 5 and 6). The model hands these to the
// sharing worker (homebrew/sharing_service.hpp) and gets its answers back; it never holds the
// console's sharing ID (the install secret), which only that worker reads and sends.
enum class SharingRequestKind { Submit, Status, Vote, MarkAsked, ResetSharingId, Report, FeedbackSeen, AccountStart, AccountPoll,
                                AccountCheck, AccountUnlink };
struct SharingRequest {
    SharingRequestKind kind = SharingRequestKind::Submit;
    std::uint64_t ticket = 0;   // matches the result to the request
    GameId game_id;             // Submit, Vote
    // Submit: the whole request. An empty idempotency_key asks the worker for a new one (one per share
    // attempt); Try again sends back the key the failed attempt used.
    playden::community::SubmissionRequest submission;
    std::string submission_id;  // Status
    // Vote: the whole request; MarkAsked: recipe_id and revision only.
    playden::community::VoteRequest vote;
    // Report: the whole request (the worker adds the versions and, when asked, the redacted logs of
    // the game's title found by logs_app or logs_name). An empty idempotency_key asks for a new one.
    playden::community::ReportRequest report;
    bool attach_logs = false;
    std::uint32_t logs_app = 0;
    std::string logs_name;
    // FeedbackSeen: a feedback prompt was shown (or a report sent: answered) for the game's settings.
    std::string feedback_game, feedback_kit, feedback_settings;
    bool feedback_answered = false;
    // FeedbackSeen: "Did the fix work?" was asked about feedback_game by this Playden version (no settings or kit).
    std::string retest_playden;
    bool use_account = false;  // Submit, Report: send the linked account (the player shares as it)
};
struct SharingResult {
    SharingRequestKind kind = SharingRequestKind::Submit;
    std::uint64_t ticket = 0;
    GameId game_id;
    playden::community::SubmissionResult submission;  // Submit
    std::string idempotency_key;                      // Submit, Report: the key the attempt used
    playden::community::SubmissionStatus status;      // Status (its id is the submission asked about)
    playden::community::VoteResult vote;              // Vote
    playden::community::ReportResult report;          // Report
    // Account*: what the link is now. state: none, started (user_code and verification_uri to show), pending, slow,
    // linked (name, trusted), expired, denied or error. The token never leaves the worker.
    struct AccountAnswer {
        std::string state;
        std::string user_code, verification_uri;
        std::int64_t interval = 5, expires_in = 900;
        std::string name;
        bool trusted = false;
        std::string error;
    } account;
    bool account_unlinked = false;  // Submit, Report: the API said the account link ended (the token is forgotten)
    bool ok = false;                                  // ResetSharingId
    std::string error;                                // ResetSharingId: why it failed
};
// A shared recipe's pull request as GET /v1/submissions/<id> last answered.
struct SubmissionView {
    std::string state;       // provisioning, in-review, published, closed, duplicate; empty: not known yet
    std::string recipe_id;
    std::string pr_url;
    std::int64_t checked_at = 0;  // wall clock of the last answer (or request), 0 never
    bool checking = false;
    std::string error;       // the last check's failure, short
    bool operator==(const SubmissionView&) const = default;
};
// A preparation that ended Ready, listed in Queue after the waiting games.
struct LiveCompletedPreparation {
    GameId game_id;
    std::int64_t finished_at = 0;  // Unix seconds
    bool operator==(const LiveCompletedPreparation&) const = default;
};
// An uninstall that runs or waits its turn, listed in Queue's Preparation section.
struct LiveUninstall {
    GameId game_id;
    std::string step;  // what it does now, e.g. "Removing PS5 title…"; empty while it waits its turn
    bool operator==(const LiveUninstall&) const = default;
};
// An uninstall that ended this session: uninstalled, or stopped with the reason.
struct EndedUninstall {
    GameId game_id;
    std::string title;  // kept: an imported game leaves the library once it is uninstalled
    std::string stopped;  // why it stopped; empty once uninstalled
    std::int64_t finished_at = 0;  // Unix seconds, 0 unknown
    bool operator==(const EndedUninstall&) const = default;
};
// Live: the runtime's preparation queue, for Queue's Preparation section.
struct PreparationQueue {
    std::optional<GameId> active;  // being prepared now
    std::vector<GameId> waiting;   // in the order they start
    std::vector<LiveCompletedPreparation> completed;  // newest first
    // Why the latest preparation of a game that is neither prepared nor waiting was refused.
    std::map<GameId, std::string> refused;
    std::vector<LiveUninstall> uninstalls;  // in the order they were asked for
    bool operator==(const PreparationQueue&) const = default;
};
// Saves and settings kept from an uninstalled game (its private bottle).
struct LiveKeptBottle {
    GameId game_id;
    std::string name;
    std::int64_t kept_at = 0;
    std::uint64_t bytes = 0;
    bool operator==(const LiveKeptBottle&) const = default;
};
// A PS5 title folder no install record owns; only its title is removed.
struct LiveLeftoverTitle {
    std::string title_id;
    std::string name;
    std::uint64_t bytes = 0;
    bool operator==(const LiveLeftoverTitle&) const = default;
};
struct LiveLeftoverDelete {
    std::string title_id;
    std::string name;
    std::string step;  // empty while queued
    std::string failure;
    bool operator==(const LiveLeftoverDelete&) const = default;
};
// A kept game data deletion the player confirmed: waiting its turn (no step), running, or stopped with a failure.
struct LiveKeptDelete {
    GameId game_id;
    std::string step;  // empty while queued
    std::string failure;
    bool operator==(const LiveKeptDelete&) const = default;
};
// A game that plays in place from a folder Playden doesn't manage (an imported game on a drive):
// never in Installed games, its files never deleted.
struct LiveExternalGame {
    GameId game_id;
    std::string volume_id;
    bool available = true;  // its drive and folder are there and the PS5 can play from them
    std::string reason;     // why a folder that is there can't be played from; empty otherwise
    bool operator==(const LiveExternalGame&) const = default;
};
// A folder in an import folder that could be added to the library (stores/local/library_source.h).
struct LiveImportProgram {
    std::string path;  // inside the game folder, '/' separators
    std::uint64_t bytes = 0;
    bool helper = false;  // an installer or tool, ranked last
    bool operator==(const LiveImportProgram&) const = default;
};
// Why a folder's program list may be incomplete (stores/local ScanGap), the most serious first.
enum class ImportScanGap { None, Failed, TooManyFiles, TooDeep, Unreadable };
struct LiveImportCandidate {
    std::string volume_id;
    std::string folder;  // relative to the volume's mount
    std::string path;    // console path
    std::string title;
    std::vector<LiveImportProgram> programs;  // ranked: the likely game first
    bool ascii_ok = false;  // can play in place
    ImportScanGap gap = ImportScanGap::None;
    std::uint64_t total_bytes = 0;  // what a copy takes; 0 until measured
    GameId imported;        // already in the library as this game; invalid when not
    bool operator==(const LiveImportCandidate&) const = default;
};
// Requests for the Local store: look for games, add a candidate (in place), remove an imported game.
// A game moved into Playden is prepared once it is there, as a finished copy is.
// CopyIntoPlayden: copy an imported game playing in place into Playden's own storage (volume_id:
// an install volume, empty for the default one). MoveIntoPlayden: rename a drop-folder game into
// Playden's games folder on the console storage (instant; its PS5 title, if any, follows).
enum class ImportRequestKind { LookForGames, Add, Remove, CopyIntoPlayden, MoveIntoPlayden };
struct ImportRequest {
    ImportRequestKind kind = ImportRequestKind::LookForGames;
    GameId game_id;          // Remove, CopyIntoPlayden, MoveIntoPlayden
    std::string volume_id;   // Add, CopyIntoPlayden
    std::string folder;      // Add: relative to the volume's mount
    std::string program;     // Add: relative to the folder
    bool prepare = false;    // Add: prepare the game once it is in the library (it plays in place)
};
// Live Steam Cloud save state for one game, projected from the cloud service.
// Waiting: transfers that need no choice wait for the player (an uninstalled game's saves, or
// saves deleted here that Cloud still has).
enum class CloudStatus { None, Checking, Syncing, Synced, UpToDate, Conflict, NeedsAccount, Unsupported, Failed, Waiting };
// What one Cloud saves choice does (download, upload, delete here, delete from Steam Cloud).
struct SavesChoice {
    std::size_t downloads = 0, uploads = 0, local_deletes = 0, remote_deletes = 0;
};
struct LiveCloudGame {
    GameId game_id;
    CloudStatus status = CloudStatus::None;
    std::string message;
    std::size_t local_files = 0;
    std::size_t remote_files = 0;
    std::uint64_t local_bytes = 0;
    std::uint64_t remote_bytes = 0;
    std::int64_t local_latest = 0;
    std::int64_t remote_latest = 0;
    bool first_sync = false;      // a conflict before any sync on this console: both sides already had saves
    bool first_overwrite = false; // a conflict because this console's first upload would replace Cloud saves
    // A conflict's files by reason since the last sync, and what each choice does; choices is false when not
    // known (a state an older Playden saved).
    std::size_t changed_both = 0, deleted_here = 0, deleted_in_cloud = 0;
    SavesChoice use_local, use_cloud;
    bool choices = false;
    std::int64_t last_sync = 0;   // Unix time saves were last in step
    bool queued = false;          // waiting in the running check or Sync all
    std::uint64_t moved_bytes = 0, total_bytes = 0;  // the transfer in progress
    std::size_t downloads = 0, uploads = 0;          // what the transfer moves
    bool after_play = false;      // the game may be running: its saves sync once it stops
    bool background = false;      // the result of a check the player did not start: no dialogs
};
// The words for a Cloud saves choice, shared by the Saves tab, its details page and the game page's dialog.
// "Downloads 1 save", "Uploads 2, deletes 1 from Cloud"; empty when nothing is known or nothing happens.
std::string SavesChoiceText(const SavesChoice& choice);
// The choice deletes saves on one side (its words are shown in red).
bool SavesChoiceDeletes(const SavesChoice& choice);
// Why a conflict needs a choice, in one or two sentences ("What's going on").
std::string SavesConflictNote(const LiveCloudGame& cloud);
inline constexpr const char* kSavesBackupNote = "Saves that get replaced or deleted are backed up first.";
// The Saves tab's check or Sync all, projected from the cloud service.
// A Steam friend, as the controller projects FriendsService's snapshot (no Steam backend types or credentials).
struct Friend {
    std::uint64_t steam_id = 0;
    std::string name;
    std::uint32_t persona_state = 0;  // EPersonaState: 0 offline, 1 online, 2 busy, 3 away, 4 snooze, ...
    std::uint32_t app_id = 0;         // the Steam game being played, 0 for none
    std::string game_name;            // a non-Steam game's name
    std::uint64_t lobby_id = 0;       // the lobby they are in, 0 for none
    std::string avatar_hash;          // 40 lowercase hex digits, or empty for none
    bool operator==(const Friend&) const = default;
};
enum class SavesJobKind { None, QuickCheck, SyncAll };
struct LiveTrophyEntry {
    int id = 0;                // 0 = Platinum, 1..N = Steam achievements
    char grade = 'B';          // 'P', 'G', 'S', 'B'
    bool hidden = false;
    bool unlocked = false;
    std::int64_t unlock_time = 0;
    double global_percent = -1.0;  // 0..100 Steam global rarity, <0 if unknown/platinum
    std::string api_name;
    std::string name;
    std::string detail;
    std::string icon_url;
    bool operator==(const LiveTrophyEntry&) const = default;
};

struct LiveSavesJob {
    SavesJobKind kind = SavesJobKind::None;
    std::size_t done = 0, total = 0;
    GameId current;
    bool stopping = false;
};
// RemoveLocal deletes a game's saves on this console (backed up first); RemoveLeftover deletes an
// uninstalled game's kept data with its sync state. QuickCheck, SyncAll and StopJob are the Saves
// tab's (game_id 0).
enum class CloudRequestKind { Sync, UseLocal, UseCloud, ConfirmAccount, RemoveLocal, RemoveLeftover, QuickCheck, SyncAll, StopJob };
struct CloudRequest {
    CloudRequestKind kind = CloudRequestKind::Sync;
    GameId game_id;
};
enum class Compatibility { Untested, Works, Playable, Broken };
enum class RowKind { Heading, Action, Toggle, Choice, Text, Game, Job, Volume, Profile, Status, Separator };

// The sign-in screen: the QR code, or the account name and password form and its Steam Guard steps.
enum class SignInStep { Qr, Password, Submitting, Approval, EmailCode, AuthenticatorCode };
struct SignInForm {
    SignInStep step = SignInStep::Qr;
    std::string account_name;
    std::string password;        // never saved, shown or snapshotted; cleared after submit, cancel or leaving
    std::string code;            // the Steam Guard code being typed
    std::string email_domain;    // where Steam sent the email code or approval
    bool code_allowed = false;   // Approval: a typed code works too
    bool code_is_email = false;  // the code Steam takes is the emailed one
    bool code_entry = false;     // Approval: the player chose to type a code
    bool code_rejected = false;  // the last code was wrong
    bool code_sent = false;      // waiting for Steam to check the code
    std::string error;           // why the last password sign-in failed
};
// A password as the screen shows it: one dot per character.
std::string mask_secret(std::string_view value);
struct SignInCredentials {
    std::string account_name;
    std::string password;
};

struct Account {
    std::string id;
    std::string display_name;
    std::string challenge_url;
    AuthState authentication = AuthState::SignedOut;
    std::int64_t challenge_expiry = 0;
    std::int64_t last_sync = 0;
    bool cache_available = false;
    std::string error;
    bool storage_full = false;  // Failed: the sign-in can't be saved until console storage has room
    std::string user_code;
    std::string verification_uri;
    bool corrective_action = false;
    bool code_expired = false;
};

struct AccountUpdate {
    AuthState authentication = AuthState::SignedOut;
    std::string id;
    std::string display_name;
    std::string challenge_url;
    std::string error;
    bool clear_library = false;
    // Waiting and Failed: the sign-in screen's step and its Steam Guard prompt.
    SignInStep sign_in = SignInStep::Qr;
    std::string email_domain;
    bool code_allowed = false;
    bool code_is_email = false;
    bool code_rejected = false;
    // Authenticated by a sign-in (not a restore): whether it used the password, remembered for next time.
    std::optional<bool> signed_in_with_password;
    bool storage_full = false;  // Failed: console storage is full
    // Failed or SignedOut: the saved sign-in could not be restored (Steam out of reach, storage busy or
    // full, the session revoked), not a sign-in the player started. With another store's games, Playden
    // stays on (or goes to) Home and a notification gives the error.
    bool restoring = false;
    // The store whose account this is. Another store's update changes only its own account and, as it signs in, the
    // screen it lands on: never the sign-in form or Steam's account and games.
    Store store = Store::kSteam;
    // Another store's SignedIn: it answered a sign-in the player started (not a restore), so a player without Steam
    // lands on the Library.
    bool from_sign_in = false;
    std::string user_code;
    std::string verification_uri;
    std::int64_t challenge_expiry = 0;
    bool corrective_action = false;
    bool code_expired = false;
};

struct LibraryUpdate {
    std::vector<playden::GameSummary> games;
    bool loading = false;
    std::string error;
    bool stale = false;
    bool cache_available = false;
    std::optional<std::int64_t> retrieved_at;
    Store source = Store::kSteam;  // the store whose games these are; other stores' games stay
};

struct PersistenceLoadToken {
    std::uint64_t id = 0;
    std::uint64_t baseline_revision = 0;
};

inline bool operator==(PersistenceLoadToken left, PersistenceLoadToken right) {
    return left.id == right.id && left.baseline_revision == right.baseline_revision;
}

// A version of a game (a Steam branch) an install can choose, from Steam app info.
struct GameVersion {
    std::string name;  // as Steam names the branch; "public" is the default
    std::string description;
    std::int64_t time_updated = 0;  // unix seconds; 0 = unknown
    std::uint64_t build_id = 0;
    std::optional<std::uint64_t> download_bytes;
    std::optional<std::uint64_t> install_bytes;
    // The same per content language ("german"), for an install in another language than Settings'.
    struct LanguageSize {
        std::string language;
        std::uint64_t download_bytes = 0;
        std::uint64_t install_bytes = 0;
    };
    std::vector<LanguageSize> languages;
};

struct InstallAssessment;  // storage_sim.hpp

// One install choice's size measured from its manifests: Steam's figures add up each depot, so depots holding the
// same files count them twice.
struct MeasuredInstallSize {
    std::uint64_t install_bytes = 0;
    std::uint64_t download_bytes = 0;
};

// A size check the install sheet asks for: a version (Steam branch), a content language, and the owned DLC turned off.
struct SizeCheckRequest {
    GameId id;
    std::string branch;
    std::string language;
    std::vector<GameId> excluded_dlc;
};

// A DLC with files that an install can leave out.
struct GameDlc {
    GameId id;  // the DLC's own ID in the game's store
    std::string name;  // empty: Steam doesn't describe it
    std::uint64_t download_bytes = 0;
    std::uint64_t install_bytes = 0;
    bool free = false;  // not owned yet: the install claims it
    // Where another version or language differs from the sizes above (public, the Settings language). No install
    // bytes: that choice doesn't have the DLC.
    struct OtherSize {
        std::string branch;
        std::string language;
        std::uint64_t download_bytes = 0;
        std::uint64_t install_bytes = 0;
        bool optional = false;
    };
    std::vector<OtherSize> other_sizes;
    bool optional = false;  // Steam doesn't download it by itself
};

// What the DLC choice does to an install's size. Off: owned DLC turned off, which Steam's figures for the game count.
// Free: free DLC left on, which they don't count, as the account doesn't own it yet.
struct InstallDlcSizes {
    std::uint64_t off_install_bytes = 0;
    std::uint64_t off_download_bytes = 0;
    std::uint64_t free_install_bytes = 0;
    std::uint64_t free_download_bytes = 0;
};

// An installed game's update, from Steam app info compared with its install record.
struct GameUpdate {
    bool newer = false;    // a newer version of the game's content
    bool new_dlc = false;  // DLC the account owns that the install doesn't hold
    // Measured from the manifests against the install's files (`sized`): what the update downloads, and the
    // changed files' bytes staged beside the game until they go in place.
    std::uint64_t download_bytes = 0;
    std::uint64_t staged_bytes = 0;
    std::uint64_t target = 0;  // the depots and manifests updated to (0 unknown): sizes hold for this one only
    bool sized = false;
    [[nodiscard]] bool available() const noexcept { return newer || new_dlc; }
    bool operator==(const GameUpdate&) const = default;
};

// One store's part of the update check: its signed-in account's saved check and its running check.
struct StoreUpdateCheck {
    std::uint64_t account = 0;
    bool loaded = false;          // the account's saved check has been read (or there was none)
    std::int64_t checked_at = 0;  // the store's last check that finished for every game, unix seconds; 0: never
    bool failed = false;          // its last check couldn't reach the store: the saved results stand
    bool pending = false;         // a check of the store's games runs
    std::size_t asked = 0;
    std::size_t answered = 0;
    std::size_t total = 0;
};

// Live: the check of the signed-in store accounts' installed games for updates (Manage installed games). It runs
// at most once a day when the screen opens, or when the player asks; the result is saved per store account. The
// fields above `games` are what the screens show, made from `stores`.
struct UpdateCheckState {
    bool loaded = false;          // every store's saved check has been read (or there was none); none: false
    std::int64_t checked_at = 0;  // the oldest store's last full check, unix seconds; 0: a store never finished one
    bool checking = false;     // a store's check runs
    std::size_t asked = 0;     // games sent to the stores so far
    std::size_t answered = 0;  // games the stores answered (or failed to)
    std::size_t total = 0;     // games the running checks cover; 0 until the controller starts them
    bool failed = false;       // a store's last check couldn't reach it: the saved results stand ("Couldn't check")
    std::map<GameId, GameUpdate> games;  // installed games of every store with an update or new DLC
    std::map<Store, StoreUpdateCheck> stores;  // the stores with an account, Steam first
};

struct Game {
    GameId id;
    std::string title;
    std::string description;
    std::string source;
    std::string artwork_source;
    // The store's wide picture for the game's page, for a store that names one per game (GOG); empty for Steam.
    std::string hero_source;
    std::string folded_title; // Derived once for production query/sort; never persisted.
    std::string cover_key;
    std::string hero_key;
    std::string logo_key;
    std::vector<std::string> genres;
    std::string controller_support;
    // The store's DRM and anti-cheat notices, in Steam's words as plain text (#1418): third-party DRM, a third-party
    // account, and whether it lists Valve Anti-Cheat. Known once its store details were fetched; the details page lists
    // them.
    std::string drm_notice;
    std::string account_notice;
    bool vac = false;
    std::optional<std::uint64_t> download_bytes;
    std::optional<std::uint64_t> install_bytes;
    std::optional<std::int64_t> added_at;
    // From the store, or from Playden's own play history when that is later (#446).
    std::optional<std::int64_t> last_played;
    // From the store, or the time Playden measured when that is longer (#446).
    std::optional<std::uint64_t> playtime_minutes;
    bool played_here = false;  // Playden's play history has it: Continue playing lists it without a store play time
    std::optional<bool> windows_installable;  // from the store's details; absent until fetched
    // Why the store's details say this console can't install the game (GOG: an older download format), shown on its
    // page instead of "No Windows version to install"; empty: no reason given.
    std::string install_unavailable;
    std::vector<std::string> content_languages;  // from Steam app info: the languages an install can choose
    std::vector<GameDlc> dlc;  // from Steam app info: what an install's DLC list offers
    std::vector<GameVersion> versions;  // from Steam app info: public first; two or more offer a choice
    GameUpdate update;  // from Steam app info, for an installed game
    bool demo = false;  // a Steam demo; Sort and filters › Demos hides it
    bool family_shared = false;  // shared by a Steam family member; the tile says "Family"
    bool art_pending = false;
    bool art_failed = false;
};

// What a game that isn't installed takes with the install sheet's defaults: Steam's figures count the owned DLC, so
// optional DLC (which starts off) comes off them and free DLC (which starts on, not owned yet) goes on. Nothing when
// Steam gave no figure.
[[nodiscard]] inline std::optional<std::uint64_t> default_install_bytes(const Game& game) {
    if (!game.install_bytes) return std::nullopt;
    std::uint64_t off = 0, free = 0;
    for (const auto& choice : game.dlc) {
        if (choice.free) free += choice.install_bytes;
        else if (choice.optional) off += choice.install_bytes;
    }
    return *game.install_bytes - std::min(*game.install_bytes, off) + free;
}
[[nodiscard]] inline std::optional<std::uint64_t> default_download_bytes(const Game& game) {
    if (!game.download_bytes) return std::nullopt;
    std::uint64_t off = 0, free = 0;
    for (const auto& choice : game.dlc) {
        if (choice.free) free += choice.download_bytes;
        else if (choice.optional) off += choice.download_bytes;
    }
    return *game.download_bytes - std::min(*game.download_bytes, off) + free;
}

struct Collection {
    std::string id;
    std::string name;
    bool pinned = false;
    std::set<GameId> members;
};

// A collection a store keeps for the player (a Steam collection, a GOG tag), read from the store and shown
// read-only in the Library rail under its store. Never in the organization file: the store holds it.
struct StoreCollection {
    Store store = Store::kSteam;
    std::string id;    // the store's own ID; the rail scope is store_collection_scope()
    std::string name;
    std::set<GameId> members;
};

struct UserLibrary {
    std::set<GameId> favorites;
    std::set<GameId> hidden;
    std::vector<Collection> collections;
    std::map<GameId, Compatibility> ratings;
    std::map<GameId, std::string> notes;
    std::string query;
    std::string scope = "all";
    std::string sort = "name";
    // The order "More" on Continue playing shows (most recently played first) while the Library,
    // or a game opened from it, is on screen. Never saved: `sort` stays the player's own choice.
    std::string view_sort;
    std::set<std::string> filters;
};

struct Installation {
    GameId game_id;
    std::string volume_id;
    std::uint64_t installed_bytes = 0;
    bool available = true;
    bool runtime_ready = true;
    bool saves_present = true;
    std::int64_t installed_at = 0;  // live: when it was installed (Unix seconds), 0 unknown; Home's Recently installed
    // What Manage DLC starts from (dlc_known: the install record was read): the DLC whose depots the install holds,
    // and the DLC the player turned off, which stay off when the sheet doesn't list them.
    bool dlc_known = false;
    std::vector<GameId> installed_dlc;
    std::vector<GameId> excluded_dlc;
    // An Epic game installed in one language's files (#1484): that language; empty when it holds every language's.
    std::string language;
};

struct Job {
    std::string id;
    GameId game_id;
    std::string kind = "install";
    int queue_order = 0;
    JobStage stage = JobStage::Download;
    JobState state = JobState::Queued;
    std::uint64_t completed_bytes = 0;
    std::uint64_t total_bytes = 0;
    std::optional<std::uint64_t> bytes_per_second;
    std::optional<int> eta_seconds;
    std::string failure;
    JobStage retry_stage = JobStage::Download;
    std::string volume_id;
    int stage_ticks = 0;
    std::uint64_t reserved_bytes = 0;
    bool reservation_held = false;
    bool completion_applied = false;
    std::uint64_t held_bytes = 0;  // live: installed bytes already on the drive
    std::optional<std::uint64_t> estimated_bytes;  // live: what the job was asked with
    std::int64_t finished_at = 0;  // live: when a Downloaded job finished (Unix seconds), 0 unknown
    bool checking_licenses = false;  // live: a slow Steam license check before the download starts
    bool checking_files = false;  // live: an update checks the installed files; completed/total_bytes count them
    std::string server_name;  // live, while downloading: the download server's display name
    bool update = false;  // an installed game's update (kind stays "install": a game's download)
    bool dlc_change = false;  // live: the update changes the game's DLC (Manage DLC)
    bool workshop_change = false;  // live: the update brings the game's Workshop items in line, not the game
    bool program_restore = false;  // live: the update downloads the game's Steam DRM programs again
    bool locked = false;  // the update is putting its files in place, or the move must finish: Play waits for it
    bool move = false;    // an installed game moving to volume_id from from_volume_id: Play waits while it runs
    std::string from_volume_id;
    // A job that is not a game's (the Playden update): its title and the words for its stage and state.
    std::string title;
    std::string stage_text;
    std::string state_text;
};

// The size to show for a game that isn't installed: what its running install was asked with, else the sheet's defaults.
[[nodiscard]] inline std::optional<std::uint64_t> uninstalled_size(const Game& game, const std::vector<Job>& jobs) {
    for (const auto& job : jobs)
        if (job.game_id == game.id && job.estimated_bytes && job.state != JobState::Failed && job.state != JobState::Cancelled)
            return job.estimated_bytes;
    return default_install_bytes(game);
}

struct Volume {
    std::string id;
    std::string label;
    std::uint64_t capacity_bytes = 0;
    std::uint64_t used_bytes = 0;
    std::uint64_t reserved_bytes = 0;
    bool available = true;
    bool writable = true;
    std::uint64_t base_used_bytes = 0;
    std::uint64_t base_reserved_bytes = 0;
    bool capacity_known = true;    // false when the storage query did not return capacity and free space
    std::uint64_t games_bytes = 0; // live: bytes of finished installs on this volume
};

struct ModalEntry {
    std::string id;
    std::string title;
    std::string opener_focus_key;
    std::vector<std::string> action_keys;
    int focused_action = 0;
    bool destructive = false;
    std::string body;  // explanatory text; empty uses the simulation's default wording
    std::string setting_id;  // Game settings picker: the catalogue setting being chosen
    std::string link;  // a web page the dialog shows as a QR code with its address (release notes)
    std::string link_caption;  // the line beside the code; empty: the release notes' wording
    GameId saves_game;  // the Cloud saves choice: draws this game's Steam Cloud / This console table above the buttons
};

struct Navigation {
    Route route = Route::Startup;
    Route detail_origin = Route::Library;
    std::optional<GameId> detail_id;
    std::vector<ModalEntry> modals;
    std::string focus_key = "startup-connect";
    std::map<std::string, int> scroll_offsets;
    GameId selected_game_id;
    int selected_index = 0;
    int home_shelf = 0;
    std::map<std::string, int> home_shelf_focus;
    bool library_rail_focused = false;
    // The store open in the Library rail ("steam", "gog"; empty: none). Unset: the store of the chosen scope opens
    // (library_rail_open_store()). Not saved.
    std::optional<std::string> library_rail_open_store;
    bool settings_rail_focused = false;
    int library_grid_column = 0;
    // The Home/Library/Downloads/Saves/Settings bar has focus (Up from the top of a page), and
    // which tab is focused there: 0 Home, 1 Library, 2 Downloads, 3 Saves, 4 Settings.
    bool tabs_focused = false;
    int tab_focus = 0;
    // Saves tab: the filter (0 All, 1 Needs you, 2 In sync, 3 This console only, 4 Not installed)
    // and the game its details page shows.
    int saves_filter = 0;
    // Friends tab (online-steam): the section its rail shows (0 Online, 1 In my games, 2 All).
    int friends_filter = 0;
    GameId save_id;
    GameId trophies_id;
    bool trophies_reveal_all = false;
    std::set<int> trophies_revealed;
    ManageTab manage_tab = ManageTab::Uninstall;  // Manage installed games: the open tab
};

struct EditorState {
    bool active = false;
    std::string purpose;
    std::string value;
    std::string original;
    std::string opener_focus_key;
    std::size_t caret = 0;
    bool shifted = false;
    bool symbols = false;
    bool secret = false;    // a password: shown as dots, never snapshotted
    bool revealed = false;  // the keyboard's Show key; reset each time the editor opens
    std::uint64_t serial = 0;  // tells each opened editor apart (the PS5 offers each one to its system keyboard)
    bool system_keyboard = false;  // the PS5's keyboard is (about to be) open for it: Playden's own is not drawn
    int focus_row = 0;
    int focus_key = 0;
};

// Controller layout › Keyboard: a PC keyboard over the editor, to pick a key or a combination of up to four. The
// model moves the focus over layout::PickerKeys() and keeps the pick; view.cpp draws ps5-homebrew-ui's KeyPicker at
// the same place.
struct KeyPickerState {
    bool active = false;
    std::string title;              // "Keys for Cross"
    std::vector<std::string> keys;  // the pick, modifiers first; may hold keys the grid lacks (num4, vk:0x92)
    int focus = 0;                  // an index into layout::PickerKeys(), or layout::PickerDoneIndex()
    float column = 0.5F;            // where the player is across the grid, for Up and Down
    int max_keys = 4;               // 1: Cross replaces the pick
    bool allow_empty = false;       // a stick direction: nothing picked sends nothing
    std::string refusal;            // why the last press did nothing ("Up to 4 keys.")
};

struct Notice {
    std::string id;
    std::string message;
    std::string action;
    bool persistent = false;
    int remaining_ticks = 0;  // simulation ticks; live mode counts wall-clock seconds while visible
    bool failure = false;     // drawn with the failure tone
    std::string detail;       // second line; when empty the action key is shown, as fixtures expect
    bool alert = true;        // a live failure waits in a dialog for OK; false keeps it a corner notification
    float progress = -1.0F;   // 0 to 1: a corner notification draws a bar; below 0 it has none
};

struct ControllerState {
    float left_x = 0.0F;
    float left_y = 0.0F;
    float right_x = 0.0F;
    float right_y = 0.0F;
    float l2 = 0.0F;
    float r2 = 0.0F;
    bool cross = false;
    bool circle = false;
    bool square = false;
    bool triangle = false;
    bool l1 = false;
    bool r1 = false;
    bool options = false;
};

struct State {
    // Each store's account. Steam's has its own sign-in screens (sign_in, sign_in_password below).
    std::map<Store, Account> accounts;
    Account& account(Store store = Store::kSteam) { return accounts[store]; }
    const Account& account(Store store = Store::kSteam) const {
        static const Account none;
        const auto found = accounts.find(store);
        return found == accounts.end() ? none : found->second;
    }
    std::uint64_t account_generation = 1; // Invalidates account-scoped presentation resources.
    std::vector<Game> games;
    UserLibrary library;
    // The stores' own collections (Steam collections, GOG tags), as the stores last gave them.
    std::vector<StoreCollection> store_collections;
    // The stores whose collection list is known (read from the store or its saved copy, or a store that can't
    // have any). A chosen store collection of such a store that isn't in the list falls back to the store.
    std::set<Store> store_collections_known;
    std::vector<Installation> installations;
    std::vector<Job> jobs;
    std::vector<Volume> volumes;
    std::string default_volume_id;  // live: where new installs go
    std::map<GameId, LiveCloudGame> cloud;  // live: Steam Cloud save state by game
    std::map<GameId, LiveRuntimeGame> runtime_games;  // live: per-game runtime state
    std::map<GameId, std::vector<LiveTrophyEntry>> trophies;  // Steam trophy lists by game
    PreparationQueue preparation_queue;                 // live: games being prepared, waiting and done
    std::vector<EndedUninstall> ended_uninstalls;       // live: this session's, newest first; one stop per game
    // Queue: the section the player expanded ("downloads", "preparation"), "none" once they closed it;
    // empty until they choose.
    std::string queue_expanded;
    std::size_t runtime_leftover_requests = 0;          // live: unused settings requests to clean up
    // live: games whose title still has its own copy of the runtime kit's files, the bytes Share runtime kit files
    // frees, and whether it runs (#1001)
    std::size_t runtime_copies = 0;
    std::uint64_t runtime_copy_bytes = 0;
    bool sharing_runtime = false;
    LiveKitInfo kit;                                    // live: the runtime kit in use
    LiveSelfUpdate self_update;                         // live: Playden's own update
    std::vector<LiveLeftoverTitle> leftover_titles;
    std::vector<LiveLeftoverDelete> leftover_deletions;
    LivePublishers publishers;                          // publisher accounts and their phone sign-in
    std::vector<LiveKeptBottle> kept_bottles;           // live: saves kept from uninstalled games
    std::vector<LiveKeptDelete> kept_deletions;         // live: their queued, running or failed deletions
    // live: games whose uninstall stopped part way (not a move), and whether it deletes their saves; finishing it keeps
    // that choice (RuntimeHost::RunRemove). Listed whether or not the game's files are still there (#1441).
    std::map<GameId, bool> unfinished_removals;
    std::set<GameId> gone_games;                        // live: files gone, PS5 title left (#1167); Uninstall removes it
    std::vector<LiveExternalGame> external_games;       // live: games playing in place (imported)
    std::map<GameId, std::string> also_on_drives;       // live: a game's folder is on this USB volume too
    std::vector<LiveImportCandidate> import_candidates; // live: folders on the drives that could be imported
    bool import_scanning = false;                       // live: Playden is looking for games to import
    LiveSavesJob saves_job;                             // live: the Saves tab's running check or Sync all
    // Steam friends (online-steam only): the Friends tab and a game's Friends playing. friends_connected: Playden's
    // Steam session is logged on; friends_need_sign_in: no stored Steam sign-in to log it on with.
    std::vector<Friend> friends;
    bool friends_connected = false;
    bool friends_need_sign_in = false;
    UpdateCheckState update_check;                      // live: installed games' updates, the signed-in account's
    CommunityCatalog community;                         // community recipes the chooser offers
    // Sharing and votes: the shared recipes' pull requests by submission id, and what the sharing worker
    // remembers about votes (votes cast and revisions asked about; never the sharing ID).
    std::map<std::string, SubmissionView> submissions;
    playden::community::VoteState vote_memory;
    bool vote_memory_loaded = false;
    // Preferences: Recipe votes (Settings › Accounts), whether a share explained what it sends, and
    // the name shared recipes credit.
    playden::RecipeVotesPreference recipe_votes = playden::RecipeVotesPreference::kUnset;
    bool sharing_explained = false;
    bool reports_explained = false;  // the first report said what it sends
    playden::ShareAs share_as = playden::ShareAs::kNone;  // who shares and reports credit (Settings › Accounts)
    bool ask_after_games = true;  // Settings › Accounts › Ask how games ran; "Don't ask again" turns it off
    // Preference (online-steam): the account appears invisible to Steam friends instead of online (Friends › Triangle).
    bool steam_invisible = false;
    // Settings › Accounts › Steam sign-in notice (online-steam): an Online game's start names the account. Saved.
    bool steam_online_notice = true;
    // The Playden account this console is linked to (Settings › Accounts › Playden account), as the sharing worker last said.
    struct AccountLink {
        std::string state;  // "" not linked (or not known yet), "linking" (a code shown), "linked"
        std::string name;
        bool trusted = false;
        std::string user_code, verification_uri, error;
        std::int64_t interval = 5, next_poll = 0, expires_at = 0;
        bool waiting = false;  // a request is with the worker
        bool checked = false;  // the worker was asked once since start
        // The saved link couldn't be checked (the API didn't answer): counted as linked, checked again at next_poll.
        bool unverified = false;
        bool operator==(const AccountLink&) const = default;
    } account_link;
    std::string share_name;
    std::map<GameId, std::uint64_t> save_sizes;         // live: Windows user folders of games without Steam Cloud
    Navigation navigation;
    EditorState editor;
    KeyPickerState key_picker;
    // The Steam account's sign-in screen and its preference: the last sign-in used the account name and password.
    SignInForm sign_in;
    bool sign_in_password = false;
    bool stay_signed_in = true;       // preference: keep Steam's sign-in token on the PS5 (else memory only)
    std::vector<Notice> notices;
    // Per-game settings: preset and player overrides (see runtime/game_settings.h).
    std::map<GameId, playden::runtime::GameSettingsRecord> game_settings;
    SessionState session = SessionState::Idle;
    RuntimeState runtime = RuntimeState::Unavailable;
    std::string runtime_problem;  // why games can't be prepared or played, in words a person can act on
    // Live: started without the root grant, so only the "Root access is missing" screen shows.
    bool root_access_missing = false;
    std::string root_access_detail;  // the startup error, shortened
    bool root_access_granted = false;  // the grant succeeded; its data in /data/playden failed
    // Uninstall Playden finished (or stopped with files left): the one-action screen above says so instead.
    bool playden_removed = false;
    bool playden_removed_complete = false;
    std::vector<std::string> playden_removed_notes;  // what stays and why: kept saves, a drive not connected
    bool removing_playden = false;  // live: Uninstall Playden is running
    LogState log_state = LogState::Ready;
    std::vector<std::string> log_lines;
    int log_offset = 0;
    std::string log_context;
    GameId session_game_id;
    std::string session_error;
    bool reduced_motion = false;
    bool title_store_suffix = true;  // PS5 titles named "<game> (Steam)"; on for a new install
    bool cloud_saves_auto = false;    // Cloud saves move before Play, after sessions and at startup (opt-in)
    bool beta_updates = false;
    bool nightly_updates = false;  // with beta_updates: the Nightly track (Preferences::nightly_updates)
    // The language games are downloaded in, as Steam names its depot languages ("german").
    std::string content_language{playden::steam::kDefaultContentLanguage};
    bool downloads_slow_network = false;  // 8 download pieces at a time instead of 4 (Settings › Downloads)
    // Empty: Steam default (Steam's order); kFastestDownloadServer: Fastest (raced at each download); otherwise
    // the chosen provider's stable identifier.
    std::string download_server;
    bool hide_run_once_help = false;  // "Don't show again" on Run launcher or setup's dialog
    std::string runtime_prompt_kit;  // the kit whose runtime kit prompt was answered (its manifest SHA-256)
    bool hide_launcher_help = false;  // ...and on the one for turning on Start through a launcher
    bool web_access = true;  // Settings › Web access: the logs and game files page on the local network (on by default)
    std::string web_pairing_code;  // live: a browser asked to pair; shown in a corner over every screen
    bool controller_connected = true;
    ControllerState controller;
    bool persistence_available = true;
    bool library_syncing = false;
    bool startup_loading = false;
    bool library_loading = false;
    bool library_offline = false;
    bool screenshot_mode = false;
    bool quit_requested = false;
    bool quit_waiting = false;  // a quit to Home waits for a preparation; no new one starts meanwhile
    // Queue › Preparation's Pause all: the one being prepared finishes, the waiting ones stay queued and don't start,
    // nor does a game that joins meanwhile, until Resume all. Not saved: Playden starts unpaused.
    bool preparation_paused = false;
    // The quit is Play on a game waiting for the PS5: the player starts it from Home next.
    bool quit_to_home = false;
    GameId quit_to_home_game;  // that game; invalid for any other quit
    bool simulation_mode = true;
    std::int64_t clock_ticks = 0;
};

struct ViewRow {
    std::string key;
    RowKind kind = RowKind::Action;
    std::string title;
    std::string subtitle;
    std::string value;
    std::string badge;
    std::string action;
    GameId game_id;
    float progress = 0.0F;
    bool enabled = true;
    bool selected = false;
    bool dangerous = false;
    bool modified = false;  // Game settings: the player changed this value
    bool checked = false;   // a sheet's pick-one row (the sort): the current choice, an accent tick
    std::string section;  // Settings: the rail section the row belongs to
    std::string tone;     // Saves: the status colour (good, busy, attention, problem, quiet)
    std::string aside;    // Saves: the right-hand note (size, last sync)
    bool rail_only = false;  // Settings: the section's rail entry is the action (Quit Playden), no card
    std::string qr;          // Settings: a link drawn as a QR code beside the row's text (Web access)
    // Recipe chooser: more lines under the subtitle (what changes, what changes how the game starts, notes).
    std::vector<std::string> lines;
    // Recipe chooser: the author's name drawn in the account colour ("account"), with a star when trusted ("trusted").
    std::string author;
    std::string author_style;
};

// A read-only label and value above a sheet's rows; the focus never goes there.
struct ViewFact {
    std::string label;
    std::string value;
    bool warn = false;
    bool operator==(const ViewFact& other) const { return label == other.label && value == other.value && warn == other.warn; }
};

// A warning a sheet shows above its rows (the Install sheet's for a game the compatibility list has as Partial,
// Broken or Refused); the focus never goes there. kind: "warning" or "danger", for its colour and symbol.
struct ViewNotice {
    std::string kind;
    std::string title;
    std::string body;
    bool operator==(const ViewNotice&) const = default;
};

struct ViewData {
    // The controller layout editor and its sheets: everything the focused input does (E2), beside the list.
    struct InputPanel {
        std::string title;  // "R2"
        std::string kind;   // "Trigger"
        std::vector<ViewFact> facts;
        std::vector<std::string> notes;
        bool operator==(const InputPanel&) const = default;
    };
    std::optional<InputPanel> input_panel;
    std::vector<ViewFact> facts;
    // The facts are a list to read (DRM and anti-cheat, #1418): under the subtitle, each label above its value, which
    // wraps. Otherwise they sit above the subtitle, one line each.
    bool stacked_facts = false;
    std::optional<ViewNotice> notice;
    std::string surface;
    std::string title;
    std::string subtitle;
    std::string eyebrow;  // a sheet's label above its title; empty: the sheet's place (view.cpp)
    std::vector<ViewRow> rows;
    // Manage installed games: its tabs (selected: the open one; value: the count badge) and each drive's free space.
    std::vector<ViewRow> tabs;
    std::string aside;
    std::vector<ViewRow> actions;
    struct Shelf {
        std::string key;
        std::string title;
        std::vector<ViewRow> items;
        int focused_item = -1;
    };
    std::vector<Shelf> shelves;
    std::vector<std::string> legends;
    std::string footer;  // a sheet's pinned footer note (Installed games: the selection or the batch)
    int focused_row = 0;
    int focused_action = 0;
    std::size_t total_count = 0;
    std::size_t first_index = 0;
    bool show_simulation_label = true;
    std::string tone;  // Saves details: the status colour
    // Preset chooser: the focused preset's name and hint, each setting it changes as
    // {setting, current value, value with the preset}, and a closing line.
    struct Comparison {
        std::string title;
        std::string hint;
        std::vector<std::array<std::string, 3>> rows;
        std::string note;
        std::string column = "This preset";  // the right column's heading
        std::string first = "Setting";       // the left column's heading
        std::string current = "Current";     // the middle column's heading
        bool compact = false;                 // tighter rows, for a long list (a controller layout's inputs)
        bool single = false;                  // one value column (rows[2]) under `column`: what plays, no comparison
        std::vector<std::string> starts;      // a community recipe's "Changes how the game starts" items
    };
    std::optional<Comparison> comparison;
};

// The recipe chooser's section headings ("Community recipes", "Built-in presets"): rows that never take focus.
inline bool IsChooserHeading(std::string_view key) { return key.rfind("chooser-heading-", 0) == 0; }

// Characters a Details description page holds: live pages have status lines above it.
inline std::size_t DetailsDescriptionPage(bool simulation_mode) { return simulation_mode ? 300 : 200; }

// Player words for a preparation journal step ("copy-template" → "Copying the Windows environment").
std::string PreparationStepWords(const std::string& step);
// Where a preparation stands, for the player: "Step 3 of 6 · Copying the Windows environment".
// No record yet (the PS5 title is being reserved) is step 1.
inline constexpr int kPreparationSteps = 6;
int PreparationStepNumber(const std::string& step);
std::string PreparationProgressWords(bool has_record, const std::string& step);

// A job's state for the player ("Downloading", "Paused", "Complete"…): its own words when it has them
// (the Playden update), and "Copying" while an imported game is copied into Playden.
std::string JobStateText(const Job& job);

class Simulation {
public:
    Simulation(std::filesystem::path fixture_directory, std::filesystem::path profile_path,
               ModelMode mode = ModelMode::Simulation);

    bool scenario(const std::string& name);
    // repeat: the step comes from a held direction, not a new press (a side menu stops at its ends).
    bool action(const std::string& logical_action, bool repeat = false);
    void controller_sample(ControllerState sample);
    void text(const std::string& utf8);
    // The PS5 system keyboard's accepted text replaces the open editor's value and commits it, as Done does.
    void SubmitEditorText(std::string utf8);
    void SetSystemKeyboardOpen(bool open) { state_.editor.system_keyboard = open && state_.editor.active; }
    // The PS5 offers every field to its system keyboard: fields open with Playden's keyboard hidden
    // until that one is refused (SetSystemKeyboardOpen(false)).
    void SetSystemKeyboardAvailable(bool available) { system_keyboard_available_ = available; }
    void tick(int ticks = 1);
    void SetControllerConnected(bool connected);
    void SetWallClock(std::int64_t unix_seconds);
    void UpdateAccount(AccountUpdate update);
    // Another store has a signed-in account or games: Steam's sign-in screen need not take over.
    [[nodiscard]] bool HasGamesBeyondSteam() const { return beyond_steam(); }
    bool UpdateLibrary(LibraryUpdate update);
    // How many times a store's library has arrived: each arrival replaces its games, and what their pages were told
    // (sizes, whether they install) with them, so an open page asks again (#1439).
    [[nodiscard]] std::uint64_t LibraryRevision(Store store) const {
        const auto found = library_revisions_.find(store);
        return found == library_revisions_.end() ? 0 : found->second;
    }
    // A store's collections as the store last gave them (#536), replacing that store's; its list is then known. A
    // chosen collection the store no longer has falls back to the store's games. Live only.
    void UpdateStoreCollections(Store store, std::vector<playden::LibraryCollection> collections);
    // The store's library stopped loading with nothing to show (its request was dropped): its games and status stay.
    void EndLibraryLoading(Store store);
    // Live mode: requests for the real install service, and its state for display.
    [[nodiscard]] std::vector<InstallRequest> TakeInstallRequests();
    // Live mode: the exact sizes the install sheet asks for, and the answers. `measured` false: Steam's figures
    // stand (nothing to check, or the check failed; `failed` lets the sheet ask again when it opens next).
    [[nodiscard]] std::vector<SizeCheckRequest> TakeSizeChecks();
    void UpdateMeasuredSize(const SizeCheckRequest& request, bool measured, bool failed, MeasuredInstallSize size);
    // Live mode: installed games whose update has no measured size yet, each asked once for what it updates to;
    // and the answers. `target` is the selection measured: a size for another one than the saved update's is
    // dropped. Not measured (the network, a full queue): the size stays unknown until Steam answers for the
    // game again. True when Steam should be asked about the game again (a size for a newer update than the
    // one listed), once per update measured. Take gives one store's games; without a store, Steam's.
    [[nodiscard]] std::vector<GameId> TakeUpdateSizeChecks(Store store);
    [[nodiscard]] std::vector<GameId> TakeUpdateSizeChecks() { return TakeUpdateSizeChecks(Store::kSteam); }
    bool UpdateMeasuredUpdate(GameId id, bool measured, std::uint64_t target, std::uint64_t download_bytes,
                              std::uint64_t staged_bytes);
    // The details service dropped what it was asked (another account, or the language changed): checks
    // still waiting for an answer are asked again.
    void ResetSizeChecks();
    // As ResetSizeChecks for one store's updates only (its details source dropped them at a new sign-in).
    void ResetUpdateSizeChecks(Store store);
    void UpdateInstalls(const std::vector<LiveInstallJob>& jobs, const std::vector<LiveInstalledGame>& installed,
                        const std::vector<LiveCompletedDownload>& completed = {});
    // Live mode: Steam Cloud save requests for the cloud service, and its state for display.
    [[nodiscard]] std::vector<CloudRequest> TakeCloudRequests();
    void UpdateCloud(const std::vector<LiveCloudGame>& games);
    // Live mode: the Saves tab's running job, and the size of saves of games without Steam Cloud.
    void UpdateSavesJob(LiveSavesJob job);
    // Live mode, online-steam only: the Steam friends and whether the session that brings them is logged on.
    void UpdateFriends(std::vector<Friend> friends, bool connected, bool need_sign_in);
    void UpdateSaveSizes(std::map<GameId, std::uint64_t> sizes);
    // Live mode: what Playden saw of each game's play on this console (#446). It stays across library loads, and
    // each game takes the later of its store's last played date and this one.
    void SetPlayHistory(playden::PlayHistory history);
    // Live mode: the answer to a Cloud request the player made (its settled result), or its refusal
    // (the game's title may run). Play waiting to quit to Home goes on from these.
    void NotifyCloudAnswered(GameId id, CloudStatus status);
    void NotifyCloudRefused(GameId id);
    // Live mode: games to prepare (bottle + PS5 title), and the runtime state for display.
    [[nodiscard]] std::vector<GameId> TakeRuntimePrepareRequests();
    // Queues Prepare without a button press: after a download, or before Play.
    void RequestRuntimePrepare(GameId id);
    [[nodiscard]] std::vector<GameId> TakeRuntimePlayRequests();
    // Verbose or input logging lasts one session: back to Normal for the game's next start, as this one starts.
    void EndOneSessionLogging(GameId id);
    // The Play requests above that run a program from the game folder once instead of the game (Run a program
    // once…): the program, relative to the game folder. A plain Play request of the same game replaces its entry.
    [[nodiscard]] std::map<GameId, std::string> TakeRuntimeSetupPrograms();
    // The Play requests above that ask the online bridge to join a friend's lobby or invite friends, once (Join,
    // Invite friends). A Play request without an entry asks nothing.
    [[nodiscard]] std::map<GameId, playden::runtime::OnlineLaunch> TakeRuntimeOnlineLaunches();
    // The Play requests above the player made past the untested notice (NotifyPublisherUntested): the runtime
    // remembers it for the game and doesn't ask again.
    [[nodiscard]] std::set<GameId> TakeRuntimeUntestedSeen();
    [[nodiscard]] bool TakeRuntimeCleanupRequest();
    [[nodiscard]] bool TakeShareRuntimeRequest();
    // Live mode: kept game data, deletions the player confirmed, and why an uninstall stopped.
    void UpdateKeptBottles(std::vector<LiveKeptBottle> kept);
    void UpdateKeptDeletions(std::vector<LiveKeptDelete> deletions);
    void UpdateLeftoverTitles(std::vector<LiveLeftoverTitle> titles);
    // Games whose files are gone while their PS5 title stays: their page offers Uninstall, which removes the title.
    void UpdateGoneGames(std::set<GameId> games);
    void UpdateUnfinishedRemovals(std::map<GameId, bool> removals);
    void UpdateLeftoverDeletions(std::vector<LiveLeftoverDelete> deletions);
    [[nodiscard]] std::vector<std::string> TakeLeftoverDeleteRequests();
    // Live mode: games playing in place, and what the drives offer to import.
    void UpdateExternalGames(std::vector<LiveExternalGame> games);
    void UpdateAlsoOnDrives(std::map<GameId, std::string> drives);
    // Games being published again in the background after a USB drive changed places.
    void UpdateDriveUpdates(std::size_t done, std::size_t total, std::size_t failed = 0);
    void UpdateImportCandidates(std::vector<LiveImportCandidate> candidates, bool scanning);
    // Live mode: requests for the Local store (the Import sheet, the dev request file).
    void RequestImport(ImportRequest request);
    [[nodiscard]] std::vector<ImportRequest> TakeImportRequests();
    // Live mode: a request from TakeImportRequests that the Local store refused (an add, copy, move
    // or removal), with its sentence for the player: shown as a notice, and what waited on it dropped.
    void NotifyImportFailed(const ImportRequest& request, const std::string& message);
    // Writes the program an imported game starts with into its Game settings when the game has no
    // saved settings yet (just added); never over anything the player changed, a reset Program
    // included. Saved at once so the next preparation reads it. True when it was written.
    bool SeedGameProgram(GameId id, const std::string& program);
    // The program each imported game was added with (relative to its folder): Reset goes back to it.
    void UpdateImportedPrograms(std::map<GameId, std::string> programs);
    // Whether Reset would change the game's settings (never for an imported game before UpdateImportedPrograms).
    [[nodiscard]] bool can_reset_settings(GameId id) const;
    [[nodiscard]] std::vector<GameId> TakeKeptDeleteRequests();
    // Live mode: maintenance the player confirmed (and settings to apply when the sheet
    // closes), and games whose title activity the sheet needs to know.
    [[nodiscard]] std::vector<std::pair<GameId, MaintenanceKind>> TakeMaintenanceRequests();
    [[nodiscard]] std::vector<GameId> TakeActivityRequests();
    void UpdateGameTrophies(std::map<GameId, std::vector<LiveTrophyEntry>> trophies,
                            std::set<GameId> failed = {});
    [[nodiscard]] std::vector<GameId> TakeTrophyRequests();
    void NotifyUninstallStopped(GameId id, const std::string& reason);
    // A move or an update the install service refused when it was asked (InstallRequestKind::Move, ::Update).
    void NotifyMoveRefused(GameId id, const std::string& reason);
    // `title`: what the notice says ("Can't update", or the Workshop items' "Can't change Workshop items").
    void NotifyUpdateRefused(GameId id, const std::string& reason, const std::string& title = "Can't update");
    // The uninstall is over: the game's PS5 title and files are gone. Queue lists it as done.
    void NotifyUninstallFinished(GameId id);
    // Play prepared the game first and that ended without a playable title.
    void NotifyPlayStopped(GameId id, const std::string& reason);
    // Play updated the game's title to the installed kit's runtime and left it there: asks whether to start it.
    void NotifyRuntimeUpdated(GameId id);
    // The game's last run tried to start this program and couldn't: offers launcher mode.
    // False until the game is known, so the caller tells it again.
    bool NotifyLauncherHint(GameId id, const std::string& program);
    // The log of the game's last run shows a problem one of its settings fixes (a runtime::LogSuggestion id): offers to
    // change it and play. False until the game is known, so the caller tells it again.
    bool NotifySettingSuggestion(GameId id, const std::string& suggestion);
    // Whether that dialog came on screen since the last call: it may wait behind another one.
    bool TakeSettingSuggestionShown() { return std::exchange(suggestion_shown_, false); }
    // A preparation the player started left the game waiting for the PS5: ask, when
    // nothing else is open, whether to quit to the PS5 Home screen to play it.
    void NotifyReadyToPlay(GameId id);
    void SetRuntimeLeftovers(std::size_t count);
    // The games Share runtime kit files would change, whether it runs, and its last result (handled counts results).
    void SetRuntimeCopies(std::size_t copies, std::uint64_t bytes, bool sharing, bool ok, const std::string& message,
                          std::uint64_t handled);
    void SetKitInfo(LiveKitInfo kit);
    // Publisher accounts and the phone sign-in screen's progress; a finished sign-in closes the
    // screen two seconds later (and starts the game it was for). Requests are the player's.
    void SetPublishers(LivePublishers publishers);
    [[nodiscard]] std::vector<PublisherRequest> TakePublisherRequests();
    // The publisher slug of the game whose details page is open with a signed-in account ("" otherwise),
    // with the game: the controller has the runtime check that sign-in while the page shows it.
    [[nodiscard]] std::pair<std::string, GameId> DetailsPublisherCheck() const;
    // Play was refused because the game's publisher needs the player to sign in: ask to.
    void NotifyPublisherSignInNeeded(GameId id);
    // Play was refused because the publisher pack marks the game as not tested yet and the player wasn't told:
    // say so once, with Play to go on.
    void NotifyPublisherUntested(GameId id);
    void UpdateRuntime(RuntimeState runtime, const std::vector<LiveRuntimeGame>& games);
    // Live mode: the preparation queue for Queue, and what the player asked of it there: games to
    // prepare next, waiting games canceled, finished preparations dismissed, and Clear completed.
    void UpdatePreparationQueue(PreparationQueue queue);
    [[nodiscard]] std::vector<GameId> TakePrepareNextRequests();
    [[nodiscard]] std::vector<GameId> TakePrepareCancels();
    [[nodiscard]] std::vector<LiveCompletedPreparation> TakePreparedDismissals();
    [[nodiscard]] bool TakePreparedClear();
    // The game runtime could not start (raw: its log reason; empty: it runs). Shown on every screen
    // until it is fixed, with the reason under Settings › System › Runtime kit status (#64).
    void UpdateRuntimeProblem(const std::string& raw);
    // Live mode: a one-line note from startup's data layout move (a step held back this start).
    void ShowLayoutNotice(const std::string& text);
    // Live mode: startup got no root grant (raw: NativeAccessResult::error). Shows only the
    // "Root access is missing" screen; its one action quits to Home (quit_requested).
    // granted: the grant succeeded but Playden can't use /data/playden (other words, same screen).
    void ShowRootAccessMissing(const std::string& raw, bool granted = false);
    // Uninstall Playden (#868): the screen after it, with Quit to Home. `complete`: every file is gone (but
    // what `notes` says stays).
    void ShowPlaydenRemoved(bool complete, std::vector<std::string> notes);
    // Uninstall Playden: running (the progress dialog), or stopped with `refusal` before removing anything final.
    void UpdatePlaydenRemoval(bool running, const std::string& refusal);
    // Uninstall Playden asked for (Settings › System › Uninstall Playden), keep_saves; taken once.
    [[nodiscard]] std::optional<bool> TakePlaydenRemovalRequest();
    // Live mode: Playden's own update, and what the player asked of it: "check" (from Settings),
    // "install", "cancel", "restart" (apply at quit; quit follows), "rollback" (put the previous
    // version back at quit; quit follows) and "acknowledge" (a finished update's message was shown).
    void UpdateSelfUpdate(const LiveSelfUpdate& update);
    [[nodiscard]] std::vector<std::string> TakeSelfUpdateRequests();
    void ApplyLiveDownloadServers(const LiveDownloadServers& snapshot);
    void ApplyLiveWebAccess(const LiveWebAccess& snapshot);
    // Quit Playden from outside the UI (web access). A game being prepared or queued is waited for, with the
    // dialog the TV shows then, since nobody may be in front of the TV to see a half-made title.
    void RequestQuit();
    // Live mode: the game whose Finish setup is quitting Playden, once the quit is requested (quit_requested): it
    // starts from Home next, and Playden hands it what Play would first (Controller::HandOverForHome).
    [[nodiscard]] std::optional<GameId> FinishSetupGame() const;
    [[nodiscard]] std::vector<DownloadServerRequest> TakeDownloadServerRequests();
    // Live mode: the games whose Workshop items the sheet asks for (it opened, or Try again), oldest first; and the
    // listing worker's answer for one, which the open sheet shows at once.
    [[nodiscard]] std::vector<GameId> TakeWorkshopRequests();
    void UpdateWorkshopItems(LiveWorkshopItems listing);
    // Live mode: the folder holding install.log, auth.log and launch.log for the log viewer.
    void SetLogDirectory(std::filesystem::path directory);
    // Live mode: the drives installs can use and the one new installs go to.
    // default_volume_saved false: the drive choice couldn't be written and lasts until Playden closes.
    void UpdateVolumes(const std::vector<LiveVolume>& volumes, const std::string& default_volume_id,
                       bool default_volume_saved = true);
    // False on a console that cannot read free space at all: installs are then allowed without it.
    void SetFreeSpaceSupported(bool supported) noexcept { free_space_supported_ = supported; }
    // Live mode: Steam app-info estimates for one game (download/install size, installability).
    // `languages`: the content languages the game carries, as Steam names them. `dlc`: the DLC with
    // files an install can leave out, which the install sheet lists. `versions`: the versions an
    // install can choose, public first. `update`: an installed game's update or new DLC, which the account's
    // saved update list takes only when `updates_known` (the library refresh has read the licenses).
    // `install_unavailable`: why the game can't be installed here, when `windows_installable` is false.
    bool UpdateAppDetails(GameId id, std::optional<std::uint64_t> download_bytes,
                          std::optional<std::uint64_t> install_bytes, std::optional<bool> windows_installable,
                          std::vector<std::string> languages = {}, std::vector<GameDlc> dlc = {},
                          std::vector<GameVersion> versions = {}, GameUpdate update = {}, bool updates_known = true,
                          std::string install_unavailable = {});
    // Live mode: the Steam store's description, genres, controller support, whether it uses Valve Anti-Cheat and its
    // DRM and account notices, for one game; kept across library refreshes. `size_estimate`: another store's estimate
    // of the disk space it takes (EA's), the game's size while nothing else gives one.
    void UpdateStoreDetails(GameId id, std::string description, std::vector<std::string> genres,
                            std::string controller_support, bool vac = false, std::string drm_notice = {},
                            std::string account_notice = {}, std::optional<std::uint64_t> size_estimate = {});
    PersistenceLoadToken BeginOrganizationLoad(std::uint64_t account);
    bool ApplyOrganization(std::uint64_t account, PersistenceLoadToken token,
                           std::optional<playden::OrganizationSnapshot> loaded);
    bool FailOrganizationLoad(std::uint64_t account, PersistenceLoadToken token,
                              playden::StorageError error);
    void OrganizationCleared(std::uint64_t account);
    PersistenceLoadToken BeginPreferencesLoad();
    // Live mode: the update check of installed games, saved per store account. BeginUpdateCheckLoad: that
    // store account's saved check is read next (ApplyUpdateCheck; nothing saved: an empty optional; only the
    // store's own games are taken from it). Reset: the store has no account; its games leave the list, other
    // stores' stay. Export gives the store's own games only: an older Playden refuses a file with a key it
    // can't read. Each call without a store means Steam's.
    void BeginUpdateCheckLoad(Store store, std::uint64_t account);
    void ApplyUpdateCheck(Store store, std::uint64_t account, std::optional<playden::SavedUpdateCheck> saved);
    void ResetUpdateCheck(Store store);
    [[nodiscard]] std::uint64_t UpdateCheckAccount(Store store) const noexcept;
    [[nodiscard]] std::uint64_t UpdateCheckRevision(Store store) const noexcept;
    // Loaded, and changed since the last save that worked.
    [[nodiscard]] bool UpdateCheckDirty(Store store) const noexcept;
    [[nodiscard]] playden::SavedUpdateCheck ExportUpdateCheck(Store store) const;
    void UpdateCheckSaveResult(Store store, std::uint64_t account, std::uint64_t revision, playden::StorageError error);
    void BeginUpdateCheckLoad(std::uint64_t account) { BeginUpdateCheckLoad(Store::kSteam, account); }
    void ApplyUpdateCheck(std::uint64_t account, std::optional<playden::SavedUpdateCheck> saved) {
        ApplyUpdateCheck(Store::kSteam, account, std::move(saved));
    }
    void ResetUpdateCheck() { ResetUpdateCheck(Store::kSteam); }
    [[nodiscard]] std::uint64_t UpdateCheckAccount() const noexcept { return UpdateCheckAccount(Store::kSteam); }
    [[nodiscard]] std::uint64_t UpdateCheckRevision() const noexcept { return UpdateCheckRevision(Store::kSteam); }
    [[nodiscard]] bool UpdateCheckDirty() const noexcept { return UpdateCheckDirty(Store::kSteam); }
    [[nodiscard]] playden::SavedUpdateCheck ExportUpdateCheck() const { return ExportUpdateCheck(Store::kSteam); }
    void UpdateCheckSaveResult(std::uint64_t account, std::uint64_t revision, playden::StorageError error) {
        UpdateCheckSaveResult(Store::kSteam, account, revision, error);
    }
    // A check the store's controller should start: the player asked, or the screen opened a day after the
    // store's last one.
    [[nodiscard]] bool TakeUpdateCheckRequest(Store store);
    [[nodiscard]] bool TakeUpdateCheckRequest() { return TakeUpdateCheckRequest(Store::kSteam); }
    // The store's running check's progress, in games; Finish ends it (ignored when the store isn't checking).
    // `failed`: the store gave no answer for some games, so the time of its last full check stays and their saved
    // results stand.
    void UpdateCheckProgress(Store store, std::size_t asked, std::size_t answered, std::size_t total);
    void FinishUpdateCheck(Store store, bool failed);
    void UpdateCheckProgress(std::size_t asked, std::size_t answered, std::size_t total) {
        UpdateCheckProgress(Store::kSteam, asked, answered, total);
    }
    void FinishUpdateCheck(bool failed) { FinishUpdateCheck(Store::kSteam, failed); }
    bool ApplyPreferences(PersistenceLoadToken token,
                          const playden::PreferencesLoadResult& loaded);
    [[nodiscard]] playden::OrganizationSnapshot ExportOrganization() const;
    [[nodiscard]] playden::Preferences ExportPreferences() const;
    [[nodiscard]] std::uint64_t OrganizationAccount() const noexcept { return organization_account_; }
    [[nodiscard]] std::uint64_t OrganizationRevision() const noexcept { return organization_revision_; }
    [[nodiscard]] std::uint64_t PreferencesRevision() const noexcept { return preferences_revision_; }
    [[nodiscard]] bool OrganizationDirty() const noexcept;
    [[nodiscard]] bool PreferencesDirty() const noexcept;
    // The saved preferences have been read (or found missing), so a setting such as web access is the player's.
    [[nodiscard]] bool PreferencesLoaded() const noexcept { return preferences_loaded_; }
    [[nodiscard]] bool OrganizationReadyForSave() const noexcept;
    void OrganizationSaveResult(std::uint64_t account, std::uint64_t revision,
                                playden::StorageError error);
    void PreferencesSaveResult(std::uint64_t revision, playden::StorageError error);
    bool TakePersistenceRetryRequest();
    [[nodiscard]] std::vector<ServiceRequest> TakeServiceActions();
    // Live mode: asks the controller to act on one store's account (another store's sign-out, from its own row).
    void RequestServiceAction(ServiceRequest request);
    // The password sign-in's secrets, handed over once; the form keeps no copy of the password.
    [[nodiscard]] std::optional<SignInCredentials> TakeSignInCredentials();
    [[nodiscard]] std::optional<std::string> TakeGuardCode();
    // Presets and recipes for the Game settings sheet (runtime/presets.json, runtime/recipes/).
    void SetSettingsData(std::vector<playden::runtime::SettingsPreset> presets,
                         std::vector<playden::runtime::GameRecipe> recipes);
    void SetKitCapabilities(playden::runtime::KitCapabilities kit);
    // Live mode: where per-game settings are kept (loaded now, saved on every change).
    // An empty path: the settings folder could not be prepared (unavailable_reason says why, as logged); the
    // settings show as unreadable and nothing is saved.
    void SetGameSettingsFile(std::filesystem::path path, std::string unavailable_reason = {});
    // Live mode: the player's own presets (my-presets.json beside the settings file), loaded now. A file that can't be
    // read as presets is set aside (my-presets.json.bad) or, when that isn't safe, left alone with changes refused;
    // either shows a notice. The load comes back for the log (runtime::MyPresetsLoadLog).
    playden::runtime::MyPresetsLoad SetMyPresetsFile(std::filesystem::path path);
    // The player's layout templates in my-templates.json (Controller layout › Templates), loaded and set aside as
    // My presets are. The load comes back for the log (runtime::MyTemplatesLoadLog).
    playden::runtime::MyTemplatesLoad SetMyTemplatesFile(std::filesystem::path path);
    [[nodiscard]] const std::vector<playden::runtime::MyTemplate>& MyTemplates() const { return my_templates_; }
    // Where new presets get their id (a random UUID) and time (Unix seconds); unset: RandomUuid and the clock.
    void SetMyPresetSources(std::function<std::optional<std::string>()> uuid, std::function<std::int64_t()> now);
    // The player's presets, in the order they were made, and how many games' settings use each (by id; unused ones
    // are left out).
    [[nodiscard]] const std::vector<playden::runtime::MyPreset>& MyPresets() const noexcept { return my_presets_; }
    [[nodiscard]] std::map<std::string, std::size_t> MyPresetUseCounts() const;
    // Changes to the player's presets. Live, a failed game-settings save restores the previous preset file; a failed
    // restoration is reported and disables further preset writes. New settings or a deletion reach every game using
    // the preset as a Game settings edit does: its record's revision goes up (a deletion also takes it back to Playden default, keeping its own changes), the
    // settings are saved, and a prepared game gets its title updated (applied now when stopped, otherwise from its
    // next start in Playden). A rename changes no game. *created_id: the new preset's id.
    playden::runtime::MyPresetChange CreateMyPreset(std::string_view name, std::map<std::string, std::string> settings,
                                                    std::string* created_id = nullptr);
    playden::runtime::MyPresetChange RenameMyPreset(const std::string& id, std::string_view name);
    playden::runtime::MyPresetChange ReplaceMyPresetSettings(const std::string& id, std::map<std::string, std::string> settings);
    playden::runtime::MyPresetChange DeleteMyPreset(const std::string& id);
    // Game settings › Save as my preset…: a new player preset with what the player chose for the game
    // (runtime::PresetSettingsFromGame, kSave). The game then uses it with no changes of its own: its record names the
    // new preset and loses the overrides the preset now holds; overrides a preset can't hold (program, arguments,
    // graphics, INI values, locked or unavailable rows) stay. A game on a community recipe keeps it and its changes, as
    // switching away would change its program and what else the recipe sets; *switched says which happened. The
    // preset file and the game's settings are saved together (a failed settings save takes the new preset back out)
    // and a prepared game has its title updated as after a Game settings edit. Nothing chosen: kNoSettings, and
    // nothing changes.
    playden::runtime::MyPresetChange SaveGameAsMyPreset(GameId id, std::string_view name, std::string* created_id = nullptr,
                                                        bool* switched = nullptr);
    // Game settings › Update “<name>”: the game's own changes (PresetSettingsFromGame, kOwnChanges) go into the player
    // preset it uses, and come off the game. Every other game using the preset follows it (ReplaceMyPresetSettings),
    // all saved together. kUnknownId: the game doesn't use one of the player's presets; kNoSettings: it has no changes
    // a preset can hold.
    playden::runtime::MyPresetChange UpdateMyPresetFromGame(GameId id);
    // Which of the two Game settings offers: Update for a game on one of the player's presets with changes a preset can
    // hold, nothing for one on a player preset without, Save for every other game.
    enum class MyPresetAction { kNone, kSave, kUpdate };
    [[nodiscard]] MyPresetAction MyPresetActionFor(GameId id) const;
    // The recipe and effective settings the sheet shows for a game.
    // Recipes the runtime generated from Steam launch options; a shipped recipe wins.
    void SetGeneratedRecipes(const std::vector<playden::runtime::GameRecipe>& recipes);
    // Live: each game's programs and, for a refused game, its draft recipe (RecipeFor uses it).
    void SetGameSetups(std::map<GameId, LiveGameSetup> setups);
    // Live: games whose folder the Program picker needs scanned.
    [[nodiscard]] std::vector<GameId> TakeProgramScanRequests();
    // The folder "Export as file" writes into (exported-recipes, beside the logs; library/recipe_exports.h), and the
    // console's firmware for its metadata.
    void SetRecipeExportTarget(std::filesystem::path directory, std::string firmware);
    [[nodiscard]] const playden::runtime::GameRecipe& RecipeFor(GameId id) const;
    [[nodiscard]] bool EffectiveSettingsFor(GameId id, playden::runtime::EffectiveSettings* settings) const;
    // The game's Steam features is Online: it plays with Valve's Steam client (runtime/steam_host.h).
    [[nodiscard]] bool SteamFeaturesOnline(GameId id) const { return game_online(id); }
    // Whether Game settings lists "Known problems" (Try anyway) for a game.
    [[nodiscard]] bool known_problem(GameId id) const;
    void follow_refresh_rate(GameId game);
    [[nodiscard]] bool game_settings_row_shown(const playden::runtime::SettingDefinition& definition, GameId game) const;
    // The overrides a preset change or a reset keeps: the program choices and the game's own defaults (simulation.cpp).
    [[nodiscard]] std::map<std::string, std::string> kept_start_choices(GameId id) const;
    // The game's own defaults among its overrides (rt::GameDefaultOverrides): a baseline without the player's changes
    // keeps them.
    [[nodiscard]] std::map<std::string, std::string> game_default_overrides(GameId id) const;
    // A Steam game this Playden installs shows in Steam's folder (Steam library folder) by default; one installed
    // before keeps its own folder. Called when an install starts; an installed game is left as it is.
    void set_new_install_defaults(GameId id);
    // Opens the picker, editor or "Change anyway" for one Game settings row.
    void open_setting(const std::string& id);
    // Game settings › Controller layout (layout_editor.hpp): the full-screen list, its sheets and the key picker.
    void open_layout_editor();
    std::vector<std::string> layout_editor_actions() const;
    bool layout_action(const std::string& action_name);
    void layout_key_picker_action(const std::string& logical_action, bool repeat = false);
    void open_layout_key_picker(int direction);
    void open_layout_sheet(const std::string& id, const std::string& title, std::vector<std::string> actions,
                           const std::string& focus);
    void close_layout_sheets(const std::string& keep);
    void build_layout_row(const ModalEntry& modal, const std::string& action_key, ViewRow& item) const;
    // A template by its id: a built-in one (ControllerLayoutTemplates) or one of the player's ("my-…").
    struct TemplateChoice {
        std::string id, name, mode, text;
        bool mine = false;
    };
    [[nodiscard]] std::optional<TemplateChoice> template_choice(const std::string& id) const;
    [[nodiscard]] std::vector<std::string> layout_template_actions() const;
    void start_my_template_save();
    void commit_my_template_name();
    void open_my_template_menu(const std::string& id);
    void refresh_layout_templates_sheet();
    void show_my_template_refusal(const playden::runtime::MyTemplateChange& change, const std::string& title);
    playden::runtime::MyTemplateChange commit_my_templates(std::vector<playden::runtime::MyTemplate> next);
    void build_layout_view(const ModalEntry& modal);
    std::vector<std::string> layout_stick_actions() const;
    void save_layout();
    bool layout_in_settings(GameId game) const;
    // The actions of a row whose value the recipe starts (edit, reset, library override entries).
    [[nodiscard]] std::vector<std::string> setting_value_actions(const std::string& id) const;
    // "Export as file": the game's effective settings as recipe-<game name>-<install id>.json for a pull request.
    void export_recipe(GameId id);

    // Community recipes (docs/community-recipes.md). The catalog the service has (no IO here), and
    // how to read one recipe's object by its revision (64 hex): the service's LoadRecipe, called at
    // most once per revision and kept (objects are named by their content, so they never change).
    void UpdateCommunityCatalog(CommunityCatalog catalog);
    // GOG (features.txt gog-store); off unless set. Off: every view is as without GOG (no Stores section, no GOG
    // sign-in, no GOG scope rows beyond what its games bring). On: Settings › Accounts lists Steam and GOG, Startup
    // offers Sign in to GOG, and the gog-sign-in dialog shows the phone relay's QR code.
    void SetGogStoreEnabled(bool enabled);
    [[nodiscard]] bool GogStoreEnabled() const noexcept { return gog_store_enabled_; }
    void SetEpicStoreEnabled(bool enabled);
    // The EA store (features.txt ea-store): its Settings row and its games in the Library. Its account is the EA
    // publisher account, so the row opens that account's sheet under Publishers.
    void SetEaStoreEnabled(bool enabled);
    // Live mode: the EA store's games leave the Library, with its collections and its last sync (installed games stay),
    // as after its sign-out: another account's sign-in replaced it under Publishers and is about to show its own.
    void ForgetEaGames();
    [[nodiscard]] bool EaStoreEnabled() const noexcept { return ea_store_enabled_; }
    [[nodiscard]] bool EpicStoreEnabled() const noexcept { return epic_store_enabled_; }
    // Nightly updates (features.txt nightly-updates); off unless set. On: Settings › Playden updates shows the Updates
    // picker (Stable, Beta, Nightly) instead of the Beta updates switch. Off: a saved Nightly shows and acts as Beta.
    void SetNightlyUpdatesEnabled(bool enabled);
    // Whether a store's games can be installed in this build (on for every store but GOG unless set). Off: a game's
    // page shows Install disabled with the reason, and no install starts.
    void SetStoreInstalls(Store store, bool enabled);
    [[nodiscard]] bool StoreInstalls(Store store) const;
    void SetCommunityRecipeLoader(std::function<std::optional<playden::runtime::CommunityRecipe>(const std::string& revision)> loader);
    // The admitted kit (the view CommunityRecipeFits checks requirements against); nothing: no kit.
    void SetKitView(std::optional<playden::runtime::VerifiedKitView> view);
    // The Install sheet opened (or Install was pressed): the catalog may be refreshed (it limits itself).
    [[nodiscard]] bool TakeCommunityRefreshRequest();
    // Every community revision a game's settings choose (wanted, saved or not), plus the ones still
    // pending in an open Install sheet or switch confirmation, for the cache's garbage collection.
    // Nothing when the game settings file could not be read: what is in use is not known.
    [[nodiscard]] std::optional<std::set<std::string>> CommunityChoicesInUse() const;
    // The community recipe a game's settings run with now (the wanted one, when it applies); nothing
    // for Playden's own recipe. Share uses it as the recipe the game is based on.
    [[nodiscard]] std::optional<playden::runtime::CommunityRecipeChoice> RecipeBaseFor(GameId id) const;
    // Where an imported recipe file came from. Web: a paired browser sent it over web access. GameFolder: the
    // playden/recipe.json in an imported game's folder, which the player chose to use when the game was added.
    enum class RecipeSource { Web, GameFolder };
    // A recipe file kept in the community recipe store as `revision` (community::PrepareImportedRecipe): the game uses
    // it now, and a notification on the TV says so. Returns the HTTP status and a sentence for the browser.
    // From the web, it keeps the player's changes that still apply, and only the game's own recipe is taken. From the
    // game's folder, it replaces the game's settings (Reset, then the recipe; the program the game was added with
    // stays only when the recipe names none), and the game it names doesn't have to be this one.
    std::pair<int, std::string> ImportRecipe(GameId id, const std::string& revision, RecipeSource source = RecipeSource::Web);
    // Live mode: an imported game just added whose folder has a playden/recipe.json, kept as `revision`. Once the library
    // lists the game, a dialog asks whether to use it; it says the game's settings will be replaced when the game
    // already has some (the folder was added before). Call before SeedGameProgram.
    void OfferFolderRecipe(GameId id, const std::string& revision);
    // Live mode: the playden/recipe.json in the folder of a game just added can't be used (`problem`, a sentence): a notice
    // says so, and the game is added without it.
    void NotifyFolderRecipeRefused(const ImportRequest& request, GameId id, const std::string& problem);
    // Live mode: pictures in the playden folder of a game just added can't be used as its title art (`problems`, one
    // sentence each): a notice says so, and the game is added with Playden's art for them.
    void NotifyFolderArtRefused(const ImportRequest& request, GameId id, const std::vector<std::string>& problems);
    // Whether the game's folder recipe question is waiting or open: its preparation waits for the answer.
    [[nodiscard]] bool FolderRecipeWaiting(GameId id) const;
    // The game on this console a kept recipe is for (its GameRef: a Steam game's app ID, an imported game's Steam app ID
    // or name key), among the installed games and the ones whose bottle Playden kept. Nothing, with an HTTP status and a
    // sentence for the browser, when no game or more than one is.
    std::optional<GameId> GameForRecipe(const std::string& revision, int* status, std::string* message);
    // The base the game's last "Export as recipe" was made from (RecipeBaseFor at that time).
    [[nodiscard]] std::optional<playden::runtime::CommunityRecipeChoice> ExportedRecipeBase(GameId id) const;
    // Why the wanted community recipe is not what the game runs with: the runtime's reason from the last
    // preparation when it gave one, else SelectRecipe's now. Empty when it is used or none is wanted.
    [[nodiscard]] std::string RecipeFallbackFor(GameId id) const;
    // The game's community recipes in the chooser's order: works, playable, broken, then untested; then
    // by votes (up − down), then by title.
    [[nodiscard]] std::vector<CommunityRecipeOffer> CommunityOffersFor(GameId id) const;
    // Another game's recipes in the same order (the linked game's, a search result's).
    [[nodiscard]] std::vector<CommunityRecipeOffer> CommunityOffersOf(const GameRef& game) const;
    // Search by game name (docs/community-recipes.md): the games with community recipes whose name matches the query
    // (playden::NameMatchesSearch), the game's own GameRef left out; by name, then store.
    bool SearchMatchesOwnGame(GameId id, std::string_view query) const;  // the game's own recipes match the search
    [[nodiscard]] std::vector<RecipeSearchResult> SearchRecipeGames(GameId id, std::string_view query) const;
    // The other game whose recipes the chooser lists beside the game's own (GameSettingsRecord::linked_game).
    [[nodiscard]] std::optional<GameRef> LinkedGameFor(GameId id) const;
    // Another game's recipe whose program isn't in this copy: "Made for <name> · <store>: <program> isn't in this copy,
    // so Playden's program is used." Empty for the game's own recipes and when the program is there.
    [[nodiscard]] std::string ProgramNoteFor(GameId id, const std::string& revision) const;

    // Sharing and votes. Requests for the sharing worker (live; fixture mode answers them itself),
    // its answers, and what it remembers about votes.
    [[nodiscard]] std::vector<SharingRequest> TakeSharingRequests();
    // Settings › Web access › Forget all, once; the controller tells web::Service.
    [[nodiscard]] bool TakeForgetWebBrowsers() { return std::exchange(forget_web_browsers_, false); }
    void ApplySharingResult(const SharingResult& result);
    void UpdateVoteMemory(playden::community::VoteState memory);
    // The console's firmware and Playden's version, sent with every share and vote.
    void SetSharingContext(std::string firmware, std::string playden_version);
    // A session of a game Playden started ended after played_seconds: Playden may ask how it ran
    // (community::NextFeedbackQuestion); with a community recipe in use the answer is also its vote.
    // `run_seconds`: how long the game itself ran (RuntimeLaunchView::run_seconds). A Steam CEG game that quit within
    // kDrmQuickExitSeconds of getting going asks instead whether to download its program again (once per game while
    // Playden runs): Steam's DRM stops a program it completed once that no longer passes, and completes it again only
    // as the depot has it.
    void NotifySessionEnded(GameId id, std::int64_t played_seconds, std::optional<double> run_seconds = std::nullopt);
    // A game Playden handed off to exited with an error before it got going (`message`: the runtime's reason, may be
    // empty). Playden already knows the answer to "Did it start?": it says the game couldn't start and offers Change
    // settings, Report the problem and Open logs instead of asking.
    void NotifyStartFailed(GameId id, std::string message);
    // As NotifyStartFailed, for a game its publisher refused because the player's account doesn't hold it yet (#1275):
    // a dialog titled "Activate <game> first" says the runtime's `message` (how to add it), with OK only, since
    // neither a setting nor a report gets past it.
    void NotifyPublisherNotActivated(GameId id, std::string message);
    // The community recipe revision (64 hex) the game's title plays with, by the runtime's
    // recipe_id and recipe_version; nothing for Playden's own.
    [[nodiscard]] std::optional<playden::community::RecipeRef> AppliedCommunityRecipe(GameId id) const;
    // The recipe "Your vote" in Game settings is for: the one the game was prepared with
    // (AppliedCommunityRecipe) once it is; the chosen one (RecipeBaseFor) before that.
    [[nodiscard]] std::optional<playden::community::RecipeRef> VoteTargetFor(GameId id) const;
    // What Share would do for a game now (the decision table, plan Phase 5 item 3).
    [[nodiscard]] playden::community::ShareDecision ShareDecisionFor(GameId id) const;

    [[nodiscard]] const State& state() const noexcept { return state_; }
    [[nodiscard]] const ViewData& view() const noexcept { return view_; }
    [[nodiscard]] const ViewData& route_view() const noexcept { return route_view_; }
    [[nodiscard]] std::vector<const Game*> visible_games() const;
    [[nodiscard]] std::string snapshot() const;
    [[nodiscard]] const std::string& last_error() const noexcept { return last_error_; }

private:
    std::filesystem::path fixture_directory_;
    std::filesystem::path profile_path_;
    ModelMode mode_ = ModelMode::Simulation;
    State state_;
    ViewData view_;
    ViewData route_view_;
    std::string last_error_;
    std::string pending_destructive_action_;
    // The game a live Uninstall or Remove from library confirmation acts on, fixed when it opens.
    std::optional<GameId> destructive_target_;
    std::vector<std::string> self_update_requests_;
    LiveDownloadServers download_servers_;
    std::vector<DownloadServerRequest> download_server_requests_;
    bool download_server_focus_choice_ = false;
    bool download_server_cancel_pending_ = false;
    bool download_server_test_requested_ = false;
    bool download_server_fixture_ = false;
    std::size_t drive_updates_done_ = 0, drive_updates_total_ = 0;  // what the corner notification last said
    bool manage_fixture_ = false;  // a Manage installed games scenario: Settings shows its rows in the fixture
    void refresh_download_servers(const std::string& focus = {});
    [[nodiscard]] std::string best_tested_download_server() const;
    [[nodiscard]] std::string download_server_choice_key() const;
    // The Playden update track in use: "stable", "beta" or "nightly" (Nightly only with nightly-updates on).
    [[nodiscard]] std::string update_track() const;
    static std::string update_track_title(const std::string& track);
    [[nodiscard]] bool download_server_test_allowed() const;
    std::string self_update_prompted_;   // "available 0.3.0" or "staged 0.3.0": each prompt shows once
    std::string pending_update_prompt_;  // a prompt waiting for the open dialog to close
    std::string self_update_offered_;    // the version the open "is available" dialog shows
    std::string self_update_skipped_;    // the version "Skip this version" asked for, until the service saved it
    bool kit_prompted_ = false;          // the kit was offered since its last check (a cancel doesn't offer it again)
    void show_update_prompt();
    void sync_self_update_job();
    void request_self_update_restart(const std::string& request = "restart");
    void close_game_modals();
    void open_release_notes(bool after_update);
    std::string selected_volume_id_;
    bool default_volume_saved_ = true;  // last install-service report, so a failed save is said once
    // Live: the drive chosen in the install sheet for this one install (empty: the default drive),
    // and whether the open storage picker chooses it rather than the default.
    std::string install_volume_id_;
    bool picking_install_volume_ = false;
    // Live: the content language chosen in the install sheet for this one install (empty: the one the
    // Settings download language resolves to for the game).
    std::string install_language_;
    std::map<GameId, bool> install_dlc_choice_;  // what the install sheet's player changed (on?), for this install only
    std::map<GameId, bool> manage_dlc_choice_;  // Manage DLC: what the player changed (on?) while the sheet is open
    // Workshop items (#856): each game's last listing (with the account generation it was read under), the games
    // waiting for one, the requests for the controller, and what the player changed (on?) while the sheet is open.
    std::map<GameId, std::pair<std::uint64_t, LiveWorkshopItems>> workshop_items_;
    std::set<GameId> workshop_loading_;
    std::vector<GameId> workshop_requests_;
    std::map<std::uint64_t, bool> workshop_choice_;
    bool page_under_install_sheet_ = false;  // while the page behind the install sheet is built
    // Live: the version (branch) chosen in the install sheet for this one install (empty: public).
    std::string install_version_;
    bool free_space_supported_ = true;
    std::vector<playden::runtime::SettingsPreset> settings_presets_;
    // Shipped and generated recipes by game (runtime::RecipeGame).
    std::map<GameId, playden::runtime::GameRecipe> recipes_;
    std::map<GameId, playden::runtime::GameRecipe> generated_recipes_;
    mutable std::map<GameId, playden::runtime::GameRecipe> simulated_recipes_;
    playden::runtime::KitCapabilities kit_;
    std::set<std::string> expanded_settings_sections_;
    std::string editing_setting_id_;
    // Game settings › Controller layout while it is open: the layout being edited (seeded from what the game uses now;
    // nothing is saved until the first change), the controller mode it is for, and what its sheets are editing.
    struct LayoutEdit {
        GameId game;
        std::string mode;
        playden::runtime::ControllerLayout layout;
        playden::runtime::LayoutInput input = playden::runtime::LayoutInput::kCross;
        int direction = -1;  // the stick direction the key picker edits; -1: the input's target
        layout::Tuning tuning = layout::Tuning::kDeadzone;  // what the values sheet sets
        std::string template_id;  // a template waiting for its confirmation
    };
    std::optional<LayoutEdit> layout_edit_;
    bool editing_append_ = false;  // the editor adds one library override to the list
    std::map<GameId, LiveGameSetup> game_setups_;
    std::vector<GameId> pending_program_scans_;
    std::set<GameId> requested_program_scans_;
    // Community recipes: the loader and the objects read so far (nothing: missing or refused), the
    // admitted kit's view and version, the Install sheet's refresh request, the bases exports were
    // made from, the Install sheet's pending choice and the chooser's game and context.
    std::function<std::optional<playden::runtime::CommunityRecipe>(const std::string&)> community_loader_;
    mutable std::map<std::string, std::optional<playden::runtime::CommunityRecipe>> community_objects_;
    std::map<std::string, playden::runtime::CommunityRecipe> synthetic_community_;  // simulation scenarios
    std::optional<playden::runtime::VerifiedKitView> kit_view_;
    std::optional<playden::runtime::KitVersion> kit_version_;
    bool community_refresh_requested_ = false;
    std::map<GameId, playden::runtime::CommunityRecipeChoice> exported_bases_;
    // A game's base: a preset (empty: Playden default) or a community recipe (its id set).
    struct BaseChoice {
        std::string preset_id;
        playden::runtime::CommunityRecipeChoice community;
        bool operator==(const BaseChoice&) const = default;
    };
    std::optional<BaseChoice> install_choice_;  // the Install sheet's Settings row, until Install
    GameId install_choice_game_;
    GameId chooser_game_;
    bool chooser_for_install_ = false;
    // The chooser's search: the results of a query (set), or one result's recipes (chooser_browse_ too). Both empty:
    // the game's own recipes (and its linked game's).
    std::optional<std::string> chooser_query_;
    std::optional<GameRef> chooser_browse_;
    // Other games' recipes as they apply to a game: with Playden's own program when theirs isn't in the copy
    // (runtime::UseOwnProgram), by game and revision. Rebuilt when asked, so they follow the game's programs.
    mutable std::map<std::pair<GameId, std::string>, playden::runtime::CommunityRecipe> adapted_community_;
    // The game a catalog revision is for (its object's when the catalog no longer lists it).
    [[nodiscard]] std::optional<GameRef> offer_game(const std::string& revision) const;
    // The game a chosen recipe is for, as a choice records it: empty when it is the game's own.
    [[nodiscard]] GameRef choice_game(GameId id, const std::string& revision) const;
    // A community recipe object as it applies to the game: another game's whose program isn't in this copy starts
    // the game's own (*missing names it); the object itself otherwise.
    [[nodiscard]] const playden::runtime::CommunityRecipe* applied_object(GameId id, const playden::runtime::CommunityRecipe& object,
                                                                         std::string* missing = nullptr) const;
    // A game-relative program's architecture in the game's copy, as far as Playden knows without reading the folder
    // here: the game's own launch entries (its recipe's architecture) and its scanned programs; empty when the copy
    // hasn't it. A live game not scanned yet counts as having it, built as `assumed` says (the recipe's).
    [[nodiscard]] std::string program_in_copy(GameId id, const std::string& program, const std::string& assumed) const;
    // "<name> · <store>" for another game.
    [[nodiscard]] std::string recipe_game_label(const GameRef& game) const;
    // The chooser's rows again (after a search, a result chosen, Back or Unlink), focused on focus when it is listed.
    void refresh_chooser(const std::string& focus);
    // Live: a scan of the game's folder when it has another game's recipe chosen, linked or shown (program_in_copy).
    void request_program_scan_for_other_recipes(GameId id);
    // A switch on an installed game waits for the player's confirmation.
    std::optional<BaseChoice> pending_switch_;
    GameId pending_switch_game_;
    std::string pending_switch_label_;
    [[nodiscard]] BaseChoice base_of(GameId id) const;
    // The recipe Playden itself picks (shipped, generated, the refused game's draft or a generic one).
    [[nodiscard]] const playden::runtime::GameRecipe& own_recipe(GameId id) const;
    // SelectRecipe for a wanted community recipe (null: none).
    [[nodiscard]] playden::runtime::RecipeSelection select_recipe(GameId id, const playden::runtime::CommunityRecipeChoice* wanted) const;
    [[nodiscard]] const playden::runtime::CommunityRecipe* community_object(const std::string& revision,
                                                                           playden::runtime::CommunityObjectState* state) const;
    // The recipe and preset a base gives the game (a community recipe that can't apply gives Playden's own).
    [[nodiscard]] const playden::runtime::GameRecipe& recipe_for_base(GameId id, const BaseChoice& base) const;
    // A base as the chooser previews it: a community recipe's own settings even when it can't apply
    // here (its refusal is shown apart); recipe_for_base is what the game would really run.
    [[nodiscard]] const playden::runtime::GameRecipe& candidate_recipe(GameId id, const BaseChoice& base) const;
    [[nodiscard]] const playden::runtime::SettingsPreset* preset_for_base(const BaseChoice& base) const;
    // A preset by id: a built-in one, then the player's. A player's preset that is gone is Playden default.
    [[nodiscard]] const playden::runtime::SettingsPreset* find_preset(const std::string& id) const;
    // What a change to the player's presets does to the games using one.
    enum class MyPresetFollow { kNone, kSettings, kDeleted };
    // edited: one game's new record, saved with the presets and rolled back with them; it doesn't follow again.
    playden::runtime::MyPresetChange commit_my_presets(
        std::vector<playden::runtime::MyPreset> next, const std::string& id, MyPresetFollow follow,
        const std::optional<std::pair<GameId, playden::runtime::GameSettingsRecord>>& edited = std::nullopt);
    // What a game's effective settings give a preset (runtime::PresetSettingsFromGame); false when they can't be built.
    bool preset_settings_from_game(GameId id, playden::runtime::PresetCapture capture,
                                   std::map<std::string, std::string>* settings) const;
    [[nodiscard]] const CommunityRecipeOffer* community_offer(GameId id, const std::string& recipe_id,
                                                              const std::string& revision = {}) const;
    // The Steam app ID another store's game uses for Steamworks: its own steam_appid.txt's (as the runtime last saw
    // it), else the one in Game settings; 0 when none. A Steam game's own app ID.
    [[nodiscard]] std::uint32_t steam_app_of(GameId id) const;
    // The GameRef whose community recipes the game gets (MatchingGameRef), and the one its shares are for
    // (SharingGameRef: an imported game without a Steam app ID shares under imported/<name key>).
    [[nodiscard]] std::optional<GameRef> community_ref(GameId id) const;
    [[nodiscard]] std::optional<GameRef> sharing_ref(GameId id) const;
    // The catalog's offers for the game's community_ref; null when none.
    [[nodiscard]] const std::vector<CommunityRecipeOffer>* community_offers(GameId id) const;
    // Why a community recipe can't apply to the game now (CommunityRecipeFits with the title's kit); empty when it can.
    [[nodiscard]] std::string community_refusal(GameId id, const CommunityRecipeOffer& offer) const;
    // "Playden default", a preset's name, or "Community: <title>".
    [[nodiscard]] std::string base_name(GameId id, const BaseChoice& base) const;
    // A newer revision of the game's chosen community recipe than the one it runs (or chose).
    [[nodiscard]] const CommunityRecipeOffer* updated_offer(GameId id) const;
    [[nodiscard]] bool title_made(GameId id) const;  // the game has a PS5 title (live) or is installed (fixtures)
    [[nodiscard]] std::vector<std::string> install_sheet_actions(GameId id) const;
    void open_install_sheet(GameId id, std::vector<std::string> actions);
    void open_chooser(GameId id, bool install);
    // The chooser's rows for a game: Playden default, its community recipes, the other presets.
    [[nodiscard]] std::vector<std::string> chooser_actions(GameId id, bool install, int* focused) const;
    // A chooser row's recipe: from the catalog, or from its object (a chosen revision the catalog no longer lists).
    [[nodiscard]] std::optional<CommunityRecipeOffer> chooser_offer(GameId id, const std::string& revision) const;
    // The offer's thumbs with this console's own accepted vote counted while the catalog's totals predate it.
    void add_own_vote(CommunityRecipeOffer* offer) const;
    [[nodiscard]] BaseChoice chooser_current(GameId id) const;
    // Makes base the game's (or the Install sheet's) choice; a switch on an installed game that involves a
    // community recipe asks first, unless confirmed.
    void choose_base(GameId id, const BaseChoice& base, bool confirmed);
    // The game's record moves onto base (no dialog, no save): a community switch drops what no longer applies and keeps
    // the rest of the player's changes; between presets, the changes are cleared.
    void set_base(GameId id, const BaseChoice& base, const std::vector<playden::runtime::DroppedOverride>& dropped,
                  bool community);
    void build_recipe_comparison(GameId id, const CommunityRecipeOffer& offer);
    void seed_community_scenario(bool offline);
    // My presets in Choose settings and Game settings: the Triangle menu on a preset's row, the keyboard that names one
    // (Save as my preset… when editing_target_id_ is empty, else Rename… of that preset), and the dialog after a change.
    void open_my_preset_menu(const std::string& id);
    void start_my_preset_save();
    void commit_my_preset_name();
    void finish_my_preset_change(GameId game, const playden::runtime::GameSettingsRecord& before);
    void show_my_preset_dialog(std::string title, std::string body);
    void show_my_preset_refusal(const playden::runtime::MyPresetChange& change, const std::string& title);
    void seed_my_presets_scenario(const std::string& name);
    // Sharing: the Share sheet's draft, what it compares and sends, and the votes it offers.
    struct ShareDraft {
        GameId game;
        playden::community::ShareDecision decision;
        playden::community::ShareChoice answer = playden::community::ShareChoice::kNone;  // kAskPlayer: the radio
        std::optional<playden::community::RecipeRef> based_on;
        std::string base_title, base_author;
        std::string title;
        std::string changes;   // the Changes list against Playden default or the base recipe
        std::string sent;      // what is sent: program, graphics and the changes
        // The attempt's Idempotency-Key once the worker made one: Try again sends it back.
        std::string idempotency_key;
        std::uint64_t ticket = 0;  // the request in flight; 0 none
        std::string error;
        // Nothing to share: the recipe the game matches, for a thumbs up.
        std::optional<playden::community::RecipeRef> vote_offer;
        std::string vote_title;
        bool nothing_new = false;
    };
    std::optional<ShareDraft> share_;
    // The vote sheet: its recipe revision, the game, and the answer being made.
    struct VoteDraft {
        GameId game;
        playden::community::RecipeRef recipe;
        std::string recipe_title;
        std::string vote;         // up or down; empty until the player chooses
        std::string reason;       // down only
        std::string reason_text;  // what "Other" was, typed by the player (sent with Other only)
        std::uint64_t ticket = 0; // the vote is sending: the sheet waits for its answer
        std::string error;        // why the last send failed: Send reads Try again
    };
    std::optional<VoteDraft> vote_;
    // Game settings › How did this recipe run?: a vote still sending ("sending") or that failed ("failed"), per game.
    std::map<GameId, std::string> vote_status_;
    // The feedback sheet: "How did it run?" (or "Did it start?") and the test report it sends.
    struct FeedbackDraft {
        GameId game;
        bool short_session = false;  // asks "Did it start?"
        bool after_play = false;     // the prompt after a session, not Share feedback…
        bool from_failure = false;   // Report the problem from "couldn't start": no question to go back to
        bool retest = false;         // asks "Did the fix work?" about a game the list has as fixed (Fix shipped)
        std::string fixed_in;        // the release with the fix, as the list says it
        std::string step = "ask";    // ask, good or problems
        std::string result;          // works, partial, broken or no-start
        std::string reason;          // a problem's reason (the vote reasons)
        std::string reason_text;     // what "Other" was, typed by the player (optional; sent with Other only)
        std::string details;         // What happened, optional
        // The logs go with every report unless the player leaves them out of one that works (a problem always has them).
        bool attach_logs = true;
        bool recipe_offer = false;   // the settings count as a recipe (program, arguments, controls...)
        bool share_recipe = false;   // and the player wants them shared after the report
        std::optional<playden::community::RecipeRef> recipe;  // the community recipe in use: the answer votes for it
        std::string recipe_title;
        std::string kit, settings;   // the feedback memory's keys
        std::uint64_t ticket = 0;
        std::string error;
        std::string idempotency_key;
    };
    std::optional<FeedbackDraft> feedback_;
    struct FeedbackPrompt { GameId game; std::int64_t played_seconds = 0; std::int64_t queued_at = 0; };
    std::vector<FeedbackPrompt> feedback_prompts_;  // sessions that may ask, oldest first
    std::vector<SharingRequest> pending_sharing_requests_;
    std::map<std::uint64_t, playden::community::CastVote> votes_in_flight_;  // by ticket
    std::set<std::uint64_t> feedback_votes_;  // votes sent with a report: no notice of their own
    std::uint64_t next_sharing_ticket_ = 0;
    std::string sharing_playden_version_;
    std::uint64_t simulated_submissions_ = 0;
    void open_share_sheet(GameId id);
    void refresh_share_sheet();
    void send_share();
    void open_share_privacy();
    void open_vote_sheet(GameId id, const playden::community::RecipeRef& recipe);
    void send_vote();
    void dismiss_vote();
    void show_feedback_prompt();
    void start_account_link();
    void apply_account_answer(SharingRequestKind kind, const SharingResult::AccountAnswer& answer);
    void account_link_tick();
    void open_feedback(GameId id, bool short_session, bool after_play);
    // "Did the fix work?" after a session of a game the list has as Fix shipped, once per game and Playden version.
    void open_retest(GameId id);
    // This Playden's version as the retest memory keys it ("0.12.1", "0.12.1-beta.2"): no build metadata; empty when
    // not known. In synthetic data, a fixture release.
    std::string running_playden_version() const;
    // Whether this Playden has the fix the list names: running fixed_in or newer (true when the list names no release).
    bool has_compat_fix(const CommunityListing& listed) const;
    bool retest_due(GameId id) const;
    [[nodiscard]] std::vector<std::string> feedback_actions() const;
    void send_feedback();
    void open_feedback_privacy();
    void note_feedback(const FeedbackDraft& draft, bool answered);
    [[nodiscard]] std::string feedback_settings(GameId id) const;
    [[nodiscard]] std::string feedback_kit() const;
    [[nodiscard]] bool changes_worth_sharing(GameId id) const;
    // Shared as: what is credited now (an unlinked account or an empty name credits nobody), its label, the picker.
    [[nodiscard]] playden::ShareAs share_as_effective() const;
    [[nodiscard]] std::string share_as_label() const;
    [[nodiscard]] std::vector<std::string> share_as_actions() const;
    void set_share_as(playden::ShareAs share_as);
    std::optional<playden::ShareAs> pending_share_as_;  // chosen once its name is typed or its account linked
    void request_submission_status(GameId id, bool force);
    std::optional<playden::runtime::CommunityRecipe> build_community_recipe(GameId id) const;
    // What a share sends: the recipe with its program, or (settings_only, ShareDecision::settings_only) a settings-only
    // recipe made from the game's settings-only base (runtime::BuildSettingsOnlyRecipe).
    std::optional<playden::runtime::CommunityRecipe> build_shared_recipe(GameId id, bool settings_only) const;
    // The Changes list between the game's base (Playden default without one) and its effective settings,
    // and whether anything, or the program or graphics, differs; program_changed: whether the player changed a row
    // that chooses the program or how it starts (runtime::IsProgramRow). program_path: the program by its path in the
    // game folder (a report, which a recipe is made from) rather than its file name (the Share sheet).
    std::string share_changes(GameId id, const std::optional<playden::community::RecipeRef>& base, bool* differs,
                              bool* program_or_graphics, bool* program_changed = nullptr, bool program_path = false) const;
    [[nodiscard]] std::string community_title(GameId id, const std::string& recipe_id, const std::string& revision) const;
    [[nodiscard]] std::string vote_words(const playden::community::CastVote* vote) const;
    [[nodiscard]] std::vector<std::string> share_actions() const;
    [[nodiscard]] std::vector<std::string> vote_actions() const;
    [[nodiscard]] bool sheet_open(const std::string& id) const;
    void close_sheet(const std::string& id);
    void record_vote_locally(const playden::community::CastVote& vote);
    std::filesystem::path recipe_export_directory_;
    std::string console_firmware_;
    std::filesystem::path game_settings_file_;
    std::map<GameId, playden::runtime::GameSettingsRecord> saved_game_settings_;
    // The player's presets (SetMyPresetsFile); unavailable: the file couldn't be read or set aside, so none are shown
    // and none are saved.
    std::filesystem::path my_presets_file_;
    std::vector<playden::runtime::MyPreset> my_presets_;
    bool my_presets_unavailable_ = false;
    // The player's layout templates (SetMyTemplatesFile), with the same unavailable rule; the menu's template, and
    // whether the "Template name" keyboard renames it (else it saves the layout as a new one).
    std::filesystem::path my_templates_file_;
    std::vector<playden::runtime::MyTemplate> my_templates_;
    bool my_templates_unavailable_ = false;
    std::string my_template_menu_id_;
    bool my_template_renaming_ = false;
    bool gog_store_enabled_ = false;
    bool epic_store_enabled_ = false;
    bool ea_store_enabled_ = false;
    bool nightly_updates_enabled_ = false;
    bool update_track_fixture_ = false;  // the update-track scenario: the Updates picker without a live update service
    std::map<Store, bool> store_installs_;  // stores set with SetStoreInstalls; the rest use the default
    // The gog-sign-in dialog was opened and its sign-in not yet ended: closing the dialog (or losing it) ends it.
    bool gog_sign_in_open_ = false;
    bool epic_sign_in_open_ = false;
    std::function<std::optional<std::string>()> my_preset_uuid_;
    std::function<std::int64_t()> my_preset_now_;
    std::string my_preset_menu_id_;  // the preset whose Triangle menu (or its Delete dialog) is open
    bool settings_save_failed_ = false;
    bool settings_load_failed_ = false;
    std::optional<playden::runtime::GameSettingsRecord> settings_opened_record_;  // for the close toast
    std::string editing_target_id_;
    std::uint64_t challenge_generation_ = 0;
    std::uint64_t cancelled_challenge_generation_ = 0;
    std::uint64_t next_collection_serial_ = 1;
    std::uint64_t next_job_serial_ = 1;
    bool controller_seen_ = false;  // a connected controller has been reported this run
    std::vector<ServiceRequest> pending_service_actions_;
    std::optional<SignInCredentials> pending_credentials_;
    std::optional<std::string> pending_guard_code_;
    std::uint64_t editor_serial_ = 0;
    bool system_keyboard_available_ = false;
    std::vector<InstallRequest> pending_install_requests_;
    std::vector<ImportRequest> pending_import_requests_;
    std::vector<GameId> pending_runtime_prepare_requests_;
    std::vector<GameId> pending_prepare_next_requests_;
    std::vector<GameId> pending_prepare_cancels_;
    // Waiting games the player canceled that the runtime still lists: Queue hides them until it doesn't.
    std::vector<GameId> prepare_cancel_asked_;
    std::vector<LiveCompletedPreparation> pending_prepared_dismissals_;
    bool pending_prepared_clear_ = false;
    // Asked of the runtime and not carried out yet: finished preparations dismissed, a game moved first.
    std::vector<LiveCompletedPreparation> prepared_dismissed_;
    std::optional<GameId> prepare_next_asked_;
    std::vector<GameId> pending_runtime_play_requests_;
    std::map<GameId, std::string> pending_runtime_setup_programs_;
    std::map<GameId, playden::runtime::OnlineLaunch> pending_runtime_online_launches_;
    std::set<GameId> pending_runtime_untested_seen_;
    std::string setup_program_choice_;  // Run launcher or setup: the program the confirmation names
    bool pending_runtime_cleanup_ = false;
    bool pending_share_runtime_ = false;
    std::optional<std::uint64_t> runtime_shares_seen_;  // results already shown; unset until the first snapshot
    bool library_catalog_received_ = false;
    std::set<Store> catalog_sources_;  // stores whose library arrived at least once
    std::map<Store, std::uint64_t> library_revisions_;  // LibraryRevision
    playden::PlayHistory play_history_;  // live: SetPlayHistory's, applied to each library load
    // The sign-in screen shows because Steam's saved sign-in failed to restore, not for a sign-in the player started.
    bool restore_failed_sign_in_ = false;
    std::set<Store> loading_sources_;  // stores whose library is loading now
    std::set<Store> answered_sources_;  // stores whose library answered at least once (loaded or failed)
    // Live install events become notifications; the first snapshot is restored history, not an event.
    bool live_installs_seen_ = false;
    std::map<GameId, JobState> live_job_states_;
    std::set<GameId> live_update_jobs_;  // the live jobs that are updates, as last projected
    std::set<GameId> live_dlc_jobs_;     // of those, the DLC changes
    std::set<GameId> live_workshop_jobs_;  // of those, the Workshop items jobs
    std::set<GameId> live_move_jobs_;    // the live jobs that are moves, as last projected
    std::set<GameId> canceled_updates_;  // updates the player canceled, until their job ends
    std::set<GameId> live_installed_ids_;
    std::set<GameId> pending_uninstalls_;
    std::vector<GameId> pending_kept_delete_requests_;
    std::vector<std::string> pending_leftover_delete_requests_;
    int leftover_delete_ticks_ = 0;
    std::vector<std::pair<GameId, MaintenanceKind>> pending_maintenance_requests_;
    std::vector<GameId> pending_activity_requests_;
    std::vector<GameId> pending_trophy_requests_;
    std::set<GameId> trophy_loaded_;
    std::set<GameId> trophy_in_flight_;
    GameId trophy_visit_game_;
    // Games whose Game actions asked the console whether they run, for Move to…; cleared by the game's next runtime update.
    std::set<GameId> move_activity_asked_;
    std::vector<PublisherRequest> pending_publisher_requests_;
    // The publisher sign-in screen: where Cancel returns to, the game it starts once signed in,
    // and when it saw the sign-in succeed (it closes two seconds later).
    Route publisher_return_route_ = Route::Settings;
    std::string publisher_return_focus_;
    GameId publisher_play_game_;  // invalid: none
    std::int64_t publisher_signed_in_at_ = -1;
    [[nodiscard]] const LivePublisher* find_publisher(const std::string& slug) const;
    [[nodiscard]] const LivePublisher* publisher_of(GameId id) const;
    // The publisher whose launcher the game starts beside, which Steam features = Online leaves out.
    [[nodiscard]] const LivePublisher* launcher_publisher(GameId id) const;
    void begin_publisher_sign_in(const std::string& slug, GameId play_game);
    void leave_publisher_sign_in(bool signed_in);
    void settle_publisher_sign_in();
    bool uninstall_delete_saves_ = false;  // the uninstall dialog's choice
    std::optional<bool> playden_removal_request_;  // Uninstall Playden asked for: keep_saves
    bool remove_playden_delete_saves_ = false;  // its dialog's "Delete saves too"
    std::set<GameId> kept_selected_;  // the kept game data manager's checked games
    std::set<GameId> kept_batch_;     // kept data deletions the corner notice counts, until they all end
    std::set<std::string> leftover_selected_;  // the leftover titles manager's checked title IDs
    // Manage installed games: each tab's checked games, order and focus, kept while the screen is open.
    struct ManageTabState {
        std::set<GameId> selected;
        std::set<GameId> listed;  // Updates: games listed so far; each is checked when it first shows up
        bool by_played = false;   // false: largest first (download size on Updates); true: never played, then the oldest
        std::string focus;        // the row focused when the player switched away
        std::string list_focus;   // the game row the focus left for the footer
    };
    std::map<ManageTab, ManageTabState> manage_tabs_;
    Route manage_return_route_ = Route::Settings;  // where Circle returns: Settings, or the storage-full sign-in
    std::string manage_return_focus_;              // the row that opened the screen
    int manage_focus_index_ = 0;       // the focused row's place, to stay near it when that game goes
    // Games uninstalled together from the Installed games list: Queue follows them, so they post
    // no notice of their own when they finish, and a stop is a corner notice, not a dialog.
    std::set<GameId> batch_uninstalls_;
    std::map<GameId, std::string> uninstall_titles_;  // names of games being uninstalled, for once they are gone
    // Steam games still being uninstalled when their account signed out: how they end is not listed.
    std::set<GameId> previous_account_uninstalls_;
    std::string manage_message_;  // the Uninstall tab's note when a confirmed uninstall could not start
    // Move: the drive the checked games go to (each moves from where it is), and the game a drive is being
    // chosen for from its page's Maintenance (none: the Move tab's Move to).
    std::string manage_move_volume_id_;
    GameId move_picker_game_;
    std::string manage_move_from_id_;  // Move: only the games on this drive are listed; empty lists every drive
    std::string manage_uninstall_from_id_;  // Uninstall: only the games on this drive are listed; empty lists every drive
    bool rebuilding_overlay_ = false;  // rebuild_view is building the screen under an open sheet
    struct StoreFacts {
        std::string description;
        std::vector<std::string> genres;
        std::string controller_support;
        bool vac = false;
        std::string drm_notice;
        std::string account_notice;
        std::optional<std::uint64_t> size_estimate;
    };
    // The store says the game uses Valve Anti-Cheat (known once its details were fetched this run).
    [[nodiscard]] bool uses_vac(GameId id) const;
    std::map<GameId, StoreFacts> store_facts_;  // live: from the Steam store, applied over library refreshes
    std::vector<GameId> ready_prompts_;  // games to announce as ready to play, oldest first
    // settings_game: a game whose refusal Game settings can get past; the dialog offers it.
    struct AlertPrompt {
        std::string title;
        std::string body;
        GameId settings_game;
        bool launcher_hint = false;
        bool start_failed = false;  // "<game> couldn't start": titled when shown, once the library names the game
        bool drm_restore = false;  // "<game> quit right after it started": offers to download its program again
        bool not_activated = false;  // "Activate <game> first": the publisher's account doesn't hold the game yet
        // "Use the recipe in the game's folder?" for settings_game: the kept recipe's revision. Titled when shown, once
        // the library names the game.
        std::string folder_recipe;
        bool folder_recipe_replaces = false;  // the game had settings when it was added
        std::string suggestion;  // a runtime::LogSuggestion id: offers its setting
    };
    // The folder recipe question open now, until the player answers it (Circle is Don't use it). Dialogs closed without
    // an answer (a page that clears them) put it back in the queue.
    GameId folder_recipe_game_;
    std::string folder_recipe_revision_;
    bool folder_recipe_replaces_ = false;
    // Games whose start failure has its own dialog, and when (clock seconds): the runtime's "Could not start" for that
    // failure, arriving within a minute, raises no notice too. Older marks are for an outcome long past.
    std::map<GameId, std::int64_t> start_failures_told_;
    std::set<GameId> drm_restores_offered_;  // games asked whether to download their DRM program again, once per run
    // Sessions that quit at once, of games whose files' facts aren't known yet (Playden just started): they wait for
    // the generated recipes and the installs, then ask as NotifySessionEnded would have. By game: played, ran seconds.
    std::map<GameId, std::pair<std::int64_t, double>> quick_exits_waiting_;
    bool generated_recipes_seen_ = false;
    bool installs_seen_ = false;
    void resolve_quick_exits();
    // A game Playden handed off didn't start: its "Did it start?" is answered, and the runtime's notice for it is quiet.
    void settle_start_failure(GameId id);
    GameId alert_settings_game_;  // the game the open failure dialog's "Game settings" opens
    std::string alert_suggestion_;  // the open dialog's AlertPrompt::suggestion
    bool suggestion_shown_ = false;
    // Saves one setting of the game and starts it. A setting that can't be saved is put back and told (`failed`).
    void change_setting_and_play(GameId game, const std::string& setting, const std::string& value, const std::string& failed);
    // Games refused at Prepare whose program or "Try anyway" the player changed since: their page
    // no longer shows the old refusal.
    std::set<GameId> rechosen_after_refusal_;
    // Launches that stopped before their store's library arrived (a start from Home reported when Playden
    // starts): told once the game's name is known.
    std::map<GameId, std::string> pending_play_stops_;
    void tell_play_stopped(GameId id, const std::string& reason);
    // Tells the launches of the store's games that waited for its library (pending_play_stops_).
    void tell_pending_play_stops(Store store);
    // Game settings asked for on a game not set up yet: it opens once preparing makes a draft or a title.
    std::set<GameId> settings_after_prepare_;
    void open_settings_after_prepare();
    std::vector<AlertPrompt> alert_prompts_;  // failures waiting for an OK, oldest first
    std::filesystem::path log_directory_;
    std::vector<CloudRequest> pending_cloud_requests_;
    std::map<GameId, CloudStatus> settled_cloud_;  // each game's last settled Cloud state, for notices
    // The Runtimes tab's batch: the games still to send, in order, and the one at work. One at a time, so free space
    // is checked before each. Not kept across runs: what didn't finish stays listed on the tab.
    std::vector<std::pair<GameId, MaintenanceKind>> runtime_batch_;
    std::optional<std::pair<GameId, MaintenanceKind>> runtime_batch_current_;
    std::int64_t runtime_batch_sent_at_ = 0;
    std::size_t runtime_batch_total_ = 0;
    std::size_t runtime_batch_failed_ = 0;
    PreparationQueue runtime_queue_;  // the runtime's own queue, before the batch's waiting games are added to it
    GameId ready_prompt_game_;  // the game the "ready to play" dialog is about
    std::vector<GameId> update_ready_prompts_;  // games Play updated, whose "is ready" dialog hasn't opened yet
    GameId update_ready_game_;  // the game the open "is ready" dialog is about
    GameId quit_sync_game_;     // Play quits to Home once this game's saves are in step
    GameId finish_setup_game_;  // the game whose Finish setup (or ready dialog's Play) asked for the quit
    std::string quit_wait_title_;   // the dialog a quit to Home waits in while a game is prepared
    std::string live_log_topic_;
    GameId live_log_game_;
    bool details_primary_pending_ = false;  // live Details: move focus to the first action once known
    // Live start (always a return from a game, which closed Playden): Home lands on the game played last until the
    // player presses anything.
    bool home_landing_pending_ = false;
    // Settings: the last focused row, so focus stays nearby when that row goes away.
    int settings_focus_index_ = 0;
    int queue_focus_index_ = 0;  // Queue: the focused row's place, for when that row goes away
    bool queue_shown_ = false;   // Queue was on screen at the last rebuild
    std::string queue_return_focus_;  // Queue: the row a game page was opened from, focused again on Back
    std::string friends_return_focus_;  // Friends: the friend a game page was opened from, focused again on Back
    std::uint64_t join_friend_ = 0;     // the Join sheet's friend
    std::set<std::uint64_t> invite_choice_;  // the Invite sheet's friends
    // Install sheet size checks by (game, branch, language): asked and not answered, and the answers.
    using SizeCheckKey = std::tuple<GameId, std::string, std::string, std::vector<GameId>>;
    std::vector<SizeCheckRequest> size_checks_;
    std::set<SizeCheckKey> size_checks_running_;
    std::set<SizeCheckKey> size_checks_answered_;
    std::set<SizeCheckKey> size_checks_failed_;  // not asked again until the sheet reopens
    std::map<SizeCheckKey, MeasuredInstallSize> measured_sizes_;
    std::string settings_focus_section_;

    struct OrganizationJournalEntry {
        playden::OrganizationSnapshot before;
        playden::OrganizationSnapshot after;
        bool reset = false;
        bool selected = false;
        std::size_t bytes = 0;
    };
    std::uint64_t next_persistence_load_token_ = 0;
    std::uint64_t organization_account_ = 0;
    std::uint64_t organization_revision_ = 0;
    std::uint64_t organization_saved_revision_ = 0;
    std::uint64_t preferences_revision_ = 0;
    std::uint64_t preferences_saved_revision_ = 0;
    PersistenceLoadToken organization_load_token_;
    PersistenceLoadToken preferences_load_token_;
    bool organization_load_pending_ = false;
    bool organization_load_failed_ = false;
    bool organization_save_failed_ = false;
    bool organization_journal_full_ = false;
    bool organization_save_suppressed_ = false;
    bool preferences_load_pending_ = false;
    bool preferences_loaded_ = false;
    LiveWebAccess web_access_;
    bool forget_web_browsers_ = false;
    bool preferences_load_may_apply_ = false;
    bool preferences_load_failed_ = false;
    bool preferences_save_failed_ = false;
    bool persistence_retry_requested_ = false;
    bool force_organization_reset_ = false;
    bool force_organization_selection_ = false;
    bool force_preferences_reset_ = false;
    std::size_t organization_journal_bytes_ = 0;
    std::vector<OrganizationJournalEntry> organization_journal_;
    playden::OrganizationSnapshot captured_organization_;
    playden::OrganizationSnapshot persisted_organization_;
    playden::Preferences captured_preferences_;
    // Per store, kept when its account leaves: the update check's revisions and the controller's request.
    struct UpdateCheckBook {
        std::uint64_t revision = 0;
        std::uint64_t saved_revision = 0;
        bool requested = false;
        std::optional<bool> waiting;  // asked (true: by the player) before the store's saved check was read
    };
    std::map<Store, UpdateCheckBook> update_check_books_;
    std::map<GameId, GameUpdate> update_check_early_;  // results before their store's saved check was read
    std::map<GameId, std::uint64_t> update_sizes_running_;          // asked, with the target then saved
    std::set<std::pair<GameId, std::uint64_t>> update_sizes_ended_;  // answered without a size: not asked again
    std::set<std::pair<GameId, std::uint64_t>> update_sizes_newer_;  // measured targets Steam was asked about again
    // An update's size as the screens say it: the download, "Checking size…" while it is measured, else "Size unknown".
    [[nodiscard]] std::string update_size_text(GameId id) const;
    // What an update needs on its game's drive, as its request carries it for the drive to reserve: the changed files'
    // bytes it stages beside the game, when measured; empty while unknown (the download checks the room itself).
    [[nodiscard]] std::optional<std::uint64_t> update_reserve_bytes(GameId id) const;

    // The screen opened (`forced` false: only a store whose last full check is a day old) or Check for updates:
    // every store with an account, or one.
    void request_update_check(bool forced);
    void request_store_update_check(Store store, bool forced);
    // The shown fields of the update check, from its stores.
    void summarize_update_check();
    // The stores of the update check that `which` picks, as the screens name them ("Steam", "Steam and GOG"),
    // Steam first; no store with an account: "Steam". `checked_at` gets their oldest full check (0: one never).
    [[nodiscard]] std::string update_check_names(bool (*which)(const StoreUpdateCheck&),
                                                 std::int64_t* checked_at = nullptr) const;
    // A game's update as its store answered it: kept when there is one, dropped otherwise.
    void set_saved_update(GameId id, const GameUpdate& update);
    void load_fixtures();
    void load_profile();
    bool save_profile();
    // Raises saved settings that are behind their prepared PS5 title's settings revision above it; true when one was.
    bool lift_settings_behind_titles();
    GameId import_page_asked_;  // the imported game whose open page has asked whether it runs
    void reset_default_state();
    void rebuild_view();
    void activate();
    void cancel();
    void move(int delta_x, int delta_y, bool repeat = false);
    void move_content(int delta_x, int delta_y);
    [[nodiscard]] bool tab_bar_shown() const;
    bool move_settings(int delta_x, int delta_y);
    bool move_saves(int delta_x, int delta_y);
    // The Saves tab's games, in name order, after the filter when `filtered`.
    [[nodiscard]] std::vector<GameId> save_games(bool filtered) const;
    [[nodiscard]] std::vector<GameId> saves_awaiting_account() const;
    void ask_upload_all();
    void open_saves();
    void settle_quit_sync(GameId id, std::optional<CloudStatus> status);
    void quit_to_home();
    void change_route(int delta);
    void open_modal(ModalEntry modal);
    void prepare_next(GameId id);
    void cancel_preparations(std::vector<GameId> ids);
    void set_preparation_paused(bool paused);
    void close_modal();
    void open_details_from_queue(GameId id);
    void start_editor(std::string purpose, std::string value, bool secret = false);
    // Sign-in screen: opened in the remembered method, its actions, and the form's secrets wiped.
    void open_sign_in(bool reauthenticate = false);
    bool sign_in_action(const std::string& action_name);
    void submit_fixture_sign_in();
    void clear_sign_in_secrets();
    void set_route_focus(std::string key);
    // Steam Guard codes: five characters, uppercase.
    void normalize_editor();
    void commit_editor();
    void show_setting_validation(std::string message, std::string detail);
    void advance_jobs();
    // Game settings opens on a summary (the preset, the player's changes, actions); Change settings… opens the list.
    [[nodiscard]] std::vector<std::string> game_settings_actions() const;
    [[nodiscard]] std::vector<std::string> game_settings_list_actions() const;
    [[nodiscard]] std::vector<std::string> controller_panel_actions() const;
    void build_controller_card(GameId game, const playden::runtime::EffectiveSettings& values);
    void build_hold_preview(const playden::runtime::EffectiveSettings& values);
    // Touchpad hold back to Off or Switch to Mouse: the template goes, and one a recipe or preset sets is turned off.
    void clear_held_layout();
    void ask_controller_reset();
    void reset_controller_settings();
    // One line per change the player made (Reset's rule): the summary's rows, in catalogue order.
    struct SettingsSummaryLine {
        std::string key;    // summary-<setting id>, summary-buttons, summary-tuning
        std::string id;     // the setting, or empty for Button mapping and Controller tuning
        std::string label;
        std::string value;
        playden::runtime::SettingGroup group = playden::runtime::SettingGroup::kGame;
    };
    [[nodiscard]] std::vector<SettingsSummaryLine> settings_summary(GameId id) const;
    // Kept game data: kept saves and leftover PS5 titles in one manager (Settings › Games › Kept game data).
    [[nodiscard]] std::vector<std::string> kept_manager_actions() const;
    void refresh_kept_manager();
    void update_kept_notice();
    void queue_kept_delete(GameId id);
    void open_kept_delete_confirmation();
    [[nodiscard]] bool leftover_queued(const std::string& title_id) const;
    [[nodiscard]] bool kept_queued(GameId id) const;
    // The Import sheet: Look for games, then the candidates grouped by drive (headings never take
    // the focus), then Close. Opened from Startup, Home's empty state and Settings › Games.
    [[nodiscard]] std::vector<std::string> import_sheet_actions() const;
    [[nodiscard]] const LiveImportCandidate* import_candidate(const std::string& key) const;
    void open_import_sheet();
    void refresh_import_sheet();
    void move_import_sheet(int delta);
    void look_for_games();
    std::string import_programs_key_;  // the candidate whose program list is open
    std::map<GameId, std::string> imported_programs_;  // UpdateImportedPrograms
    bool imported_programs_known_ = false;             // the first UpdateImportedPrograms came
    // The import wizard. Step 1 (surface import-choice), for the program picked in the open program
    // list: play the game from its folder, or Copy to storage. Step 2 (surface import-storage):
    // the drive the game goes to, for that program's folder or for a game already added
    // (import_choice_game_ valid: its page's Copy to storage opens step 2 directly).
    void open_import_choice(std::size_t program);
    void open_import_storage(GameId game = {});
    void choose_import(const std::string& action);
    void choose_import_volume(const std::string& volume_id);
    // Sends the add of the open program list's folder with the transfer to start once it has its
    // game, and returns to the Import sheet.
    void add_import_candidate(const std::string& key, std::optional<ImportRequestKind> then, const std::string& volume_id);
    // What the wizard imports: the candidate (step 1 from the program list) or the game added
    // already, its size and the volume its files are on now.
    struct ImportSubject {
        const LiveImportCandidate* candidate = nullptr;
        std::string title;
        std::string volume;
        std::uint64_t bytes = 0;
        bool ascii_ok = true;
    };
    [[nodiscard]] ImportSubject import_subject() const;
    // Why a drive can't take the game in step 2 (empty: it can), and its words there.
    [[nodiscard]] std::string import_volume_blocker(const ImportSubject& subject, const Volume& volume) const;
    // An add sent to the Local store waits for its game: then the copy or move chosen with it is sent
    // and its page opens.
    struct PendingImport {
        std::optional<ImportRequestKind> then;  // CopyIntoPlayden or MoveIntoPlayden
        std::string volume_id;                  // the copy's install volume
        Route from = Route::Startup;            // where the Import sheet was open
    };
    void settle_pending_imports();
    void start_import_transfer(GameId id, ImportRequestKind kind, const std::string& volume_id);
    void open_game_page(GameId id);
    // Imported games playing in place from their folder (State::external_games), and a copy running.
    [[nodiscard]] const LiveExternalGame* external_game(GameId id) const;
    [[nodiscard]] const Job* import_copy_job(GameId id) const;
    // A game whose setup waits for its program (LiveGameSetup::steam_choices): the sheet that asks,
    // installers and tools last, and the choice, which sets the game up again.
    void open_steam_programs(GameId id);
    // Run launcher or setup: the game folder's programs, then a confirmation.
    void open_setup_programs();
    void choose_steam_launch(GameId id, const std::string& program);
    std::vector<LaunchProgram> steam_programs_shown_;
    std::set<GameId> steam_programs_asked_;  // games whose waiting setup asked once already
    GameId steam_programs_game_;
    std::size_t import_program_index_ = 0;
    bool import_program_chosen_ = false;  // the program was clear (ClearGameProgram): its list was skipped
    GameId import_choice_game_;
    std::map<std::string, PendingImport> pending_imports_;  // by candidate key
    // Live: a copy or move asked for whose job (or finished move) isn't listed yet; its page shows it starting.
    std::map<GameId, ImportRequestKind> import_transfers_starting_;
    // Why the latest add of a folder was refused, by candidate key: its row on the Import sheet says it
    // (a dialog waits until the sheet closes).
    std::map<std::string, std::string> import_failures_;
    // Manage installed games: a tab's games in its order, why a game cannot be picked now (empty when it
    // can), and the screen's refresh when installs, jobs or the runtime change.
    [[nodiscard]] std::vector<GameId> manage_list(ManageTab tab) const;
    [[nodiscard]] std::string installed_blocker(GameId id) const;
    // Why Game actions' Uninstall can't start now: installed_blocker, but only a move counts of the game's Queue jobs.
    [[nodiscard]] std::string sheet_uninstall_blocker(GameId id) const;
    // On Updates also a game whose drive is disconnected or read-only.
    [[nodiscard]] std::string manage_blocker(ManageTab tab, GameId id) const;
    // What the Runtimes tab would do for a game: update its runtime or repair it; nothing when it is current.
    [[nodiscard]] std::optional<MaintenanceKind> runtime_work(GameId id) const;
    void start_runtime_batch();
    // Sends the batch's next game once the last one is done and nothing else is being prepared. Stops first if
    // console storage is too low to go on.
    void runtime_batch_step();
    void stop_runtime_batch();
    void refresh_manage_games();
    void open_manage_games(ManageTab tab);
    void close_manage_games();
    void show_manage_queue(GameId first);
    void switch_manage_tab(int delta);
    void manage_select_all();
    void ask_manage_uninstall();
    // The Updates tab's checked games that can update now, in list order, the download they add up to, and
    // the first drive without room for its share (empty when they all fit or free space can't be read).
    struct ManageUpdates {
        std::vector<GameId> games;
        std::uint64_t bytes = 0;     // the sized games' downloads
        std::size_t unsized = 0;     // games whose size isn't known yet
        std::vector<std::pair<std::string, std::uint64_t>> free;  // each drive's label and free space
        std::string short_drive;
        std::uint64_t short_bytes = 0;
    };
    [[nodiscard]] ManageUpdates manage_updates() const;
    void queue_manage_updates(bool anyway = false);
    // The Move tab's checked games that can move now, in list order, their size, and the destination's free
    // space (none when it can't be read); short when they don't fit there.
    struct ManageMoves {
        std::vector<GameId> games;
        std::uint64_t bytes = 0;
        std::optional<std::uint64_t> free;
        bool short_of_space = false;
    };
    [[nodiscard]] ManageMoves manage_moves() const;
    void queue_manage_moves();
    // Drives a game can move to: available and writable. Moving needs two of them.
    [[nodiscard]] std::vector<const Volume*> move_volumes() const;
    // Live: how many more games the Queue takes (kQueueJobLimit less its jobs and those asked for); false
    // when the batch of `count` doesn't fit, after telling the player.
    [[nodiscard]] std::size_t queue_room() const;
    bool queue_fits(std::size_t count);
    void choose_manage_move_volume();
    // Move from: the drives with games that can move, in the drives' order; Cross on the button goes round
    // them after All drives.
    [[nodiscard]] std::vector<const Volume*> move_from_volumes() const;
    void cycle_manage_move_from();
    [[nodiscard]] std::vector<const Volume*> uninstall_from_volumes() const;
    void cycle_manage_uninstall_from();
    void open_move_picker(GameId game);
    void choose_move_volume(const std::string& volume_id);
    // Why a game can't move to `volume_id` now (empty when it can).
    [[nodiscard]] std::string move_blocker(GameId id, const std::string& volume_id) const;
    void build_manage_games_view();
    [[nodiscard]] std::string manage_default_focus() const;
    bool move_manage(int delta_x, int delta_y);
    // Asks the controller to uninstall a game; batch: from the Installed games list.
    void request_uninstall(GameId id, bool delete_saves, bool batch);
    void start_setup_program();  // Run launcher or setup: the program chosen, when the game is closed
    // Friends (online-steam). The library game a friend plays (its Steam app), or none.
    [[nodiscard]] GameId friend_game(const Friend& person) const;
    [[nodiscard]] const Friend* find_friend(std::uint64_t steam_id) const;
    // "Playing Ember Hollow · in a lobby", "Online", "Away", "Offline", and its colour (good, attention, quiet).
    [[nodiscard]] std::pair<std::string, std::string> friend_status(const Friend& person, bool with_game = true) const;
    // The friends a section of the Friends tab lists (0 Online, 1 In my games, 2 All), playing first, then by name.
    [[nodiscard]] std::vector<const Friend*> friends_in_section(int section) const;
    // Why a friend's lobby can't be joined from here, or empty when Join can start the game: the game is in the
    // library, installed and ready to play.
    [[nodiscard]] std::string join_refusal(GameId game) const;
    // The game's Steam features is Online.
    [[nodiscard]] bool game_online(GameId game) const;
    // Details: Invite friends is offered (online-steam, the game set to Online and ready to play, friends listed).
    [[nodiscard]] bool invite_offered(GameId game) const;
    bool move_friends(int delta_x, int delta_y);
    void open_join_sheet(std::uint64_t steam_id);
    void open_friend_game(GameId game);  // a friend's game page, from the Friends tab
    void open_invite_sheet(GameId game);
    // Join and Invite: Play with what the online bridge does once.
    void play_online(GameId game, playden::runtime::OnlineLaunch online);
    void seed_friends_scenario();
    bool launcher_mode_kit() const { return kit_.launcher_mode || kit_.launcher_mode_needs_update; }
    void end_uninstall(GameId id, const std::string& stopped);
    [[nodiscard]] const EndedUninstall* uninstall_stop(GameId id) const;
    [[nodiscard]] std::vector<std::string> collection_sheet_actions(const std::string& sheet) const;
    void refresh_collection_sheets(const std::string& focus = {});
    void refresh_game_settings();
    bool can_change_game_settings();
    // What Reset leaves of a game's changes: an imported game's own program.
    std::map<std::string, std::string> reset_overrides(GameId id) const;
    bool set_game_setting(const std::string& id, const std::string& value);
    void announce_settings_saved();
    // The game's Game settings and maintenance can change it: in live mode, its title is prepared.
    [[nodiscard]] bool game_prepared(GameId id) const;
    // Whether a setting or action that needs the game closed can run: false while the game
    // runs or the console has not said; reason says why.
    [[nodiscard]] bool game_closed(GameId id, std::string* reason = nullptr) const;
    // Whether Game settings' "Game must be closed" rows can change: game_closed, or the game is being set up.
    [[nodiscard]] bool settings_closed(GameId id, std::string* reason = nullptr) const;
    [[nodiscard]] std::vector<std::string> maintenance_actions() const;
    // The game page's Game actions (Options): the game's own rows, then Start, Library and Your rating under headings,
    // then Uninstall… (or Remove from library…) and Cancel below a divider.
    [[nodiscard]] std::vector<std::string> details_context_actions() const;
    // A game the community's compatibility list has as Partial, Broken or Refused: More offers its notes (#977).
    [[nodiscard]] bool compat_notes_offered(GameId id) const;
    // A game's DRM and anti-cheat notices (#1418), in the order the page and the sheet list them: what the Steam store
    // lists, in Steam's words, then what Playden found in the game's files once it is installed and probed. Empty when
    // there is nothing to show.
    [[nodiscard]] std::vector<ViewFact> drm_notices(GameId id) const;
    // The DRM and anti-cheat facts of Playden's own probe of the installed game (its generated recipe, or the draft of
    // a game it refused): never a community recipe's, which are another player's files. Empty when not installed.
    [[nodiscard]] std::string probed_summary(GameId id) const;
    // An open Game actions sheet of the page gains or loses its DRM and anti-cheat row as the notices arrive.
    void refresh_drm_notices_row();
    // A tile's Game actions (Home and Library): the page's rows with some left out, never reordered. It fixes the game
    // Remove from library acts on.
    [[nodiscard]] std::vector<std::string> tile_context_actions();
    // The game's download or update in Queue that Cancel download stops (the Queue's own Cancel): queued, running,
    // paused or failed. Not a move, a job putting its files in place, or an imported game's copy.
    [[nodiscard]] const Job* cancelable_download(GameId id) const;
    // Opens the page's Game actions (Options on the page or its More button).
    void open_game_actions();
    void request_maintenance(GameId id, MaintenanceKind kind);
    // A Steam CEG game whose programs Playden can download again: installed from Steam, and the probe found CEG.
    [[nodiscard]] bool drm_programs_restorable(GameId id) const;
    // Queues downloading the game's Steam DRM programs again (InstallRequestKind::RestoreDrmPrograms).
    void request_drm_program_restore(GameId id);
    // Rows the preset chooser compares: Current → This preset for the focused preset.
    void build_preset_comparison(GameId id, const std::string& preset_id);
    [[nodiscard]] const playden::runtime::SettingsPreset* preset_for(GameId id) const;
    // The kit's capabilities as the game's PS5 title can use them: a title still on an earlier kit's runtime (Update
    // pending) gets no 120 Hz output until it is updated (runtime::KitForTitleRuntime); the rows wait for it.
    [[nodiscard]] playden::runtime::KitCapabilities kit_for(GameId id) const;
    void start_logs();
    void finish_logs();
    void queue_service_action(ServiceAction action, Store store = Store::kSteam);
    // Another store has a signed-in account or games: then Playden opens on Home without Steam.
    [[nodiscard]] bool beyond_steam() const;
    // Another store's account (GOG) is signed in or offline.
    [[nodiscard]] bool other_account_signed_in() const;
    // After a Steam update cleared its games on a Home or Library the player stays on: the cursor follows the game
    // still selected, as a library update does.
    void resync_browse_focus();
    // Startup can't yet tell a player with accounts or games from a first run: Steam's saved sign-in is
    // restoring, or another store's library has not answered once.
    [[nodiscard]] bool startup_undecided() const;
    // Steam's sign-in ended without an account: Home when another store has games, else Startup.
    void leave_steam_sign_in();
    // GOG: the Settings row's text, the account sheet and the sign-in dialog (kept current while it is open).
    [[nodiscard]] std::string gog_row_subtitle() const;
    void open_gog_account();
    void open_gog_sign_in();
    void refresh_gog_sign_in();
    // The gog-sign-in dialog left the screen: the open sign-in ends (CancelQr), unless it signed in.
    void end_gog_sign_in();
    // GOG signed out by the player: its games that are neither installed nor in a job leave the library.
    void forget_gog_games();
    // Epic: the Settings row's text, the account sheet and the device-code sign-in dialog.
    [[nodiscard]] std::string epic_row_subtitle() const;
    void open_epic_account();
    void open_epic_sign_in();
    void refresh_epic_sign_in();
    void end_epic_sign_in();
    // EA: the Settings row's text (the account is the EA publisher account's).
    [[nodiscard]] std::string ea_row_subtitle() const;
    // A signed-out account's games (Epic, EA) leave the Library with its collections; installed ones stay.
    void forget_store_games(Store store);
    // A notification for Steam's saved sign-in that failed while another store's games show.
    void steam_restore_notice();
    void clear_account_specific_state();
    void apply_organization_snapshot(const playden::OrganizationSnapshot& snapshot);
    void reconcile_applied_organization_selection(GameId prior_selected_id);
    void land_home_on_last_played();
    void set_browse_focus(std::string key);
    GameId home_ring_game() const;
    bool select_home_ring_cell();
    void arrive_home();
    bool record_live_persistence();
    void update_persistence_notice();
    void apply_live_volume_usage();
    void push_notice(Notice notice);
    void show_ready_prompt();
    void show_update_ready_prompt();
    // The runtime kit prompt: once per kit, when games wait for its runtime, after What's new.
    void show_runtime_prompt();
    std::size_t runtime_prompt_games_ = 0;  // what its button starts: kit updates and repairs
    bool runtime_prompt_open_ = false;
    std::string runtime_prompt_shown_kit_;
    void show_alert(std::string title, std::string body, GameId settings_game = {});
    void open_game_settings();
    void open_settings_list();
    void show_alert_prompt();
    [[nodiscard]] bool folder_recipe_question_open() const;
    void open_live_log(const std::string& topic, GameId game_id);
    void load_live_log();
    [[nodiscard]] bool live_notices_visible() const noexcept;
    [[nodiscard]] bool live() const noexcept { return mode_ == ModelMode::Live; }
    [[nodiscard]] const std::string& install_target() const noexcept {
        return install_volume_id_.empty() ? selected_volume_id_ : install_volume_id_;
    }
    [[nodiscard]] std::string next_job_id();
    // The language the install sheet would install `id` in, and the sheet's rows for it.
    [[nodiscard]] std::string install_language(GameId id) const;
    // Every DLC as the install sheet's version and language have it (no install bytes: that choice doesn't).
    [[nodiscard]] std::vector<GameDlc> install_dlc_for_choice(GameId id) const;
    // The DLC the install sheet's version and language offer, with their sizes for that choice.
    [[nodiscard]] std::vector<GameDlc> install_dlc(GameId id) const;
    // Off when the player turned it off; else optional DLC the account owns starts off and the rest on. Free DLC stays
    // on: some games need it, and the list shows its size.
    [[nodiscard]] bool install_dlc_off(const GameDlc& dlc) const;
    [[nodiscard]] std::vector<GameId> install_excluded_dlc(GameId id) const;
    // A size check of an install choice, unless it is under way, answered or has failed.
    void request_size_check(const SizeCheckRequest& check);
    // The check of the choice an install sheet opens with, and what that choice takes: a game's page says the same.
    [[nodiscard]] SizeCheckRequest default_size_check(const Game& game) const;
    [[nodiscard]] std::optional<std::uint64_t> default_install_size(const Game& game) const;
    // The install sheet's choice in figures: "About" until its exact size is known.
    [[nodiscard]] std::string install_size_text(GameId id, const std::optional<std::uint64_t>& bytes, const char* unknown) const;
    [[nodiscard]] InstallDlcSizes install_dlc_sizes(GameId id) const;
    [[nodiscard]] std::uint64_t install_dlc_on_bytes(GameId id) const;
    // Manage DLC of an installed Steam game: its DLC with files (as its install's version and language have them),
    // whether the install holds one, and whether it is on in the sheet (as installed, until the player turns it).
    [[nodiscard]] std::vector<GameDlc> manage_dlc(GameId id) const;
    [[nodiscard]] bool manage_dlc_installed(GameId id, const GameId& dlc) const;
    [[nodiscard]] bool manage_dlc_on(GameId id, const GameId& dlc) const;
    // What Apply asks for: every DLC to leave out (the record's that the sheet doesn't list stay), and what changes.
    struct ManageDlcPlan {
        std::vector<GameId> excluded;
        std::size_t turned_on = 0, turned_off = 0;
        std::uint64_t download_bytes = 0;  // the DLC turned on (Steam's figures)
        std::uint64_t install_bytes = 0;
        std::uint64_t freed_bytes = 0;     // the DLC turned off (files another depot also has stay)
        bool claims_free = false;          // a free DLC turned on: the download adds it to the account
        [[nodiscard]] bool changed() const noexcept { return turned_on || turned_off; }
    };
    [[nodiscard]] ManageDlcPlan manage_dlc_plan(GameId id) const;
    // Why the game's DLC can't change now (short, for a row), or empty.
    [[nodiscard]] std::string manage_dlc_blocker(GameId id) const;
    // What the DLC turned on install doesn't fit the game's drive (with the install margin).
    [[nodiscard]] bool manage_dlc_short_of_room(GameId id) const;
    [[nodiscard]] bool manage_dlc_offered(GameId id) const;
    // An installed Epic game whose build can be installed in another language (#1484): the Language sheet's
    // languages are its details' ones, and its blocker is Manage DLC's.
    [[nodiscard]] bool change_language_offered(GameId id) const;
    void open_manage_dlc(GameId id);
    // Workshop items (#856) of an installed Steam game: its listing once read (this account's), each item's choice
    // in the sheet, what Apply does, why it can't now, and the sheet's rows.
    [[nodiscard]] const LiveWorkshopItems* workshop_listing(GameId id) const;
    // In Online Steam installs every item the account subscribes to: none turns, and each one that downloads is on.
    // `online`: workshop_mode is "online".
    [[nodiscard]] bool workshop_item_on(const LiveWorkshopItem& item, bool online) const;
    [[nodiscard]] static bool workshop_item_toggles(const LiveWorkshopItem& item, bool online);
    [[nodiscard]] static WorkshopItemAction workshop_item_action(const LiveWorkshopItem& item, bool on);
    struct WorkshopPlan {
        std::vector<std::uint64_t> off;  // the whole choice: the listed items off, and saved ones it doesn't list
        std::size_t downloads = 0, updates = 0, removals = 0;
        std::uint64_t download_bytes = 0;
        std::uint64_t freed_bytes = 0;
        bool choice_changed = false;  // off differs from the saved choice (never in Online, which has none)
        [[nodiscard]] bool changed() const noexcept { return downloads || updates || removals || choice_changed; }
    };
    [[nodiscard]] WorkshopPlan workshop_plan(GameId id) const;
    [[nodiscard]] std::string workshop_blocker(GameId id) const;
    [[nodiscard]] bool workshop_offered(GameId id) const;
    // What the game's Steam features setting means for its items: "online" (Valve's client keeps every subscription),
    // "online-library" (Online, but the game isn't in the bottle's Steam library: nothing reaches the client), "game"
    // (not handed over), or empty (Offline emulation).
    [[nodiscard]] std::string workshop_mode(GameId id) const;
    // What Online needs for the items to reach Valve's client.
    [[nodiscard]] std::string workshop_library_hint() const;
    void open_workshop_items(GameId id);
    void refresh_workshop_sheet();
    [[nodiscard]] std::vector<std::string> workshop_sheet_actions(GameId id) const;
    // Fixture mode: a synthetic listing with an item in each state.
    [[nodiscard]] LiveWorkshopItems fixture_workshop_items(GameId id) const;
    // A sheet's rows depend on the game's details and on the version and language chosen.
    void refresh_install_sheet(GameId id);
    // The version chosen in the install sheet for `id`, when it is not the public one.
    [[nodiscard]] const GameVersion* install_version(GameId id) const;
    [[nodiscard]] const GameVersion* install_sized_version(GameId id) const;
    // The install sheet's choice for `id` as a size check names it, and its measured size once known.
    [[nodiscard]] SizeCheckRequest install_size_check(GameId id) const;
    [[nodiscard]] const MeasuredInstallSize* measured_install_size(GameId id) const;
    [[nodiscard]] bool install_size_checking(GameId id) const;
    // The live install sheet's fit check: the chosen version, language and drive, with the measured size.
    [[nodiscard]] InstallAssessment install_assessment(GameId id) const;
    [[nodiscard]] std::vector<std::string> live_install_sheet_actions(GameId id) const;
    // An installed game's update on its own drive: whether it can start, and the words the sheet shows.
    struct UpdateCheck {
        bool allowed = false;
        std::string volume_label;
        std::optional<std::uint64_t> free_bytes;
        std::optional<std::uint64_t> download_bytes;  // measured; none unknown
        std::string reason;  // short, for the confirm row: why not, or what pressing does
    };
    [[nodiscard]] UpdateCheck update_check(GameId id) const;
    // The game's update is putting its files in place: Play waits.
    [[nodiscard]] bool update_locked(GameId id) const;
};

} // namespace playden::homebrew
