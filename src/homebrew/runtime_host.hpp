#pragma once
// runtime_host.hpp - Worker-owned composition of the per-game runtime services.
// Copyright (c) 2026 Playden contributors
// SPDX-License-Identifier: MIT
#include "platform/ps5/native_coordinator.h"
#include "platform/ps5/title_registry.h"
#include "platform/ps5/title_runtime.h"
#include "runtime/achievement_schema.h"
#include "runtime/game_install.h"
#include "runtime/game_settings.h"
#include "runtime/install_service.h"
#include "runtime/launch_service.h"
#include "runtime/log_suggestions.h"
#include "runtime/my_presets.h"
#include "runtime/my_templates.h"
#include "runtime/leftover_titles.h"
#include "runtime/online_session.h"
#include "runtime/package_installer.h"
#include "runtime/publisher_account.h"
#include "steam/secret.h"
#include "runtime/publisher_manifest.h"
#include "runtime/publisher_pack.h"
#include "runtime/recipe_choice.h"
#include "runtime/redist_install.h"
#include "runtime/steam_input.h"
#include "library/play_history.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include "runtime/layout_migration.h"
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <sys/stat.h>
#include <memory>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace playden::runtime {
struct PublisherRuntimeHolder;  // runtime/publisher_runtime.h
}  // namespace playden::runtime

namespace playden::homebrew {

// An admitted kit: the verified view and the capabilities its manifest declares.
struct RuntimeKit {
  runtime::VerifiedKitView view;
  std::vector<std::string> capabilities;
  std::string manifest_sha256;
  std::string expected_manifest_sha256;  // the kit this build was tested with
  std::string prospero_win_revision;     // what its PS5 titles were built from
  bool source_dirty = false;
};

// A game's private bottle kept after its PS5 title was removed: its saves and
// settings, until the game is prepared again or the player deletes it.
struct KeptBottleView {
  std::string install_id;
  std::uint32_t runtime_number = 0;
  GameId game;               // from the marker; one without "store"/"game" is Steam(runtime_number)
  std::string name;          // the game's name when it was kept
  std::int64_t kept_at = 0;  // Unix time
  std::uint64_t bytes = 0;   // size when it was kept
  std::string data_root;     // the kept bottle's folder (its library/prefixes/game holds the saves)
};

// What the one-shot title remover reported: whether it was sent, its result code
// when it answered, and a diagnostic.
struct TitleRemoverResult {
  bool sent = false;
  std::optional<int> code;
  std::string detail;
};

// A publisher's unpacked pack release (its folder, a host path), or why its games can't use it.
struct PublisherReleaseResult {
  bool ok = false;
  std::string directory;
  std::string message;  // for the player
  std::string version;  // the pack's version, when an earlier one (runtime::EarlierPublisherPacks); "": this build's
};

// A publisher's runtime made from a game's own installer: its version folder (a host path), or
// why not.
struct PublisherRuntimeResult {
  bool ok = false;
  std::string version_dir;
  std::string reason;  // for the player
};

struct RuntimeHostConfig {
  // Existing trusted parent of state_root (for example /data).
  std::filesystem::path boundary;
  // Private 0700 OWNER state: installs.json and requests/ (settings requests).
  std::filesystem::path state_root;
  std::filesystem::path homebrew_root = "/data/homebrew";
  // Host-test namespace prefix for console paths; empty on the console.
  std::filesystem::path host_namespace_prefix;
  // Empty members use the native SQLite inventory and process activity readers.
  ps5::NativeCoordinatorOperations native;
  ps5::TitleRegistry::Transport registry_transport;
  // Verifies the installed kit on the worker, or returns nothing with a reason.
  std::function<std::optional<RuntimeKit>(std::string* reason)> admit_kit;
  // Package layer paths and base operations (hashing, sync, space, bottle
  // validation). The host adds cancellation.
  runtime::PackageInstallPaths package_paths;
  runtime::PackageInstallerOperations package_operations;
  // Bundled recipes/presets/input presets (<title>/runtime).
  std::string runtime_dir;
  // gbe_fork's steam_api DLLs; empty: <runtime_dir>/steamworks.
  std::string steamworks_dir;
  // The player's saved settings for a game; nothing means Playden defaults.
  std::function<std::optional<runtime::GameSettingsRecord>(const GameId& game)> settings_record;
  // The player's own presets (my-presets.json, read on the worker each time a record is resolved, never moved).
  // Unset or none: a record naming one plays as Playden default with its own changes.
  std::function<std::vector<runtime::MyPreset>()> my_presets;
  // The player's layout templates, read again for each profile (the UI saves them while Playden runs).
  std::function<std::vector<runtime::MyTemplate>()> my_templates;
  // A community recipe's file from the recipes cache, by its revision (the SHA-256 of the file, 64
  // hex) or the first 32 hex of it (an install record's recipe_version); nothing when the cache has
  // no such object. Runs on the worker. The host parses it, checks the hash, applies the community
  // rules and refuses a file that fails any of them. Empty: no community recipes.
  std::function<std::optional<std::string>(std::string_view revision_or_prefix)> community_recipe_bytes;
  // Canonical lower-case UUID for a publication transaction, or nothing when no
  // secure random source is available. Empty uses /dev/urandom.
  std::function<std::optional<std::string>()> uuid;
  std::function<std::int64_t()> unix_time;
  // The console's processor, written into each bottle's CentralProcessor keys before a start (wineboot's job, which
  // kit bottles never run). Empty or nothing: the bottle is left as it is.
  std::function<std::optional<runtime::ProcessorDescription>()> processor;
  // Diagnostic lines (no credentials): startup, each preparation step and refusals.
  std::function<void(const std::string&)> log;
  // Shows a PS5 system notification (the bubble over any screen, the Home screen included), for
  // what the player needs to know outside Playden. Called on the worker. Empty: only logged.
  std::function<void(const std::string& text)> system_notification;
  // Held around startup and each batch of work on the worker: while the token lives, nothing
  // else may raise root, which is process-wide and would fail the worker's ownership checks
  // (ps5::HoldEffectiveUid). Empty holds nothing.
  std::function<std::shared_ptr<void>()> hold_effective_uid;
  // hold_effective_uid without waiting, for RuntimeNumberFor's callers that would rather come back
  // later than wait for a batch: sets *busy and returns nothing when another thread holds it
  // (ps5::TryHoldEffectiveUid). Empty: RuntimeNumberFor waits, with hold_effective_uid.
  std::function<std::shared_ptr<void>(bool* busy)> try_hold_effective_uid;
  // Runs work with root raised (ps5::WithRoot), as UpdateConfig::as_root; used on the worker,
  // whose batch hold keeps other threads from raising root meanwhile. Empty: folders can't be fixed.
  std::function<bool(const std::function<bool()>& work)> as_root;
  // Console folders Prepare, Repair and Play check (and fix with as_root) before writing, with the
  // game's root and working folder (runtime/writable_folders.h). Missing ones are skipped.
  std::vector<std::string> writable_folders;
  // Receives each prepared title's newest wrapper session log (bounded tail) at
  // startup. The wrapper writes it inside the private bottle tree, which only
  // the app user can read.
  std::function<void(const std::string& title_id, const std::string& text)> title_log;
  // The game's PS5 title icon: a 512x512 PNG made from its store artwork, else from the
  // game's own icon file `icon_file` (a GOG copy's .ico, homebrew/gog_icon.hpp; a host path,
  // empty when it has none), else from the icon of `program` (the program the title starts,
  // a host path; empty when unknown), or nothing (the kit's icon stays). Runs on the worker;
  // may use the network. Named by the game, so a runtime number never reaches a store's artwork.
  std::function<std::optional<std::string>(const GameId& game, const std::filesystem::path& program,
                                           const std::filesystem::path& icon_file)> title_icon;
  // The art for an imported game's first title from the pictures in its folder (homebrew/folder_art.hpp,
  // `install_root` a host path), or nothing. Runs on the worker, only while the game has no title yet.
  std::function<std::optional<runtime::TitleArtSeed>(const GameId& game, const std::filesystem::path& install_root)>
      folder_title_art;
  // The Home background for a store game's first title (pic0.dds and pic1.dds from its store hero
  // artwork, homebrew/folder_art.hpp), or nothing. Runs on the worker, only while the game has no title
  // yet; may use the network or the artwork cache.
  std::function<std::optional<runtime::TitleArtSeed>(const GameId& game, const std::string& hero_url)>
      store_title_art;
  // The DLC of a Steam game this account owns, from the Library's license read and app lookups
  // (EntitledLibraryBackend::DlcOf). Each prepare adds them to what the download recorded, so DLC past
  // the 64 that Steam's listofdlc names, or bought after the download, reach the emulator; DLC the download
  // recorded as turned off doesn't. Empty: none.
  std::function<std::vector<std::uint32_t>(std::uint64_t steam_id, std::uint32_t app_id)> owned_dlc;
  // The apps of runtime::kSourceSdkBaseApps this account's licenses grant, from the Library's license read. Each
  // prepare adds them to what the download recorded and the emulator counts them as owned, for a Source engine
  // game that checks one before it starts (Black Mesa). Nullopt: no license read of this account yet, so the
  // saved list stands.
  std::function<std::optional<std::vector<std::uint32_t>>(std::uint64_t steam_id)> owned_sdk_apps;
  // A Steam game's Steam Input configuration as its developer published it on Steam (#1500,
  // steam/backend/steam_input_config.h), for a game that ships no action manifest: asked at a start of the game with
  // Steam features = Offline emulation and kept beside it (runtime::kSteamInputConfigFile), so later starts work
  // offline. Worker only, with the session the worker read before its hold; it should give up soon after cancel.
  // Nullopt: Steam couldn't be asked or the file didn't arrive (why in `detail`); published_file_id 0: the game has
  // none Playden can use. Empty: such games get no configuration.
  std::function<std::optional<runtime::SteamInputConfigCache>(std::uint32_t app_id, const runtime::OnlineSession& session,
                                                              const std::atomic<bool>& cancel, std::string* detail)>
      steam_input_config;
  // One ranged HTTPS GET for what Playden downloads for a game's bottle: Microsoft's Visual C++ redistributable,
  // for a game whose files import MFC (runtime/redist_install.h). Runs on the worker, only for work the player
  // started (Play, Prepare, maintenance), never at start-up; it should give up soon after cancel turns true
  // (Shutdown). Empty: nothing is downloaded, and such games start without MFC.
  std::function<std::optional<std::string>(const std::string& url, std::uint64_t offset, std::uint64_t length,
                                           const std::atomic<bool>& cancel, std::string* error)>
      fetch_range;
  // The length of the file at an HTTPS url (one ranged GET, its Content-Range): with fetch_range, how Playden downloads
  // a publisher's installer its pack takes files from (stage manifest "vendor"). Worker only, for work the player
  // started. Empty: nothing is downloaded, and those games can't be prepared.
  std::function<std::optional<std::uint64_t>(const std::string& url, const std::atomic<bool>& cancel, std::string* error)>
      fetch_size;
  // One HTTPS GET of a small file of unknown length (at most max_bytes): Valve's Steam client manifest, read at a Play of
  // an Online game to take Valve's current client. Empty: the installed client stays, and none is downloaded.
  std::function<std::optional<std::string>(const std::string& url, std::size_t max_bytes, const std::atomic<bool>& cancel,
                                           std::string* error)>
      fetch_text;
  // A file in a depot of Steam's shared redistributables (app 228980), where a game's MFC comes from first: its path,
  // kept once per console under <console data>/playden/redist/steam (steam/backend/shared_redist.h) and checked against
  // the depot's file list. Without a session only the kept copy is given; with one a missing or damaged copy is
  // downloaded with that account (on the worker, only for work the player started; it should give up soon after
  // cancel). The session is the one the worker read before its hold (online_session), never read here: the session
  // store takes that hold under its own lock. Empty: MFC comes from vc_redists only.
  struct SharedDepot {
    enum class Status { kReady, kNotCached, kRefused, kUnavailable, kFailed };
    Status status = Status::kFailed;
    std::string file;         // kReady: on the host's side of the console paths
    bool downloaded = false;  // kReady: fetched now
    std::string detail;       // for the log
  };
  std::function<SharedDepot(std::uint32_t depot, const std::string& file_name, const runtime::OnlineSession* session,
                            const std::atomic<bool>& cancel)>
      shared_redist;
  // A pinned manifest of a Steam depot a game lists (Rockstar's depot 1899671 at a known Social Club manifest), when
  // the game's own runtime installer isn't the one the publisher pack's stage.json pins (PublisherRuntimeSpec
  // steam_depot): downloaded under owner_app, the game's app, with the account the worker read before its hold, and
  // reported as it goes. Only for work the player started (Play, Prepare, maintenance).
  std::function<SharedDepot(std::uint32_t owner_app, std::uint32_t depot, std::uint64_t manifest_id,
                            const std::string& file_path, const runtime::OnlineSession* session,
                            const std::atomic<bool>& cancel,
                            const std::function<void(std::uint64_t done, std::uint64_t total)>& progress)>
      pinned_depot_file;
  // Removes pinned_depot_file's copy of that manifest once its installer has been extracted: the extracted version
  // answers from then on. False with *why when it is still there.
  std::function<bool(std::uint32_t depot, std::uint64_t manifest_id, std::string* why)> drop_pinned_depot;
  // The redistributables MFC comes from when Steam's depot can't give it (pinned Microsoft downloads), by
  // architecture; kept under <console data>/playden/redist.
  std::vector<runtime::VcRedist> vc_redists = runtime::MicrosoftVcRedists();
  // How long a failed download is not tried again (a preparation runs its steps more than once).
  std::chrono::seconds redist_retry_wait{60};
  // Native start of a prepared title with its arguments ("session=<UUID>").
  // Called only on the application thread, from Handoff. Empty disables Play.
  std::function<ps5::TitleResult(const std::string& title_id, const std::vector<std::string>& arguments)> launch_title;
  // Unregisters a game's PS5 title through the one-shot title remover (worker
  // only; bounded). The nonce ties its answer to this request. Empty disables
  // removal of PS5 titles.
  std::function<TitleRemoverResult(const std::string& title_id, const std::string& nonce)> unregister_title;
  // Replaces the root-owned allow-list (runtime::kTitleRuleAllowList) that a kit's any-title
  // helper reads with these bytes: one title ID per line (worker only). Empty: a kit with one
  // shell for every game can't prepare games.
  std::function<bool(const std::string& contents, std::string* error)> write_title_allow_list;
  // Reads a PS5 title folder's name while it is removed (lstat when empty). Tests stand in for the console, whose old
  // name can go on resolving to the folder moved to the trash (#1473).
  std::function<int(const std::filesystem::path& path, struct stat* info)> lstat_title_source;
  // How long removal waits for the console to drop an unregistered title.
  int removal_confirm_polls = 30;
  std::chrono::milliseconds removal_poll_interval{1000};
  // How often the mounter is asked about titles waiting for the PS5 while Playden runs.
  std::chrono::milliseconds registration_poll_interval{5000};
  // Canonical /data as this process sees it, for the wrapper's session records.
  std::filesystem::path session_data_root = "/data";
  // The user storage root, for Playden's own play history (`play-history.v1`, #446). Empty: none is kept.
  std::string play_history_root;
  std::function<std::int64_t()> now_ms;
  // How long a started title may take to report its session before Play gives up.
  std::int64_t launch_evidence_wait_ms = 60000;
  // The 0.6 layout's games move (runtime/layout_migration.h), finished on the worker.
  // moved_games_root: the old and new games root (console paths) while the journal is at
  // "games-moved"; nothing otherwise. finish_games_move: called once every moved Ready game is
  // republished; false keeps the move pending for the next start. Empty: LoadLayoutJournal and
  // MarkLayoutDone on state_root.
  std::optional<runtime::LayoutPaths> layout_paths;
  runtime::LayoutOps layout_operations;
  std::function<std::optional<std::pair<std::string, std::string>>()> moved_games_root;
  // Console path of the folder holding the games' Cloud indexes (.playden-saves on console storage).
  std::string cloud_saves_root;
  std::function<bool(std::string* error)> finish_games_move;
  // Publisher games (runtime/publisher_*.h): the console folder with the pack (<root>/<version>/). The upload tool
  // creates it over FTP, so Playden writes there only as root (the pack download, update::UpdateService::CheckPack).
  std::string publisher_root = runtime::kPublisherPackRoot;
  // Playden downloads the pack itself (feature publisher-pack-download): a missing pack points to Settings, not to
  // builds.playden.club.
  bool publisher_pack_download = false;
  // Playden's own publisher folder (console path): unpacked releases (<work>/cache/) and the
  // runtimes made from games' installers (<work>/runtime/<publisher>/).
  std::string publisher_work_root = runtime::kPublisherWorkRoot;
  // Where pack releases are unpacked (console path); empty: <publisher_work_root>/cache.
  std::string publisher_cache_root;
  // Earlier packs a publisher's games may start with while this build's isn't there yet (worker only).
  std::vector<runtime::PublisherPackPin> earlier_publisher_packs = runtime::EarlierPublisherPacks();
  // Where publisher accounts are kept (the Steam state root, host path); empty: state_root.
  std::filesystem::path publisher_account_root;
  // Sends a pack's sign-in refresh (stage manifest "refresh") and returns the answer; called on the
  // worker, so it must give up within seconds. Empty: sign-ins are never refreshed.
  runtime::PublisherRefreshTransport publisher_refresh;
  // When the worker first checks whether a sign-in needs renewing, and how often after that.
  std::chrono::milliseconds publisher_renew_first_check{std::chrono::minutes(1)};
  std::chrono::milliseconds publisher_renew_interval{std::chrono::hours(1)};
  // Finds and verifies the pack and unpacks one publisher's release (worker only). Empty: the
  // pinned pack under publisher_root, hashed once while it passes, unpacked into the cache root.
  std::function<PublisherReleaseResult(runtime::Publisher publisher)> publisher_release;
  // Makes sure the publisher's runtime is extracted from the game's installer below install_root
  // (a host path) and returns its version folder (worker only). holder: the game (its app id) and
  // the pack, so the game keeps the version it already uses. Empty: extracted from the installer
  // (runtime/publisher_runtime.h) into <publisher_work_root>/runtime/<slug>/.
  std::function<PublisherRuntimeResult(const runtime::PublisherRuntimeSpec& spec, const std::string& install_root,
                                       runtime::Publisher publisher, const runtime::PublisherRuntimeHolder& holder)>
      ensure_publisher_runtime;
  // SQLite and the native readers run on this worker. PS5 std::thread stacks are
  // too small for them, so the worker uses an explicit stack size.
  std::size_t stack_bytes = 1024 * 1024;
  // The signed-in account's Steam session for games set to Steam features = Online (worker only): handed to the Steam
  // host beside the game at Play (runtime/online_session.h). Empty function or nothing: those games start offline.
  std::function<std::optional<runtime::OnlineSession>()> online_session;
};

struct RuntimeInstallView {
  std::string install_id;
  std::uint32_t runtime_number = 0;
  GameId game;
  std::string title_id;
  // The game folder the title starts (console path). When the game is installed again on another
  // drive it no longer matches, and Prepare makes the title again.
  std::string install_path;
  // Its title is being removed to follow the game to another drive; Prepare finishes that.
  bool moving = false;
  // An uninstall that deletes the game's saves stopped part way: finishing it deletes them, whatever is asked (#1441).
  bool removal_deletes_saves = false;
  // The title moved to another folder and its publication there isn't done yet: what Home starts may still
  // name the old folder (the record's moved_from).
  bool republish_pending = false;
  // The game's private bottle (console path); Cloud saves under Windows
  // folders live here.
  std::string prefix_root;
  // Its title's shell has publication-open-modes, so its bottle is open (#868): what Playden writes there is 0777/0666.
  bool opens_bottle = false;
  runtime::PreparationState state = runtime::PreparationState::kDownloaded;
  std::string step;     // current journal step, if any
  std::string failure;
  // A durable journal is present while no preparation runs. Recovery is
  // explicit; startup never resumes it.
  bool recovery_pending = false;
  // Staged and its registration submitted: the mounter registers it at its next scan (an older ShadowMountPlus
  // once Playden quits), so the game is ready to play from the PS5 Home screen.
  bool awaiting_registration = false;
  // False when a Ready title was made from an earlier kit; Prepare updates it.
  bool title_current = true;
  // What the game's Steam page said about Denuvo when Playden last read it (RuntimeInstall::store_drm); empty while
  // unknown, and the controller reads the page then.
  std::string store_drm;
  // The game's own icon file (a GOG copy's .ico, homebrew/gog_icon.hpp; console path), empty when it has none.
  // The library's poster and the title's icon both use it when the store has no cover.
  std::string title_icon_file;
  // False when the title's icon was made before the game's icon file was known (or from another one):
  // Prepare (or Play) writes it again. Not a runtime kit update.
  bool title_icon_current = true;
  // A Ready game whose files an update changed since its launch was set up (the update's marker in its
  // folder): Play refuses it until Prepare has made its launch again from the new files and published it.
  bool files_changed = false;
  // Whether the title runs the installed kit's runtime (its files and artifacts are the kit's). Unlike title_current,
  // a new game name or icon does not count. Settings only the newer runtime takes (120 Hz output) wait for Update.
  bool runtime_current = true;
  // For a Ready title that isn't: the release whose capabilities the kit it was made with surely has (its owner marker,
  // RuntimeHost::TitleCapabilityKit), when known. What that kit already had, the title keeps.
  std::optional<runtime::KitVersion> title_kit_version;
  // A setup that stopped before Ready (Failed, Unavailable or Downloaded) left a title or bottle made with
  // another kit: Try again can't finish over it, and Prepare refuses. Recreate bottle (remove, then prepare)
  // does, keeping saves and settings.
  bool setup_other_kit = false;
  // A Ready game whose PS5 title folder is gone (deleted outside Playden, #1584): there is nothing left to update
  // or repair, and Prepare refuses. Recreate bottle makes the title again, keeping saves and settings.
  bool title_missing = false;
  // Publication admission result for Ready titles ("ok" or the refusal); a
  // refusal means the next start would be refused, and Prepare repairs it.
  std::string admission = "ok";
  // The settings revision its published profile was made from, and the launch entry the
  // title was prepared with (a different Launch option needs the bottle made again).
  std::uint64_t settings_revision = 0;
  // The recipe the title plays under (applied): its id and version tag (runtime::RecipeVersionTag; a
  // community recipe's first 32 hex of its revision). The player's wanted recipe is the settings
  // record's community_recipe; when they differ, Play or Apply settings switches (RuntimeSnapshot::
  // recipe_switch_failures says when that didn't finish).
  std::string recipe_id;
  std::string recipe_version;
  std::string launch_entry_id;
  std::string launch_path;               // its program, relative to the install root
  std::string launch_working_directory;  // its folder; empty: the program's own, or the install root:
  bool launch_in_install_root = false;    // a Steam entry that names no folder starts there
  // Save backups kept for the game, and when the newest was made (Unix time).
  std::size_t save_backups = 0;
  std::int64_t latest_save_backup = 0;
  std::string failure_code;  // Recorded preparation failure; the message remains available in diagnostics.
  // A publisher whose files Playden places in the game folder (RuntimeSnapshot::publishers),
  // found in the game's files; nothing for other games.
  std::optional<runtime::Publisher> publisher;
  // The pack's key for the game (RuntimePublisherView::listed_titles): its runtime number, or the Steam app ID of the
  // title an EA copy from another store was found under by its content IDs. 0 without a publisher.
  std::uint32_t publisher_listed_as = 0;
};

// Work on a prepared game's files, run while its PS5 title is stopped.
enum class RuntimeMaintenance {
  kApplySettings,     // publish the saved settings when they are newer than the title's
  kClearShaderCache,  // delete DXVK's pipeline cache for the launch program
  kRepair,            // fix the bottle's start files, then apply the settings
  kBackupSaves,       // copy the bottle's Windows user folders aside
  kRegisterAgain,     // unregister the PS5 title and register it again with the parameters Playden writes now
  kRepairPublisher,   // take the publisher's files out of the game folder and place them again
};

// The newest maintenance request for one game.
struct RuntimeMaintenanceView {
  RuntimeMaintenance action = RuntimeMaintenance::kApplySettings;
  bool running = false;
  bool ok = false;
  std::string message;  // the outcome, for the player
};

// Play: the launch in progress, or how the last one ended.
struct RuntimeLaunchView {
  std::string install_id;
  std::uint32_t runtime_number = 0;
  GameId game;
  std::string title_id;
  runtime::LaunchState state = runtime::LaunchState::kIdle;
  std::string code;
  std::string message;
  std::optional<int> exit_code;
  // A session that ended: seconds from the handoff to when Playden first saw it end (an upper bound
  // of the play time: on the console Playden may only see the end when the player comes back to it).
  // Nothing while it runs, or when the handoff time isn't known.
  std::optional<std::int64_t> played_seconds;
  // A session that ended: seconds from when the title saw the game get going (its "phase=running" record) to the
  // session's end, from the title's session report (SessionRunSeconds). Nothing when the report doesn't show both.
  std::optional<double> run_seconds;
};

enum class RuntimeHostStatus { kStarting, kUnavailable, kReady, kStopped };

// A program one of Steam's launch options names, found in the game's folder.
struct SteamLaunchChoice {
  std::string path;     // as Steam names it, '/' separated
  bool helper = false;  // an installer or tool (the import rules)
};
// A publisher whose games Playden stages: its account on the console and its part of the pack.
struct RuntimePublisherView {
  runtime::Publisher publisher = runtime::Publisher::kRockstar;
  std::string name;  // "Rockstar Games"
  runtime::PublisherAccountState account = runtime::PublisherAccountState::kSignedOut;
  std::string display;            // the account's name, when signed in or expired
  std::uint64_t obtained_at = 0;  // Unix time of the sign-in
  // Whether the pack was checked yet, and whether its games can be staged; otherwise why not.
  bool pack_checked = false;
  bool pack_ready = false;
  std::string pack_message;
  std::uint64_t pack_check = 0;  // the latest RefreshPublishers whose look for this pack is in this view
  std::string signin_page;    // the pack's sign-in page (host path), "" when it has none
  std::string runtime_label;  // the runtime the pack makes from games' installers, "" when none
  bool launcher = false;      // the pack runs a launcher beside its games (stage manifest "helper")
  // The player copies what the publisher's page shows and pastes it (stage manifest "signin.exchange").
  bool paste_signin = false;
  bool needs_account = true;  // false: the pack starts its games without a sign-in (no account in its manifest)
  std::set<std::uint32_t> listed_titles;    // Steam app ids the pack lists (once the pack is loaded)
  std::set<std::uint32_t> untested_titles;  // of those, the ones it marks untested
};

// How the latest publisher sign-in submission ended.
struct RuntimePublisherSignIn {
  std::uint64_t serial = 0;  // SubmitPublisherSignIn's return value
  runtime::Publisher publisher = runtime::Publisher::kRockstar;
  bool ok = false;
  std::string display;  // the account's name on success
  std::string message;  // why not, for the player
};

// A signed-in publisher account's access token, for a store that reads the account's library (EA's). Never in the
// snapshot: only the caller of RuntimeHost::PublisherAccessToken gets it, and wipes it.
struct RuntimePublisherToken {
  enum class Status {
    kOk,
    kSignedOut,  // no account, or the pack can't be read
    kExpired,    // the account is expired, or the renewal just found it so
    kFailed,     // a renewal asked for didn't go through (no answer from the publisher): the token is not given
    kBusy,       // the worker didn't take the request in time, or Playden is closing
  };
  Status status = Status::kSignedOut;
  std::string token;              // the stage field (the access token), when kOk
  std::uint64_t obtained_at = 0;  // the sign-in's time: another value is another sign-in
  std::string display;            // the account's name, when signed in or expired
  ~RuntimePublisherToken() { playden::steam::ZeroizeSecret(token); }
};

// RuntimeSnapshot::play_refusal_codes: Play needs the player to sign in to the game's publisher.
inline constexpr const char* kPlayRefusalPublisherSignIn = "publisher-sign-in";
// The pack doesn't list the game (it is a publisher game Playden can't start yet).
inline constexpr const char* kPlayRefusalPublisherUnsupported = "publisher-unsupported";
// The pack lists the game as untested and the player hasn't been told yet: the UI says so, then plays
// with Play(…, untested_seen = true).
inline constexpr const char* kPlayRefusalPublisherUntested = "publisher-untested";
// RuntimeLaunchView::code of a failed session the publisher refused because the account doesn't hold the game yet
// (#1275): the message says how to add it, and the UI shows it instead of "couldn't start".
inline constexpr const char* kLaunchPublisherNotActivated = "publisher-not-activated";

// What Game settings needs to pick a game's program: the Windows programs in its folder and,
// for a game Playden could not prepare, a draft recipe to start the sheet from.
struct RuntimeGameSetup {
  std::vector<runtime::GameProgram> programs;
  bool scanned = false;  // programs is the folder's latest scan
  // Set when preparing was refused: the recipe the player's choices start from (it may list
  // no launch entry yet) and whether a choice (a program, "Try anyway") can get past the refusal.
  std::optional<runtime::GameRecipe> draft;
  bool refusal_soft = false;
  // Steam's options are all for other branches and more than one of their programs is in the game's
  // folder: preparing waits for the player to choose one (Game settings' steam_launch).
  std::vector<SteamLaunchChoice> steam_choices;
};


// The Steam app ID a game's Steamworks emulator is given (RuntimeSnapshot::steamworks_apps).
struct SteamworksAppView {
  enum class Source {
    kNone,      // none: the game keeps its own Steam files ("Steam features" acts as "game")
    kStore,     // a Steam game's own app ID
    kGameFile,  // the game's steam_appid.txt
    kSettings,  // the "Steam app ID" in Game settings
  };
  std::uint32_t app_id = 0;  // 0 with kNone
  Source source = Source::kNone;
  // Game settings names another app ID, which the game's own steam_appid.txt overrides.
  bool overridden = false;
  bool operator==(const SteamworksAppView&) const = default;
};

// A preparation that ended Ready. Queue lists it after the waiting games until the player dismisses it;
// a dismissal names the finish time, so preparing the game again lists it again.
struct PreparedGame {
  std::uint32_t runtime_number = 0;
  std::int64_t finished_at = 0;  // Unix seconds
  bool operator==(const PreparedGame&) const = default;
};
inline constexpr std::int64_t kPreparedDays = 7;
inline constexpr std::size_t kMaxPrepared = 20;

// Uninstall Playden (#868): how RuntimeHost::RemovePlayden went.
struct PlaydenRemovalOutcome {
  bool complete = false;                 // every PS5 title and every file of Playden's is gone
  std::string message;                   // why it stopped, when it did
  std::vector<std::string> kept;         // kept on purpose: kept saves, an import folder that holds files
  std::vector<std::string> failed;       // files that could not be removed
  std::vector<std::string> disconnected; // drives with games that weren't connected: their playden folder stays
};

struct RuntimeSnapshot {
  std::uint64_t revision = 0;
  RuntimeHostStatus status = RuntimeHostStatus::kStarting;
  std::string reason;  // why the runtime services are unavailable
  bool kit_available = false;
  std::string kit_reason;  // why preparation is unavailable
  // The Steam client version Playden installed for Online games (Valve's manifest version); empty when none is.
  std::string steam_client_version;
  // Where Valve's client goes, installed or not: it keeps an Online game's Steam storage in userdata/<Steam3 account ID>,
  // which Cloud saves use before the client's first install too (Play installs it after the check).
  std::string steam_client_folder;
  // Games published again in the background after their USB drive changed places: how many of how many.
  std::size_t drive_updates_done = 0;
  std::size_t drive_updates_total = 0;
  std::size_t drive_updates_failed = 0;  // of those done, the ones that could not be published
  std::optional<RuntimeKit> kit;  // the admitted kit, for display
  std::vector<RuntimeInstallView> installs;
  // False while the PS5 title records could not be read (after a failed write): `installs` is then
  // empty, which does not mean that no game has a PS5 title.
  bool installs_known = true;
  // Below, games are named by runtime number (RuntimeHost::RuntimeNumberFor): a Steam game's app ID.
  // The games of the other numbers, for the fields that carry no GameId.
  std::map<std::uint32_t, GameId> runtime_games;
  // Latest refused or failed request per runtime number, for presentation, and how many
  // preparation requests the worker has finished.
  std::map<std::uint32_t, std::string> refusals;
  std::uint64_t prepares_handled = 0;
  std::optional<std::uint32_t> preparing_app;  // the game being prepared now
  // Preparations that ended Ready at most kPreparedDays ago and were not dismissed, newest first, at most
  // kMaxPrepared; only games whose title is still Ready.
  std::vector<PreparedGame> prepared;
  // Games whose preparation is asked for but not started yet, in the order they will start: each
  // waits behind another game's preparation, or for the runtime to finish starting.
  std::vector<std::uint32_t> queued_prepares;
  // Games waiting for the PS5 whose title the mounter now lists as registered, by runtime number: each is named once
  // (registered_serial counts the changes), for the UI to check it the way it does at startup.
  std::set<std::uint32_t> registered_waiting;
  std::uint64_t registered_serial = 0;
  // How far the current copy or deletion (including a leftover title) is, when
  // that is measurable; absent for steps whose progress is unknown.
  std::optional<float> work_progress;
  // A step of a game's work the install journal doesn't name (a publisher runtime being
  // extracted, during preparation or Play), in player words; work_progress tells how far it is.
  std::optional<std::uint32_t> work_app;
  std::string work_step;
  std::optional<RuntimeLaunchView> launch;
  // Settings requests no install record's journal names: left by an interrupted
  // preparation, a refused request or a finished publication. They grant nothing.
  std::size_t leftover_requests = 0;
  // Games whose PS5 title still carries its own copy of the runtime kit's files that Share runtime kit files would
  // free (#1001), and those bytes. 0 with a runtime kit that can't share them.
  std::size_t runtime_copies = 0;
  std::uint64_t runtime_copy_bytes = 0;
  // Share runtime kit files: running, and what the last run says (runtime_shares_handled counts the runs).
  bool sharing_runtime = false;
  bool runtime_share_ok = false;
  std::string runtime_share_message;
  std::uint64_t runtime_shares_handled = 0;
  // Answers to CheckActivity: the title's activity per runtime number, with the
  // check's serial so a caller can tell a fresh answer from an older one.
  std::map<std::uint32_t, std::pair<runtime::NativeActivity, std::uint64_t>> activity;
  std::uint64_t activity_serial = 0;
  // Play requests the worker has finished handling (accepted or refused).
  std::uint64_t plays_handled = 0;
  // Latest refused Play per runtime number, for presentation, and the code of those the UI acts on
  // (kPlayRefusalPublisherSignIn opens the publisher's sign-in).
  std::map<std::uint32_t, std::string> play_refusals;
  std::map<std::uint32_t, std::string> play_refusal_codes;
  // Refused Plays whose message Playden's own checks wrote for the player ("This game isn't supported yet.").
  // The others come from the launch service, in its own terms: the UI keeps those in the logs.
  std::set<std::uint32_t> play_refusals_for_player;
  // A checked session waits for Handoff on the application thread.
  bool handoff_ready = false;
  // Recipes Playden generated (from Steam's launch options or the game's files), for the settings sheet.
  std::vector<runtime::GameRecipe> generated_recipes;
  // Program choices per runtime number, from ScanPrograms and from preparation.
  std::map<std::uint32_t, RuntimeGameSetup> game_setups;
  // Steam achievement lists loaded on demand for the in-app Trophies view (by Steam app ID).
  // `trophies_serial` increments after every completed load (including failures recorded in
  // `trophies_failed`) so the UI can distinguish a transient failure from a game with 0 trophies.
  std::map<std::uint32_t, std::vector<runtime::SteamTrophyEntry>> trophies;
  std::set<std::uint32_t> trophies_failed;
  std::uint64_t trophies_serial = 0;
  // Removal: the game whose PS5 title is being removed now, the latest refusal or
  // failure per runtime number, and how many removal requests the worker has finished.
  std::optional<std::uint32_t> removing_app;
  std::map<std::uint32_t, std::string> removal_failures;
  std::uint64_t removals_handled = 0;
  // Uninstall Playden: running, and how the last one went (RemovePlayden).
  bool removing_playden = false;
  std::optional<PlaydenRemovalOutcome> playden_removal;
  std::uint64_t playden_removals_handled = 0;  // one more for each outcome, so none is missed between looks
  // Game data kept when a game was uninstalled (bottles with no install record), and their queued/running deletion or
  // latest failure (by runtime number).
  std::vector<KeptBottleView> kept_bottles;
  std::vector<std::uint32_t> queued_kept_deletes;
  std::optional<std::uint32_t> deleting_kept;
  std::map<std::uint32_t, std::string> kept_delete_failures;
  // Unrecorded PS5 titles, and their queued/running deletion or latest failure (keyed by title ID).
  std::vector<runtime::LeftoverTitle> leftover_titles;
  std::vector<std::string> queued_leftover_deletes;
  std::optional<std::string> deleting_leftover_title;
  std::string deleting_leftover_step;
  std::map<std::string, std::string> leftover_delete_failures;
  std::uint64_t leftover_deletes_handled = 0;
  // Maintenance per runtime number, and how many requests the worker has finished.
  std::map<std::uint32_t, RuntimeMaintenanceView> maintenance;
  std::uint64_t maintenance_handled = 0;
  // How many HandOverForHome requests the worker has finished.
  std::uint64_t home_handoffs_handled = 0;
  // Bytes in each game's Windows user folders (installed and kept), from the latest MeasureSaves.
  std::map<std::uint32_t, std::uint64_t> save_bytes;
  // What Playden saw of each game's play on this console (#446), and a number that grows with each change.
  PlayHistory play_history;
  std::uint64_t play_history_serial = 0;
  // What Play does before the launch is requested, per runtime number, while it runs: a game whose
  // folder moved in Playden 0.6 is republished first (kPlayUpdatingForLayout).
  std::map<std::uint32_t, std::string> play_progress;
  // Games without the PhysX engine they need, by runtime number: the version, empty when it isn't known.
  std::map<std::uint32_t, std::string> physx_needed;
  // What the latest Play from Playden went ahead without, per runtime number (Microsoft's MFC that could not be
  // downloaded): Play still starts the game, and the player sees why it may stop.
  std::map<std::uint32_t, std::string> play_notices;
  // Games whose last run couldn't start a program in their folder: a launcher, without launcher mode. Told once.
  std::map<std::uint32_t, std::string> launcher_hints;
  // A game whose last run's log shows a problem one of its settings fixes (runtime::LogSuggestion ids, #1649), by runtime
  // number. Offered once per game, at most one each time Playden starts.
  std::map<std::uint32_t, std::string> setting_suggestions;
  // Steam games with Ubisoft Connect's loader, by runtime number, served or not: Game settings shows their Ubisoft
  // Connect row (Simulation::game_settings_row_shown).
  std::set<std::uint32_t> publisher_choice_games;
  // EA games (EA's installer data, or a Steam game that starts through the EA app), by runtime number, served or not:
  // Game settings shows their EA app row.
  std::set<std::uint32_t> ea_choice_games;
  // The Steam app ID each game from another store was last prepared with, by runtime number. Steam
  // games are not listed: theirs is their own.
  std::map<std::uint32_t, SteamworksAppView> steamworks_apps;
  // Community recipes (docs/community-recipes.md), by runtime number:
  // - why the wanted community recipe was not used the last time the game was prepared or its
  //   settings published, and Playden's own recipe was ("The recipe needs runtime kit version 0.13 or newer.",
  //   runtime::kCommunityRecipeRemoved, runtime::kCommunityRecipeUnreadable); absent when it was
  //   used, or none is wanted;
  std::map<std::uint32_t, std::string> recipe_fallbacks;
  // - a recipe switch (wanted differs from the applied recipe) that did not finish, for the sheet
  //   ("The switch didn't finish: …"); the game keeps playing with its applied recipe, and the next
  //   Play or Apply settings tries again. Erased once a switch commits.
  std::map<std::uint32_t, std::string> recipe_switch_failures;
  // Community recipe objects the installed games still need, for the cache's garbage collection:
  // the applied recipes (32-hex prefixes), the full revisions whose registry values are in a bottle,
  // and the recipes unfinished settings transactions carry. The wanted choices of games are in the
  // settings file, which the cache's owner reads itself.
  std::vector<std::string> community_references;
  // Publishers whose games Playden stages, and the latest sign-in submission.
  std::map<runtime::Publisher, RuntimePublisherView> publishers;
  std::optional<RuntimePublisherSignIn> publisher_sign_in;
};

// What a refused Play shows for runtime number app (RuntimeSnapshot::play_refusals): "Could not start: …" and,
// when Playden's own check wrote it, the reason for the player. A Play refused for the publisher's sign-in
// shows neither: the sign-in it asks for (kPlayRefusalPublisherSignIn) is its message.
struct PlayRefusalView {
  std::string detail;
  std::string for_player;
};
PlayRefusalView PlayRefusalFor(const RuntimeSnapshot& snapshot, std::uint32_t app);

// Whether the game's preparation waits in the runtime's queue.
inline bool PrepareQueued(const RuntimeSnapshot& snapshot, std::uint32_t runtime_number) {
  return std::find(snapshot.queued_prepares.begin(), snapshot.queued_prepares.end(), runtime_number) !=
         snapshot.queued_prepares.end();
}

inline constexpr const char* kPlayUpdatingForLayout = "Updating this game for Playden 0.6…";
inline constexpr const char* kPlayInstallingPhysx = "Installing PhysX…";
inline constexpr const char* kPlayInstallingComponent = "Installing a component…";
inline constexpr const char* kPlayDownloadingMfc = "Downloading Microsoft's MFC for this game…";
inline constexpr const char* kPlayDownloadingPhysx = "Downloading PhysX for this game…";
inline constexpr const char* kPlayDownloadingSteamClient = "Downloading Steam's client for online play…";
inline constexpr const char* kPlaySteamClientNotDownloaded =
    "Steam's client could not be downloaded, so the game starts offline. Play again to retry.";
inline constexpr const char* kPlayMfcNotDownloaded = "Microsoft's MFC could not be downloaded. Play again to retry.";
inline constexpr const char* kPlayMfcNotInstalled = "Microsoft's MFC could not be installed for this game.";

// A downloaded game to prepare. The game files stay at install_path.
struct RuntimePrepareRequest {
  // From RuntimeHost::RuntimeNumberFor(game).
  std::uint32_t runtime_number = 0;
  std::string install_path;  // console path of the Steam install
  std::string volume_id;
  std::string title_name;    // the game's name, shown for its PS5 title
  // Steam's Windows launch options (label = Steam's description), used when Playden
  // ships no recipe for the game. launch_reason says why they are missing.
  std::vector<runtime::LaunchEntry> launches;
  std::string launch_reason;
  // No option is for the public branch: `launches` are every branch's, and Steam doesn't say
  // which program starts the game.
  bool launches_any_branch = false;
  // An imported game's program from when it was added (the Local store's). With no program in Game settings (a
  // recipe.json from the game's folder that names its own takes the player's out, #1034), Playden's recipe for the game
  // is made from the settings-only recipe's program when the copy has it, else from this one.
  std::string added_program;
  // A Steam game's folder name in a Steam library (installdir), when Steam's app details gave it.
  std::string steam_install_dir;
  // Whether the game's Steam store page names Ubisoft Connect (runtime::StoreNoticesNamePublisher): "ubisoft", "none",
  // or "" when Playden hasn't read it (the install record keeps what it had). RuntimeInstall::store_publisher.
  std::string store_publisher;
  // Whether the game's Steam store page names Denuvo (runtime::StoreNoticeNamesDenuvo): "denuvo", "none", or "" when
  // Playden hasn't read it (the install record keeps what it had). RuntimeInstall::store_drm.
  std::string store_drm;
  // The game's store hero artwork address (HeroUrl), when known (needed for GOG and Epic; Steam
  // can derive its hero address from `game`).
  std::string hero_url;
  // The game; a default one stands for the Steam game runtime_number names.
  GameId game;
};

// An imported game's folder becoming its folder in Playden ("Copy into Playden" once the copy is
// verified, "Move into Playden" for a drop-folder game): RuntimeHost::Relocate.
struct RuntimeRelocation {
  std::uint32_t runtime_number = 0;  // 0: the game has no number yet, so no PS5 title
  std::string to;                    // console path of the game's folder in Playden
  std::string volume_id;             // the install volume of `to`
  // The move itself, run on the worker under the game's publication lease once its title is
  // stopped (and at once for a game without a title): empty, or why not. It must be safe to run
  // again after it succeeded (a restart in between). For a copy it copies again the files
  // changed since they were copied. Empty: the files are at `to` already.
  std::function<std::string()> move_files;
};

// What RuntimeHost::Relocate answers once Playden is closing (BeginClosing).
inline constexpr const char* kRelocationClosing = "Playden is closing.";

struct RuntimeRelocationResult {
  enum class Outcome {
    kDone,    // the game plays from `to` (its record names it; a marked republish may still wait)
    kBusy,    // nothing changed: its title runs or is unknown, or the runtime is busy; try again
    kFailed,  // nothing changed, or the files moved but the record could not follow (try again)
  };
  Outcome outcome = Outcome::kFailed;
  std::string message;  // for the player
  // The moved publication could not be verified: the old PS5 title was removed keeping its saves,
  // and the next Play prepares the game again where it is now.
  bool prepare_again = false;
};

// The worker constructs and owns every runtime collaborator, so durable work and
// native inventory never run on the main thread. The main thread reads snapshots
// and queues requests. Play is split the same way: the worker checks the game
// and prepares the launch session, and only Handoff, on the application thread
// that constructed this object, starts the title.
class RuntimeHost {
 public:
  explicit RuntimeHost(RuntimeHostConfig config);
  ~RuntimeHost();
  RuntimeHost(const RuntimeHost&) = delete;
  RuntimeHost& operator=(const RuntimeHost&) = delete;

  bool Start();
  void Shutdown();
  // Playden quits so the player starts app_id, the game they chose Play on, from the PS5 Home
  // screen: when that game is a publisher game waiting for the PS5 that will start without its
  // publisher's sign-in (signed out, expired, or not placed), the next Shutdown first says so as a
  // system notification. Other games waiting for the PS5 are not reported; 0 reports nothing.
  void ReportHomeStartsAtQuit(std::uint32_t app_id);
  RuntimeSnapshot Snapshot() const;
  // Before any download service receives its games root.
  bool WaitForStartup();
  // The same state without a copy per call: shared and read-only, made again only after a change.
  // The UI reads it many times a frame; Snapshot() copies every field each time.
  std::shared_ptr<const RuntimeSnapshot> Shared() const;
  // A console path, as this process opens it (differs only in a host test's namespace).
  std::string HostFilePath(const std::string& console_path) const { return HostPath(console_path).string(); }
  // Queues preparation of a downloaded game, or a retry of a failed one. Games are prepared one
  // at a time, in the order asked; asking again for a queued game keeps its place.
  void Prepare(RuntimePrepareRequest request);
  // Moves a queued preparation to the front of the queue. The one running now finishes first.
  // False when the game is not queued (it started or was never asked for): nothing changes.
  bool PrepareNext(std::uint32_t runtime_number);
  // Takes a queued preparation out of the queue (its game is being uninstalled). False when it is not
  // queued: it started already, or was never asked for.
  bool WithdrawPrepare(std::uint32_t runtime_number);
  // While held, no queued preparation starts (a quit to Home waits for the running one only).
  void HoldPreparations(bool hold);
  // The player's Pause all in Queue: like a hold, no queued preparation starts (nor a drive update's next game), and
  // the one running finishes. Kept apart from the quit's hold so either can end without ending the other. Not saved:
  // a restart starts unpaused.
  void PausePreparations(bool pause);
  // Takes a finished preparation off RuntimeSnapshot::prepared; ClearPrepared takes every one off,
  // including those past the kMaxPrepared the snapshot lists.
  void DismissPrepared(std::uint32_t runtime_number, std::int64_t finished_at);
  void ClearPrepared();
  // Asks the console whether a game's PS5 title runs (from any origin, Home
  // included). A game with no prepared title reports stopped.
  void CheckActivity(std::uint32_t runtime_number);
  // The dialog for the snapshot's setting_suggestions entry was on screen.
  void SettingSuggestionShown();
  // CheckActivity, waiting up to `timeout` for the answer (kUnknown without one). For other
  // threads, such as the Cloud worker checking a game just before moving its saves.
  runtime::NativeActivity ActivityNow(std::uint32_t runtime_number, std::chrono::milliseconds timeout);
  // Queues removal of the leftover settings requests (rechecked on the worker).
  void CleanUpRequests();
  // Every stopped game whose title is current loads the runtime kit from one shared folder; its own copy goes (#1001).
  void ShareRuntimeFiles();
  // The names each game's PS5 title should carry. A Ready title whose installed
  // name differs reports an update, and Prepare applies the new name.
  void SetTitleNames(std::map<std::uint32_t, std::string> names);
  // What each Steam game's store page says about Ubisoft Connect, by runtime number (RuntimePrepareRequest::
  // store_publisher), as Playden reads the pages. A prepared game's install record takes a changed value, and Game
  // settings › Ubisoft Connect = Automatic follows it at the game's next Play.
  void SetStorePublishers(std::map<std::uint32_t, std::string> values);
  // What each Steam game's store page says about Denuvo, by runtime number (RuntimePrepareRequest::store_drm), the same
  // way: Game settings › DRM system calls = Automatic follows a changed value at the game's next Play.
  void SetStoreDrm(std::map<std::uint32_t, std::string> values);
  // Queues Play of a Ready game. With setup_program (a program in the game folder, relative to it), the title starts
  // that program once instead, with the Mouse controller preset, and the game's saved settings come back with the
  // next publication: the next Play, or the next start of Playden (RuntimeInstall::setup_program).
  // online: what this Play asks for once (runtime/online_session.h OnlineLaunch), written only when the
  // game is set to Online and gets the Steam session.
  // untested_seen: the player went past the notice for a publisher title nobody has tested
  // (kPlayRefusalPublisherUntested); it is remembered for the game and Play goes on.
  void Play(std::uint32_t runtime_number, std::string setup_program = {}, runtime::OnlineLaunch online = {},
            bool untested_seen = false);
  // A game's files changed outside the runtime (an update finished): the installs are checked again, so
  // RuntimeInstallView::files_changed follows.
  void RecheckInstalls();
  // The signed-in Steam account, for the Steamworks emulator's settings (empty when signed out).
  void SetSteamAccount(std::string account_name, std::uint64_t steam_id);
  // How the account shows to Steam friends in Online games (Friends tab › Appear invisible): written into each handoff
  // from now on (runtime/online_session.h). A handoff kept for the Home screen keeps the choice it was written with
  // until it is written again: at the game's next Play, a change of its settings or the account's next sign-in (each
  // Playden start). Safe from any thread.
  void SetSteamInvisible(bool invisible);
  // Settings › Accounts › Steam sign-in notice: whether each handoff from now on asks the Steam host to show the
  // account it signed in as (notice=1). On until the saved choice says otherwise; kept handoffs as above. Any thread.
  void SetSteamOnlineNotice(bool notice);
  // Queues removal of a game's PS5 title. Its bottle (saves and settings) is kept
  // unless delete_saves; an interrupted removal continues with its first choice.
  void Remove(std::uint32_t runtime_number, bool delete_saves);
  // Queues deletion of a game's kept bottle.
  // `kept_at`, when not 0, is the kept data the player chose (its marker's time): data kept since then under the same
  // number (a leftover title deleted in the same batch) is left alone.
  void DeleteKeptBottle(std::uint32_t runtime_number, std::int64_t kept_at = 0);
  // Uninstall Playden (#868): removes every game's PS5 title (keeping each bottle as <id>.kept with
  // keep_saves), every leftover title of Playden's, then every file Playden made on the console
  // (runtime/playden_removal.h). Refused while a game runs. The outcome is RuntimeSnapshot::playden_removal;
  // Playden then quits. A removal stopped part way is finished by the next start (uninstall.json).
  void RemovePlayden(bool keep_saves);
  // Deletes only a scanned leftover's PS5 title and registration; its game files and saves stay.
  bool DeleteLeftoverTitle(const std::string& title_id, std::string* error = nullptr);
  // The installs (by install ID) whose game files are gone while their PS5 title stays (InstallService::Gone).
  // Their titles are listed as leftovers, and deleting one uninstalls it as Remove does, keeping its saves.
  void SetGoneInstalls(std::set<std::string> install_ids);
  // Queues a scan of a game folder for the Program picker (RuntimeSnapshot::game_setups).
  void ScanPrograms(std::uint32_t runtime_number, std::string install_path);
  // Loads Steam achievement metadata and unlocks for a Steam game on demand (RuntimeSnapshot::trophies).
  void RequestGameTrophies(std::uint32_t app_id);
  // Measures each game's Windows user folders (where saves of games without Steam Cloud live).
  void MeasureSaves();
  // Reads when each installed game's title last ran a game from its session records: a game started from its Home
  // tile while Playden was closed or in the background shows as played (RuntimeSnapshot::play_history).
  void ScanPlayHistory();
  // A kit was put in place while Playden runs (the first-run kit download): the worker stops its
  // services and starts them again to admit it, publishing kStarting in between, once no launch is
  // being handed off or followed. Queued requests wait for it.
  void ReloadKit();
  // Queues maintenance of a prepared game. Each action is refused while the game's
  // title runs or its state is unknown.
  void Maintain(std::uint32_t runtime_number, RuntimeMaintenance action);
  // Finish setup quits to Home, where the game starts for the first time with nothing of Playden running: a game set
  // to Online gets the Steam session Play would hand it (HomeHandoff). Called as Playden quits, on the application
  // thread; waits up to `limit` for the worker. False when it didn't answer in time: the game then starts as before.
  bool HandOverForHome(std::uint32_t runtime_number, std::chrono::milliseconds limit);
  // A game's runtime number, which every call above takes: a Steam game's app ID; for a game from
  // another store, the number of its install record, or a new one, saved before it is returned.
  // Any thread. A new number is written to installs.json under the effective-UID hold, so it waits
  // while the worker starts up or works through a batch; with `busy`, it returns nothing at once
  // and sets *busy instead (ask again later). Nothing otherwise when the game is invalid, the
  // runtime records are not loaded (yet) or the write fails; the runtime log says which.
  // RuntimeSnapshot::runtime_games lists the number before it returns.
  std::optional<std::uint32_t> RuntimeNumberFor(const GameId& game, bool* busy = nullptr);
  // Makes `request.to` the game's folder, keeping its PS5 title, runtime number and bottle (the
  // 0.6 games move's republish, for one game): with the game's publication lease held and its title
  // stopped, move_files runs, then one record write names the new folder (moved_from the old one)
  // and the game is published again at its revision. A publication that can't be verified falls
  // back to removing the old title, keeping its saves (prepare_again). A record already naming `to`
  // (a restart after its write) only finishes the republish. A preparation queued for the game
  // answers kBusy (it names the old folder). Blocks the calling thread (never the worker's) until
  // the worker answers; a request the worker hasn't started within `timeout` is dropped and answers
  // kBusy. Once Playden is closing (BeginClosing), a request not started yet
  // answers kBusy with kRelocationClosing at once: the copy or move resumes at the next start.
  RuntimeRelocationResult Relocate(RuntimeRelocation request, std::chrono::milliseconds timeout);
  // Playden is quitting: callers waiting in Relocate for a relocation the worker hasn't started stop
  // waiting now, and new ones are refused, so the install and Local workers they block can be
  // joined before this host shuts down. Doesn't stop the worker (Shutdown does); safe to call twice.
  void BeginClosing();
  // Publisher accounts, handled on the worker. A sign-in is the credential JSON the player's
  // sign-in delivered (wiped here once handled); its outcome is RuntimeSnapshot::publisher_sign_in
  // with the returned serial, and the account is in RuntimeSnapshot::publishers.
  std::uint64_t SubmitPublisherSignIn(runtime::Publisher publisher, std::string credential);
  // The same, waiting up to `timeout` for the outcome (for the sign-in relay's answer). A timeout
  // answers not ok ("Playden is busy") and withdraws the sign-in: it is never kept later. One the
  // worker is already keeping is waited for, so the answer always matches the account.
  RuntimePublisherSignIn SubmitPublisherSignInNow(runtime::Publisher publisher, std::string credential,
                                                  std::chrono::milliseconds timeout);
  void SignOutPublisher(runtime::Publisher publisher);
  // Checks a signed-in publisher account with the server when its pack can renew it and the last renewal
  // is older than the pack's before_launch_minutes: a renewal that the server refuses marks it expired
  // (RuntimeSnapshot::publishers). For a page showing the account (a game's details).
  void CheckPublisher(runtime::Publisher publisher);
  // Checks the publisher pack again (an upload while Playden runs) and reloads the accounts. A publisher's view holds
  // the answer once its pack_check reaches the number returned (0: closing, nothing asked).
  std::uint64_t RefreshPublishers();
  // The signed-in account's access token, read on the worker, waiting up to `timeout`. With renew, the account is
  // renewed first, as a scheduled renewal would (a token the store just refused): a refused renewal marks it expired.
  // One the worker hasn't taken by then is withdrawn and answers kBusy, as is one whose caller sets `cancel` while it
  // waits. Called from a store's worker, never the UI.
  RuntimePublisherToken PublisherAccessToken(runtime::Publisher publisher, bool renew,
                                             std::chrono::milliseconds timeout,
                                             const std::atomic<bool>* cancel = nullptr);
  // Application thread only: starts the title of a prepared launch session.
  // Returns false when no session is waiting.
  bool Handoff();

 private:
  struct Composition;
  static void* Entry(void* self);
  void Run();
  // Starts the services and runs requests until Shutdown (false) or ReloadKit (true).
  bool RunServices();
  void Publish(const std::function<void(RuntimeSnapshot&)>& change);
  // With `only`, that install's title is checked again and the others keep their last
  // check (about two seconds per title on the console).
  void PublishInstalls(const Composition& composition, const std::string& only = {});
  // Empty when the title is Ready or, with *awaiting set, staged and waiting for the
  // console to register it; otherwise why not.
  std::string RunPrepare(Composition& composition, const RuntimePrepareRequest& request, bool* awaiting = nullptr);
  const runtime::GameRecipe* RecipeForPrepare(Composition& composition, const RuntimePrepareRequest& request,
                                              std::string* reason);
  // The recipe generated from Steam's launch options and the game's files, saved for later
  // preparations and switches; null with the reason for the player. quiet: a fallback made beside a
  // chosen community recipe, so a refusal publishes no draft and waits for no program choice.
  const runtime::GameRecipe* GenerateRecipeForPrepare(Composition& composition, const RuntimePrepareRequest& request,
                                                      std::string* reason, bool quiet);
  void LoadGeneratedRecipes(Composition& composition);
  // A generated recipe set up with older defaults for its engine takes the current ones and its title is published
  // again. Nothing of the game may be running. A refusal leaves the game as it was, for the next try.
  void RefreshGeneratedRecipeDefaults(Composition& composition, const runtime::RuntimeInstall& record);
  // A community recipe from the cache (RuntimeHostConfig::community_recipe_bytes) by revision or
  // 32-hex prefix: parsed, hash-checked, the community rules applied, kept for the session.
  struct CommunityLoad {
    const runtime::CommunityRecipe* recipe = nullptr;
    runtime::CommunityObjectState state = runtime::CommunityObjectState::kMissing;
    std::string reason;  // why not loaded
  };
  CommunityLoad LoadCommunityRecipe(Composition& composition, std::string_view revision_or_prefix);
  // The recipe an install record was prepared with (runtime::RecipeMatchesInstall): a shipped or
  // generated one from the loaded list, or a community one by the record's revision prefix. Null when
  // Playden no longer has it.
  const runtime::GameRecipe* RecipeOf(Composition& composition, const runtime::RuntimeInstall& record);
  const runtime::CommunityRecipe* CommunityOf(Composition& composition, const runtime::RuntimeInstall& record);
  // Whether a community recipe made for recipe_game may apply to a game: the game's own GameRef (MatchingRefOf) or the
  // game its choice records (CommunityRecipeChoice::game), and with linked also its linked game (an installed record
  // whose choice changed since, while that game stays linked).
  bool CommunityRecipeAllowed(const GameId& game, std::uint32_t runtime_number, const runtime::GameSettingsRecord& saved,
                              const GameRef& recipe_game, bool linked) const;
  // A loaded community recipe bound to one game (runtime::BindCommunityRecipe), kept for the session.
  // Another game's recipe whose program isn't in the game folder at install_path starts Playden's own program instead
  // (runtime::UseOwnProgram); the bound copy follows the folder and Playden's recipe at every call, in place.
  const runtime::CommunityRecipe* BoundCommunityRecipe(Composition& composition, const runtime::CommunityRecipe& loaded,
                                                       const GameId& game, std::uint32_t runtime_number,
                                                       const std::string& install_path,
                                                       const runtime::GameSettingsRecord& saved);
  // The GameRef whose community recipes a game takes (MatchingGameRef); nothing for another store's game without a
  // Steam app ID.
  std::optional<GameRef> MatchingRefOf(const GameId& game, std::uint32_t runtime_number,
                                       const runtime::GameSettingsRecord& saved) const;
  // The kit version a game's title runs with: the installed kit's when the title runs its runtime (or
  // the title is not made yet), otherwise unknown (CommunityRecipeFits then refuses a min_kit).
  std::optional<runtime::KitVersion> TitleKitVersion(const Composition& composition,
                                                     const runtime::RuntimeInstall* record) const;
  // For a Ready title made with another kit: the release whose capabilities its runtime surely has, from its owner
  // marker (runtime::CapabilityKitVersion: a development kit counts as the release before). Nothing otherwise.
  std::optional<runtime::KitVersion> TitleCapabilityKit(const Composition& composition,
                                                        const runtime::RuntimeInstall& record) const;
  // runtime::SelectRecipe for a game: its shipped and generated recipes, the saved record's wanted
  // community recipe (loaded from the cache) and the kit as the game's title (record, or none yet) runs it. The game
  // folder is the record's, else install_path (a game being prepared).
  runtime::RecipeSelection SelectRecipeFor(Composition& composition, const GameId& game, std::uint32_t runtime_number,
                                           const runtime::RuntimeInstall* record, const runtime::GameSettingsRecord& saved,
                                           const std::string& install_path = {});
  // The shipped and generated recipes of a game, from the loaded list.
  const runtime::GameRecipe* ShippedRecipeFor(const Composition& composition, const GameId& game,
                                              std::uint32_t runtime_number) const;
  const runtime::GameRecipe* GeneratedRecipeFor(const Composition& composition, const GameId& game,
                                                std::uint32_t runtime_number) const;
  // After a recipe switch committed: the title and bottle owner markers get the record's recipe
  // (FilesystemPackageInstaller::RebindRecipe). Idempotent; also run before Play and Update so a
  // switch interrupted between its commit and this finishes. Empty, or why not.
  std::string RebindRecipeMarkers(Composition& composition, const runtime::RuntimeInstall& record);
  // RuntimeSnapshot::community_references from the records, the registry state files and the
  // unfinished settings transactions.
  void PublishCommunityReferences(const Composition& composition);
  void PublishRecipes(const Composition& composition);
  runtime::PackageActionResult DrivePublication(Composition& composition, const runtime::RuntimeInstall& record);
  // Moves *next (an install record) to the program and folder the saved settings choose, after checking
  // them on disk. Empty on success, otherwise why not (for the player). Call only while the game is stopped.
  // recipe_switch: recipe is a recipe the game switches to, whose program may differ from the record's.
  std::string FollowChosenLaunch(const runtime::GameRecipe& recipe, const runtime::SettingsPreset* preset,
                                 const runtime::KitCapabilities& kit, const runtime::GameSettingsRecord& saved,
                                 runtime::RuntimeInstall* next, bool recipe_switch = false);
  // Puts the saved settings into a Ready title when they are newer than its publication:
  // Steam files, then a journaled settings update (profile, dxvk.conf, registry). Call only
  // while the title is stopped. Empty on success or when nothing changed; *published says
  // whether an update ran. The title keeps the launch entry it was prepared with.
  // A moved game, or an owned publication with a kit that admits unowned folders
  // (NeedsUnownedPublication), is published again at its revision.
  // steam_account_known false (at startup): the Steam emulator's files wait for the account (CatchUpSteamworks).
  // *prepare_again: refused for a reason only a new preparation gets past (recipe or settings).
  // The unowned upgrade alone (not moved, no newer settings) never refuses: its failure is in
  // *upgrade_deferred and the owned publication stays, as it played before.
  // `code`: the publication's failure code when the publication itself refused (empty otherwise).
  // With force, the settings are published again even when the title already has their revision:
  // after Update moved the title to another runtime, which may take different profile keys (120 Hz
  // output). Nothing is published when they write the same profile and dxvk.conf as before.
  // With setup_program, the saved settings are published with that program and the Mouse controller preset in
  // their place, for one run (Play). A title that publishes such a run gets its saved settings back from the next
  // call without it, whatever their revision.
  std::string RepublishSettings(Composition& composition, const runtime::RuntimeInstall& record,
                                bool* published = nullptr, bool steam_account_known = true,
                                bool* prepare_again = nullptr, std::string* upgrade_deferred = nullptr,
                                std::string* code = nullptr, bool force = false, const std::string& setup_program = {});
  // RepublishSettings without the upgrade's fallback.
  // `defaults_published`: with force, a game with no saved settings whose title has revision 0 was
  // published from Playden's defaults, so they are published again.
  std::string PublishSavedSettings(Composition& composition, const runtime::RuntimeInstall& record,
                                   bool* published, bool steam_account_known, bool* prepare_again,
                                   std::string* code = nullptr, bool force = false, bool defaults_published = false,
                                   const std::string& setup_program = {});
  // Records the program the title's profile starts once (RuntimeInstall::setup_program); empty: none.
  std::string MarkSetupProgram(Composition& composition, const std::string& install_id, const std::string& program);
  // Whether an update left its marker in the Ready game's folder (installs::kFilesChangedName).
  bool FilesChanged(const runtime::RuntimeInstall& record) const;
  // The Ready-path part of Prepare for a game whose files changed: its generated recipe is made again
  // from the request's launch options and the files (as a fresh preparation makes it), the saved
  // settings are published with it, and the marker goes. Empty, or why not (the marker stays).
  std::string RefreshChangedFiles(Composition& composition, const RuntimePrepareRequest& request,
                                  const runtime::RuntimeInstall& record);
  // A Ready game published owned (schema 2, before 0.6 or by a kit before 0.10) while the kit
  // admits unowned game folders: published again as unowned, so folders the player opened pass.
  bool NeedsUnownedPublication(const Composition& composition, const runtime::RuntimeInstall& record);
  // The request of an unowned upgrade alone (same revision, the game not moved) that failed before
  // its publication began: the record still carries the request arm, so the owned publication the
  // game played under is intact. Dropped (true), the game plays as before; Play, Update, Repair and
  // the next start try the upgrade again. Moved games and newer settings keep their request.
  bool DropUpgradeRequest(Composition& composition, const std::string& install_id, const std::string& why);
  // The 0.6 games move: rewrites the records and Cloud indexes under the old games root at startup,
  // and marks the move done once no moved Ready game is left to republish.
  bool MoveGames(Composition& composition, std::string* error);
  bool MoveGameRecords(Composition& composition);
  // USB drives can change places: records follow their games' folders. One publication still naming the old mount
  // is marked (moved_from), and the startup pass or Play publishes it again; the title itself is kept.
  void FollowUsbDrives(Composition& composition);
  // What a game's profile and descriptor should name: the search form for a USB game whose title can find its drive,
  // unless a copy on another drive would make the title refuse. Empty names install_path as it is.
  std::string UsbSearchRoot(const Composition& composition, const runtime::RuntimeInstall& record) const;
  // A Ready USB game whose publication names its folder the other way (see UsbSearchRoot).
  bool NeedsDrivePublication(const Composition& composition, const runtime::RuntimeInstall& record) const;
  bool RebaseUsbRecord(Composition& composition, runtime::RuntimeInstall record, const std::string& install_path);
  // One game of that background job. A busy console (a game running, a session Playden hasn't closed yet) makes it
  // try again shortly; a refusal is logged and left for Play.
  void RunDriveUpdateStep(Composition& composition);
  std::set<std::string> drive_update_tried_;  // install IDs, this session; worker only
  // Install IDs whose emulator's files waited for the Steam account (SteamworksStep); worker only.
  std::set<std::string> steam_step_waiting_;
  // By install ID, what the last Steam step decided for GameMigrationStep: the Steam app, and whether the game gets a
  // Steam Input controller. This session's, worker only.
  std::map<std::string, std::pair<std::uint32_t, bool>> game_migrations_;
  void FinishGamesMove(Composition& composition);
  // Relocate on the worker.
  RuntimeRelocationResult RunRelocate(Composition& composition, const RuntimeRelocation& request);
  struct PendingRelocation {
    RuntimeRelocation request;
    bool started = false;
    bool abandoned = false;  // the caller stopped waiting before it started
    std::optional<RuntimeRelocationResult> result;
  };
  // Empty when the game's Ready title is stopped with no launch pending, otherwise why not.
  std::string MaintenanceRefusal(Composition& composition, const runtime::RuntimeInstall& record);
  // Runs one maintenance action; empty message on refusal means none; *ok tells success.
  std::string RunMaintenance(Composition& composition, std::uint32_t runtime_number, RuntimeMaintenance action, bool* ok);
  // RuntimeMaintenance::kRegisterAgain for a Ready, stopped record.
  std::string RegisterTitleAgain(Composition& composition, const runtime::RuntimeInstall& record, bool* ok);
  std::string ShareRuntimes(Composition& composition, bool* ok);
  // Removes the shared runtime folders no title names, then publishes runtime_copies.
  void SweepRuntimes(Composition& composition);
  void PublishRuntimeCopies(Composition& composition);
  // Asks the mounter about each game waiting for the PS5 and names the ones it lists registered (registered_waiting).
  // Only a query: an armed registration is never submitted again.
  void CheckWaitingRegistrations(Composition& composition);
  // Schedules the next CheckWaitingRegistrations while a game waits for the PS5, and stops when none does.
  void ScheduleRegistrationCheck(Composition* composition);
  bool RegistrationCheckDueLocked() const {
    return registration_check_at_ && !snapshot_.handoff_ready && !launch_poll_ &&
           std::chrono::steady_clock::now() >= *registration_check_at_;
  }
  std::filesystem::path SaveBackupRoot(const std::string& install_id) const;
  // The preset a saved record names: a built-in one or one of the player's. One of the player's that is gone plays as
  // Playden default: *record loses its preset_id (its own changes stay), logged once per preset.
  std::optional<runtime::SettingsPreset> RecordPreset(Composition& composition, runtime::GameSettingsRecord* record);
  // A game's files and settings as the preparation steps see them.
  struct GameFiles;
  // Puts the game's files and bottle in the state its recipe and settings ask for, before it starts:
  // generic steps for every store, and Steam-file steps that act on the Steam files a game has,
  // whatever its store (the steam_api DLLs follow its "Steam features" setting). Call only while the
  // game is stopped; empty on success, otherwise why not (for the player).
  // steam_account_known false: the emulator's files (which name the account) are left as they are until the account is
  // known (CatchUpSteamworks).
  // run_through_launcher: a program run once in launcher mode starts now, before the record names it.
  std::string ApplyPreparationSteps(Composition& composition, const runtime::RuntimeInstall& record,
                                    bool steam_account_known = true, bool run_through_launcher = false,
                                    const std::string& setup_program = {});
  // The recipe, settings, folders and programs the steps act on; false when the recipe is missing or the settings are
  // invalid (publication reports those). setup_program: the program run once now, if any.
  bool FillGameFiles(Composition& composition, GameFiles& files, bool run_through_launcher,
                     const std::string& setup_program = {});
  // The Steam step, now with the account, for the games whose emulator waited for it (steam_step_waiting_).
  void CatchUpSteamworks(Composition& composition);
  // Generic steps.
  void MediaStep(Composition& composition, const runtime::RuntimeInstall& record);
  std::string Ue3EulaStep(const GameFiles& files);
  void SourceAddonStep(const GameFiles& files);  // never stops the start
  std::string Direct3D12Step(Composition& composition, const GameFiles& files);
  void KitMonoStep(Composition& composition, const runtime::RuntimeInstall& record, const char* when);  // never stops the start
  void VcRuntimeStep(const GameFiles& files);  // never stops the start
  void ProcessorStep(const GameFiles& files);  // never stops the start
  void SaveFoldersStep(Composition& c, const GameFiles& files);  // never stops the start
  std::string BottleEnvironmentStep(const GameFiles& files);
  // The Steam host's app ID for a game from another store, in the bottle's Environment (#1625); 0 takes it away.
  std::string SteamAppIdStep(const GameFiles& files, std::uint32_t app_id);
  // The recipe's registry values, tracked per install (runtime::RecipeRegistryState) so a switch
  // removes what the earlier recipe wrote and left; idempotent.
  std::string RecipeRegistryStep(Composition& composition, const GameFiles& files);
  std::string RecipeIniStep(const GameFiles& files);
  void GameMigrationStep(const runtime::RuntimeInstall& record);
  void SavedGpuIdStep(const GameFiles& files);
  void SavedGpuIdAfterPublish(Composition& c, const runtime::RuntimeInstall& record);
  void SyncSavedGpuId(const runtime::RuntimeInstall& record, const std::filesystem::path& root,
                      const runtime::EffectiveSettings& settings, const runtime::KitCapabilities& kit);
  void GogScriptStep(const GameFiles& files);  // never stops the start
  std::string RecipeFilesStep(const GameFiles& files);
  std::string DotnetHeapStep(const GameFiles& files);
  void MfcStep(const GameFiles& files);  // an upgrade: never stops the start
  // A file of a depot of Steam's shared redistributables (config_.shared_redist): the kept copy, else, for work the
  // player started, a download with the session the worker read before its hold (progress_text on the game's page
  // meanwhile), not tried again within redist_retry_wait of a failed one. Empty when there is none: *why says why, and
  // *not_downloaded whether that was the download (not the file).
  std::string SharedRedistFile(std::uint32_t depot, const std::string& name, const char* progress_text, bool* downloaded,
                               bool* not_downloaded, std::string* why);
  // Steam features = Online with the Steam host: Valve's client files in place (downloaded at Play), and no saved
  // sign-in of the client's unless the game keeps its sign-in for the Home screen. Never stops the start.
  void SteamClientStep(const GameFiles& files);
  // Steam features = Online on a title that shows the game in steamapps\common ([steam], Steam library folder = Steam's
  // folder): the client lists the bottle's Steam library and finds the game's appmanifest there, so it says the game is
  // installed (runtime/steam_library.h). Never stops the start.
  void SteamLibraryStep(Composition& composition, const GameFiles& files);
  std::filesystem::path SteamClientFolder() const;  // shared by every Online game, on internal storage
  // Playden's own record of the client it installed (version and the SHA-256 hashes of steamclient64.dll,
  // steamclient.dll and bin/SteamService.dll), while that version is the one installed; the hosts check the DLLs
  // against them.
  struct InstalledSteamClient {
    std::string version;
    std::string client64_sha256;
    std::string client32_sha256;
    std::string service_sha256;
  };
  std::optional<InstalledSteamClient> SteamClientRecord() const;
  bool SaveSteamClientRecord(const InstalledSteamClient& client);
  void PublishSteamClient();  // RuntimeSnapshot::steam_client_version
  // Steam-file steps.
  std::string SteamStubStep(const GameFiles& files);
  // And the legacy steam.dll. other_store_app_id gets the app ID SteamAppIdStep writes, 0 for none.
  std::string SteamworksStep(const GameFiles& files, bool steam_account_known, std::uint32_t* other_store_app_id = nullptr);
  // At Play: one runtime log line with the settings the game starts with (the performance overlay and the rows the
  // player or a preset set), so a report's logs show what a failed start ran with.
  void LogPlaySettings(Composition& composition, const runtime::RuntimeInstall& record);
  // How a game gets the Steam session: not at all (not set to Online), at Play only, or kept for the Home screen.
  enum class OnlineHandoff { kNone, kAtPlay, kKept };
  // invites (optional): Game invites as the game's title runs it (ask, join, show or off), when there is a handoff.
  // verbose (optional): the game's Logging is Verbose, so the title shows the Steam host's steps.
  // adapters_off (optional): Network adapters is Off, or Environment variables set PW_NSIPROXY_DISABLE = 1.
  // launcher (optional): the game starts through a launcher whose programs each start the title anew
  // (runtime::StartsThroughLauncher), so a handoff at Play goes on to the program the launcher starts.
  OnlineHandoff OnlineHandoffFor(Composition& composition, const runtime::RuntimeInstall& record,
                                 std::string* invites = nullptr, bool* verbose = nullptr, bool* adapters_off = nullptr,
                                 bool* launcher = nullptr);
  // Whether the game uses Steam CEG DRM (steam-ceg.exe, 32-bit steamclient.dll + SteamService.dll): its recipe says so,
  // or one of its programs does (runtime::FindSteamCegExecutables, which reads up to 64 of them).
  bool UsesSteamCeg(Composition& composition, const runtime::RuntimeInstall& record);
  // Whether the title's published profile starts the Steam CEG host (true) or the Steam host (false); none when it
  // names neither or can't be read.
  std::optional<bool> PublishedSteamCeg(const runtime::RuntimeInstall& record) const;
  // At Play, as the game starts: the Steam session for a game set to Online, or no leftover one for any other. True
  // when the session was handed over. renewal: a kept handoff that is there gets the account's current session, for
  // the Steam host the title's published profile starts (SyncOnlineSessions).
  bool OnlineSessionStep(Composition& composition, const runtime::RuntimeInstall& record, bool renewal = false);
  // At startup and when the Steam account changes: handoffs no game took go, kept ones get the current session, and
  // with no account every one goes. A Steam sign-in goes with its handoff: the token Valve's client saved in the bottle,
  // and its account list in the client folder once no game keeps its sign-in.
  void SyncOnlineSessions(Composition& composition, bool startup);
  void CopyTitleLogs(const Composition& composition);
  void DropOnlineSession(const std::filesystem::path& bottle);  // before a bottle is kept without its game
  // At Play, after OnlineSessionStep: no earlier Play's one-launch file, and this Play's when the session was handed
  // over (handed) and it asks something.
  void OnlineLaunchStep(const runtime::RuntimeInstall& record, bool handed, const runtime::OnlineLaunch& online);
  // What a start gets from Playden, nothing of the game running: the bottle's modes settled, then the Steam session
  // (OnlineSessionStep) and this start's one-launch file (OnlineLaunchStep). At Play, and for the first start from
  // Home after Finish setup (HomeHandoff). True when the session was handed over.
  bool HandOverOnline(Composition& composition, const runtime::RuntimeInstall& record,
                      const runtime::OnlineLaunch& online, const char* when);
  // HandOverForHome's work, on the worker: only for a game waiting for the PS5 whose title has its saved settings.
  void HomeHandoff(Composition& composition, std::uint32_t runtime_number);
  std::string InstallScriptsStep(Composition& composition, const GameFiles& files);  // and redistributables
  // A GOG game's setRegistry values (its products' goggame-<id>.script), after RecipeRegistryStep.
  std::string GogRegistryStep(const GameFiles& files);
  std::string PublisherRegistryStep(Composition& composition, const GameFiles& files);
  // An EA game Playden installed: the registry values its installer (Touchup) writes, with the installed language.
  std::string EaRegistryStep(const GameFiles& files);
  // A GOG game's redistributables (its .playden-gog/redist.list), at InstallScriptsStep's end; the outcomes go to log.
  void GogRedistStep(const GameFiles& files, const std::string& install_dir, const runtime::RedistProgress& progress,
                     const std::function<void(const runtime::RedistInstallResult&)>& log);
  // An Epic game's manifest prerequisite installer (prereq_path in .playden-install.json), at InstallScriptsStep's end.
  void EpicRedistStep(const GameFiles& files, const std::string& install_dir, const runtime::RedistProgress& progress,
                      const std::function<void(const runtime::RedistInstallResult&)>& log);
  // Stages epic-launch.exe and writes C:\playden\epic-launch.txt for an Epic game's primary launch option.
  // What EpicLaunchStep staged for a publication (epic_launch_deferred_): the bottle whose epic-launch.txt.next it
  // wrote and the game program's Windows Version value. CommitPendingEpicLaunch applies both once the publication
  // commits (or turns out not to be needed); DropPendingEpicLaunch throws them away when it is refused.
  struct PendingEpicLaunch {
    std::uint32_t runtime_number = 0;
    std::string prefix;
    std::optional<runtime::RegistryValue> windows_version;
  };
  void CommitPendingEpicLaunch();
  void DropPendingEpicLaunch();
  bool epic_launch_deferred_ = false;  // worker thread only
  std::optional<PendingEpicLaunch> pending_epic_launch_;
  std::string EpicLaunchStep(const GameFiles& files, const runtime::KitCapabilities& kit,
                             const std::string& setup_program);
  // An Epic game's program starts through epic-launch.exe, with Epic's sign-in arguments, or on its own
  // (runtime::EpicSignInGiven); false for another store's game. settings: the game's effective settings when the caller
  // has them, else read here. Every step that names the program asks this, so they agree.
  bool EpicSignIn(Composition& composition, const runtime::RuntimeInstall& record, const std::string& setup_program,
                  const runtime::EffectiveSettings* settings = nullptr);
  // What UsesEpicServices found for a program, by its host path, while its size and change time stay the same: the
  // steps of one preparation ask it several times, and it reads the whole program.
  struct EpicServicesSeen {
    std::uintmax_t size = 0;
    std::int64_t changed = 0;
    std::string manifest;  // the install record's manifest SHA-1 then
    bool uses = true;
  };
  // EpicSignIn's answers while a publication runs (EpicSignInPinScope): its profile (EpicLauncherTarget) and its
  // config (EpicLaunchStep) are decided once, even if the player changes the row in between.
  struct EpicSignInPin {
    bool active = false;
    std::map<std::uint32_t, bool> decided;
  };
  std::optional<EpicSignInPin> epic_sign_in_pin_;  // worker thread only
  struct EpicSignInPinScope;
  std::map<std::string, EpicServicesSeen> epic_services_seen_;  // worker thread only
  void EpicLauncherTarget(Composition& composition, const runtime::RuntimeInstall& record,
                          const std::string& setup_program, runtime::ProfileTarget* target);
  // The Steam app ID the game's emulator uses.
  SteamworksAppView SteamworksAppFor(const GameFiles& files) const;
  // Whether the install's title runs the installed kit's runtime: its owner markers name this kit
  // (PackageInstaller::TitleCurrent) and its bound artifacts are the kit's. A title made from an earlier kit runs
  // that kit's runtime until Update.
  bool TitleRuntimeCurrent(const Composition& composition, const runtime::RuntimeInstall& record) const;
  // The installed kit's capabilities as this install's title can use them (runtime::KitForTitleRuntime): profile
  // keys only a newer runtime takes are left out until Update. Use it wherever a profile is built for the title.
  runtime::KitCapabilities TitleKit(const Composition& composition, const runtime::RuntimeInstall& record) const;
  // Empty while the kit on disk is the one admitted at startup; otherwise what to tell the player.
  std::string KitReplaced(const Composition& composition) const;
  // Makes an owned, world-writable folder from root down to working 0755 (dxvk.conf goes there).
  std::string TightenWorkingFolder(const std::filesystem::path& root, const std::string& working);
  // Checks (and fixes, as root) config.writable_folders, the game's root and its working folder
  // (relative to the root; empty: none) before anything is written; empty, or which can't be written.
  // Call before any ManagedDirectory of the operation is opened.
  std::string EnsureWritable(const std::string& install_path, const std::string& working);
  // Once the game is published unowned (kit with game-root-unowned): opens what older Playdens
  // tightened, the folders from the game root down to its working folder that the app user owns
  // and that are 0755 become 0777, so FTP can write into them (mods). Folders of other users are
  // left alone. Call after the publication, while none of its ManagedDirectory objects is open.
  void OpenGameFolders(const Composition& composition, const runtime::RuntimeInstall& record);
  // A dxvk.conf with more than one link fails the title's start check; it becomes a copy of its own.
  std::string UnlinkDxvkConfig(const runtime::RuntimeInstall& record);
  // The bottle takes its title's modes: an open bottle (OpensBottle) is opened to FTP again (Wine made its
  // new folders 0700 and files 0600), an older title's way goes back to 0700. Only for a stopped title,
  // while no ManagedDirectory of the bottle is open. Failures are logged; the start check decides.
  void SettleBottle(Composition& composition, const runtime::RuntimeInstall& record, const char* when);
  runtime::LaunchPreflight Preflight(Composition& composition, const runtime::RuntimeInstall& record);
  // Worker only. Gives the bottle at data_root (console path) its title's modes when they drifted and its title is
  // stopped: an older title's bottle is tightened, an open one opened. record: the game's install record when
  // there is one (its title decides whether the bottle is open).
  void HealBottle(Composition& composition, const std::string& data_root, const std::string& title_id,
                  const runtime::RuntimeInstall* record);
  runtime::LaunchEvidence Evidence(Composition& composition, const runtime::RuntimeInstall& record,
                                   const std::string& session_id);
  void RunPlay(Composition& composition, std::uint32_t runtime_number, const std::string& setup_program = {},
               const runtime::OnlineLaunch& online = {}, bool untested_seen = false);
  // Removes a game's PS5 title; empty when it has none left, otherwise why not.
  // moving: the title goes because its game was installed again elsewhere (journal "remove-move"),
  // so Prepare, not Uninstall, finishes a removal that stopped part way.
  std::string RunRemove(Composition& composition, std::uint32_t runtime_number, bool delete_saves, bool moving = false);
  struct RemovalFailure { std::string code, message; };
  std::optional<RemovalFailure> RetireTitle(Composition& composition, const std::string& title_id,
                                           const std::string& operation_id,
                                           const runtime::LeftoverTitle* expected = nullptr);
  std::optional<RemovalFailure> UnregisterTitle(Composition& composition, const std::string& title_id,
                                               const std::string& operation_id);
  std::string DeleteRetiredTitle(const std::string& title_id, const std::string& operation_id);
  // A retired title's folder name: gone, still a folder, or not readable. A name that still leads to the retired
  // folder in the trash (#1473) is gone once that folder is deleted, which this does.
  // Only with delete_retired is that folder deleted; otherwise such a name counts as gone as it is.
  enum class RetiredSource { kGone, kPresent, kUnknown };
  RetiredSource CheckRetiredSource(const std::string& title_id, const std::string& operation_id, bool delete_retired);
  int LstatTitleSource(const std::filesystem::path& source, struct stat* info) const;
  // Whether a Ready game's title folder is positively gone; one that can't be read doesn't count.
  bool TitleFolderMissing(const runtime::RuntimeInstall& record) const;
  // Marks a bottle as kept saves (<install id>.kept), as Uninstall without "delete saves" does.
  std::optional<RemovalFailure> KeepBottle(const std::filesystem::path& bottle, const std::string& install_id,
                                           const GameId& game, std::uint32_t runtime_number, const std::string& name,
                                           const std::string& operation_id);
  // Keeps bottles no install record and no unrecorded PS5 title names (their title was deleted
  // as a leftover, or its record was lost) as kept saves, so Storage lists them.
  void KeepUnrecordedBottles(Composition& composition);
  PlaydenRemovalOutcome RunRemovePlayden(Composition& composition, bool keep_saves);
  // Opens a bottle no title uses (kept, set aside, or a saves backup) to FTP: folders 0777, files 0666,
  // launcher sign-ins (runtime::PrivateProfilePaths under `profile`, relative to folder) 0700/0600.
  // Logs what it couldn't open.
  void OpenKeptBottle(const std::filesystem::path& folder,
                      const std::filesystem::path& profile = "library/prefixes/game/drive_c/users/prospero");
  struct LeftoverDelete {
    runtime::LeftoverTitle title;
    std::string operation_id;
    std::string step = "retire";
  };
  std::string RunDeleteLeftover(Composition& composition, LeftoverDelete request);
  std::string SaveLeftoverDelete(Composition& composition, const LeftoverDelete& request);
  void ResumeLeftoverDeletes(Composition& composition);
  // The game of this record has no files left (SetGoneInstalls), and isn't moving.
  bool FilesGone(const runtime::RuntimeInstall& record);
  void PublishLeftoverTitles(Composition& composition);
  // Whether the console still lists the title (app.db or /user/app); unknown counts as listed.
  bool TitleListed(Composition& composition, const std::string& title_id);
  // Moves the saves of a kept bottle into the game's new bottle and drops the kept copy.
  std::string RestoreKeptSaves(Composition& composition, std::uint32_t runtime_number);
  std::string DeleteKept(Composition& composition, std::uint32_t runtime_number);
  // Lists the kept bottles; a non-Steam game's number is remembered (RememberNumber) for it.
  void PublishKeptBottles(Composition& composition);
  // Finished preparations, in prepared_history_ and the state root's prepared-history file (worker thread).
  void LoadPreparedHistory();
  void SavePreparedHistory();
  // Play history (#446), on the worker: loaded once per Run, saved and published after each change.
  void LoadPlayHistory();
  void CommitPlayHistory();
  // Each installed game's newest session record; true when the history changed.
  bool ScanPlays(Composition& c);
  std::vector<PreparedGame> ListPrepared(const Composition* composition) const;
  void PublishPrepared(const Composition* composition);
  // With an any-title kit, lists every recorded game title in the helper's allow-list so their
  // titles may start; empty on success (or with no such kit), otherwise why not.
  std::string SyncTitleAllowList(Composition& composition);
  std::filesystem::path HostPath(const std::string& console_path) const;
  // The param.json Playden wrote for the game's title, or nothing.
  std::optional<std::string> InstalledTitleParameters(const runtime::RuntimeInstall& record) const;
  std::optional<std::string> InstalledTitleName(const runtime::RuntimeInstall& record) const;
  bool TitleNameCurrent(const Composition& composition, const runtime::RuntimeInstall& record) const;
  // `installed` is the name the player gave the title with another app (#213), adopted.
  bool TitleNameIsCustom(const Composition& composition, const runtime::RuntimeInstall& record,
                         const std::string& installed) const;
  // The kit can declare a title VRR-supported (display-vrr).
  static bool KitDeclaresVariableRefresh(const Composition& composition);
  // The title's written parameters declare VRR support exactly when the kit can (an unreadable layout counts as current).
  bool TitleVariableRefreshCurrent(const Composition& composition, const runtime::RuntimeInstall& record) const;
  // The game's own icon file name in its folder (homebrew/gog_icon.hpp), empty when it has none.
  std::string GameIconFile(const runtime::RuntimeInstall& record) const;
  // The title's icon was written for the game's icon file it now has (none counts for metadata written
  // before sources were recorded). `icon_file`: GameIconFile(record).
  bool TitleIconCurrent(const Composition& composition, const runtime::RuntimeInstall& record,
                        const std::string& icon_file) const;
  // Writes the game's own title name (and icon) for its PS5 title.
  runtime::PackageActionResult WriteTitleMetadata(Composition& composition, const runtime::RuntimeInstall& record,
                                                  const std::string& title_name);
  // Polls a pending launch session and ends it once its outcome is final.
  // Returns true while a session is still undecided.
  bool PollLaunch(Composition& composition);
  void PublishLaunch(Composition& composition, const runtime::LaunchSnapshot& launch,
                     std::optional<std::int64_t> played_seconds = std::nullopt,
                     std::optional<double> run_seconds = std::nullopt);
  // Settings request files that no record's journal names; with remove, deletes them.
  std::size_t LeftoverRequests(Composition& composition, bool remove);
  void RemoveFinishedRequests(Composition& composition);
  // Publisher games: the publisher found in a game's files (cached per install), its unpacked
  // release and stage manifest, staging, the credential before Play and the status after it.
  struct PublisherRequest;
  struct InstallPublisher;
  struct CachedPublisher;
  const InstallPublisher* PublisherOf(Composition& composition, const runtime::RuntimeInstall& record);
  // The version of publisher's loaded pack; "" when none is loaded (or no publisher).
  std::string PublisherPackVersion(Composition& composition, std::optional<runtime::Publisher> publisher);
  // The game's Game settings row for publisher (Ubisoft Connect, EA app: "auto", "on" or "off"); "auto" when its
  // settings can't be read or the publisher has no row.
  std::string PublisherChoiceOf(Composition& composition, const runtime::RuntimeInstall& record,
                                runtime::Publisher publisher);
  // The title a publisher's game is served with: the one PublisherOf chose, or the pack's entry for app_id; nullptr
  // when there is none (the pack is not loaded, or doesn't list a game of a publisher that claims every game).
  const runtime::PublisherTitleSpec* PublisherTitle(Composition& composition, const InstallPublisher& game,
                                                   std::uint32_t app_id);
  // Offers the launcher hints of publisher's games that wait for its pack, now that it is loaded: all but those naming
  // an installer the pack covers (its runtime's installers and covered_installers) for a game it lists. Without the
  // pack they keep waiting.
  void OfferPublisherHints(Composition& composition, runtime::Publisher publisher);
  // Looks at the session reports written since the last look and publishes a setting to offer (setting_suggestions), once
  // per Playden start.
  void SuggestFromLogs(Composition& composition);
  // Whether the game can take the suggested value and nobody chose another one.
  bool SuggestionApplies(Composition& composition, const runtime::RuntimeInstall& record,
                         const runtime::LogSuggestion& suggestion);
  // The suggestion was on screen: it isn't made again.
  void RecordShownSuggestion(Composition& composition);
  runtime::LogSuggestionState ReadLogSuggestionState(Composition& composition);
  void WriteLogSuggestionState(Composition& composition, const runtime::LogSuggestionState& state);
  // The one published, until its dialog was shown. Worker only.
  struct OfferedSuggestion { std::string install_id; std::int64_t report = 0; std::string id; };
  std::optional<OfferedSuggestion> offered_suggestion_;
  bool logs_checked_ = false;
  bool suggestion_shown_ = false;  // under mutex_
  // Empty when the publisher's pack release and manifest are loaded, otherwise why not.
  std::string LoadPublisher(Composition& composition, runtime::Publisher publisher);
  std::string StagePublisher(Composition& composition, const runtime::RuntimeInstall& record);
  // The program the publisher's pack names for a game (titles[<app>].program, relative to the
  // install root), or "" when it names none or the pack can't be used yet (staging says why). *arguments, when given:
  // the arguments it starts with (titles[<app>].program_args).
  std::string PublisherProgram(Composition& composition, std::uint32_t app_id, runtime::Publisher publisher,
                               std::string* arguments = nullptr, const std::string& install_root = {});
  // The launcher a publisher's pack runs beside the game (stage manifest "helper"), set on the profile target
  // when the game is a staged publisher game whose pack names one.
  void PublisherHelperTarget(Composition& composition, const runtime::RuntimeInstall& record, runtime::ProfileTarget* target);
  // A prepared game whose generated recipe predates the publisher's program gets it as the
  // recipe's default launch entry (same recipe id and version); its next Play starts it, unless the
  // player chose a program. So does a game under a settings-only community recipe, whose programs are
  // the generated recipe's (SettingsOnlyProgramSource), unless that recipe names a program. Empty on
  // success or with nothing to do, otherwise why the game can't start.
  std::string AdoptPublisherProgram(Composition& composition, const runtime::RuntimeInstall& record);
  // The generated recipe a title's settings-only community recipe takes its programs from (FillSettingsOnlyRecipe),
  // or null: another recipe, a game with a shipped recipe, or settings that want another recipe now.
  // *names_program: the community file names a program of its own that this copy has (a launch_option or program
  // default that binding kept).
  runtime::GameRecipe* SettingsOnlyProgramSource(Composition& composition, const runtime::RuntimeInstall& record,
                                                 bool* names_program = nullptr);
  // This build has a pack for the publisher (pinned, an earlier one, or the publisher_release hook).
  bool PublisherAvailable(runtime::Publisher publisher) const;
  // Where a publisher's own files (stage manifest "vendor") are kept: <publisher_work_root>/vendor/<slug> (host path).
  std::string PublisherVendorDirectory(runtime::Publisher publisher) const;
  // The default ensure_publisher_runtime: extracts below <publisher_work_root>/runtime/<slug>/, one
  // extraction per folder at a time, reporting its progress as work.
  PublisherRuntimeResult EnsurePublisherRuntime(const runtime::PublisherRuntimeSpec& spec,
                                                const std::string& install_root, runtime::Publisher publisher,
                                                const runtime::PublisherRuntimeHolder& holder);
  // *failure, when given, gets the bare reason a signed-in account's credential could not be made
  // or written. untested: Play's own check for a title the pack marks untested (Play: the player went past
  // the notice, or not yet); nothing for a start outside Play, which can't show the notice.
  enum class UntestedCheck { kSkip, kAsk, kSeen };
  std::string PlacePublisherCredential(Composition& composition, const runtime::RuntimeInstall& record,
                                       std::string* code, bool* placed, std::string* failure = nullptr,
                                       UntestedCheck untested = UntestedCheck::kSkip);
  // Places the credential for a start outside Play (from Home); logs when it cannot.
  void PlacePublisherCredentialForHome(Composition& composition, const runtime::RuntimeInstall& record);
  // Renews the publisher's sign-in with its pack's refresh recipe when the last renewal is old enough. A renewed sign-in replaces the credential already placed in
  // its games' folders (a start from Home reads it); an expired one takes it out of them.
  // before_launch: the recipe's before_launch_minutes is the age that counts (0: not renewed then),
  // otherwise its every_hours.
  void RenewPublisher(Composition& composition, runtime::Publisher publisher, bool before_launch);
  // RenewPublisher's renewal itself, whatever the sign-in's age; `why` names it in the log (launch, schedule,
  // refused) and age_s is the sign-in's age then. Returns the result, or nothing when no renewal was tried
  // (no recipe or transport, the pack isn't loaded, nobody signed in).
  std::optional<runtime::PublisherRefreshResult> RenewPublisherNow(Composition& composition,
                                                                   runtime::Publisher publisher, const char* why);
  void RemovePublisherCredentialFor(Composition& composition, const runtime::RuntimeInstall& record);
  // Takes the credential out of every staged game folder of publisher.
  void RemovePublisherCredentialsOf(Composition& c, runtime::Publisher publisher);
  // Reads the status a game's last session left. from_home: a session Playden didn't start (from
  // the PS5 Home screen), which the player is told about as a system notification. A refused sign-in that
  // Playden hasn't just renewed is renewed once. Only a renewal the server refuses, or a refused sign-in that
  // was already older than the pack's before_launch_minutes with no renewal to try, expires the account; a
  // fresh one refused is the publisher refusing the account's sign-in, and the account stays (#1252).
  // before_play: read as Play starts, which places the (renewed) credential itself.
  // not_activated: set, for a session Playden started, to what the player is told when the publisher refused it
  // because the account doesn't hold the game yet; the session's failure dialog says it instead of a notice.
  void ApplyPublisherStatus(Composition& composition, const runtime::RuntimeInstall& record, bool from_home = false,
                            bool before_play = false, std::string* not_activated = nullptr);
  // Statuses left by starts from Home of publisher's stopped games with no Playden session pending.
  void ApplyHomeStatuses(Composition& composition, runtime::Publisher publisher);
  // ReportHomeStartsAtQuit's notification for app_id (worker, while stopping).
  void ReportHomeStarts(Composition& composition, std::uint32_t app_id);
  void Notify(const std::string& text) const;
  std::string RestorePublisher(Composition& composition, const runtime::RuntimeInstall& record, bool removing = false);
  void RunPublisherRequest(Composition* composition, PublisherRequest& request);
  void PublishPublishers(Composition& composition);
  std::filesystem::path PublisherAccountRoot() const;
  std::string GameName(const runtime::RuntimeInstall& record) const;
  bool Stopping() const;
  void Log(const std::string& line) const;
  void LogSteamStubPrograms(std::uint32_t app, const std::vector<runtime::GameProgram>& programs) const;
  // Worker thread: publishes the work fraction when its whole percent changes; ClearWork removes it.
  void ReportWork(std::uint64_t done, std::uint64_t total);
  void ClearWork();
  // Worker thread: makes the loaded repository the one RuntimeNumberFor asks (nullptr: none) and
  // learns its records' numbers.
  void ShareNumbers(runtime::RuntimeInstallRepository* repository);
  // Remembers a non-Steam game's number for RuntimeNumberFor and RuntimeSnapshot::runtime_games.
  void LearnNumber(const GameId& game, std::uint32_t runtime_number);

  RuntimeHostConfig config_;
  // When each redistributable's download last failed (worker only): a preparation runs its steps more than once,
  // and Play shouldn't wait for a network that just failed.
  std::map<std::string, std::chrono::steady_clock::time_point> redist_download_failed_;
  // When asking Steam for a game's Steam Input configuration last failed (worker only), by Steam app: not asked again
  // within kSteamInputRetryWait, so a Steam that doesn't answer delays one Play, not each one.
  std::map<std::uint32_t, std::chrono::steady_clock::time_point> steam_input_failed_;
  // A publisher's own files whose download failed (stage manifest "vendor"): when, and why. Not tried again within
  // redist_retry_wait.
  std::map<runtime::Publisher, std::pair<std::chrono::steady_clock::time_point, std::string>> vendor_download_failed_;
  // What the work in progress lets MfcStep do (worker only; RedistWorkScope sets it): download only for work the
  // player started, never at start-up or for other background republishing. play_app: the Play that waits, for
  // its progress line; notice: what that Play went ahead without.
  struct RedistWork {
    bool downloads = false;
    std::optional<std::uint32_t> play_app;
    std::string notice;
  };
  RedistWork redist_work_;
  struct RedistWorkScope;
  // Set by Shutdown: a download in progress gives up.
  std::atomic<bool> cancel_downloads_{false};
  mutable std::mutex mutex_;
  std::condition_variable wake_;
  std::condition_variable published_;  // notified on every Publish
  RuntimeSnapshot snapshot_;
  mutable std::shared_ptr<const RuntimeSnapshot> shared_;  // Shared()'s copy of snapshot_ at shared_revision_
  mutable std::uint64_t shared_revision_ = 0;
  std::vector<RuntimePrepareRequest> prepare_requests_;
  struct PlayRequest {
    std::uint32_t app = 0;
    std::string setup_program;  // Play(…, setup_program)
    runtime::OnlineLaunch online;  // Play(…, online)
    bool untested_seen = false;    // Play(…, untested_seen)
  };
  std::vector<PlayRequest> play_requests_;
  // Untested publisher titles whose notice the player went past this run (worker only): asked no more even when
  // the seen file can't be written.
  std::set<std::uint32_t> untested_seen_this_run_;
  struct RemovalRequest {
    std::uint32_t app = 0;
    bool delete_saves = false;
    std::optional<LeftoverDelete> leftover;
    std::uint64_t order = 0;
  };
  std::vector<RemovalRequest> remove_requests_;
  std::uint64_t next_work_order_ = 0;
  std::map<std::uint32_t, std::uint64_t> prepare_order_;
  std::vector<std::uint32_t> kept_delete_requests_;
  std::map<std::uint32_t, std::int64_t> kept_delete_expected_;  // the kept_at each request was made for
  std::optional<bool> playden_removal_request_;  // keep_saves; guarded by mutex_
  std::vector<std::pair<std::uint32_t, std::string>> scan_requests_;
  std::vector<std::uint32_t> trophy_load_requests_;
  std::vector<std::pair<std::uint32_t, RuntimeMaintenance>> maintenance_requests_;
  std::vector<std::uint32_t> home_handoff_requests_;
  std::uint64_t home_handoffs_requested_ = 0;
  std::vector<std::uint32_t> activity_requests_;
  std::vector<std::shared_ptr<PendingRelocation>> relocation_requests_;  // guarded by mutex_
  std::vector<std::unique_ptr<PublisherRequest>> publisher_requests_;
  std::uint64_t publisher_serial_ = 0;  // guarded by mutex_
  // SubmitPublisherSignInNow and the worker, guarded by mutex_: sign-ins whose waiter gave up
  // (answered busy) while the worker held them, so they are never kept; and the sign-in the
  // worker is keeping now, which its waiter waits for instead.
  std::set<std::uint64_t> withdrawn_sign_ins_;
  std::uint64_t keeping_sign_in_ = 0;
  // PublisherAccessToken and the worker, guarded by mutex_: answers by serial, and the requests whose waiter gave up.
  std::map<std::uint64_t, RuntimePublisherToken> publisher_tokens_;
  std::set<std::uint64_t> withdrawn_tokens_;
  int work_percent_ = -1;  // worker thread only: the published work percent, -1 for none
  bool launch_poll_ = false;
  // More games to publish for a USB drive that changed places, and when to try next. Guarded by mutex_.
  bool drive_updates_pending_ = false;
  std::chrono::steady_clock::time_point drive_update_not_before_{};
  // When the worker next checks whether a publisher sign-in needs renewing (RenewPublisher): a minute
  // after startup, then hourly. Guarded by mutex_.
  std::chrono::steady_clock::time_point renew_check_at_{};
  // When the worker next asks the mounter about titles waiting for the PS5; empty while none waits. Guarded by mutex_.
  std::optional<std::chrono::steady_clock::time_point> registration_check_at_;
  // Worker thread only: waiting installs already named in registered_waiting.
  std::set<std::string> registered_named_;
  std::uint32_t report_home_start_ = 0;  // guarded by mutex_: the app ReportHomeStartsAtQuit names
  bool cleanup_requested_ = false;
  bool share_runtime_requested_ = false;
  // Worker only: an install, removal or maintenance ran, so a shared runtime folder may have no title left.
  bool runtime_sweep_due_ = false;
  bool measure_requested_ = false;
  bool play_scan_requested_ = false;  // guarded by mutex_
  // Worker thread only: the play history as loaded and since changed, and whether it may be saved (it loaded).
  PlayHistory play_history_;
  bool play_history_saveable_ = false;
  std::set<std::string> gone_installs_;  // guarded by mutex_
  bool gone_installs_changed_ = false;    // guarded by mutex_
  bool kit_reload_requested_ = false;  // guarded by mutex_
  bool prepares_held_ = false;    // guarded by mutex_
  bool prepares_paused_ = false;  // guarded by mutex_
  // Whether queued preparations wait (a quit's hold or the player's pause). Called with mutex_ held.
  bool PreparesHeldLocked() const { return prepares_held_ || prepares_paused_; }
  std::vector<PreparedGame> prepared_dismissals_;  // guarded by mutex_
  bool prepared_clear_requested_ = false;          // guarded by mutex_
  std::vector<PreparedGame> prepared_history_;     // worker thread only, oldest first
  std::map<std::uint32_t, std::string> title_names_;  // guarded by mutex_
  std::string steam_account_name_;                     // guarded by mutex_
  std::uint64_t steam_id_ = 0;                         // guarded by mutex_
  std::atomic<bool> steam_invisible_{false};
  std::atomic<bool> steam_online_notice_{true};
  bool title_names_changed_ = false;
  std::map<std::uint32_t, std::string> store_publishers_;  // SetStorePublishers; guarded by mutex_
  bool store_publishers_changed_ = false;
  std::map<std::uint32_t, std::string> store_drm_;  // SetStoreDrm; guarded by mutex_
  bool store_drm_changed_ = false;
  // Records the store_drm values SetStoreDrm gave on the prepared Steam games that differ.
  void RecordStoreDrm(Composition& composition, const std::map<std::uint32_t, std::string>& values);
  // Records the store_publisher values SetStorePublishers gave on the prepared Steam games that differ.
  void RecordStorePublishers(Composition& composition, const std::map<std::uint32_t, std::string>& values);
  bool installs_recheck_requested_ = false;
  bool steam_catch_up_due_ = false;  // guarded by mutex_: CatchUpSteamworks has games to try
  bool steam_account_changed_ = false;  // guarded by mutex_: kept Steam sessions follow the account
  // The Steam session for this batch of work, read before its effective-UID hold (worker thread only).
  std::optional<runtime::OnlineSession> batch_online_session_;
  bool batch_online_session_loaded_ = false;
  bool startup_online_session_ = true;  // a stored Steam session at startup, read before its hold
  // Guards the worker's launch service and preflight cache for Handoff.
  std::mutex launch_mutex_;
  runtime::LaunchService* launch_ = nullptr;
  Composition* launch_composition_ = nullptr;
  pthread_t application_thread_{};
  // Runtime numbers of games from other stores. Lock order: the effective-UID hold (which the
  // worker keeps around startup and each batch, repository use included), then numbers_mutex_,
  // then the repository's own lock (never the other way round), then mutex_. A number lookup that
  // may write the repository takes the hold first: a repository write waits for the hold itself.
  mutable std::mutex numbers_mutex_;
  std::unordered_map<GameId, std::uint32_t> numbers_;     // guarded by numbers_mutex_
  runtime::RuntimeInstallRepository* numbers_repository_ = nullptr;  // guarded by numbers_mutex_
  bool stopping_ = false;
  bool closing_ = false;  // BeginClosing: relocations not started answer at once
  bool started_ = false;
  void* thread_ = nullptr;  // pthread_t storage, owned by the implementation
};

// Canonical random (version 4) UUID from /dev/urandom, or nothing (platform/random_id.h).
std::optional<std::string> RandomUuid();

// How long a session ran, in seconds, from a title's session report (library/logs/session-N.log, TELEMETRY.md):
// from the "PW_WINE64 session id=<session_id> phase=running" record to the first "PW_WINE64 session_end" record after
// it, by their "REC ... t=<seconds>" times. Nothing when the report doesn't hold both: another session's report, a
// session that didn't get going, or a long one whose start moved to the older chunk (session-N.previous.log).
std::optional<double> SessionRunSeconds(std::string_view report, std::string_view session_id);

}  // namespace playden::homebrew
