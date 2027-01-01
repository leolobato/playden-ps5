// homebrew_live_model_test.cpp - Live homebrew model boundary tests.
// Copyright (c) 2026 Playden contributors
// SPDX-License-Identifier: MIT

#undef fsync
#include "homebrew/simulation.hpp"
#include "runtime/my_templates.h"
#include "runtime/game_settings.h"

#include <cerrno>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include "steam_id.h"

// The managed-directory translation unit in this test redirects fsync here. All
// calls remain real except the selected directory barrier, after an atomic rename.
static int directory_syncs_before_failure = -1;
extern "C" int playden_live_test_fsync(int fd) {
    struct stat status {};
    if (directory_syncs_before_failure >= 0 && ::fstat(fd, &status) == 0 && S_ISDIR(status.st_mode) &&
        directory_syncs_before_failure-- == 0) {
        errno = EIO;
        return -1;
    }
    return ::fsync(fd);
}

namespace {

using playden::homebrew::AccountUpdate;
using playden::homebrew::AuthState;
using playden::homebrew::ModelMode;
using playden::homebrew::Route;
using playden::homebrew::ServiceAction;
using playden::homebrew::Simulation;

void check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

bool settings_page_with(playden::homebrew::Simulation& simulation, const std::string& key);

void activate(Simulation& model, const std::string& key) {
    settings_page_with(model, key);
    check(model.action("focus:" + key), "requested live row must exist");
    check(model.action("cross"), "requested live row must activate");
}

bool has_action(const std::vector<playden::homebrew::ServiceRequest>& actions, ServiceAction expected) {
    return std::find(actions.begin(), actions.end(), expected) != actions.end();
}

Simulation make_live(const std::filesystem::path& base) {
    return Simulation(base / "fixtures-that-do-not-exist", base / "missing" / "profile.json", ModelMode::Live);
}

void live_starts_clean_and_never_reads_or_writes_fixtures(const std::filesystem::path& base) {
    auto model = make_live(base);
    const auto& state = model.state();
    check(!state.simulation_mode && state.account().authentication == AuthState::SignedOut,
          "live model starts signed out and identifies itself as live");
    check(state.games.empty() && state.jobs.empty() && state.installations.empty() && state.volumes.empty(),
          "live model does not inherit fixture library or operation state");
    check(state.runtime == playden::homebrew::RuntimeState::Unavailable && state.clock_ticks == 0,
          "live model starts without synthetic runtime readiness or fixture time");
    check(!model.view().show_simulation_label && model.snapshot().find("\"simulation\":false") != std::string::npos,
          "live presentation and diagnostics do not claim simulation mode");
    check(model.last_error().empty(), "missing fixture and profile paths are not consulted in live mode");

    const auto clock = state.clock_ticks;
    check(!model.scenario("default"), "scenario API is unavailable in live mode");
    check(!model.action("scenario:qr-approved") && !model.action("inject:qr-approved")
              && !model.action("route:library") && !model.action("install:1:external")
              && !model.action("runtime-retry"),
          "synthetic scenario, injection, route, install and runtime actions are unavailable live");
    model.tick(100);
    check(model.state().clock_ticks == clock && model.state().account().authentication == AuthState::SignedOut,
          "manual ticks cannot advance live authentication or fixture time");
    check(!std::filesystem::exists(base / "missing" / "profile.json"),
          "live interactions do not create the comparison profile");

    model.SetControllerConnected(false);
    check(!model.state().controller_connected, "production controller connection state has an explicit setter");
}

void live_dispatches_bounded_service_effects_and_replaces_challenges(const std::filesystem::path& base) {
    auto model = make_live(base);
    activate(model, "startup-connect");
    auto actions = model.TakeServiceActions();
    check(actions.size() == 1 && actions.front() == ServiceAction::BeginQr,
          "connect dispatches one QR begin effect");
    check(model.TakeServiceActions().empty(), "taking service actions drains the queue");

    model.UpdateAccount({AuthState::Waiting, {}, {}, "https://example.invalid/first-secret", {}, false});
    check(model.state().account().challenge_url == "https://example.invalid/first-secret",
          "external challenge is accepted for presentation");
    model.UpdateAccount({AuthState::Waiting, {}, {}, "https://example.invalid/replacement-secret", {}, false});
    check(model.state().account().challenge_url == "https://example.invalid/replacement-secret",
          "new external challenge replaces the prior challenge");
    check(model.snapshot().find("replacement-secret") == std::string::npos,
          "diagnostic snapshot omits the private challenge URL");
    model.UpdateAccount({AuthState::Expired, {}, {}, {}, "Code expired", false});
    check(model.state().account().challenge_url.empty() && model.view().subtitle == "Code expired",
          "external update can clear the challenge and expose a static recovery error");

    activate(model, "qr-refresh");
    model.action("circle");
    actions = model.TakeServiceActions();
    check(actions.size() == 2 && actions[0] == ServiceAction::BeginQr && actions[1] == ServiceAction::CancelQr,
          "retry and cancel dispatch ordered service effects without synthetic approval");

    for (int index = 0; index < 40; ++index) {
        activate(model, "startup-connect");
        model.action("circle");
    }
    actions = model.TakeServiceActions();
    check(actions.size() == 32, "pending service effects are bounded to 32 entries");
}

void failed_signout_preserves_account_until_external_clear(const std::filesystem::path& base) {
    auto model = make_live(base);
    model.UpdateAccount({AuthState::SignedIn, "76561198000000001", "Synthetic Tester", {}, {}, false});
    check(model.state().navigation.route == Route::Home && !model.state().account().cache_available,
          "authentication success does not invent a delivered cache");
    check(model.snapshot().find("76561198000000001") == std::string::npos
              && model.snapshot().find("Synthetic Tester") == std::string::npos,
          "live snapshot omits account identity");

    model.action("l1");
    check(model.state().navigation.route == Route::Settings, "controller navigation reaches account settings");
    activate(model, "settings-signout");
    activate(model, "confirm-destructive");
    auto actions = model.TakeServiceActions();
    check(has_action(actions, ServiceAction::SignOut) && model.state().account().authentication == AuthState::SigningOut,
          "confirmed signout dispatches a barrier and waits for the service result");
    check(model.state().account().id == "76561198000000001",
          "pending signout does not clear account state before durable service completion");

    model.UpdateAccount({AuthState::Failed, "76561198000000001", "Synthetic Tester", {}, "Sign out failed", false});
    check(model.state().account().authentication == AuthState::Failed
              && model.state().account().id == "76561198000000001"
              && model.state().account().error == "Sign out failed"
              && model.view().subtitle == "Sign out failed",
          "failed signout preserves the account and shows the external error without fake success");

    model.UpdateAccount({AuthState::SignedOut, {}, {}, {}, {}, true});
    check(model.state().account().id.empty() && model.state().account().display_name.empty()
              && model.state().games.empty() && model.state().navigation.modals.empty()
              && model.state().navigation.route == Route::Startup,
          "confirmed external account clear removes account-specific state and restores safe startup focus");
}

void account_commands_dispatch_refresh_and_switch_barriers(const std::filesystem::path& base) {
    auto refresh = make_live(base);
    refresh.UpdateAccount({AuthState::SignedIn, "76561198000000002", "Refresh Tester", {}, {}, false});
    refresh.action("l1");
    activate(refresh, "settings-account");
    activate(refresh, "refresh-library");
    auto actions = refresh.TakeServiceActions();
    check(actions.size() == 1 && actions.front() == ServiceAction::RefreshLibrary
              && refresh.state().account().authentication == AuthState::SignedIn
              && refresh.state().library_loading && refresh.state().library_syncing,
          "account sync dispatches refresh and remains pending external completion");
    check(refresh.state().navigation.route == Route::Settings,
          "Refresh library in Steam's account sheet keeps Settings on screen, as GOG's does");

    auto switching = make_live(base);
    switching.UpdateAccount({AuthState::SignedIn, "76561198000000003", "Switch Tester", {}, {}, false});
    switching.action("l1");
    activate(switching, "settings-account");
    activate(switching, "account-switch");
    activate(switching, "confirm-destructive");
    actions = switching.TakeServiceActions();
    check(actions.size() == 1 && actions.front() == ServiceAction::SwitchAccount
              && switching.state().account().authentication == AuthState::SigningOut
              && switching.state().account().id == "76561198000000003",
          "confirmed account switch dispatches a barrier without prematurely clearing identity");
}

void settings_survive_account_restore_and_cache_action_is_honest(const std::filesystem::path& base) {
    std::filesystem::create_directories(base);
    std::filesystem::permissions(base, std::filesystem::perms::owner_all);
    const auto file = base / "game-settings.json";
    playden::runtime::GameSettingsRecord stored;
    stored.revision = 3;
    stored.overrides["resolution"] = "1280x720";
    std::string reason;
    check(playden::runtime::SaveGameSettingsFile(file.string(), {{SteamId(220), stored}}, &reason), "seed live settings");
    auto model = make_live(base);
    model.SetGameSettingsFile(file);
    model.UpdateAccount({AuthState::Restoring, {}, {}, {}, {}, true});
    check(model.state().game_settings.count(SteamId(220)) && model.state().game_settings.at(SteamId(220)) == stored,
          "initial account restore retains device game settings");
    model.UpdateAccount({AuthState::SignedOut, {}, {}, {}, {}, true});
    model.SetWallClock(100);
    std::map<playden::GameId, playden::runtime::GameSettingsRecord> loaded;
    check(playden::runtime::LoadGameSettingsFile(file.string(), &loaded, &reason) && loaded.at(SteamId(220)) == stored,
          "sign-out does not erase settings from disk");
    model.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    playden::GameSummary game;
    game.id = SteamId(220);
    game.title = "Half-Life 2";
    check(model.UpdateLibrary({{game}, false, {}, false, true, 100}), "settings game library delivered");
    {
        std::ofstream corrupt(file);
        corrupt << "malformed settings";
    }
    model.SetGameSettingsFile(file);
    check(model.state().game_settings.count(SteamId(220)) && model.state().game_settings.at(SteamId(220)) == stored,
          "failed settings reload preserves the current records");
    model.action("r1");
    check(!model.state().navigation.modals.empty() &&
              model.state().navigation.modals.back().title == "Game settings could not be read",
          "a settings load failure waits in a dialog");
    activate(model, "alert-ok");
    std::ifstream unchanged(file);
    std::string contents;
    std::getline(unchanged, contents);
    check(contents == "malformed settings", "load failure blocks destructive automatic save");
    check(model.action("details:220"), "open settings game details");
    activate(model, "details-more");
    check(std::none_of(model.view().rows.begin(), model.view().rows.end(),
                       [](const auto& row) { return row.key == "game-settings"; }),
          "live settings wait until the game has a prepared PS5 title");
}

// Game settings has two pages: the summary, and over it the list that Change settings… opens. Tests name rows on
// either page; this goes to the page that has the row, as a player would, and stays put when neither has it.
bool settings_page_with(playden::homebrew::Simulation& simulation, const std::string& key) {
    const auto shown = [&] {
        for (const auto& row : simulation.view().rows)
            if (row.key == key) return true;
        return false;
    };
    if (shown()) return true;
    const auto& modals = simulation.state().navigation.modals;
    if (modals.empty()) return false;
    // A row on neither page leaves the page and its focus as they were.
    const std::string start_id = modals.back().id;
    const std::string start_focus = simulation.state().navigation.focus_key;
    const auto restore = [&] {
        if (!simulation.state().navigation.modals.empty() && simulation.state().navigation.modals.back().id == start_id)
            simulation.action("focus:" + start_focus);
        return false;
    };
    if (modals.back().id == "game-settings-list") {
        simulation.action("circle");
        if (shown()) return true;
        simulation.action("focus:change-settings");
        simulation.action("cross");
    } else if (modals.back().id == "game-settings" && simulation.action("focus:change-settings") && simulation.action("cross")) {
        if (shown()) return true;
        simulation.action("circle");
    } else {
        return false;
    }
    return shown() || restore();
}

const playden::homebrew::ViewRow* find_row(Simulation& model, const std::string& key) {
    settings_page_with(model, key);
    const auto& rows = model.view().rows;
    const auto found = std::find_if(rows.begin(), rows.end(), [&key](const auto& row) { return row.key == key; });
    return found == rows.end() ? nullptr : &*found;
}

bool has_notice(const Simulation& model, const std::string& id) {
    const auto& notices = model.state().notices;
    return std::any_of(notices.begin(), notices.end(), [&id](const auto& notice) { return notice.id == id; });
}

// Steam features = Online on a game the store lists with Valve Anti-Cheat says the account could be banned, on the
// choice and on the row once chosen. Without the store's word, Online keeps its own text.
// Game settings › Controller while the game's title updates to the runtime kit's runtime: the panel drops the older
// rows (and their heading) once its layout plays, without being closed and opened again.
void live_controller_panel_follows_runtime_update(const std::filesystem::path& base) {
    std::filesystem::create_directories(base);
    auto model = make_live(base);
    model.SetGameSettingsFile(base / "panel-settings.json");
    model.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {}}}, {});
    model.SetKitCapabilities(playden::runtime::KitCapabilitiesFromManifest({"dxvk", "input-map", "touchpad-switch"}, true));
    model.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    playden::GameSummary game;
    game.id = SteamId(220);
    game.title = "Half-Life 2";
    check(model.UpdateLibrary({{game}, false, {}, false, true, 100}), "panel game library delivered");
    model.UpdateInstalls({}, {{SteamId(220), 1024, "internal", true}});
    playden::homebrew::LiveRuntimeGame runtime;
    runtime.game_id = SteamId(220);
    runtime.prepared = runtime.has_title = true;
    runtime.runtime_current = false;  // the title still runs an older runtime
    runtime.launch_entry_id = "game";
    runtime.activity = playden::homebrew::TitleActivity::Stopped;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    check(model.action("details:220"), "open the panel game's details");
    activate(model, "details-more");
    activate(model, "game-settings");
    check(model.action("focus:change-settings") && model.action("cross"), "Change settings");
    check(model.action("focus:controller-panel") && model.action("cross"), "the Controller panel opens");
    // A layout chosen now waits for the update: the older rows play until then, under their heading.
    check(model.action("focus:setting-controller_layout") && model.action("cross"), "the layout editor opens");
    check(model.action("triangle") && model.action("focus:layout-template-wasd-mouse") && model.action("cross") &&
              model.action("focus:layout-template-confirm") && model.action("cross"),
          "a template is used");
    model.action("circle");
    const auto has = [&](const std::string& key) {
        const auto& keys = model.state().navigation.modals.back().action_keys;
        return std::find(keys.begin(), keys.end(), key) != keys.end();
    };
    check(model.state().navigation.modals.back().id == "controller-panel" && has("heading-until-kit-update") &&
              has("setting-controller_preset"),
          "while the layout waits, the older rows show under their heading");
    runtime.runtime_current = true;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    check(model.state().navigation.modals.back().id == "controller-panel" && !has("heading-until-kit-update") &&
              !has("setting-controller_preset") && !has("button-mapping"),
          "after the update the open panel drops the older rows");
    // My templates in live mode: a save the file can't take is refused, and neither the list nor the file changes.
    {
        const auto folder = base / "templates";
        std::filesystem::create_directories(folder);
        std::filesystem::permissions(folder, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
        const auto file = playden::runtime::MyTemplatesPath(folder / "game-settings.json");
        check(model.SetMyTemplatesFile(file).status == playden::runtime::MyTemplatesLoadStatus::kLoaded,
              "my templates: the live file loads");
        check(model.action("focus:setting-controller_layout") && model.action("cross"), "my templates: the editor opens");
        check(model.action("focus:layout-input-cross") && model.action("cross") && model.action("focus:layout-kind-mouse") &&
                  model.action("cross") && model.action("focus:layout-mouse-right") && model.action("cross"),
              "my templates: Cross sends the right button");
        std::filesystem::permissions(folder, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec,
                                     std::filesystem::perm_options::replace);
        check(model.action("focus:layout-save-template") && model.action("cross") && model.state().editor.active,
              "my templates: Save opens the keyboard");
        model.action("clear");
        model.text("Refused");
        model.action("done");
        check(model.state().navigation.modals.back().title == "The template was not saved" && model.MyTemplates().empty() &&
                  !std::filesystem::exists(file),
              "my templates: a write the folder refuses changes nothing");
        std::filesystem::permissions(folder, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
        model.action("cross");
    }
    while (!model.state().navigation.modals.empty()) model.action("circle");
}

void live_vac_warns_on_online(const std::filesystem::path& base) {
    std::filesystem::create_directories(base);
    playden::runtime::SetOnlineSteamEnabled(true);
    auto model = make_live(base);
    model.SetGameSettingsFile(base / "vac-settings.json");
    model.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {}}}, {});
    // A runtime kit that runs Steam beside the game: Online is offered.
    model.SetKitCapabilities(playden::runtime::KitCapabilitiesFromManifest({"dxvk", "helper-process"}, true));
    model.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    playden::GameSummary game;
    game.id = SteamId(220);
    game.title = "Half-Life 2";
    check(model.UpdateLibrary({{game}, false, {}, false, true, 100}), "VAC game library delivered");
    model.UpdateInstalls({}, {{SteamId(220), 1024, "internal", true}});
    playden::homebrew::LiveRuntimeGame runtime;
    runtime.game_id = SteamId(220);
    runtime.prepared = runtime.has_title = true;
    runtime.runtime_current = true;
    runtime.launch_entry_id = "game";
    runtime.activity = playden::homebrew::TitleActivity::Stopped;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    check(model.action("details:220"), "open the VAC game's details");
    activate(model, "details-more");
    activate(model, "game-settings");
    const std::string warning = "This game uses Valve Anti-Cheat (VAC). Playing it online could get your account banned from this game.";
    activate(model, "section-compatibility");
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});  // the console's answer: not running
    const auto opens_picker = [&] {
        activate(model, "setting-steam_features");
        if (find_row(model, "unlock-setting")) activate(model, "unlock-setting");
    };
    opens_picker();
    const auto* online = find_row(model, "choice-1");
    check(online && online->title == "Online (experimental)" && online->subtitle.find(warning) == std::string::npos,
          "without the store's word, Online keeps its own text");
    check(model.action("circle"), "close the Steam features picker");
    model.UpdateStoreDetails(SteamId(220), "A game.", {"Action"}, "full", true);
    activate(model, "setting-steam_features");
    online = find_row(model, "choice-1");
    check(online && online->enabled && online->subtitle.rfind(warning, 0) == 0, "a VAC game's Online choice warns about bans");
    check(find_row(model, "choice-0") && find_row(model, "choice-0")->subtitle.find(warning) == std::string::npos,
          "Offline emulation doesn't warn");
    activate(model, "choice-1");
    const auto* row = find_row(model, "setting-steam_features");
    check(row && row->value == "Online (experimental)" && row->subtitle.rfind(warning, 0) == 0,
          "the Steam features row warns while a VAC game is on Online");
    // A game that starts beside its publisher's launcher can't run it with Online: that warning comes first, on the
    // row and on the choice. A publisher whose pack runs no launcher leaves the VAC warning.
    const std::string launcher_warning =
        "Not supported for this game yet: it needs the Rockstar launcher, which doesn't run with Online. Use Offline emulation.";
    playden::homebrew::LivePublishers publishers;
    publishers.publishers.push_back(
        {"rockstar", "Rockstar Games", "Rockstar", playden::homebrew::PublisherAccountState::SignedOut, {}, 0, true});
    publishers.games[SteamId(220)] = "rockstar";
    model.SetPublishers(publishers);
    row = find_row(model, "setting-steam_features");
    check(row && row->subtitle.find("VAC") != std::string::npos, "a publisher without a launcher keeps the VAC warning");
    publishers.publishers[0].launcher = true;
    model.SetPublishers(publishers);
    row = find_row(model, "setting-steam_features");
    check(row && row->subtitle.rfind(launcher_warning, 0) == 0, "the Steam features row says Online can't start the publisher's launcher");
    activate(model, "setting-steam_features");
    online = find_row(model, "choice-1");
    check(online && online->subtitle == launcher_warning, "the Online choice says the publisher's launcher doesn't run");
    check(find_row(model, "choice-0") && find_row(model, "choice-0")->subtitle.find("launcher") == std::string::npos,
          "Offline emulation doesn't warn about the launcher");
    check(model.action("circle"), "close the Steam features picker again");
    model.SetPublishers({});
    // Ubisoft Connect is listed only for a game with its loader (the runtime says which).
    check(!find_row(model, "setting-ubisoft_connect"), "Ubisoft Connect is not listed for a game without its loader");
    publishers = {};
    publishers.choice.insert(SteamId(220));
    model.SetPublishers(publishers);
    const auto* ubisoft = find_row(model, "setting-ubisoft_connect");
    check(ubisoft && ubisoft->value == "Automatic", "Ubisoft Connect is listed, Automatic, for a game with its loader");
    model.SetPublishers({});
    row = find_row(model, "setting-steam_features");
    // Game invites shows only once the game is Online. A runtime kit without title-notify runs Ask as Off, and its
    // picker offers only Join at once and Off.
    const auto* invites = find_row(model, "setting-game_invites");
    check(invites && invites->value == "Off" &&
              invites->subtitle.find("Needs a runtime kit that shows game invites.") != std::string::npos,
          "Game invites shows Off and why on a runtime kit without notifications");
    activate(model, "setting-game_invites");
    check(find_row(model, "choice-0") && !find_row(model, "choice-0")->enabled && find_row(model, "choice-1")->enabled &&
              !find_row(model, "choice-2")->enabled && find_row(model, "choice-3")->enabled,
          "only Join at once and Off can be picked");
    check(model.action("circle"), "close the Game invites picker");
    activate(model, "setting-steam_features");
    activate(model, "choice-0");
    check(!find_row(model, "setting-game_invites"), "Game invites is not listed for Offline emulation");
    playden::runtime::SetOnlineSteamEnabled(false);
}

// Workshop items (#856) follow the game's Steam features: in Online Steam installs every subscription, so nothing turns
// and Apply downloads them all with no choice saved; Offline emulation keeps the switches, and the game's own files say
// which setting hands them over.
void live_workshop_items_follow_steam_features(const std::filesystem::path& base) {
    std::filesystem::create_directories(base);
    playden::runtime::SetOnlineSteamEnabled(true);
    auto model = make_live(base);
    model.SetGameSettingsFile(base / "workshop-settings.json");
    model.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {}}}, {});
    model.SetKitCapabilities(playden::runtime::KitCapabilitiesFromManifest({"dxvk", "helper-process", "steam-library-path"}, true));
    model.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    playden::GameSummary game;
    game.id = SteamId(1942280);
    game.title = "Brotato";
    check(model.UpdateLibrary({{game}, false, {}, false, true, 100}), "workshop: library delivered");
    model.UpdateInstalls({}, {{SteamId(1942280), 1024, "internal", true}});
    playden::homebrew::LiveRuntimeGame runtime;
    runtime.game_id = SteamId(1942280);
    runtime.prepared = runtime.has_title = true;
    runtime.runtime_current = true;
    runtime.launch_entry_id = "game";
    runtime.activity = playden::homebrew::TitleActivity::Stopped;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    check(model.action("details:1942280"), "workshop: details open");
    activate(model, "details-more");
    const auto subtitle = [&model] {
        const auto& rows = model.view().rows;
        const auto row = std::find_if(rows.begin(), rows.end(), [](const auto& value) { return value.key == "workshop-items"; });
        return row == rows.end() ? std::string("(no row)") : row->subtitle;
    };
    check(subtitle() == "Games that ask Steam for their items need Steam features set to Offline emulation.", "workshop: the game's own files");
    const auto choose_setting = [&model, &runtime](const char* setting, const char* choice) {
        activate(model, "game-settings");
        activate(model, "section-compatibility");
        model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});  // the console's answer: not running
        activate(model, setting);
        if (find_row(model, "unlock-setting")) activate(model, "unlock-setting");
        activate(model, choice);
        while (!model.state().navigation.modals.empty()) model.action("circle");
        activate(model, "details-more");
    };
    const auto choose = [&](const char* choice) { choose_setting("setting-steam_features", choice); };
    using A = playden::homebrew::WorkshopItemAction;
    using playden::homebrew::RowKind;
    // 1 is in the bottle; 2 was turned off in Offline emulation and isn't.
    playden::homebrew::LiveWorkshopItems listing;
    listing.game_id = SteamId(1942280);
    listing.items = {{1, "Mod", 1'000'000, true, true, A::Keep, A::Remove, 0, 1'000'000},
                     {2, "Off mod", 2'000'000, true, false, A::Download, A::SkipOff, 2'000'000, 0}};
    listing.saved_off = {2};
    choose("choice-1");
    // Online, but the game in Playden's folder: Valve's client gets none of the items. The sheet says what they need
    // and keeps the switches of Offline emulation, where they work.
    const std::string hint = "In Online, Workshop items need Game settings › Steam library folder set to Steam's folder.";
    check(subtitle() == hint, "workshop: Online in Playden's folder says what the items need");
    activate(model, "workshop-items");
    model.UpdateWorkshopItems(listing);
    check(model.view().subtitle == hint && model.view().legends.front() == "Cross Turn on or off",
          "workshop: the sheet says it too, and keeps the switches");
    auto row = find_row(model, "workshop-item-2");
    check(row && row->kind == RowKind::Toggle && row->enabled && !row->selected, "workshop: the Offline choice holds");
    activate(model, "workshop-item-2");
    activate(model, "workshop-item-1");
    model.TakeInstallRequests();
    activate(model, "workshop-apply");
    auto requests = model.TakeInstallRequests();
    check(requests.size() == 1 && !requests[0].workshop_all && (requests[0].workshop_off == std::vector<std::uint64_t>{1}),
          "workshop: Apply saves the choice as in Offline emulation");
    while (!model.state().navigation.modals.empty()) model.action("circle");
    activate(model, "details-more");
    choose_setting("setting-steam_library_path", "choice-0");
    check(subtitle() == "In Online, Steam installs every item you subscribe to.", "workshop: Online says Steam installs them");
    activate(model, "workshop-items");
    model.UpdateWorkshopItems(listing);
    check(model.view().subtitle == "In Online, Steam installs every item you subscribe to. Unsubscribe on Steam to remove one.",
          "workshop: the sheet says Steam installs every subscription");
    check(model.view().legends.front() == "Cross Select", "workshop: Online has nothing to turn on or off");
    row = find_row(model, "workshop-item-1");
    check(row && row->kind == RowKind::Status && row->value == "1 MB" && row->subtitle.empty(), "workshop: an item is a plain row");
    row = find_row(model, "workshop-item-2");
    check(row && row->kind == RowKind::Status && row->subtitle == "Downloads", "workshop: an item turned off downloads in Online");
    activate(model, "workshop-item-2");
    activate(model, "workshop-item-1");
    check(find_row(model, "workshop-item-2")->subtitle == "Downloads" && find_row(model, "workshop-item-1")->subtitle.empty(),
          "workshop: Cross turns nothing in Online");
    row = find_row(model, "workshop-apply");
    check(row && row->enabled && row->subtitle == "Downloads 1 item", "workshop: Apply downloads every subscription");
    model.TakeInstallRequests();
    activate(model, "workshop-apply");
    requests = model.TakeInstallRequests();
    check(requests.size() == 1 && requests[0].kind == playden::homebrew::InstallRequestKind::ChangeWorkshop &&
              requests[0].workshop_all && requests[0].workshop_off.empty(),
          "workshop: Online asks for every item and leaves the saved choice alone");
    // A cut-short list, with an item Playden holds that it doesn't name and that was turned off in Offline emulation:
    // the Online job keeps it, so the sheet doesn't promise to delete it.
    activate(model, "details-more");
    activate(model, "workshop-items");
    auto cut = listing;
    cut.truncated = true;
    cut.items.push_back({3, "Held", 3'000'000, false, false, A::Keep, A::Remove, 0, 3'000'000});
    cut.saved_off = {2, 3};
    model.UpdateWorkshopItems(cut);
    row = find_row(model, "workshop-item-3");
    check(row && row->subtitle == "Unsubscribed · Kept for now", "workshop: Online keeps what a cut-short list doesn't name");
    row = find_row(model, "workshop-apply");
    check(row && row->subtitle == "Downloads 1 item" &&
              std::none_of(model.view().facts.begin(), model.view().facts.end(), [](const auto& fact) {
                  return fact.label == "Frees" || fact.value.find("frees") != std::string::npos;
              }), "workshop: Online deletes nothing turned off");
    while (!model.state().navigation.modals.empty()) model.action("circle");
    // Everything there and nothing chosen: nothing to apply, even with a choice saved in Offline emulation.
    activate(model, "details-more");
    activate(model, "workshop-items");
    auto held = listing;
    held.items[1].on_action = A::Keep;
    held.items[1].off_action = A::Remove;
    model.UpdateWorkshopItems(held);
    row = find_row(model, "workshop-apply");
    check(row && !row->enabled && row->subtitle == "Nothing to change", "workshop: an Offline choice alone is no change in Online");
    while (!model.state().navigation.modals.empty()) model.action("circle");
    activate(model, "details-more");
    row = find_row(model, "workshop-items");
    check(row && row->value == "2 of 2", "workshop: Online counts every subscription");
    choose("choice-0");
    check(subtitle() == "Download the items you subscribed to on Steam.", "workshop: Offline emulation needs no word");
    // Offline emulation keeps the switches and the saved choice.
    activate(model, "workshop-items");
    model.UpdateWorkshopItems(listing);
    check(model.view().legends.front() == "Cross Turn on or off", "workshop: Offline turns items on or off");
    row = find_row(model, "workshop-item-2");
    check(row && row->kind == RowKind::Toggle && row->enabled && !row->selected && row->subtitle.empty(),
          "workshop: Offline keeps the item off");
    row = find_row(model, "workshop-apply");
    check(row && !row->enabled && row->subtitle == "Nothing to change", "workshop: nothing to change in Offline");
    activate(model, "workshop-item-2");
    check(find_row(model, "workshop-item-2")->selected, "workshop: Cross turns it on in Offline");
    activate(model, "workshop-item-1");
    activate(model, "workshop-apply");
    requests = model.TakeInstallRequests();
    check(requests.size() == 1 && (requests[0].workshop_off == std::vector<std::uint64_t>{1}), "workshop: Offline saves the choice");
    playden::runtime::SetOnlineSteamEnabled(false);
}

// Steam friends from the controller (online-steam): the Friends tab and a game's page list them; Join on a VAC game not
// set to Online warns, sets Online and plays into the lobby; Invite friends takes 16 at most. Without online-steam,
// none of it is shown and friends handed over are dropped.
void live_friends_join_and_invite(const std::filesystem::path& base) {
    namespace rt = playden::runtime;
    using playden::homebrew::Friend;
    using playden::homebrew::Route;
    std::filesystem::create_directories(base);
    check(::chmod(base.c_str(), 0700) == 0, "friends: private settings folder");
    rt::SetOnlineSteamEnabled(true);
    auto model = make_live(base);
    model.SetGameSettingsFile(base / "friends-settings.json");
    model.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {}}}, {});
    model.SetKitCapabilities(rt::KitCapabilitiesFromManifest({"dxvk", "helper-process"}, true));
    std::vector<rt::GameRecipe> recipes;
    for (const std::uint32_t app : {220u, 440u}) {
        rt::GameRecipe recipe;
        recipe.id = rt::GeneratedRecipeId(app);
        recipe.version = 1;
        recipe.app_id = app;
        recipe.launch_entries = {{"launch-1", "Game", "game.exe", "", ""}};
        recipes.push_back(recipe);
    }
    model.SetGeneratedRecipes(recipes);
    model.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    playden::GameSummary half_life;
    half_life.id = SteamId(220);
    half_life.title = "Half-Life 2";
    playden::GameSummary fortress;
    fortress.id = SteamId(440);
    fortress.title = "Team Fortress 2";
    check(model.UpdateLibrary({{half_life, fortress}, false, {}, false, true, 100}), "friends: library delivered");
    model.UpdateInstalls({}, {{SteamId(220), 1024, "internal", true}, {SteamId(440), 1024, "internal", true}});
    std::vector<playden::homebrew::LiveRuntimeGame> runtimes;
    for (const std::uint32_t app : {220u, 440u}) {
        playden::homebrew::LiveRuntimeGame runtime;
        runtime.game_id = SteamId(app);
        runtime.prepared = runtime.has_title = runtime.ready = runtime.can_play = true;
        runtime.status = "Ready";
        runtime.runtime_current = true;
        runtime.launch_entry_id = "launch-1";
        runtime.activity = playden::homebrew::TitleActivity::Stopped;
        runtimes.push_back(runtime);
    }
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, runtimes);
    model.UpdateStoreDetails(SteamId(220), "A game.", {"Action"}, "full", true);

    std::vector<Friend> friends = {{1001, "Mara", 1, 220, "", 5001, std::string(40, 'a')}, {1002, "Rui", 1, 440, "", 5002, ""}};
    for (std::uint64_t id = 2000; id < 2020; ++id) friends.push_back({id, "Friend " + std::to_string(id), 1, 0, "", 0, ""});
    model.UpdateFriends(friends, true, false);
    check(model.state().friends.size() == 22, "friends: the controller's friends reach the model");
    for (int step = 0; step < 6 && model.state().navigation.route != Route::Friends; ++step) {
        model.action("r1");
    }
    check(model.state().navigation.route == Route::Friends, "friends: R1 reaches the Friends tab");
    check(find_row(model, "friend-1001") && find_row(model, "friend-1001")->action == "friend-join" &&
              find_row(model, "friend-1001")->subtitle == "Playing Half-Life 2 · in a lobby",
          "friends: a friend in a lobby of a library game can be joined");

    {
        // Appear invisible: a saved preference comes back as the model's state, and Triangle changes it as a preference
        // to save.
        auto restarted = make_live(base);
        playden::PreferencesLoadResult loaded;
        loaded.preferences.steam_invisible = true;
        check(restarted.ApplyPreferences(restarted.BeginPreferencesLoad(), loaded) && restarted.state().steam_invisible &&
                  !restarted.PreferencesDirty(),
              "friends: a saved Appear invisible loads");
        restarted.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
        for (int step = 0; step < 6 && restarted.state().navigation.route != Route::Friends; ++step) restarted.action("r1");
        check(restarted.state().navigation.route == Route::Friends &&
                  restarted.view().subtitle.rfind("You appear invisible", 0) == 0,
              "friends: the Friends tab says the account appears invisible");
        restarted.action("triangle");
        check(!restarted.state().steam_invisible && !restarted.ExportPreferences().steam_invisible &&
                  restarted.PreferencesDirty(),
              "friends: Triangle appears online again, as a preference change to save");
    }

    {
        // Settings › Accounts › Steam sign-in notice: on by default, a saved Off comes back, and the row changes it as
        // a preference to save.
        auto settings = make_live(base);
        check(settings.state().steam_online_notice && settings.ExportPreferences().steam_online_notice,
              "notice: the Steam sign-in notice is on by default");
        playden::PreferencesLoadResult loaded;
        loaded.preferences.steam_online_notice = false;
        check(settings.ApplyPreferences(settings.BeginPreferencesLoad(), loaded) && !settings.state().steam_online_notice,
              "notice: a saved Off loads");
        settings.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
        for (int step = 0; step < 8 && settings.state().navigation.route != Route::Settings; ++step) settings.action("r1");
        const auto* row = find_row(settings, "settings-steam-online-notice");
        check(row && row->kind == playden::homebrew::RowKind::Toggle && !row->selected && row->section == "Accounts" &&
                  row->subtitle == "Off: Online games start without the notification.",
              "notice: Settings has the row under Accounts › Stores, off");
        activate(settings, "settings-steam-online-notice");
        row = find_row(settings, "settings-steam-online-notice");
        check(settings.state().steam_online_notice && settings.ExportPreferences().steam_online_notice &&
                  settings.PreferencesDirty() && row && row->selected &&
                  row->subtitle == "When an Online game starts, a notification shows the Steam account it signed in as.",
              "notice: the row turns it on again, as a preference change to save");
        // Without online-steam there is no row, and the action does nothing.
        rt::SetOnlineSteamEnabled(false);
        settings.action("r1");
        settings.action("l1");
        check(!find_row(settings, "settings-steam-online-notice"), "notice: without online-steam Settings has no row");
        check(!settings.action("toggle-steam-online-notice") || settings.state().steam_online_notice,
              "notice: without online-steam the action changes nothing");
        rt::SetOnlineSteamEnabled(true);
    }

    // Join on Half-Life 2 (Offline emulation, Valve Anti-Cheat): the sheet warns, Use Online saves it and plays.
    activate(model, "friend-1001");
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, runtimes);  // the console's answer: not running
    check(find_row(model, "join-use-online") && model.view().subtitle.rfind("This game uses Valve Anti-Cheat (VAC).", 0) == 0,
          "friends: Join on a VAC game not set to Online offers Online with the VAC warning");
    activate(model, "join-use-online");
    const auto& record = model.state().game_settings.at(SteamId(220));
    check(record.overrides.count("steam_features") && record.overrides.at("steam_features") == "online",
          "friends: Use Online for this game saves Steam features = Online");
    const auto plays = model.TakeRuntimePlayRequests();
    auto launches = model.TakeRuntimeOnlineLaunches();
    check(plays.size() == 1 && plays.front() == SteamId(220) && launches.count(SteamId(220)) &&
              launches[SteamId(220)].connect_lobby == 5001,
          "friends: Join plays the game into the friend's lobby");
    check(model.state().navigation.route == Route::Details && model.state().navigation.detail_id == SteamId(220),
          "friends: the game's page shows the start");

    // The page: Friends playing and Invite friends; the sheet takes 16 friends at most.
    check(find_row(model, "friends-playing") && find_row(model, "friend-1001") && !find_row(model, "friend-1002"),
          "friends: the game page lists the friends playing it");
    check(find_row(model, "details-invite"), "friends: Invite friends beside Play once the game is Online");
    activate(model, "details-invite");
    for (std::uint64_t id = 2000; id < 2020; ++id) activate(model, "invite-friend-" + std::to_string(id));
    const auto* left_out = find_row(model, "invite-friend-2019");
    check(left_out && !left_out->selected && !left_out->enabled, "friends: a 17th friend can't be picked");
    activate(model, "invite-play");
    launches = model.TakeRuntimeOnlineLaunches();
    check(launches.count(SteamId(220)) && launches[SteamId(220)].invites.size() == 16 &&
              launches[SteamId(220)].connect_lobby == 0 && model.TakeRuntimePlayRequests().size() == 1,
          "friends: Play and invite plays with 16 friends to invite");
    // A plain Play asks the bridge nothing.
    activate(model, "details-play");
    check(model.TakeRuntimeOnlineLaunches().empty() && model.TakeRuntimePlayRequests().size() == 1,
          "friends: Play alone carries no online launch");

    // online-steam off: no tab, no rows, and friends handed over are dropped.
    rt::SetOnlineSteamEnabled(false);
    model.UpdateFriends(friends, true, false);
    check(model.state().friends.empty(), "friends: without online-steam the model keeps no friends");
    for (int step = 0; step < 6; ++step) {
        model.action("circle");
        model.action("r1");
        check(model.state().navigation.route != Route::Friends, "friends: without online-steam there is no Friends tab");
    }
    check(model.action("details:220") && !find_row(model, "details-invite") && !find_row(model, "friends-playing"),
          "friends: without online-steam a game page has no Invite friends or Friends playing");
}

// 120 Hz output and the Frame limit choices it brings can be chosen while the game's title waits for its kit
// update: they are saved, show as chosen and say they apply after the update; Reset takes them back.
void live_120hz_waits_for_the_title_update(const std::filesystem::path& base) {
    std::filesystem::create_directories(base);
    auto model = make_live(base);
    model.SetGameSettingsFile(base / "display-settings.json");
    model.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {}}}, {});
    model.SetKitCapabilities(playden::runtime::KitCapabilitiesFromManifest({"dxvk", "display-120hz"}, true));
    model.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    playden::GameSummary game;
    game.id = SteamId(220);
    game.title = "Half-Life 2";
    check(model.UpdateLibrary({{game}, false, {}, false, true, 100}), "display game library delivered");
    model.UpdateInstalls({}, {{SteamId(220), 1024, "internal", true}});
    playden::homebrew::LiveRuntimeGame runtime;
    runtime.game_id = SteamId(220);
    runtime.status = "Runtime kit update available";
    runtime.prepared = runtime.has_title = true;
    runtime.runtime_current = false;
    runtime.launch_entry_id = "game";
    runtime.activity = playden::homebrew::TitleActivity::Stopped;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    check(model.action("details:220"), "open the display game's details");
    activate(model, "details-more");
    activate(model, "game-settings");
    const std::string after_update = playden::runtime::kAppliesAfterKitUpdate;
    const auto says_after_update = [&](const char* key) {
        const auto* row = find_row(model, key);
        return row && row->enabled && row->subtitle.rfind(after_update, 0) == 0;
    };
    check(says_after_update("setting-refresh") && find_row(model, "setting-refresh")->value == "60 Hz",
          "120 Hz output can be chosen before the title's update and says when it applies");
    activate(model, "setting-frame_limit");
    const auto* limit_120 = find_row(model, "choice-1");
    check(limit_120 && limit_120->title == "120" && !limit_120->enabled && limit_120->subtitle == "Only with Refresh rate 120 Hz.",
          "Frame limit 120 needs 120 Hz output first");
    check(find_row(model, "choice-2") && find_row(model, "choice-2")->enabled, "Frame limit 60 stays available");
    check(model.action("circle"), "close the Frame limit picker");

    activate(model, "setting-refresh");
    activate(model, "choice-1");
    check(says_after_update("setting-refresh") && find_row(model, "setting-refresh")->value == "120 Hz" &&
              find_row(model, "setting-refresh")->modified,
          "the saved 120 Hz output shows as the player's choice, waiting for the update");
    activate(model, "setting-frame_limit");
    limit_120 = find_row(model, "choice-1");
    check(limit_120 && limit_120->enabled && limit_120->subtitle == after_update,
          "with 120 Hz output chosen, Frame limit 120 can be chosen and waits for the update");
    check(find_row(model, "choice-3") && find_row(model, "choice-3")->enabled, "Frame limit 40 can be chosen too");
    check(find_row(model, "choice-2")->subtitle.empty(), "Frame limit 60 applies now, as DXVK's cap");
    activate(model, "choice-1");
    check(says_after_update("setting-frame_limit") && find_row(model, "setting-frame_limit")->value == "120",
          "the saved Frame limit 120 shows as chosen, waiting for the update");
    const auto& saved = model.state().game_settings.at(SteamId(220)).overrides;
    check(saved.count("refresh") && saved.at("refresh") == "120" && saved.count("frame_limit") && saved.at("frame_limit") == "120",
          "both choices are saved at once");
    check(find_row(model, "preset-picker")->value == "Custom · from Playden default", "the sheet marks the settings as changed");
    activate(model, "setting-frame_limit");
    check(find_row(model, "choice-1")->selected && find_row(model, "choice-1")->value == "Your choice" &&
              !find_row(model, "choice-0")->selected,
          "the picker marks the saved choice, not the value that applies until the update");
    check(model.action("circle"), "close the Frame limit picker again");

    runtime.status = "Ready";
    runtime.ready = true;
    runtime.runtime_current = true;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    const auto* refresh = find_row(model, "setting-refresh");
    check(refresh && refresh->enabled && refresh->value == "120 Hz" && refresh->subtitle.find(after_update) == std::string::npos,
          "an updated title applies the saved 120 Hz output");
    const auto* limit = find_row(model, "setting-frame_limit");
    check(limit && limit->value == "120" && limit->subtitle.find(after_update) == std::string::npos,
          "an updated title applies the saved Frame limit");
    activate(model, "setting-frame_limit");
    check(find_row(model, "choice-1")->enabled && find_row(model, "choice-1")->subtitle.empty(), "Frame limit 120 applies now");
    check(model.action("circle"), "close the Frame limit picker on the updated title");

    // Frame limit follows Refresh rate: back at 60 Hz, a cap of 120 goes to Off and the toast says so; 60 stays.
    activate(model, "setting-refresh");
    activate(model, "choice-0");
    const auto& after_60 = model.state().game_settings.at(SteamId(220)).overrides;
    check(!after_60.count("refresh") && !after_60.count("frame_limit") &&
              find_row(model, "setting-frame_limit")->value == "Off",
          "Refresh rate 60 Hz sets a cap of 120 back to Off");
    const auto toast = std::find_if(model.state().notices.begin(), model.state().notices.end(),
                                    [](const playden::homebrew::Notice& notice) { return notice.id == "frame-limit-off"; });
    check(toast != model.state().notices.end() && toast->message == "Frame limit set to Off" &&
              toast->detail == "A cap of 120 needs Refresh rate 120 Hz.",
          "the toast says why the cap went to Off");
    activate(model, "setting-refresh");
    activate(model, "choice-1");
    activate(model, "setting-frame_limit");
    activate(model, "choice-2");
    activate(model, "setting-refresh");
    activate(model, "choice-0");
    check(model.state().game_settings.at(SteamId(220)).overrides.count("frame_limit") &&
              model.state().game_settings.at(SteamId(220)).overrides.at("frame_limit") == "60",
          "a cap of 60 stays at 60 Hz");
    // Triangle on Refresh rate takes 120 Hz back, and a cap of 40 with it.
    activate(model, "setting-refresh");
    activate(model, "choice-1");
    activate(model, "setting-frame_limit");
    activate(model, "choice-3");
    check(model.action("focus:setting-refresh") && model.action("triangle"), "reset Refresh rate with Triangle");
    check(!model.state().game_settings.at(SteamId(220)).overrides.count("refresh") &&
              !model.state().game_settings.at(SteamId(220)).overrides.count("frame_limit"),
          "resetting Refresh rate sets a cap of 40 back to Off");

    // Reset takes the waiting choices back.
    runtime.status = "Runtime kit update available";
    runtime.ready = false;
    runtime.runtime_current = false;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    activate(model, "reset-settings");
    check(model.state().game_settings.at(SteamId(220)).overrides.empty(), "Reset removes the waiting choices");
    check(find_row(model, "setting-refresh")->value == "60 Hz" && find_row(model, "setting-frame_limit")->value == "Off",
          "after Reset the rows show the preset's values");
}

// A preset's cap of 120 falls back to Off at 60 Hz without being Off: a player's 40 set back by Refresh rate 60 Hz is
// saved as Off, so 120 Hz later does not bring the preset's cap back.
void live_refresh_rate_keeps_off_over_a_preset_cap(const std::filesystem::path& base) {
    std::filesystem::create_directories(base);
    auto model = make_live(base);
    model.SetGameSettingsFile(base / "capped-settings.json");
    model.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {{"refresh", "120"}, {"frame_limit", "120"}}}}, {});
    model.SetKitCapabilities(playden::runtime::KitCapabilitiesFromManifest({"dxvk", "display-120hz"}, true));
    model.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    playden::GameSummary game;
    game.id = SteamId(220);
    game.title = "Half-Life 2";
    check(model.UpdateLibrary({{game}, false, {}, false, true, 100}), "capped game library delivered");
    model.UpdateInstalls({}, {{SteamId(220), 1024, "internal", true}});
    playden::homebrew::LiveRuntimeGame runtime;
    runtime.game_id = SteamId(220);
    runtime.status = "Ready";
    runtime.prepared = runtime.has_title = runtime.ready = runtime.runtime_current = true;
    runtime.launch_entry_id = "game";
    runtime.activity = playden::homebrew::TitleActivity::Stopped;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    check(model.action("details:220"), "open the capped game's details");
    activate(model, "details-more");
    activate(model, "game-settings");
    check(find_row(model, "setting-frame_limit")->value == "120", "the preset caps the game at 120");
    activate(model, "setting-frame_limit");
    activate(model, "choice-3");
    activate(model, "setting-refresh");
    activate(model, "choice-0");
    const auto& overrides = model.state().game_settings.at(SteamId(220)).overrides;
    check(overrides.count("frame_limit") && overrides.at("frame_limit") == "off",
          "a cap set back over the preset's 120 is saved as Off");
    activate(model, "setting-refresh");
    activate(model, "choice-1");
    check(find_row(model, "setting-frame_limit")->value == "Off", "120 Hz again keeps Off, not the preset's 120");
}

// Maintenance › Update runtime runs the update Play does first for a title on an older kit's runtime, without
// starting the game: only while the title waits for it and the game is closed.
void live_update_runtime_from_maintenance(const std::filesystem::path& base) {
    using playden::homebrew::MaintenanceKind;
    using playden::homebrew::TitleActivity;
    using Requests = std::vector<std::pair<playden::homebrew::GameId, MaintenanceKind>>;
    std::filesystem::create_directories(base);
    auto model = make_live(base);
    model.SetGameSettingsFile(base / "update-settings.json");
    model.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {}}}, {});
    model.SetKitCapabilities(playden::runtime::KitCapabilitiesFromManifest({"dxvk", "display-120hz"}, true));
    model.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    playden::GameSummary game;
    game.id = SteamId(220);
    game.title = "Half-Life 2";
    check(model.UpdateLibrary({{game}, false, {}, false, true, 100}), "update game library delivered");
    model.UpdateInstalls({}, {{SteamId(220), 1024, "internal", true}});
    playden::homebrew::LiveRuntimeGame runtime;
    runtime.game_id = SteamId(220);
    runtime.status = "Runtime kit update available";
    runtime.prepared = runtime.has_title = runtime.can_prepare = true;
    runtime.runtime_current = false;
    runtime.launch_entry_id = "game";
    runtime.activity = TitleActivity::Stopped;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    check(model.action("details:220"), "open the stale game's details");
    activate(model, "details-more");
    activate(model, "game-maintenance");
    check(!find_row(model, "maintenance-update")->enabled, "Update runtime waits for the console's answer");
    model.TakeActivityRequests();
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    const auto* update = find_row(model, "maintenance-update");
    check(update && update->enabled && update->title == "Update runtime kit…" &&
              update->subtitle == "Moves the game to the installed runtime kit without starting it." &&
              update->badge == "Game must be closed",
          "Update runtime is offered for a closed game whose title waits for its kit update");

    // Not while the game runs.
    runtime.activity = TitleActivity::Running;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    update = find_row(model, "maintenance-update");
    check(update && !update->enabled && update->subtitle == "Quit Half-Life 2 to change this.", "Update runtime waits while the game runs");
    (void)model.action("focus:maintenance-update");
    (void)model.action("cross");
    check(model.TakeMaintenanceRequests().empty(), "a running game's title is not updated");
    // Nor while its setup is queued or running.
    runtime.activity = TitleActivity::Stopped;
    runtime.can_prepare = false;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    update = find_row(model, "maintenance-update");
    check(update && !update->enabled && update->subtitle == "Wait for the game's setup to finish.", "Update runtime waits for setup");
    runtime.can_prepare = true;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});

    activate(model, "maintenance-update");
    check(model.state().navigation.modals.back().title == "Update the runtime kit?", "Update runtime asks first");
    activate(model, "confirm-destructive");
    check(model.TakeMaintenanceRequests() == Requests{{SteamId(220), MaintenanceKind::UpdateRuntime}},
          "a confirmed Update runtime goes to the runtime");
    check(model.TakeRuntimePlayRequests().empty(), "Update runtime does not start the game");
    check(find_row(model, "maintenance-update")->value == "Working…" && !find_row(model, "maintenance-repair")->enabled,
          "the update shows its progress and holds the other actions");
    runtime.maintenance = MaintenanceKind::UpdateRuntime;
    runtime.maintenance_running = true;
    runtime.status = "Preparing";
    runtime.can_prepare = false;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    update = find_row(model, "maintenance-update");
    check(update && !update->enabled && update->value == "Working…" &&
              update->subtitle == "Moves the game to the installed runtime kit without starting it.",
          "the running update keeps saying what it does");
    runtime.can_prepare = true;
    runtime.maintenance_running = false;
    runtime.maintenance_ok = true;
    runtime.maintenance_message = "Runtime kit updated.";
    runtime.status = "Ready";
    runtime.ready = true;
    runtime.runtime_current = true;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    check(has_notice(model, "maintenance-220"), "the finished update reports its outcome");
    update = find_row(model, "maintenance-update");
    check(update && !update->enabled && update->subtitle == "Runtime kit updated.", "the row shows the outcome");
    runtime.maintenance.reset();
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    update = find_row(model, "maintenance-update");
    check(update && !update->enabled && update->subtitle == "Already up to date.", "a current title has nothing to update");
}

// A prepared game's settings and maintenance: rows that need the game closed wait for the
// console's answer, a closed sheet asks for the settings to be applied, and maintenance
// requests go to the runtime after a confirmation.
void live_settings_follow_the_prepared_title(const std::filesystem::path& base) {
    using playden::homebrew::MaintenanceKind;
    using playden::homebrew::TitleActivity;
    std::filesystem::create_directories(base);
    auto model = make_live(base);
    model.SetGameSettingsFile(base / "prepared-settings.json");
    model.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {}},
                           {"mouse", "Mouse-driven game", "Point and click", "", {{"controller", "keyboard"}}}}, {});
    model.SetKitCapabilities(playden::runtime::KitCapabilitiesFromManifest({"settings-dxvk-config"}, true));
    model.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    playden::GameSummary game;
    game.id = SteamId(220);
    game.title = "Half-Life 2";
    check(model.UpdateLibrary({{game}, false, {}, false, true, 100}), "prepared game library delivered");
    model.UpdateInstalls({}, {{SteamId(220), 1024, "internal", true}});
    playden::homebrew::LiveRuntimeGame runtime;
    runtime.game_id = SteamId(220);
    runtime.status = "Ready";
    runtime.ready = runtime.prepared = runtime.has_title = true;
    runtime.launch_entry_id = "game";
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    check(model.action("details:220"), "open prepared game details");
    activate(model, "details-more");
    check(find_row(model, "game-settings") && find_row(model, "game-maintenance"),
          "a prepared game's More menu offers Game settings and Maintenance");
    // A title waiting for recovery keeps Maintenance: Recreate bottle is the way out.
    {
        auto recovering = runtime;
        recovering.status = "Needs recovery";
        recovering.ready = recovering.prepared = false;
        recovering.activity = TitleActivity::Stopped;
        model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {recovering});
        activate(model, "cancel");
        activate(model, "details-more");
        check(find_row(model, "game-maintenance") != nullptr, "a title needing recovery still offers Maintenance");
        activate(model, "game-maintenance");
        model.TakeActivityRequests();
        model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {recovering});  // the console's answer
        const auto* recreate = find_row(model, "maintenance-recreate");
        check(recreate && recreate->enabled, "Recreate bottle can run while the title waits for recovery");
        for (const char* key : {"maintenance-repair", "maintenance-shader", "maintenance-backup", "maintenance-register"}) {
            const auto* blocked = find_row(model, key);
            check(blocked && !blocked->enabled &&
                      blocked->subtitle == "Finish the PS5 title's recovery first, or use Recreate bottle.",
                  "Repair, Clear shader cache, Back up saves and Register again wait for the title's recovery");
        }
        for (const char* key : {"maintenance-repair", "maintenance-shader", "maintenance-backup", "maintenance-register"}) {
            (void)model.action(std::string("focus:") + key);
            (void)model.action("cross");
        }
        check(model.TakeMaintenanceRequests().empty(), "the rows waiting for recovery start nothing");
        const auto* reset = find_row(model, "maintenance-reset");
        check(reset && reset->subtitle.find("recovery") == std::string::npos, "Reset settings is unchanged during recovery");
        activate(model, "cancel");
        model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    }

    activate(model, "game-settings");
    check(model.TakeActivityRequests() == std::vector<playden::homebrew::GameId>{SteamId(220)}, "the sheet asks whether the game runs");
    activate(model, "section-compatibility");
    const auto* version = find_row(model, "setting-windows_version");
    check(version && !version->enabled && version->subtitle == "Checking whether Half-Life 2 is running…",
          "game-closed rows wait for the console's answer");
    runtime.activity = TitleActivity::Running;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    check(find_row(model, "setting-windows_version")->subtitle == "Quit Half-Life 2 to change this.",
          "game-closed rows are disabled while the game runs");
    runtime.activity = TitleActivity::Stopped;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    check(find_row(model, "setting-windows_version")->enabled, "game-closed rows open once the game is stopped");
    {
        // A first setup holds the runtime's answer until it ends (Mouthwashing's Steam features, 2026-11-15): the
        // runtime found the game closed before it started, so the rows don't wait for the answer.
        auto preparing = runtime;
        preparing.status = "Preparing";
        preparing.ready = preparing.prepared = preparing.can_play = false;
        preparing.activity = TitleActivity::Unknown;
        model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {preparing});
        const auto* row = find_row(model, "setting-windows_version");
        check(row && row->enabled && row->subtitle.find("Checking whether") == std::string::npos,
              "game-closed rows can change while the game is being set up");
        const auto depth = model.state().navigation.modals.size();
        activate(model, "setting-windows_version");
        check(model.state().navigation.modals.size() == depth + 1, "and open their choices");
        activate(model, "cancel");
        model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    }
    check(find_row(model, "setting-locale") && !find_row(model, "setting-locale")->enabled,
          "unbuilt rows stay listed and disabled");
    check(model.action("focus:setting-frame_limit") &&
              find_row(model, "setting-frame_limit")->subtitle.find("Also called dxgi.maxFrameRate · d3d9.maxFrameRate") != std::string::npos,
          "the focused row names the DXVK options it sets");
    check(model.action("focus:setting-resolution") &&
              find_row(model, "setting-resolution")->subtitle.find("Also called") == std::string::npos,
          "a Playden setting names no profile key");

    activate(model, "setting-resolution");
    activate(model, "choice-0");
    check(model.action("circle") && model.state().navigation.modals.back().id == "game-settings", "back from the list");
    check(model.TakeMaintenanceRequests().empty(), "leaving the list applies nothing yet");
    check(model.action("circle"), "close the settings sheet");
    check(model.TakeMaintenanceRequests() ==
              std::vector<std::pair<playden::homebrew::GameId, MaintenanceKind>>{{SteamId(220), MaintenanceKind::ApplySettings}},
          "closing the sheet asks for the settings to be applied");
    check(has_notice(model, "settings-saved"), "closing the sheet announces the change");
    check(model.state().navigation.modals.back().id == "context", "closing Game settings returns to Game actions");
    check(find_row(model, "game-settings")->subtitle == "Changes apply on next launch",
          "the More menu says unpublished changes wait for the next launch");

    activate(model, "game-maintenance");
    check(model.TakeActivityRequests() == std::vector<playden::homebrew::GameId>{SteamId(220)}, "maintenance asks whether the game runs");
    check(!find_row(model, "maintenance-backup")->enabled, "maintenance waits for the console's answer");
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    check(find_row(model, "maintenance-backup")->enabled, "maintenance is open while the game is stopped");
    activate(model, "maintenance-backup");
    activate(model, "confirm-destructive");
    check(model.TakeMaintenanceRequests() ==
              std::vector<std::pair<playden::homebrew::GameId, MaintenanceKind>>{{SteamId(220), MaintenanceKind::BackupSaves}},
          "a confirmed maintenance action goes to the runtime");
    check(find_row(model, "maintenance-backup")->value == "Working…", "the running action shows its progress");
    runtime.maintenance = MaintenanceKind::BackupSaves;
    runtime.maintenance_running = true;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    runtime.maintenance_running = false;
    runtime.maintenance_ok = true;
    runtime.maintenance_message = "Saves backed up.";
    runtime.save_backups = 1;
    runtime.latest_save_backup = 1760000000;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    check(has_notice(model, "maintenance-220"), "a finished maintenance action reports its outcome");
    check(find_row(model, "maintenance-backup")->value.rfind("1 backup", 0) == 0, "the backup row counts the backups");
    runtime.activity = TitleActivity::Running;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    check(!find_row(model, "maintenance-shader")->enabled, "maintenance waits while the game runs");
}


// A new program applies like any other setting: closing Game settings asks the runtime to apply
// it (RuntimeHost::RepublishSettings switches the prepared title's program), with no dialog, and
// Play starts at once. Reset to recipe goes back to Steam's launch option.
// Saved settings can fall below the revision their PS5 title was published from: Reset UI data clears them and keeps
// the title, and the next choice starts again at revision 1. The runtime then
// refuses to publish them ("older than its PS5 title's") and Prepare can't fix that, or reads an edit that reaches the
// title's revision as already applied. The model keeps them above the title's revision so they are published (#793).
void live_saved_settings_stay_ahead_of_the_title(const std::filesystem::path& base) {
    namespace rt = playden::runtime;
    std::filesystem::create_directories(base);
    std::filesystem::permissions(base, std::filesystem::perms::owner_all);
    const auto file = base / "behind-settings.json";
    const auto read_revision = [&file](playden::GameId game) -> std::uint64_t {
        std::map<playden::GameId, rt::GameSettingsRecord> records;
        std::string why;
        if (!rt::LoadGameSettingsFile(file.string(), &records, &why) || !records.count(game)) return 0;
        return records.at(game).revision;
    };
    rt::GameSettingsRecord stored;
    stored.revision = 1;
    rt::ChooseCommunityRecipe(&stored, rt::CommunityRecipeIdFor(playden::GameRef::Steam(220), "vkd3d"), std::string(64, 'a'),
                              playden::GameRef::Steam(220));
    stored.revision = 1;  // a fresh record and one choice, as after Reset UI data
    std::string reason;
    check(rt::SaveGameSettingsFile(file.string(), {{SteamId(220), stored}}, &reason), "behind: seed saved settings");
    auto model = make_live(base);
    model.SetGameSettingsFile(file);
    model.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {}}}, {});
    model.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    playden::GameSummary game;
    game.id = SteamId(220);
    game.title = "Half-Life 2";
    playden::GameSummary other;
    other.id = SteamId(240);
    other.title = "Counter-Strike: Source";
    check(model.UpdateLibrary({{game, other}, false, {}, false, true, 100}), "behind: library delivered");
    model.UpdateInstalls({}, {{SteamId(220), 1024, "internal", true}, {SteamId(240), 1024, "internal", true}});
    playden::homebrew::LiveRuntimeGame runtime;
    runtime.game_id = SteamId(220);
    runtime.status = "Ready";
    runtime.ready = runtime.prepared = runtime.has_title = true;
    runtime.launch_entry_id = "game";
    runtime.settings_revision = 4;
    // A game prepared at revision 1 whose settings were then cleared: no record at all.
    auto cleared = runtime;
    cleared.game_id = SteamId(240);
    cleared.settings_revision = 1;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime, cleared});
    check(read_revision(SteamId(220)) == 5, "saved settings below the title's revision are saved again above it");
    check(model.state().game_settings.at(SteamId(220)).community_recipe == stored.community_recipe,
          "lifting the revision keeps the saved choices");
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime, cleared});
    check(read_revision(SteamId(220)) == 5, "settings already ahead of the title are left alone");
    check(!model.state().game_settings.count(SteamId(240)), "a game with no saved settings gets no record");

    // The first change to the cleared game's settings lands on revision 1, its title's: it must still be published.
    check(model.action("details:240"), "behind: open the cleared game");
    activate(model, "details-more");
    activate(model, "game-settings");
    activate(model, "setting-resolution");
    activate(model, "choice-0");
    check(model.action("circle") && model.action("circle"), "behind: close the list and the settings sheet");
    check(read_revision(SteamId(240)) == 2, "a change that reaches the title's revision is saved above it");
    check(find_row(model, "game-settings")->subtitle == "Changes apply on next launch",
          "the lifted change waits for the next launch");
}

void live_program_change_applies_like_other_settings(const std::filesystem::path& base) {
    using playden::homebrew::GameId;
    using playden::homebrew::MaintenanceKind;
    using playden::homebrew::TitleActivity;
    using Requests = std::vector<std::pair<GameId, MaintenanceKind>>;
    std::filesystem::create_directories(base);
    auto model = make_live(base);
    model.SetGameSettingsFile(base / "program-settings.json");
    model.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {}}}, {});
    model.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    playden::GameSummary game;
    game.id = SteamId(22380);
    game.title = "Fallout: New Vegas";
    check(model.UpdateLibrary({{game}, false, {}, false, true, 100}), "program: library delivered");
    model.UpdateInstalls({}, {{SteamId(22380), 1024, "internal", true}});
    // Prepared for a program picked earlier, so the recipe lists it first, as on the console.
    playden::runtime::GameRecipe recipe;
    recipe.id = playden::runtime::GeneratedRecipeId(22380);
    recipe.version = 2;
    recipe.app_id = 22380;
    recipe.name = game.title;
    recipe.launch_entries = {{"program", "FalloutNV.exe", "FalloutNV.exe", "", ""},
                             {"launch-1", "Fallout: New Vegas", "FalloutNVLauncher.exe", "", ""}};
    model.SetGeneratedRecipes({recipe});
    std::map<GameId, playden::homebrew::LiveGameSetup> setups;
    setups[SteamId(22380)].scanned = true;
    setups[SteamId(22380)].programs = {{"FalloutNV.exe", "pe32", "", false, ""},
                              {"FalloutNVLauncher.exe", "pe32", "", false, ""},
                              {"Redists/vcredist_x86.exe", "pe32", "", false, ""}};
    model.SetGameSetups(setups);
    playden::homebrew::LiveRuntimeGame runtime;
    runtime.game_id = SteamId(22380);
    runtime.status = "Ready";
    runtime.ready = runtime.prepared = runtime.has_title = runtime.can_play = true;
    runtime.launch_entry_id = "launch-1";
    runtime.activity = TitleActivity::Stopped;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    check(model.action("details:22380"), "program: open details");

    // The Program picker lists each program once: Steam's launcher as its entry, the earlier pick as
    // the folder program it is, and the subtitle names the default by its label.
    activate(model, "details-more");
    activate(model, "game-settings");
    (void)model.TakeActivityRequests();
    activate(model, "setting-launch_option");
    check(!find_row(model, "choice-0") && find_row(model, "choice-1") && find_row(model, "program-0") &&
              !find_row(model, "program-1") && find_row(model, "program-2"),
          "picker: no program is listed twice");
    check(model.view().subtitle.find("Recreate") == std::string::npos, "program: no Recreate bottle is needed");
    activate(model, "program-0");
    check(find_row(model, "setting-launch_option")->badge.empty() &&
              find_row(model, "setting-launch_option")->value == "FalloutNV.exe",
          "program: the Program row is an ordinary setting");
    check(model.action("circle") && model.action("circle") && model.state().navigation.modals.size() == 1 &&
              model.state().navigation.modals.back().id == "context",
          "program: closing the sheet asks nothing");
    check(model.TakeMaintenanceRequests() == Requests{{SteamId(22380), MaintenanceKind::ApplySettings}},
          "program: closing the sheet applies the new program");
    model.action("circle");
    activate(model, "details-play");
    check(model.state().navigation.modals.empty() && model.TakeRuntimePlayRequests() == std::vector<playden::GameId>{SteamId(22380)},
          "program: Play starts at once");

    // Reset to recipe goes back to Steam's launch option, not the program the recipe lists first.
    activate(model, "details-more");
    activate(model, "game-settings");
    activate(model, "setting-launch_option");
    check(model.view().subtitle.find("Your choice: FalloutNV.exe. Applies on next launch.") != std::string::npos,
          "picker: the choice is named by its program, not its id, and applies on next launch");
    activate(model, "value-reset");
    check(find_row(model, "setting-launch_option")->value == "Fallout: New Vegas", "program: reset goes back to Steam's");
    check(model.action("circle") && model.action("circle") && model.state().navigation.modals.back().id == "context" &&
              model.TakeMaintenanceRequests() == Requests{{SteamId(22380), MaintenanceKind::ApplySettings}},
          "program: the reset applies the same way");
}

// The player's own presets: loaded at startup beside the settings file (a bad file set aside), looked up with the
// built-in ones, and changed through the model, which saves my-presets.json before the games using a preset follow it.
void live_my_presets(const std::filesystem::path& base) {
    namespace rt = playden::runtime;
    using playden::homebrew::GameId;
    using playden::homebrew::MaintenanceKind;
    using playden::homebrew::TitleActivity;
    using Requests = std::vector<std::pair<GameId, MaintenanceKind>>;
    using R = rt::MyPresetRefusal;
    const auto folder = base / "game-settings-private";
    std::filesystem::create_directories(folder);
    check(::chmod(folder.c_str(), 0700) == 0, "my presets: private folder");
    const auto settings_path = folder / "game-settings.json";
    const auto presets_path = rt::MyPresetsPath(settings_path);
    const std::string mine = "my-00000000000000a1", gone = "my-ffffffffffffffff";
    std::vector<rt::MyPreset> seeded;
    check(rt::AddMyPreset(&seeded, mine, "Point and click", {{"resolution", "1280x720"}}, 10).ok(), "my presets: seed preset");
    std::string reason;
    check(rt::SaveMyPresetsFile(presets_path.string(), seeded, &reason), "my presets: seed file");
    std::map<GameId, rt::GameSettingsRecord> records;
    records[SteamId(220)].preset_id = mine;
    records[SteamId(220)].overrides = {{"controller_preset", "gamepad"}};
    records[SteamId(220)].revision = 4;
    records[SteamId(400)].preset_id = mine;
    records[SteamId(500)].preset_id = "mouse-driven";
    records[SteamId(500)].revision = 7;
    records[SteamId(600)].preset_id = gone;
    records[SteamId(600)].overrides = {{"controller_preset", "mouse"}};
    check(rt::SaveGameSettingsFile(settings_path.string(), records, &reason), "my presets: seed settings");

    auto model = make_live(base);
    model.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {}},
                           {"mouse-driven", "Mouse", "", "", {{"controller_preset", "mouse"}}}}, {});
    model.SetGameSettingsFile(settings_path);
    const auto load = model.SetMyPresetsFile(presets_path);
    check(load.status == rt::MyPresetsLoadStatus::kLoaded && model.MyPresets() == seeded, "my presets: loaded at startup");
    check(model.MyPresetUseCounts() == std::map<std::string, std::size_t>{{mine, 2}}, "my presets: games using each are counted");
    playden::homebrew::LiveRuntimeGame runtime;
    runtime.game_id = SteamId(220);
    runtime.status = "Ready";
    runtime.ready = runtime.prepared = runtime.has_title = runtime.can_play = true;
    runtime.activity = TitleActivity::Stopped;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    (void)model.TakeMaintenanceRequests();
    unsigned uuids = 0;
    model.SetMyPresetSources([&uuids]() -> std::optional<std::string> {
        char text[40];
        std::snprintf(text, sizeof(text), "%08x-0000-4000-8000-000000000000", ++uuids);
        return std::string(text);
    }, [] { return std::int64_t{1000}; });
    const auto effective = [&model](GameId id, const std::string& setting) {
        rt::EffectiveSettings settings;
        check(model.EffectiveSettingsFor(id, &settings), "my presets: effective settings build");
        return settings.values.at(setting).value;
    };
    const auto on_disk = [&] {
        std::map<GameId, rt::GameSettingsRecord> saved;
        std::string why;
        check(rt::LoadGameSettingsFile(settings_path.string(), &saved, &why), "my presets: settings file reads");
        return saved;
    };
    const auto presets_on_disk = [&] { return rt::LoadMyPresetsFile(presets_path.string()).presets; };

    // A game on a player preset takes its settings, its own on top; one on a preset that is gone is Playden default.
    check(effective(SteamId(220), "resolution") == "1280x720" && effective(SteamId(220), "controller_preset") == "gamepad",
          "my presets: a game on a player preset uses it");
    check(effective(SteamId(600), "resolution") == "1920x1080" && effective(SteamId(600), "controller_preset") == "mouse",
          "my presets: a game on a preset that is gone is Playden default with its own changes");

    // Refusals come back and change nothing.
    std::string created;
    auto change = model.CreateMyPreset("  point AND click ", {{"resolution", "2560x1440"}}, &created);
    check(change.refusal == R::kNameTaken && created.empty() && presets_on_disk() == seeded, "my presets: a taken name is refused");
    check(model.DeleteMyPreset("my-0000000000000bad").refusal == R::kUnknownId, "my presets: an unknown preset is refused");
    check(model.ReplaceMyPresetSettings(mine, {{"architecture", "pe64"}}).refusal == R::kSettingRefused &&
              model.MyPresets() == seeded && on_disk() == records,
          "my presets: a setting a preset may not set is refused");

    // Created: saved at once, no game changes.
    change = model.CreateMyPreset("Keyboard", {{"controller_preset", "gamepad"}}, &created);
    check(change.ok() && rt::FindMyPreset(model.MyPresets(), created) && created.rfind("my-000000", 0) == 0 && model.MyPresets().size() == 2, "my presets: created");
    check(presets_on_disk() == model.MyPresets() && on_disk() == records && model.TakeMaintenanceRequests().empty(),
          "my presets: a new preset is saved and changes no game");

    // New settings: every game using it gets a new revision, saved, and a prepared one has its title updated.
    check(model.ReplaceMyPresetSettings(mine, {{"resolution", "2560x1440"}}).ok(), "my presets: settings replaced");
    auto saved = on_disk();
    check(saved.at(SteamId(220)).revision == 5 && saved.at(SteamId(400)).revision == 1 && saved.at(SteamId(500)) == records.at(SteamId(500)) &&
              saved.at(SteamId(220)).preset_id == mine && saved == model.state().game_settings,
          "my presets: games using a changed preset get a new revision");
    check(rt::FindMyPreset(presets_on_disk(), mine)->preset.settings.at("resolution") == "2560x1440" &&
              effective(SteamId(220), "resolution") == "2560x1440",
          "my presets: the new settings are saved and used");
    check(model.TakeMaintenanceRequests() == Requests{{SteamId(220), MaintenanceKind::ApplySettings}},
          "my presets: a prepared game using it has its title updated");

    // A rename changes no game.
    check(model.RenameMyPreset(mine, "Adventure").ok() && rt::FindMyPreset(presets_on_disk(), mine)->preset.name == "Adventure" &&
              on_disk() == saved && model.TakeMaintenanceRequests().empty(),
          "my presets: a rename changes no game");

    // Not saved: the file can't be written over (no longer presets), so nothing changes.
    const auto before = model.MyPresets();
    {
        const auto good = presets_on_disk();
        std::ofstream(presets_path, std::ios::trunc) << "{ not presets";
        change = model.ReplaceMyPresetSettings(mine, {{"resolution", "1280x720"}});
        check(change.refusal == R::kNotSaved && !change.detail.empty() && model.MyPresets() == before &&
                  on_disk() == saved && model.TakeMaintenanceRequests().empty(),
              "my presets: a failed save changes nothing");
        std::filesystem::remove(presets_path);
        check(rt::SaveMyPresetsFile(presets_path.string(), good, &reason), "my presets: file restored");
    }

    // Without readable game settings, an empty model cannot tell which games follow a preset.
    {
        const auto unreadable = folder / "unreadable-settings.json";
        std::ofstream(unreadable) << "{ broken";
        auto unavailable = make_live(base);
        unavailable.SetGameSettingsFile(unreadable);
        unavailable.SetMyPresetsFile(presets_path);
        check(unavailable.ReplaceMyPresetSettings(mine, {{"resolution", "1280x720"}}).refusal == R::kNotSaved &&
                  unavailable.DeleteMyPreset(mine).refusal == R::kNotSaved && presets_on_disk() == before,
              "my presets: unreadable game settings refuse changes even with no loaded followers");
    }

    // The presets file is writable, but saving the following games fails.
    for (const bool deleting : {false, true}) {
        std::filesystem::rename(settings_path, folder / "settings-held.json");
        std::filesystem::create_directory(settings_path);
        change = deleting ? model.DeleteMyPreset(mine)
                          : model.ReplaceMyPresetSettings(mine, {{"resolution", "1280x720"}});
        check(change.refusal == R::kNotSaved && !change.detail.empty() && model.MyPresets() == before &&
                  presets_on_disk() == before && model.state().game_settings == saved &&
                  model.TakeMaintenanceRequests().empty(),
              "my presets: a failed game settings save rolls back the preset and records");
        std::filesystem::remove(settings_path);
        std::filesystem::rename(folder / "settings-held.json", settings_path);
        check(on_disk() == saved, "my presets: failed following save keeps persisted records");
    }

    // Deleted: the games using it go back to Playden default with their own changes, and follow it as above.
    check(model.DeleteMyPreset(mine).ok() && !rt::FindMyPreset(presets_on_disk(), mine), "my presets: deleted");
    saved = on_disk();
    check(saved.at(SteamId(220)).preset_id.empty() && saved.at(SteamId(220)).overrides == records.at(SteamId(220)).overrides &&
              saved.at(SteamId(220)).revision == 6 && saved.at(SteamId(400)).preset_id.empty() &&
              saved.at(SteamId(400)).revision == 2 && saved.at(SteamId(500)) == records.at(SteamId(500)),
          "my presets: games using a deleted preset go back to Playden default, keeping their changes");
    check(effective(SteamId(220), "resolution") == "1920x1080" && effective(SteamId(220), "controller_preset") == "gamepad",
          "my presets: and play with Playden's values");
    check(model.TakeMaintenanceRequests() == Requests{{SteamId(220), MaintenanceKind::ApplySettings}},
          "my presets: a prepared game has its title updated after a delete");
    check(model.MyPresetUseCounts().empty(), "my presets: nothing uses the remaining preset");

    // A file that isn't presets is set aside at the next start: none shown, and the next save starts a new file.
    std::ofstream(presets_path, std::ios::trunc) << "{\"format\":1,\"presets\":[{\"id\":\"broken\"}]}";
    auto restarted = make_live(base);
    restarted.SetGameSettingsFile(settings_path);
    auto reloaded = restarted.SetMyPresetsFile(presets_path);
    check(reloaded.status == rt::MyPresetsLoadStatus::kSetAside && restarted.MyPresets().empty() &&
              std::filesystem::exists(folder / rt::kMyPresetsBadFileName) && !std::filesystem::exists(presets_path),
          "my presets: a bad file is set aside at startup");
    check(rt::MyPresetsLoadLog(reloaded).size() == 1, "my presets: the set-aside is logged");
    check(restarted.CreateMyPreset("Fresh", {{"resolution", "1280x720"}}).ok() && presets_on_disk().size() == 1,
          "my presets: saving works again after a set-aside");

    // A file this Playden can't read safely stays, and nothing can change it.
    const std::string newer = R"({"format":2,"presets":[]})";
    std::ofstream(presets_path, std::ios::trunc) << newer;
    auto later = make_live(base);
    later.SetGameSettingsFile(settings_path);
    reloaded = later.SetMyPresetsFile(presets_path);
    check(reloaded.status == rt::MyPresetsLoadStatus::kUnavailable && later.MyPresets().empty(), "my presets: a newer file is unavailable");
    change = later.CreateMyPreset("Other", {{"resolution", "1280x720"}});
    std::ifstream kept(presets_path);
    check(change.refusal == R::kNotSaved && std::string(std::istreambuf_iterator<char>(kept), {}) == newer,
          "my presets: an unavailable file refuses changes and stays as it is");
}

// My presets in the live sheets: a game whose preset is gone shows Playden default, Save and Update from Game settings
// and Delete from Choose settings update a prepared title once (closing the sheet doesn't apply again), a failed save
// says why, and Save is not offered while the presets file can't be read.
void live_my_presets_sheets(const std::filesystem::path& base) {
    namespace rt = playden::runtime;
    using playden::homebrew::GameId;
    using playden::homebrew::MaintenanceKind;
    using playden::homebrew::TitleActivity;
    using Requests = std::vector<std::pair<GameId, MaintenanceKind>>;
    const auto folder = base / "game-settings-private";
    std::filesystem::create_directories(folder);
    check(::chmod(folder.c_str(), 0700) == 0, "my presets sheets: private folder");
    const auto settings_path = folder / "game-settings.json";
    const auto presets_path = rt::MyPresetsPath(settings_path);
    const std::string mine = "my-00000000000000c1", gone = "my-000000000000dead";
    std::vector<rt::MyPreset> seeded;
    check(rt::AddMyPreset(&seeded, mine, "Adventure", {{"resolution", "1280x720"}}, 10).ok(), "my presets sheets: seed preset");
    std::string reason;
    check(rt::SaveMyPresetsFile(presets_path.string(), seeded, &reason), "my presets sheets: seed file");
    std::map<GameId, rt::GameSettingsRecord> records;
    records[SteamId(220)].overrides = {{"controller_preset", "mouse"}, {"performance_overlay", "on"}};
    records[SteamId(700)].preset_id = gone;
    records[SteamId(700)].overrides = {{"performance_overlay", "on"}};
    records[SteamId(800)].preset_id = mine;
    records[SteamId(800)].overrides = {{"performance_overlay", "on"}};
    check(rt::SaveGameSettingsFile(settings_path.string(), records, &reason), "my presets sheets: seed settings");

    auto model = make_live(base);
    model.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {}}}, {});
    model.SetGameSettingsFile(settings_path);
    check(model.SetMyPresetsFile(presets_path).status == rt::MyPresetsLoadStatus::kLoaded, "my presets sheets: presets loaded");
    model.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    std::vector<playden::GameSummary> games;
    std::vector<playden::homebrew::LiveRuntimeGame> runtimes;
    for (const std::uint32_t app : {220u, 700u, 800u}) {
        playden::GameSummary game;
        game.id = SteamId(app);
        game.title = "Game " + std::to_string(app);
        games.push_back(game);
        playden::homebrew::LiveRuntimeGame runtime;
        runtime.game_id = SteamId(app);
        runtime.status = "Ready";
        runtime.ready = runtime.prepared = runtime.has_title = runtime.can_play = true;
        runtime.activity = TitleActivity::Stopped;
        runtimes.push_back(runtime);
    }
    check(model.UpdateLibrary({games, false, {}, false, true, 100}), "my presets sheets: library delivered");
    model.UpdateInstalls({}, {{SteamId(220), 1024, "internal", true}, {SteamId(700), 1024, "internal", true},
                              {SteamId(800), 1024, "internal", true}});
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, runtimes);
    unsigned uuids = 0;
    model.SetMyPresetSources([&uuids]() -> std::optional<std::string> {
        char text[40];
        std::snprintf(text, sizeof(text), "%08x-0000-4000-8000-000000000000", ++uuids);
        return std::string(text);
    }, [] { return std::int64_t{2000}; });
    const auto open_settings = [&model](std::uint32_t app) {
        model.state();
        check(model.action("details:" + std::to_string(app)), "my presets sheets: open the game");
        activate(model, "details-more");
        activate(model, "game-settings");
        (void)model.TakeMaintenanceRequests();
    };
    const auto close_settings = [&model] {
        while (!model.state().navigation.modals.empty()) check(model.action("circle"), "my presets sheets: close");
    };
    const auto saved_notice = [&model] {
        return std::any_of(model.state().notices.begin(), model.state().notices.end(),
                           [](const playden::homebrew::Notice& notice) { return notice.id == "settings-saved"; });
    };

    // A gone preset: Playden default, in the Preset row and as current in Choose settings; choosing it changes nothing.
    open_settings(700);
    check(find_row(model, "preset-picker")->value == "Custom · from Playden default" && find_row(model, "save-my-preset"),
          "my presets sheets: a gone preset reads as Playden default, and Save is offered");
    activate(model, "preset-picker");
    check(find_row(model, "preset-playden-default")->selected && find_row(model, "preset-playden-default")->badge == "Current · changed" &&
              model.state().navigation.focus_key == "preset-playden-default",
          "my presets sheets: Choose settings marks Playden default current for a gone preset");
    activate(model, "preset-playden-default");
    check(model.state().game_settings.at(SteamId(700)) == records.at(SteamId(700)),
          "my presets sheets: choosing Playden default keeps the game's settings as they are");
    close_settings();

    // Save as my preset…: the title is updated once, by the save; closing the sheet adds nothing.
    open_settings(220);
    activate(model, "save-my-preset");
    check(model.state().editor.active && model.state().editor.value == "Game 220", "my presets sheets: the keyboard has the game's name");
    model.SubmitEditorText("Point and click");
    check(model.state().navigation.modals.back().title == "Saved “Point and click”", "my presets sheets: saved");
    check(model.TakeMaintenanceRequests() == Requests{{SteamId(220), MaintenanceKind::ApplySettings}},
          "my presets sheets: the save updates the prepared title");
    close_settings();
    check(model.TakeMaintenanceRequests().empty() && !saved_notice(), "my presets sheets: closing Game settings doesn't apply the save again");

    // Update “Adventure” from Game settings.
    open_settings(800);
    activate(model, "update-my-preset");
    check(model.state().navigation.modals.back().title == "Updated “Adventure”", "my presets sheets: updated");
    check(model.TakeMaintenanceRequests() == Requests{{SteamId(800), MaintenanceKind::ApplySettings}},
          "my presets sheets: the update updates the prepared title");
    close_settings();
    check(model.TakeMaintenanceRequests().empty() && !saved_notice(), "my presets sheets: closing Game settings doesn't apply the update again");

    // Delete from Choose settings: the game goes back to Playden default once.
    open_settings(800);
    activate(model, "preset-picker");
    check(model.action("focus:mypreset-" + mine) && model.action("triangle"), "my presets sheets: the preset's menu");
    activate(model, "my-preset-delete");
    activate(model, "my-preset-delete-confirm");
    check(model.state().game_settings.at(SteamId(800)).preset_id.empty() && !rt::FindMyPreset(model.MyPresets(), mine),
          "my presets sheets: deleted");
    check(model.TakeMaintenanceRequests() == Requests{{SteamId(800), MaintenanceKind::ApplySettings}},
          "my presets sheets: the delete updates the prepared title");
    close_settings();
    check(model.TakeMaintenanceRequests().empty() && !saved_notice(), "my presets sheets: closing Game settings doesn't apply the delete again");

    // The settings can't be saved: the dialog says so, and nothing changes.
    open_settings(700);
    std::filesystem::rename(settings_path, folder / "settings-held.json");
    std::filesystem::create_directory(settings_path);
    activate(model, "save-my-preset");
    model.SubmitEditorText("Will fail");
    const auto& dialog = model.state().navigation.modals.back();
    check(!model.state().editor.active && dialog.title == "The preset was not saved" &&
              dialog.body == "Game settings could not be read before saving your presets." &&
              model.MyPresets().size() == 1,
          "my presets sheets: a failed save says why");
    std::filesystem::remove(settings_path);
    std::filesystem::rename(folder / "settings-held.json", settings_path);
    close_settings();

    // Preset actions report revision refusals in a dialog above the sheet, not a hidden notice.
    auto exhausted = model.state().game_settings;
    exhausted.at(SteamId(220)).revision = std::numeric_limits<std::uint64_t>::max();
    exhausted.at(SteamId(220)).overrides["resolution"] = "1280x720";
    check(rt::SaveGameSettingsFile(settings_path.string(), exhausted, &reason), "seed exhausted settings revision");
    model.SetGameSettingsFile(settings_path);
    open_settings(220);
    activate(model, "update-my-preset");
    check(model.state().navigation.modals.back().id == "confirmation" &&
              model.state().navigation.modals.back().title == "The preset was not updated" &&
              model.state().navigation.modals.back().body == "The settings revision has reached its limit.",
          "preset update refusal is visible above Game settings");
    close_settings();

    open_settings(220);
    activate(model, "preset-picker");
    check(model.action("triangle"), "manage preset with exhausted follower revision");
    activate(model, "my-preset-delete");
    activate(model, "my-preset-delete-confirm");
    check(model.state().navigation.modals.back().title == "The preset was not deleted" &&
              model.state().navigation.modals.back().body == "A game using this preset can't take another settings revision.",
          "preset delete refusal is visible above Choose settings");
    check(model.state().game_settings == exhausted && model.MyPresets().size() == 1 && model.TakeMaintenanceRequests().empty(),
          "refused preset actions leave records and prepared titles unchanged");
    close_settings();

    // A presets file this Playden can't read: no Save row.
    std::ofstream(presets_path, std::ios::trunc) << R"({"format":2,"presets":[]})";
    auto later = make_live(base);
    later.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {}}}, {});
    later.SetGameSettingsFile(settings_path);
    check(later.SetMyPresetsFile(presets_path).status == rt::MyPresetsLoadStatus::kUnavailable, "my presets sheets: unavailable file");
    later.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    check(later.UpdateLibrary({games, false, {}, false, true, 100}), "my presets sheets: library delivered again");
    later.UpdateInstalls({}, {{SteamId(220), 1024, "internal", true}});
    later.UpdateRuntime(playden::homebrew::RuntimeState::Ready, runtimes);
    check(later.action("details:220"), "my presets sheets: open the game again");
    activate(later, "details-more");
    activate(later, "game-settings");
    check(!find_row(later, "save-my-preset") && !find_row(later, "update-my-preset"),
          "my presets sheets: no Save while the presets file can't be read");
}

// Save as my preset and Update "<name>": a game's chosen settings become a player preset it then uses, and a game's own
// changes move into the preset it uses; the preset file and the game settings are saved together or not at all.
void live_my_presets_from_game(const std::filesystem::path& base) {
    namespace rt = playden::runtime;
    using playden::homebrew::GameId;
    using playden::homebrew::MaintenanceKind;
    using playden::homebrew::TitleActivity;
    using Requests = std::vector<std::pair<GameId, MaintenanceKind>>;
    using Settings = std::map<std::string, std::string>;
    using R = rt::MyPresetRefusal;
    using Action = playden::homebrew::Simulation::MyPresetAction;
    const auto folder = base / "game-settings-private";
    std::filesystem::create_directories(folder);
    check(::chmod(folder.c_str(), 0700) == 0, "preset from game: private folder");
    const auto settings_path = folder / "game-settings.json";
    const auto presets_path = rt::MyPresetsPath(settings_path);
    const std::string mine = "my-00000000000000b2";
    std::vector<rt::MyPreset> seeded;
    check(rt::AddMyPreset(&seeded, mine, "Adventure", {{"resolution", "1280x720"}}, 10).ok(), "preset from game: seed preset");
    std::string reason;
    check(rt::SaveMyPresetsFile(presets_path.string(), seeded, &reason), "preset from game: seed file");
    std::map<GameId, rt::GameSettingsRecord> records;
    // Playden default with the game's own recipe value (resolution) and the player's changes, some a preset can't hold.
    records[SteamId(220)].overrides = {{"controller_preset", "mouse"}, {"performance_overlay", "on"}, {"button.cross", "space"},
                                       {"extra_arguments", "-windowed"}, {"volume", "50"}};
    records[SteamId(220)].revision = 3;
    // On a community recipe (not in the catalog here, so the game's own recipe applies), with a change of its own.
    records[SteamId(500)].community_recipe = {"community-steam-500-keyboard", std::string(64, 'a'), {}};
    records[SteamId(500)].overrides = {{"performance_overlay", "on"}};
    records[SteamId(500)].revision = 2;
    // On the player's preset: one with changes of its own, one without.
    records[SteamId(700)].preset_id = mine;
    records[SteamId(700)].overrides = {{"performance_overlay", "on"}, {"button.circle", "escape"}, {"extra_arguments", "-x"}};
    records[SteamId(700)].revision = 5;
    records[SteamId(800)].preset_id = mine;
    records[SteamId(800)].revision = 9;
    check(rt::SaveGameSettingsFile(settings_path.string(), records, &reason), "preset from game: seed settings");

    auto model = make_live(base);
    model.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {}}}, {});
    // The games' own recipes, as Playden generates them: 220 and 600 run at 1280x720 for themselves.
    std::vector<rt::GameRecipe> recipes;
    for (const std::uint32_t app : {220u, 600u}) {
        rt::GameRecipe recipe;
        recipe.id = rt::GeneratedRecipeId(app);
        recipe.version = 1;
        recipe.app_id = app;
        recipe.launch_entries = {{"launch-1", "Game", "game.exe", "", ""}};
        recipe.defaults = {{"resolution", "1280x720"}};
        recipes.push_back(recipe);
    }
    model.SetGeneratedRecipes(recipes);
    model.SetGameSettingsFile(settings_path);
    check(model.SetMyPresetsFile(presets_path).status == rt::MyPresetsLoadStatus::kLoaded, "preset from game: presets loaded");
    std::vector<playden::homebrew::LiveRuntimeGame> runtimes;
    for (const std::uint32_t app : {220u, 700u, 800u}) {
        playden::homebrew::LiveRuntimeGame runtime;
        runtime.game_id = SteamId(app);
        runtime.status = "Ready";
        runtime.ready = runtime.prepared = runtime.has_title = runtime.can_play = true;
        runtime.activity = TitleActivity::Stopped;
        runtimes.push_back(runtime);
    }
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, runtimes);
    (void)model.TakeMaintenanceRequests();
    unsigned uuids = 0;
    model.SetMyPresetSources([&uuids]() -> std::optional<std::string> {
        char text[40];
        std::snprintf(text, sizeof(text), "%08x-0000-4000-8000-000000000000", ++uuids);
        return std::string(text);
    }, [] { return std::int64_t{2000}; });
    const auto chosen = [&model](GameId id) {
        rt::EffectiveSettings settings;
        check(model.EffectiveSettingsFor(id, &settings), "preset from game: effective settings build");
        Settings values;
        for (const auto& [setting, value] : settings.values) values[setting] = rt::ChosenValue(value);
        return values;
    };
    const auto on_disk = [&] {
        std::map<GameId, rt::GameSettingsRecord> saved;
        std::string why;
        check(rt::LoadGameSettingsFile(settings_path.string(), &saved, &why), "preset from game: settings file reads");
        return saved;
    };
    const auto presets_on_disk = [&] { return rt::LoadMyPresetsFile(presets_path.string()).presets; };
    const auto mouse = rt::ControllerPresetInputs().at("mouse");

    check(model.MyPresetActionFor(SteamId(220)) == Action::kSave && model.MyPresetActionFor(SteamId(600)) == Action::kSave &&
              model.MyPresetActionFor(SteamId(700)) == Action::kUpdate && model.MyPresetActionFor(SteamId(800)) == Action::kNone,
          "preset from game: Save off a player preset, Update on one with own changes, neither on one without");

    // Only the game's own recipe: nothing to keep, nothing changes.
    std::string created;
    auto change = model.SaveGameAsMyPreset(SteamId(600), "Nothing", &created);
    check(change.refusal == R::kNoSettings && !change.detail.empty() && created.empty() && model.MyPresets() == seeded &&
              presets_on_disk() == seeded && on_disk() == records && model.TakeMaintenanceRequests().empty(),
          "preset from game: a game with only its own settings has nothing to save");

    // A directory sync can fail after either file has already been replaced. A refusal
    // must restore both files, not merely the in-memory records and the preset file.
    for (const int barrier : {0, 1}) {
        directory_syncs_before_failure = barrier;
        change = model.SaveGameAsMyPreset(SteamId(220), "Sync failure", &created);
        check(directory_syncs_before_failure == -1 && change.refusal == R::kNotSaved && created.empty(),
              "preset from game: save reports post-rename sync failure");
        check(presets_on_disk() == seeded && on_disk() == records && model.MyPresets() == seeded &&
                  model.state().game_settings == records && model.TakeMaintenanceRequests().empty(),
              "preset from game: post-rename save failure restores both files and records");
        directory_syncs_before_failure = barrier;
        change = model.UpdateMyPresetFromGame(SteamId(700));
        check(directory_syncs_before_failure == -1 && change.refusal == R::kNotSaved,
              "preset from game: update reports post-rename sync failure");
        check(presets_on_disk() == seeded && on_disk() == records && model.MyPresets() == seeded &&
                  model.state().game_settings == records && model.TakeMaintenanceRequests().empty(),
              "preset from game: post-rename update failure restores both files and records");
    }

    // The settings file can't be saved: the new preset is taken back out and the game stays as it was.
    {
        std::filesystem::rename(settings_path, folder / "settings-held.json");
        std::filesystem::create_directory(settings_path);
        change = model.SaveGameAsMyPreset(SteamId(220), "Point and click", &created);
        check(change.refusal == R::kNotSaved && created.empty() && model.MyPresets() == seeded && presets_on_disk() == seeded &&
                  model.state().game_settings == records && model.TakeMaintenanceRequests().empty(),
              "preset from game: a failed settings save rolls the new preset back");
        change = model.UpdateMyPresetFromGame(SteamId(700));
        check(change.refusal == R::kNotSaved && model.MyPresets() == seeded && presets_on_disk() == seeded &&
                  model.state().game_settings == records && model.TakeMaintenanceRequests().empty(),
              "preset from game: a failed settings save rolls an update back");
        std::filesystem::remove(settings_path);
        std::filesystem::rename(folder / "settings-held.json", settings_path);
    }

    // Saved: what the player chose (with what the Mouse controller preset brings), not the game's own resolution or
    // what a preset can't hold. The game moves onto it, keeps those other changes and plays the same.
    const auto before = chosen(SteamId(220));
    bool switched = false;
    change = model.SaveGameAsMyPreset(SteamId(220), "Point and click", &created, &switched);
    check(change.ok() && switched && rt::IsMyPresetId(created), "preset from game: saved");
    Settings expected = {{"controller_preset", "mouse"}, {"performance_overlay", "on"}, {"button.cross", "space"}};
    for (const auto& [setting, value] : mouse) expected[setting] = value;
    const auto* made = rt::FindMyPreset(model.MyPresets(), created);
    check(made && made->preset.name == "Point and click" && made->preset.settings == expected,
          "preset from game: the preset holds what the player chose");
    auto saved = on_disk();
    check(saved.at(SteamId(220)).preset_id == created &&
              saved.at(SteamId(220)).overrides == (Settings{{"extra_arguments", "-windowed"}, {"volume", "50"}}) &&
              saved.at(SteamId(220)).revision == 4 && saved == model.state().game_settings && presets_on_disk() == model.MyPresets(),
          "preset from game: the game uses it, keeping the changes a preset can't hold");
    check(chosen(SteamId(220)) == before, "preset from game: the game plays the same on its new preset");
    check(model.TakeMaintenanceRequests() == Requests{{SteamId(220), MaintenanceKind::ApplySettings}},
          "preset from game: a prepared game has its title updated");
    check(model.MyPresetActionFor(SteamId(220)) == Action::kNone, "preset from game: nothing left to update after a save");

    // On a community recipe the game stays on it with its changes; the preset is still made.
    change = model.SaveGameAsMyPreset(SteamId(500), "Overlay", &created, &switched);
    check(change.ok() && !switched && rt::FindMyPreset(model.MyPresets(), created)->preset.settings == (Settings{{"performance_overlay", "on"}}) &&
              on_disk().at(SteamId(500)) == records.at(SteamId(500)) && model.TakeMaintenanceRequests().empty(),
          "preset from game: a game on a community recipe keeps it");

    // Updated: the game's own changes a preset can hold go into its preset and off the game; the other game using it
    // follows with a new revision.
    check(model.UpdateMyPresetFromGame(SteamId(600)).refusal == R::kUnknownId, "preset from game: update needs a player preset");
    check(model.UpdateMyPresetFromGame(SteamId(800)).refusal == R::kNoSettings, "preset from game: update needs changes of its own");
    const auto before_update = chosen(SteamId(700));
    check(model.UpdateMyPresetFromGame(SteamId(700)).ok(), "preset from game: updated");
    check(rt::FindMyPreset(presets_on_disk(), mine)->preset.settings ==
              (Settings{{"resolution", "1280x720"}, {"performance_overlay", "on"}, {"button.circle", "escape"}}),
          "preset from game: the preset takes the game's changes");
    saved = on_disk();
    check(saved.at(SteamId(700)).overrides == (Settings{{"extra_arguments", "-x"}}) && saved.at(SteamId(700)).revision == 6 &&
              saved.at(SteamId(700)).preset_id == mine && saved.at(SteamId(800)).revision == 10 &&
              saved.at(SteamId(220)) == model.state().game_settings.at(SteamId(220)) && saved == model.state().game_settings,
          "preset from game: the changes come off the game and the other game using it follows");
    check(chosen(SteamId(700)) == before_update && chosen(SteamId(800)).at("performance_overlay") == "on",
          "preset from game: the game plays the same, the other one takes the change");
    auto requests = model.TakeMaintenanceRequests();
    std::sort(requests.begin(), requests.end());
    check(requests == Requests{{SteamId(700), MaintenanceKind::ApplySettings}, {SteamId(800), MaintenanceKind::ApplySettings}},
          "preset from game: both prepared games have their titles updated");
    check(model.MyPresetActionFor(SteamId(700)) == Action::kNone, "preset from game: nothing left to update");

    // A user-selected controller layout replaces explicit input rows in the previous preset.
    // Moving the layout into that preset must move its implied inputs too.
    check(model.ReplaceMyPresetSettings(mine, {{"controller", "xinput"}, {"pointer_stick", "right_stick"},
                                               {"pointer_speed", "1800"}}).ok(), "preset from game: seed old inputs");
    saved = on_disk();
    saved.at(SteamId(700)).overrides["controller_preset"] = "mouse";
    check(rt::SaveGameSettingsFile(settings_path.string(), saved, &reason), "preset from game: choose mouse");
    model.SetGameSettingsFile(settings_path);
    const auto before_layout_update = chosen(SteamId(700));
    check(before_layout_update.at("controller") == "keyboard" && before_layout_update.at("pointer_speed") == "900",
          "preset from game: user layout overrides old preset inputs");
    check(model.UpdateMyPresetFromGame(SteamId(700)).ok(), "preset from game: update layout");
    check(chosen(SteamId(700)) == before_layout_update,
          "preset from game: updating layout preserves effective inputs");
    check(on_disk().at(SteamId(700)).overrides == Settings{{"extra_arguments", "-x"}},
          "preset from game: layout update retains unrelated overrides");

    // A locked row can be supplied by the old base after "Change anyway". It cannot
    // enter the new preset, but switching bases must keep its value on this game.
    rt::GameRecipe locked_recipe;
    locked_recipe.id = rt::GeneratedRecipeId(900);
    locked_recipe.version = 1;
    locked_recipe.app_id = 900;
    locked_recipe.launch_entries = {{"launch-1", "Game", "game.exe", "", ""}};
    locked_recipe.defaults = {{"resolution", "1280x720"}};
    locked_recipe.locked = {"resolution"};
    recipes.push_back(locked_recipe);
    model.SetGeneratedRecipes(recipes);
    model.SetSettingsData({{"locked-base", "Locked base", "", "", {{"resolution", "1920x1080"}}}}, {});
    saved = on_disk();
    saved[SteamId(900)].preset_id = "locked-base";
    saved[SteamId(900)].overrides = {{"unlock.resolution", "on"}, {"performance_overlay", "on"}};
    saved[SteamId(900)].revision = 12;
    check(rt::SaveGameSettingsFile(settings_path.string(), saved, &reason), "preset from game: seed unlocked base");
    model.SetGameSettingsFile(settings_path);
    const auto before_locked_save = chosen(SteamId(900));
    check(before_locked_save.at("resolution") == "1920x1080", "preset from game: unlocked base applies");
    check(model.SaveGameAsMyPreset(SteamId(900), "Unlocked", &created, &switched).ok() && switched,
          "preset from game: save unlocked base");
    check(chosen(SteamId(900)) == before_locked_save,
          "preset from game: save preserves uncaptured unlocked base value");
    check(rt::FindMyPreset(model.MyPresets(), created)->preset.settings == Settings{{"performance_overlay", "on"}} &&
              on_disk().at(SteamId(900)).overrides == Settings{{"unlock.resolution", "on"}, {"resolution", "1920x1080"}} &&
              on_disk().at(SteamId(900)).revision == 13,
          "preset from game: locked value stays on game, outside preset, with one revision");

    // With no presets file yet, a failed settings save leaves no preset behind either.
    {
        const auto fresh = base / "fresh";
        const auto fresh_folder = fresh / "game-settings-private";
        std::filesystem::create_directories(fresh_folder);
        check(::chmod(fresh_folder.c_str(), 0700) == 0, "preset from game: fresh folder");
        const auto fresh_settings = fresh_folder / "game-settings.json";
        std::map<GameId, rt::GameSettingsRecord> one;
        one[SteamId(220)].overrides = {{"performance_overlay", "on"}};
        check(rt::SaveGameSettingsFile(fresh_settings.string(), one, &reason), "preset from game: fresh settings");
        auto first = make_live(fresh);
        first.SetGameSettingsFile(fresh_settings);
        first.SetMyPresetsFile(rt::MyPresetsPath(fresh_settings));
        std::filesystem::rename(fresh_settings, fresh_folder / "held.json");
        std::filesystem::create_directory(fresh_settings);
        check(first.SaveGameAsMyPreset(SteamId(220), "First").refusal == R::kNotSaved && first.MyPresets().empty() &&
                  rt::LoadMyPresetsFile(rt::MyPresetsPath(fresh_settings).string()).presets.empty(),
              "preset from game: the first preset is rolled back too");
    }
}

// EA's size estimate (its system requirements) is an EA game's size while nothing else gives one, and stays across
// library refreshes; without one the game has no size.
void live_ea_size_estimate(const std::filesystem::path& base) {
    std::filesystem::create_directories(base);
    auto model = make_live(base);
    model.SetEaStoreEnabled(true);
    AccountUpdate account;
    account.store = playden::Store::kEa;
    account.authentication = AuthState::SignedIn;
    account.id = "account";
    account.display_name = "Owner";
    model.UpdateAccount(account);
    const auto ea = playden::GameId::Ea("1039093");
    const auto deliver = [&] {
        playden::GameSummary game;
        game.id = ea;
        game.title = "Titanfall 2";
        playden::homebrew::LibraryUpdate update;
        update.source = playden::Store::kEa;
        update.games = {game};
        update.cache_available = true;
        update.retrieved_at = 100;
        return model.UpdateLibrary(std::move(update));
    };
    const auto size = [&]() -> std::optional<std::uint64_t> {
        for (const auto& game : model.state().games)
            if (game.id == ea) return game.install_bytes;
        return std::nullopt;
    };
    check(deliver() && !size(), "ea size: none before the store says");
    model.UpdateStoreDetails(ea, "A game.", {"Shooter"}, "", false, "", "", 45'000'000'000ULL);
    check(size() == 45'000'000'000ULL, "ea size: the store's estimate");
    check(deliver() && size() == 45'000'000'000ULL, "ea size: kept across a library refresh");
}

// Steam's default only starts the game, so Playden starts a program found in the game's files: the game page says which
// and where to change it, and the note goes once the player picks Steam's option.
// The same note for an Epic game names Epic's default program, not Steam's.
void live_names_program_found_instead_of_epic_default(const std::filesystem::path& base) {
    using playden::homebrew::TitleActivity;
    std::filesystem::create_directories(base);
    auto model = make_live(base);
    model.SetGameSettingsFile(base / "epic-swap-settings.json");
    model.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {}}}, {});
    model.SetEpicStoreEnabled(true);
    AccountUpdate account;
    account.store = playden::Store::kEpic;
    account.authentication = AuthState::SignedIn;
    account.id = "account";
    account.display_name = "Owner";
    model.UpdateAccount(account);
    const playden::GameId epic{playden::Store::kEpic, "ad210330aa424a0f843d501ca26f8488"};
    playden::GameSummary game;
    game.id = epic;
    game.title = "Fallout";
    playden::homebrew::LibraryUpdate update;
    update.source = playden::Store::kEpic;
    update.games = {game};
    update.cache_available = true;
    update.retrieved_at = 100;
    check(model.UpdateLibrary(std::move(update)), "epic swap: library delivered");
    model.UpdateInstalls({}, {{epic, 1024, "internal", true}});
    playden::runtime::GameRecipe recipe;
    recipe.id = playden::GeneratedRecipeId(epic);
    recipe.version = 2;
    recipe.game = epic;
    recipe.app_id = 4026531886u;
    recipe.name = game.title;
    recipe.launch_entries = {{"game", "falloutwHR.exe", "Fallout 1 English/falloutwHR.exe", "", ""},
                             {"launch-1", "Fallout", "Launcher.exe", "", ""}};
    model.SetGeneratedRecipes({recipe});
    playden::homebrew::LiveRuntimeGame runtime;
    runtime.game_id = epic;
    runtime.status = "Ready";
    runtime.ready = runtime.prepared = runtime.has_title = runtime.can_play = true;
    runtime.launch_entry_id = "game";
    runtime.activity = TitleActivity::Stopped;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    check(model.action("details:" + playden::ToKey(epic)), "epic swap: open details");
    const auto* hint = find_row(model, "details-hint");
    check(hint && hint->title == "Starts falloutwHR.exe because Epic's default program only starts the game. "
                                 "You can change it in Game settings.",
          "epic swap: the note names Epic's default program");
}

void live_names_program_found_instead_of_steam_default(const std::filesystem::path& base) {
    using playden::homebrew::GameId;
    using playden::homebrew::TitleActivity;
    std::filesystem::create_directories(base);
    auto model = make_live(base);
    model.SetGameSettingsFile(base / "swap-settings.json");
    model.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {}}}, {});
    model.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    playden::GameSummary game;
    game.id = SteamId(241720);
    game.title = "Guncraft";
    check(model.UpdateLibrary({{game}, false, {}, false, true, 100}), "swap: library delivered");
    model.UpdateInstalls({}, {{SteamId(241720), 1024, "internal", true}});
    playden::runtime::GameRecipe recipe;
    recipe.id = playden::runtime::GeneratedRecipeId(241720);
    recipe.version = 2;
    recipe.app_id = 241720;
    recipe.name = game.title;
    recipe.launch_entries = {{"game", "Guncraft.exe", "Bin/Guncraft.exe", "", ""},
                             {"launch-1", "Guncraft", "Launcher.exe", "", ""}};
    model.SetGeneratedRecipes({recipe});
    playden::homebrew::LiveRuntimeGame runtime;
    runtime.game_id = SteamId(241720);
    runtime.status = "Ready";
    runtime.ready = runtime.prepared = runtime.has_title = runtime.can_play = true;
    runtime.launch_entry_id = "game";
    runtime.activity = TitleActivity::Stopped;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    check(model.action("details:241720"), "swap: open details");
    const auto* hint = find_row(model, "details-hint");
    check(hint && hint->title == "Starts Guncraft.exe because Steam's default program only starts the game. "
                                 "You can change it in Game settings.",
          "swap: the game page names the program that starts");

    activate(model, "details-more");
    activate(model, "game-settings");
    (void)model.TakeActivityRequests();
    // The list opens on the Program row, which then also names its technical keys.
    check(find_row(model, "setting-launch_option")->subtitle.rfind(
              "Found in the game's files: Steam's default program only starts the game.", 0) == 0,
          "swap: the Program row says why");
    activate(model, "setting-launch_option");
    activate(model, "choice-1");
    check(find_row(model, "setting-launch_option")->subtitle.rfind("Which program starts when you press Play.", 0) == 0,
          "swap: Steam's option has the usual description");
    while (!model.state().navigation.modals.empty()) model.action("circle");
    check(!find_row(model, "details-hint"), "swap: no note once the player picks Steam's option");
}

// Run launcher or setup (Game actions): a program from the game folder, its settings launcher, starts once through
// Play's own request, which carries the program; Game settings and the next Play stay the game's.
// The suggestion comes up at start-up, and the stores' libraries that arrive after it can change the selected game.
void live_setting_suggestion_outlives_the_library(const std::filesystem::path& base) {
    std::filesystem::create_directories(base);
    auto model = make_live(base);
    model.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    playden::GameSummary first, second;
    first.id = SteamId(220);
    first.title = "First";
    second.id = SteamId(35140);
    second.title = "Second";
    check(model.UpdateLibrary({{first, second}, false, {}, false, true, 100}), "setting suggestion: library delivered");
    check(model.state().navigation.selected_game_id == SteamId(220), "setting suggestion: another game is selected");
    model.NotifySettingSuggestion(SteamId(35140), "shared-video-textures");
    check(model.UpdateLibrary({{second}, false, {}, false, true, 101}), "setting suggestion: library delivered again");
    check(model.state().navigation.selected_game_id == SteamId(35140) && !model.state().navigation.modals.empty() &&
              model.state().navigation.modals.back().title == "Videos may not show",
          "setting suggestion: the dialog stays when the library changes the selected game");
}

void live_runs_setup_program_once(const std::filesystem::path& base) {
    using playden::homebrew::GameId;
    using playden::homebrew::TitleActivity;
    std::filesystem::create_directories(base);
    auto model = make_live(base);
    model.SetGameSettingsFile(base / "setup-program-settings.json");
    model.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {}}}, {});
    model.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    playden::GameSummary game;
    game.id = SteamId(35140);
    game.title = "Batman: Arkham Asylum GOTY Edition";
    check(model.UpdateLibrary({{game}, false, {}, false, true, 100}), "setup program: library delivered");
    model.UpdateInstalls({}, {{SteamId(35140), 1024, "internal", true}});
    playden::runtime::GameRecipe recipe;
    recipe.id = playden::runtime::GeneratedRecipeId(35140);
    recipe.version = 2;
    recipe.app_id = 35140;
    recipe.name = game.title;
    recipe.launch_entries = {{"launch-1", "Play", "Binaries/ShippingPC-BmGame.exe", "", ""}};
    model.SetGeneratedRecipes({recipe});
    std::map<GameId, playden::homebrew::LiveGameSetup> setups;
    setups[SteamId(35140)].scanned = true;
    setups[SteamId(35140)].programs = {{"Binaries/BmLauncher.exe", "pe32", "", false, ""},
                                       {"Binaries/ShippingPC-BmGame.exe", "pe32", "", false, ""},
                                       {"Binaries/UE3ShaderCompileWorker.exe", "pe32", "Uses a missing DLL.", false, ""}};
    model.SetGameSetups(setups);
    playden::homebrew::LiveRuntimeGame runtime;
    runtime.game_id = SteamId(35140);
    runtime.status = "Ready";
    runtime.ready = runtime.prepared = runtime.has_title = runtime.can_play = true;
    runtime.launch_entry_id = "launch-1";
    runtime.activity = TitleActivity::Running;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    check(model.action("details:35140"), "setup program: open details");

    // Not while the game runs.
    activate(model, "details-more");
    check(find_row(model, "run-once") && !find_row(model, "run-once")->enabled, "setup program: waits while the game runs");
    model.action("circle");
    // Not known yet: the list opens (and asks), and Run once waits for the answer.
    runtime.activity = TitleActivity::Unknown;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    activate(model, "details-more");
    check(find_row(model, "run-once")->enabled, "setup program: a game not known to run can open the list");
    check(model.TakeActivityRequests() == std::vector<GameId>{SteamId(35140), SteamId(35140)},
          "setup program: each opening of Game actions asks whether the game runs, for Move to…");
    activate(model, "run-once");
    check(model.TakeActivityRequests() == std::vector<GameId>{SteamId(35140)}, "setup program: the list asks whether it runs");
    activate(model, "setup-program-0");
    activate(model, "run-once-start");
    check(model.TakeRuntimePlayRequests().empty() && !model.state().navigation.modals.empty(),
          "setup program: Run once waits until the game is known to be closed");
    while (!model.state().navigation.modals.empty()) model.action("circle");
    runtime.activity = TitleActivity::Stopped;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});

    // The folder's programs: the game's own is named, one the console can't start is not offered.
    activate(model, "details-more");
    check(find_row(model, "run-once")->enabled && find_row(model, "run-once")->title == "Run launcher or setup…",
          "setup program: Game actions offers it");
    activate(model, "run-once");
    check(model.state().navigation.modals.back().id == "setup-programs", "setup program: the picker opens");
    check(find_row(model, "setup-program-0")->enabled && find_row(model, "setup-program-1")->value == "The game" &&
              !find_row(model, "setup-program-2")->enabled,
          "setup program: the picker names the game's program and refuses what can't start");
    check(find_row(model, "setup-program-0")->title == "BmLauncher.exe" && find_row(model, "setup-program-0")->subtitle == "Binaries" &&
              find_row(model, "setup-program-0")->value == "32-bit" &&
              find_row(model, "setup-program-2")->subtitle == "Binaries · Uses a missing DLL.",
          "setup program: the file name, with its folder and any refusal under it");
    (void)model.TakeProgramScanRequests();
    activate(model, "setup-program-0");
    check(model.state().navigation.modals.back().title == "Run BmLauncher.exe once?" &&
              model.state().navigation.modals.back().body.find("Mouse preset") != std::string::npos,
          "setup program: the confirmation names the program and the Mouse preset");
    {
        // A dialog isn't a side menu: Up stops at its first button.
        const auto buttons = model.state().navigation.modals.back().action_keys;
        model.action("up");
        model.action("up");
        check(model.state().navigation.focus_key == buttons.front() && buttons.front() != buttons.back(),
              "setup program: Up stops at a dialog's first button");
    }
    check(model.TakeRuntimePlayRequests().empty(), "setup program: nothing starts before the confirmation");
    activate(model, "run-once-start");
    check(model.state().navigation.modals.empty() &&
              model.TakeRuntimePlayRequests() == std::vector<playden::GameId>{SteamId(35140)},
          "setup program: Run once asks for Play");
    check(model.TakeRuntimeSetupPrograms() == std::map<GameId, std::string>{{SteamId(35140), "Binaries/BmLauncher.exe"}},
          "setup program: the Play request carries the program");
    check(!model.state().game_settings.count(SteamId(35140)), "setup program: Game settings stay as they were");

    // A plain Play after a run that never reached the runtime starts the game.
    activate(model, "details-more");
    activate(model, "run-once");
    activate(model, "setup-program-0");
    activate(model, "run-once-start");
    activate(model, "details-play");
    check(model.TakeRuntimePlayRequests().size() == 2 && model.TakeRuntimeSetupPrograms().empty(),
          "setup program: Play replaces the program's run");

    // With launcher mode: the dialog says so and offers Don't show again, which then starts the program directly.
    model.SetKitCapabilities(playden::runtime::KitCapabilitiesFromManifest({"launcher-mode"}, true));
    activate(model, "details-more");
    check(find_row(model, "run-once")->subtitle == "For setup and settings", "the row says what it is for");
    activate(model, "run-once");
    activate(model, "setup-program-0");
    check(model.state().navigation.modals.back().body.find("launcher mode") != std::string::npos &&
              find_row(model, "run-once-dont-show") && !find_row(model, "run-once-dont-show")->selected,
          "launcher mode: the dialog explains it");
    (void)model.TakeRuntimePlayRequests();
    (void)model.TakeRuntimeSetupPrograms();
    activate(model, "run-once-dont-show");
    check(find_row(model, "run-once-dont-show")->selected && model.ExportPreferences().hide_run_once_help &&
              !model.ExportPreferences().hide_launcher_help,
          "launcher mode: Don't show again is this dialog's own");
    check(model.TakeRuntimePlayRequests().empty(), "launcher mode: the choice starts nothing");
    activate(model, "cancel");
    activate(model, "setup-program-0");
    check(model.state().navigation.modals.empty() && model.TakeRuntimePlayRequests() == std::vector<playden::GameId>{SteamId(35140)} &&
              model.TakeRuntimeSetupPrograms() == std::map<GameId, std::string>{{SteamId(35140), "Binaries/BmLauncher.exe"}},
          "launcher mode: with it set, picking a program starts it");

    // A kit without launcher mode offers nothing, and the caller may tell it again later.
    model.SetKitCapabilities(playden::runtime::KitCapabilitiesFromManifest({}, true));
    check(!model.NotifyLauncherHint(SteamId(35140), "Binaries/BatmanAC.exe") && model.state().navigation.modals.empty(),
          "launcher hint: not without the kit's launcher mode");
    model.SetKitCapabilities(playden::runtime::KitCapabilitiesFromManifest({"launcher-mode"}, true));
    // A run that couldn't start a program offers launcher mode once, and Turn on and play does both.
    model.NotifyLauncherHint(SteamId(35140), "Binaries/BatmanAC.exe");
    check(model.state().navigation.modals.back().title == "This game uses a launcher" &&
              model.state().navigation.modals.back().body.find("BatmanAC.exe") != std::string::npos,
          "launcher hint: the dialog names the program");
    activate(model, "launcher-hint-later");
    check(model.state().navigation.modals.empty() && model.TakeRuntimePlayRequests().empty(), "launcher hint: Not now does nothing");
    model.NotifyLauncherHint(SteamId(35140), "Binaries/BatmanAC.exe");
    activate(model, "launcher-hint-on");
    check(model.TakeRuntimePlayRequests() == std::vector<playden::GameId>{SteamId(35140)} &&
              model.state().game_settings.at(SteamId(35140)).overrides.at("start_through_launcher") == "on",
          "launcher hint: it turns the setting on and plays");
    model.NotifyLauncherHint(SteamId(35140), "Binaries/BatmanAC.exe");
    check(model.state().navigation.modals.empty(), "launcher hint: not offered with the setting on");

    // A log that shows a problem offers the setting that fixes it, in the words of the list's entry and the row.
    check(!model.NotifySettingSuggestion(SteamId(99999999), "shared-video-textures") && model.NotifySettingSuggestion(SteamId(35140), "unknown") &&
              model.state().navigation.modals.empty(),
          "setting suggestion: a game not listed yet is told later, and an unknown one never");
    check(model.NotifySettingSuggestion(SteamId(35140), "shared-video-textures") &&
              model.state().navigation.modals.back().title == "Videos may not show" &&
              model.state().navigation.modals.back().body.find(
                  " had trouble showing its videos. They may be green, black or missing.\n\n"
                  "Set Video decoding to System memory for this game?") != std::string::npos,
          "setting suggestion: the dialog says what was wrong and what it changes");
    check(model.TakeSettingSuggestionShown() && !model.TakeSettingSuggestionShown(), "setting suggestion: told once it is on screen");
    activate(model, "setting-suggestion-later");
    check(model.state().navigation.modals.empty() && model.TakeRuntimePlayRequests().empty() &&
              !model.state().game_settings.at(SteamId(35140)).overrides.count("video_decoding"),
          "setting suggestion: Not now changes nothing");
    model.NotifySettingSuggestion(SteamId(35140), "shared-video-textures");
    activate(model, "setting-suggestion-on");
    check(model.TakeRuntimePlayRequests() == std::vector<playden::GameId>{SteamId(35140)} &&
              model.state().game_settings.at(SteamId(35140)).overrides.at("video_decoding") == "memory",
          "setting suggestion: it changes the setting and plays");
    // No room in the profile for its environment line: nothing changes, and the game doesn't start as it was.
    model.SetKitCapabilities(playden::runtime::KitCapabilitiesFromManifest(
        {"launcher-mode", "dxvk", playden::runtime::kKitEnvironment, playden::runtime::kKitOpenGLZink, playden::runtime::kKitUsbHid}, true));
    playden::runtime::GameSettingsRecord full;
    full.revision = 9;
    full.overrides = {{"graphics", "dxvk"}, {"usb_controllers", "on"}, {"syscall_dispatch", "off"}, {"environment", "PW_A=1;PW_B=1;PW_C=1;PW_D=1"}};
    const auto full_file = base / "full-settings.json";
    std::string full_reason;
    check(playden::runtime::SaveGameSettingsFile(full_file.string(), {{SteamId(35140), full}}, &full_reason), "setting suggestion: seed");
    model.SetGameSettingsFile(full_file);
    model.NotifySettingSuggestion(SteamId(35140), "shared-video-textures");
    activate(model, "setting-suggestion-on");
    check(model.TakeRuntimePlayRequests().empty() && !model.state().navigation.modals.empty() &&
              model.state().navigation.modals.back().title == "The setting could not be saved" &&
              model.state().game_settings.at(SteamId(35140)) == full,
          "setting suggestion: a change that is refused starts nothing");
    activate(model, "alert-ok");

    // Up from a side menu's top row goes round to its last row, and carries on from there; Down from the last row
    // goes round to the top. A held direction stops at the end first.
    {
        activate(model, "details-more");
        const auto keys = model.state().navigation.modals.back().action_keys;
        check(model.state().navigation.focus_key == keys.front(), "side menu: focus starts on the top row");
        model.action("up");
        check(model.state().navigation.focus_key == keys.back(), "side menu: Up from the top goes to the last row");
        model.action("up");
        check(model.state().navigation.focus_key == keys[keys.size() - 2], "side menu: Up carries on from the bottom");
        model.action("down", true);
        model.action("down", true);
        check(model.state().navigation.focus_key == keys.back(), "side menu: a held Down stops on the last row");
        model.action("down");
        check(model.state().navigation.focus_key == keys.front(), "side menu: Down from the last row goes to the top");
        model.action("up", true);
        check(model.state().navigation.focus_key == keys.front(), "side menu: a held Up stops on the top row");
        while (!model.state().navigation.modals.empty()) model.action("circle");
    }

    // Play with detailed logs: Verbose for this start, Normal again as the game starts, even if it crashes right
    // away or Playden quits before seeing the session end.
    {
        auto idle = runtime;
        idle.activity = TitleActivity::Stopped;
        idle.can_play = true;
        idle.prepared = true;
        model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {idle});
        activate(model, "details-more");
        check(find_row(model, "play-detailed-logs") && find_row(model, "play-detailed-logs")->enabled, "detailed logs: offered");
        (void)model.TakeRuntimePlayRequests();
        activate(model, "play-detailed-logs");
        const auto plays = model.TakeRuntimePlayRequests();
        check(std::count(plays.begin(), plays.end(), SteamId(35140)) == 1 && model.state().navigation.modals.empty(), "detailed logs: it plays");
        const auto& logged = model.state().game_settings.at(SteamId(35140));
        check(logged.overrides.at("logging") == "verbose", "detailed logs: Verbose for this start");
        const auto revision = logged.revision;
        auto starting = idle;
        starting.play_status = "Starting…";
        starting.can_play = false;
        model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {starting});
        check(!model.state().game_settings.at(SteamId(35140)).overrides.count("logging") &&
                  model.state().game_settings.at(SteamId(35140)).revision > revision,
              "detailed logs: Normal again as the game starts");
        model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {idle});
        activate(model, "details-more");
        auto busy = idle;
        busy.can_play = false;
        model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {busy});
        check(!find_row(model, "play-detailed-logs")->enabled, "detailed logs: only when Play could start it");
        model.action("circle");
        // Ended before the handoff, as the Controller does it: the game's next start is Normal even if Playden stops here.
        model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {idle});
        activate(model, "details-more");
        activate(model, "play-detailed-logs");
        (void)model.TakeRuntimePlayRequests();
        model.EndOneSessionLogging(SteamId(35140));
        check(!model.state().game_settings.at(SteamId(35140)).overrides.count("logging"), "detailed logs: over before the handoff");
        // Settings that can't be saved: Play would read the old ones, so it doesn't start.
        model.SetGameSettingsFile(base / "missing-folder" / "settings.json");
        activate(model, "details-more");
        activate(model, "play-detailed-logs");
        check(model.TakeRuntimePlayRequests().empty(), "detailed logs: doesn't start without saved settings");
        model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    }
}

void live_download_telemetry() {
    using namespace playden::homebrew;
    Simulation model({}, {}, ModelMode::Live);
    LiveInstallJob job; job.game_id = SteamId(275390); job.state = JobState::Downloading;
    job.done_bytes = 100000000; job.total_bytes = 1000000000;
    job.bytes_per_second = 40055603; job.eta_seconds = 300;
    model.UpdateInstalls({job}, {});
    check(model.state().jobs.size() == 1 && model.state().jobs[0].bytes_per_second == 40055603 &&
          model.state().jobs[0].eta_seconds == 300, "live transfer telemetry reaches the Downloads model");
    check(FormatDownloadRate(job.bytes_per_second, job.eta_seconds) == "40.1 MB/s · ~5 min left", "rate and ETA formatting");
    check(FormatDownloadRate(0, {}) == "0.0 MB/s · —", "stalled rate has no invented ETA");
    check(FormatDownloadRate(1000000, {}) == "1.0 MB/s · —", "unknown total keeps rate but hides ETA");
    check(FormatDownloadRate({}, 300) == "—", "unknown rate hides stale ETA");
    check(FormatDownloadRate(1000000, 61, "Fastly") == "Fastly · 1.0 MB/s · ~2 min left", "the server comes first");
    check(FormatDownloadRate({}, 61, "Fastly") == "—", "no rate, no server");
    job.server_name = "Akamai";
    model.UpdateInstalls({job}, {});
    check(model.state().jobs[0].server_name == "Akamai", "the live server name reaches the Queue");
    check(FormatDownloadRate(1000000, 59) == "1.0 MB/s · ~59 sec left", "short ETA");
    check(FormatDownloadRate(1000000, 61) == "1.0 MB/s · ~2 min left", "ETA rounds up");
    for (const auto state : {JobState::Paused, JobState::Queued, JobState::Failed}) {
        job.state = state; // stale incoming fields must never appear outside an active transfer
        model.UpdateInstalls({job}, {});
        check(!model.state().jobs[0].bytes_per_second && !model.state().jobs[0].eta_seconds &&
                  model.state().jobs[0].server_name.empty(), "inactive telemetry clears");
    }
    // An imported game's copy into Playden says "Copying" (tiles, Queue) where a store's download says
    // "Downloading"; other states and a job's own words read the same for both.
    const auto imported = playden::GameId::Local("6d1f3a52-0c55-4f3e-9b2a-5d1c7e0a9f11");
    LiveInstallJob copy; copy.game_id = imported; copy.state = JobState::Downloading;
    copy.done_bytes = 1; copy.total_bytes = 4;
    job.state = JobState::Downloading;
    model.UpdateInstalls({job, copy}, {});
    const auto find_job = [&](playden::GameId id) -> const Job& {
        for (const auto& value : model.state().jobs) if (value.game_id == id) return value;
        check(false, "job listed");
        return model.state().jobs.front();
    };
    check(JobStateText(find_job(SteamId(275390))) == "Downloading", "a store's download says Downloading");
    check(JobStateText(find_job(imported)) == "Copying", "an imported game's copy says Copying");
    for (int i = 0; i < 6 && model.state().navigation.route != Route::Downloads; ++i) model.action("r1");
    check(model.state().navigation.route == Route::Downloads, "R1 reaches the Queue");
    bool copying_row = false, downloading_row = false;
    for (const auto& row : model.view().rows) {
        if (row.kind != RowKind::Job) continue;
        copying_row = copying_row || (row.game_id == imported && row.value == "copying");
        downloading_row = downloading_row || (row.game_id == SteamId(275390) && row.value == "downloading");
    }
    check(copying_row && downloading_row, "Queue rows: copying for the import, downloading for the store's");
    copy.state = JobState::Paused;
    model.UpdateInstalls({copy}, {});
    check(JobStateText(find_job(imported)) == "Paused", "a paused copy says Paused");
    Job update; update.state = JobState::Downloading; update.game_id = imported; update.state_text = "Unpacking";
    check(JobStateText(update) == "Unpacking", "a job's own words come first");
}


// Reinstall runtime kit: a row in Settings › System that asks first; the update service downloads the running
// version's kit again with no offer in between, and the result is a notice, or an alert that keeps the installed kit.
void live_kit_reinstall(const std::filesystem::path& base) {
    using namespace playden::homebrew;
    std::filesystem::create_directories(base);
    auto model = make_live(base);
    model.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    check(model.UpdateLibrary({{}, false, {}, false, true, 100}), "reinstall: library delivered");
    LiveSelfUpdate update;
    update.current = "0.6.0";
    update.kit_phase = "not-needed";
    model.UpdateSelfUpdate(update);
    for (int i = 0; i < 6 && model.state().navigation.route != Route::Settings; ++i) model.action("r1");
    const auto* row = find_row(model, "settings-kit-reinstall");
    check(row && row->enabled && row->title == "Reinstall runtime kit…", "reinstall: a row in Settings");
    check(model.action("focus:settings-kit-reinstall") && model.action("cross") &&
              !model.state().navigation.modals.empty() &&
              model.state().navigation.modals.back().title == "Reinstall the runtime kit?" &&
              model.state().navigation.modals.back().body.find("Repair") != std::string::npos,
          "reinstall: it asks first and points to Repair");
    check(model.TakeSelfUpdateRequests().empty(), "reinstall: nothing runs before the answer");
    check(model.action("cross") && model.state().navigation.modals.empty() && model.TakeSelfUpdateRequests().empty(),
          "reinstall: Cancel, focused first, asks for nothing");
    check(model.action("focus:settings-kit-reinstall") && model.action("cross") && model.action("right") &&
              model.action("cross") && model.TakeSelfUpdateRequests() == std::vector<std::string>{"kit-reinstall"},
          "reinstall: Reinstall asks the update service");

    // It runs: no offer pops up, the Runtime kit row shows the progress, and the reinstall row waits.
    update.kit_reinstall = true;
    update.kit_phase = "checking";
    model.UpdateSelfUpdate(update);
    update.kit_phase = "downloading";
    update.kit_done = 100;
    update.kit_total = 400;
    model.UpdateSelfUpdate(update);
    check(model.state().navigation.modals.empty() && !find_row(model, "settings-kit-reinstall") &&
              find_row(model, "settings-kit") && find_row(model, "settings-kit")->value == "25%",
          "reinstall: progress in the Runtime kit row, no offer");
    update.kit_phase = "installed";
    update.kit_reinstalls_done = 1;
    model.UpdateSelfUpdate(update);
    const auto done = std::find_if(model.state().notices.begin(), model.state().notices.end(),
                                   [](const Notice& notice) { return notice.id == "kit-installed"; });
    check(done != model.state().notices.end() && done->message == "Runtime kit reinstalled" &&
              find_row(model, "settings-kit-reinstall") && !find_row(model, "settings-kit"),
          "reinstall: a notice says so; the row is back");

    // A failed one is told though no poll saw it run, says the installed kit was kept, and Try again reinstalls.
    update.kit_phase = "failed";
    update.kit_error = "Playden could not reach GitHub to download its runtime kit.";
    update.kit_reinstalls_done = 2;
    model.UpdateSelfUpdate(update);
    if (model.state().navigation.modals.empty()) model.action("l2");  // a queued alert shows after the next press
    check(!model.state().navigation.modals.empty() &&
              model.state().navigation.modals.back().title == "Runtime kit not reinstalled" &&
              model.state().navigation.modals.back().body.find("was kept") != std::string::npos,
          "reinstall: a failure says the installed kit was kept");
    model.action("cross");
    check(!find_row(model, "settings-kit-reinstall") && find_row(model, "settings-kit"), "reinstall: Try again stands in");
    check(model.action("focus:settings-kit") && model.action("cross") &&
              model.TakeSelfUpdateRequests() == std::vector<std::string>{"kit-reinstall"},
          "reinstall: Try again reinstalls, not a plain check");
    model.UpdateSelfUpdate(update);  // the same count again: told once
    check(model.state().navigation.modals.empty(), "reinstall: an outcome is told once");

    // A build with no kit on GitHub says so.
    update.kit_phase = "unavailable";
    update.kit_reinstalls_done = 3;
    model.UpdateSelfUpdate(update);
    if (model.state().navigation.modals.empty()) model.action("l2");
    check(!model.state().navigation.modals.empty() &&
              model.state().navigation.modals.back().title == "Runtime kit not reinstalled",
          "reinstall: no download to be had is said");
    model.action("cross");

    // A cancelled one says nothing.
    update.kit_phase = "idle";
    update.kit_reinstalls_done = 4;
    model.UpdateSelfUpdate(update);
    if (model.state().navigation.modals.empty()) model.action("l2");
    check(model.state().navigation.modals.empty() && find_row(model, "settings-kit-reinstall"),
          "reinstall: a cancelled one says nothing and the row stays");

    // A plain kit download that failed: its Try again row, without the reinstall row too.
    update.kit_reinstall = false;
    update.kit_phase = "failed";
    model.UpdateSelfUpdate(update);
    check(find_row(model, "settings-kit") && !find_row(model, "settings-kit-reinstall"), "reinstall: one row, never both");

    // An update on its way brings the kit: the row waits for it, and so does Try again of a failed reinstall.
    update.kit_phase = "idle";
    update.phase = "staged";
    update.available = "0.7.0";
    model.UpdateSelfUpdate(update);
    while (!model.state().navigation.modals.empty()) model.action("circle");  // its own "is ready" question
    row = find_row(model, "settings-kit-reinstall");
    check(row && !row->enabled, "reinstall: the row waits while an update brings the kit");
    model.action("focus:settings-kit-reinstall");
    model.action("cross");
    check(model.TakeSelfUpdateRequests().empty(), "reinstall: not while an update brings the kit");
    update.kit_reinstall = true;
    update.kit_phase = "failed";
    model.UpdateSelfUpdate(update);
    while (!model.state().navigation.modals.empty()) model.action("circle");
    check(find_row(model, "settings-kit") && !find_row(model, "settings-kit")->enabled &&
              model.action("focus:settings-kit") && (model.action("cross"), model.TakeSelfUpdateRequests().empty()),
          "reinstall: Try again waits for the update too");

    // The kit is on offer but the player skipped the Playden update that would bring it: the offer row is hidden
    // (the update brings it), so the reinstall row stands in.
    update.kit_reinstall = false;
    update.kit_phase = "available";
    update.phase = "available";
    update.quiet = true;
    model.UpdateSelfUpdate(update);
    while (!model.state().navigation.modals.empty()) model.action("circle");
    check(!find_row(model, "settings-kit") && find_row(model, "settings-kit-reinstall") &&
              find_row(model, "settings-kit-reinstall")->enabled,
          "reinstall: one row is always there");
}

// The kit-only install: offered before sign-in, downloaded while the player signs in, and listed on
// the Queue and in Settings until it is in place.
void live_kit_install(const std::filesystem::path& base) {
    using namespace playden::homebrew;
    std::filesystem::create_directories(base);
    auto model = make_live(base);
    check(model.state().navigation.route == Route::Startup, "kit: a first start shows Connect Steam");
    LiveSelfUpdate update;
    update.current = "0.6.0";
    update.kit_phase = "checking";
    model.UpdateSelfUpdate(update);
    check(model.state().navigation.modals.empty(), "kit: nothing is offered while it is looked for");
    update.kit_phase = "available";
    update.kit_download_bytes = 300000000;
    model.UpdateSelfUpdate(update);
    check(!model.state().navigation.modals.empty() &&
              model.state().navigation.modals.back().title == "Download the runtime kit?" &&
              model.state().navigation.modals.back().body.find("sign in") != std::string::npos,
          "kit: offered before sign-in, with the download size");
    check(model.action("cross") && model.state().navigation.modals.empty() &&
              model.TakeSelfUpdateRequests() == std::vector<std::string>{"kit-install"},
          "kit: Download asks for the kit");

    update.kit_phase = "downloading";
    update.kit_done = 100;
    update.kit_total = 400;
    model.UpdateSelfUpdate(update);
    // Cancelled: the kit is available again, but not offered again until the next check.
    update.kit_phase = "available";
    model.UpdateSelfUpdate(update);
    check(model.state().navigation.modals.empty(), "kit: a cancelled download isn't offered again");
    update.kit_phase = "downloading";
    model.UpdateSelfUpdate(update);
    const auto job = std::find_if(model.state().jobs.begin(), model.state().jobs.end(),
                                  [](const Job& item) { return item.id == "kit-install"; });
    check(job != model.state().jobs.end() && job->title == "Runtime kit" && job->completed_bytes == 100 &&
              job->stage_text == "Downloading the runtime kit",
          "kit: the download shows on the Queue");

    // Signed in while it downloads: Settings shows the progress.
    model.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    check(model.UpdateLibrary({{}, false, {}, false, true, 100}), "kit: library delivered");
    for (int i = 0; i < 6 && model.state().navigation.route != Route::Settings; ++i) model.action("r1");
    check(find_row(model, "settings-kit") && find_row(model, "settings-kit")->value == "25%",
          "kit: Settings shows the progress");

    update.kit_phase = "installed";
    model.UpdateSelfUpdate(update);
    check(std::none_of(model.state().jobs.begin(), model.state().jobs.end(),
                       [](const Job& item) { return item.id == "kit-install"; }) &&
              !find_row(model, "settings-kit") &&
              std::any_of(model.state().notices.begin(), model.state().notices.end(),
                          [](const Notice& notice) { return notice.id == "kit-installed"; }),
          "kit: once in place, the job and row go and a notice says so");

    // Another kit is installed: the offer says it replaces it; a failed download says why.
    auto other = make_live(base / "other");
    LiveSelfUpdate replace;
    replace.current = "0.6.0";
    replace.kit_phase = "available";
    replace.kit_replaces = true;
    other.UpdateSelfUpdate(replace);
    check(!other.state().navigation.modals.empty() &&
              other.state().navigation.modals.back().title == "Replace the runtime kit?",
          "kit: replacing another kit is said");
    other.action("circle");
    replace.kit_phase = "downloading";
    other.UpdateSelfUpdate(replace);
    replace.kit_phase = "failed";
    replace.kit_error = "The runtime kit download failed.";
    other.UpdateSelfUpdate(replace);
    // Like every alert, it waits for sign-in.
    other.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    check(other.UpdateLibrary({{}, false, {}, false, true, 100}), "kit: library delivered");
    other.action("r1");  // a queued alert shows after the next press
    check(!other.state().navigation.modals.empty() &&
              other.state().navigation.modals.back().title == "Runtime kit download stopped",
          "kit: a failed download says why");

    // An update on offer brings the kit itself: the kit isn't offered on top of it.
    auto both = make_live(base / "both");
    LiveSelfUpdate newer;
    newer.current = "0.6.0";
    newer.phase = "available";
    newer.available = "0.7.0";
    newer.kit_phase = "available";
    both.UpdateSelfUpdate(newer);
    check(both.state().navigation.modals.empty(), "kit: no kit offer while a newer Playden is on offer");
}

// The publisher packs download (publisher-pack-download): never offered, shown on the Queue while it runs, and in
// Settings › Publishers with its state; a failure says why there, with no alert, and Try again asks for it again.
void live_publisher_pack(const std::filesystem::path& base) {
    using namespace playden::homebrew;
    std::filesystem::create_directories(base);
    auto model = make_live(base);
    model.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    check(model.UpdateLibrary({{}, false, {}, false, true, 100}), "pack: library delivered");
    // Feature off: the phase stays idle, nothing shows.
    LiveSelfUpdate update;
    update.current = "0.12.0";
    model.UpdateSelfUpdate(update);
    check(!find_row(model, "settings-publisher-pack"), "pack: no row while the feature is off");

    update.pack_phase = "downloading";
    update.pack_name = "Rockstar Games pack";
    update.pack_done = 600000;
    update.pack_total = 2400000;
    model.UpdateSelfUpdate(update);
    check(model.state().navigation.modals.empty(), "pack: never offered");
    const auto job = std::find_if(model.state().jobs.begin(), model.state().jobs.end(),
                                  [](const Job& item) { return item.id == "publisher-pack"; });
    check(job != model.state().jobs.end() && job->title == "Rockstar Games pack" && job->completed_bytes == 600000 &&
              job->total_bytes == 2400000 && job->stage_text == "Downloading the Rockstar Games pack" &&
              job->state == JobState::Downloading && job->queue_order == -1,
          "pack: the download shows on the Queue, first");
    const auto to = [&](Route route) {
        for (int i = 0; i < 8 && model.state().navigation.route != route; ++i) model.action("r1");
        check(model.state().navigation.route == route, "pack: the page opens");
    };
    to(Route::Settings);
    const auto* row = find_row(model, "settings-publisher-pack");
    check(row && row->title == "Publisher packs" && row->value == "25%" &&
              row->subtitle == "Downloading the Rockstar Games pack from builds.playden.club",
          "pack: Settings shows the progress");
    update.pack_phase = "installing";
    model.UpdateSelfUpdate(update);
    check(std::any_of(model.state().jobs.begin(), model.state().jobs.end(),
                      [](const Job& item) { return item.id == "publisher-pack" && item.stage_text ==
                                                   "Installing the Rockstar Games pack"; }),
          "pack: installing shows on the Queue");

    // Failed: no alert; Settings says why and tries again.
    update.pack_phase = "failed";
    update.pack_error = "Playden could not download the Rockstar Games pack. Check the network and try again.";
    model.UpdateSelfUpdate(update);
    model.action("r1");
    check(model.state().navigation.modals.empty(), "pack: a failure raises no alert");
    check(std::none_of(model.state().jobs.begin(), model.state().jobs.end(),
                       [](const Job& item) { return item.id == "publisher-pack"; }),
          "pack: a failed download leaves the Queue");
    model.TakeSelfUpdateRequests();
    to(Route::Settings);
    activate(model, "settings-publisher-pack");
    row = find_row(model, "settings-publisher-pack");
    check(row && row->value == "Try again" && row->subtitle == update.pack_error, "pack: Settings says why it stopped");
    check(model.TakeSelfUpdateRequests() == std::vector<std::string>{"pack-check"}, "pack: Try again asks for it again");

    // Installed: a notice, the job gone, the row ready.
    update.pack_phase = "downloading";
    model.UpdateSelfUpdate(update);
    update.pack_phase = "installed";
    update.pack_done = update.pack_total;
    model.UpdateSelfUpdate(update);
    check(std::any_of(model.state().notices.begin(), model.state().notices.end(),
                      [](const Notice& notice) {
                          return notice.id == "publisher-pack-installed" && notice.message == "Rockstar Games pack installed";
                      }),
          "pack: a notice says it is installed");
    // The next publisher's pack, installed right after: its own notice.
    update.pack_name = "Ubisoft Connect pack";
    model.UpdateSelfUpdate(update);
    check(std::any_of(model.state().notices.begin(), model.state().notices.end(),
                      [](const Notice& notice) { return notice.message == "Ubisoft Connect pack installed"; }),
          "pack: the next pack has its own notice");
    to(Route::Settings);
    row = find_row(model, "settings-publisher-pack");
    check(row && row->value == "Ready" && row->subtitle.rfind("Version ", 0) == 0 && !row->enabled,
          "pack: Settings shows it ready, with its version");
    update.pack_phase = "not-needed";
    model.UpdateSelfUpdate(update);
    row = find_row(model, "settings-publisher-pack");
    check(row && row->value == "Ready", "pack: already in place reads Ready");

    // In place, but the runtime can't use it: Settings says what the runtime says, not Ready.
    LivePublishers publishers;
    LivePublisher rockstar;
    rockstar.slug = "rockstar";
    rockstar.name = "Rockstar Games";
    rockstar.pack_checked = true;
    rockstar.pack_message = "The publisher pack could not be unpacked: cannot create the publisher cache";
    publishers.publishers.push_back(rockstar);
    model.SetPublishers(publishers);
    to(Route::Settings);
    row = find_row(model, "settings-publisher-pack");
    check(row && row->value == "Not ready" && row->subtitle == rockstar.pack_message,
          "pack: a pack the runtime can't use isn't Ready");
    rockstar.pack_ready = true;
    rockstar.pack_message.clear();
    publishers.publishers = {rockstar};
    model.SetPublishers(publishers);

    // While installing, the job's actions offer no cancel.
    update.pack_phase = "installing";
    model.UpdateSelfUpdate(update);
    to(Route::Downloads);
    check(model.action("focus:job-publisher-pack") && model.action("cross"), "pack: the installing job opens its actions");
    check(!model.state().navigation.modals.empty() && model.state().navigation.modals.back().action_keys ==
              std::vector<std::string>{"cancel"},
          "pack: installing can't be cancelled");
    model.action("circle");

    // The Queue job's actions: Cancel download asks the service to stop.
    update.pack_phase = "downloading";
    model.UpdateSelfUpdate(update);
    model.TakeSelfUpdateRequests();
    to(Route::Downloads);
    check(model.action("focus:job-publisher-pack") && model.action("cross"), "pack: the job opens its actions");
    check(!model.state().navigation.modals.empty() && model.state().navigation.modals.back().title == "Ubisoft Connect pack",
          "pack: the job's actions");
    check(model.action("cross") && model.TakeSelfUpdateRequests() == std::vector<std::string>{"pack-cancel"},
          "pack: Cancel download asks to stop");
}

// nightly-updates: the Updates picker replaces the Beta updates switch; each choice is saved and checks again.
void live_update_track(const std::filesystem::path& base) {
    using namespace playden::homebrew;
    std::filesystem::create_directories(base);
    auto model = make_live(base);
    model.SetNightlyUpdatesEnabled(true);
    model.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    check(model.UpdateLibrary({{}, false, {}, false, true, 100}), "track: library delivered");
    LiveSelfUpdate update;
    update.current = "0.12.0-nightly.20261122.1";
    model.UpdateSelfUpdate(update);
    for (int i = 0; i < 6 && model.state().navigation.route != Route::Settings; ++i) model.action("r1");
    check(settings_page_with(model, "settings-update-track"), "track: the Updates row shows");
    check(!find_row(model, "settings-beta-updates"), "track: no Beta updates switch beside it");
    check(find_row(model, "settings-update-track")->value == "Stable", "track: Stable by default");
    check(find_row(model, "settings-nightly-wait") &&
              find_row(model, "settings-nightly-wait")->subtitle == "Playden moves to the next stable version when it is out.",
          "track: a nightly on Stable waits for the next stable version");
    activate(model, "settings-update-track");
    check(!model.state().navigation.modals.empty() && model.state().navigation.modals.back().id == "update-track" &&
              model.state().navigation.modals.back().action_keys ==
                  std::vector<std::string>{"update-track-stable", "update-track-beta", "update-track-nightly", "cancel"},
          "track: the picker lists Stable, Beta and Nightly");
    const auto* nightly = find_row(model, "update-track-nightly");
    check(nightly && nightly->kind == RowKind::Choice && nightly->title == "Nightly" &&
              nightly->subtitle.find("builds.playden.club") != std::string::npos && !nightly->selected &&
              find_row(model, "update-track-stable")->selected,
          "track: each choice says what it offers, the one in use ticked");
    check(model.action("focus:update-track-nightly") && model.action("cross") && model.state().navigation.modals.empty(),
          "track: choosing Nightly closes the picker");
    check(model.TakeSelfUpdateRequests() == std::vector<std::string>{"track-nightly"}, "track: Nightly switches and checks");
    auto saved = model.ExportPreferences();
    check(saved.beta_updates && saved.nightly_updates, "track: Nightly exported for persistence");
    check(find_row(model, "settings-update-track")->value == "Nightly" && !find_row(model, "settings-nightly-wait"),
          "track: the row shows Nightly");
    activate(model, "settings-update-track");
    check(model.action("focus:update-track-beta") && model.action("cross") &&
              model.TakeSelfUpdateRequests() == std::vector<std::string>{"track-beta"},
          "track: Beta switches and checks");
    saved = model.ExportPreferences();
    check(saved.beta_updates && !saved.nightly_updates, "track: Beta exported as today's beta opt-in");
    check(find_row(model, "settings-nightly-wait") &&
              find_row(model, "settings-nightly-wait")->subtitle == "Playden moves to the next beta or stable version when it is out.",
          "track: a nightly moved to Beta waits for a newer beta");
    // The same choice again still checks.
    activate(model, "settings-update-track");
    check(model.action("focus:update-track-beta") && model.action("cross") &&
              model.TakeSelfUpdateRequests() == std::vector<std::string>{"track-beta"},
          "track: picking the track in use checks again");
    // The feature going away closes an open picker, and the switch comes back.
    activate(model, "settings-update-track");
    model.SetNightlyUpdatesEnabled(false);
    check(model.state().navigation.modals.empty() && find_row(model, "settings-beta-updates") &&
              find_row(model, "settings-beta-updates")->selected && !find_row(model, "settings-update-track"),
          "track: without the feature the picker closes and Beta updates shows on");

    // Without the feature a saved Nightly shows as Beta updates on, and is kept until the switch changes.
    auto plain = make_live(base / "plain");
    playden::PreferencesLoadResult loaded;
    loaded.preferences.beta_updates = true;
    loaded.preferences.nightly_updates = true;
    check(plain.ApplyPreferences(plain.BeginPreferencesLoad(), loaded), "track: saved Nightly loads");
    plain.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    check(plain.UpdateLibrary({{}, false, {}, false, true, 100}), "track: plain library delivered");
    for (int i = 0; i < 6 && plain.state().navigation.route != Route::Settings; ++i) plain.action("r1");
    check(settings_page_with(plain, "settings-beta-updates") && find_row(plain, "settings-beta-updates")->selected &&
              !find_row(plain, "settings-update-track"),
          "track: without nightly-updates a saved Nightly shows Beta updates on");
    check(plain.ExportPreferences().nightly_updates, "track: the saved Nightly is kept for when the feature is back");
    activate(plain, "settings-beta-updates");
    check(plain.TakeSelfUpdateRequests() == std::vector<std::string>{"betas-off"} &&
              !plain.ExportPreferences().beta_updates && !plain.ExportPreferences().nightly_updates,
          "track: turning Beta updates off leaves Stable");
}

// Playden's own update: the prompts, the Downloads job, the Settings row and the requests.
void live_self_update(const std::filesystem::path& base) {
    using namespace playden::homebrew;
    std::filesystem::create_directories(base);
    auto model = make_live(base);
    model.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    check(model.UpdateLibrary({{}, false, {}, false, true, 100}), "update: library delivered");
    for (int i = 0; i < 6 && model.state().navigation.route != Route::Settings; ++i) model.action("r1");
    check(model.state().navigation.route == Route::Settings, "update: settings open");
    check(find_row(model, "settings-beta-updates") && !find_row(model, "settings-beta-updates")->selected,
          "beta updates default off");
    activate(model, "settings-beta-updates");
    check(find_row(model, "settings-beta-updates")->selected, "beta updates turn on");
    check(model.ExportPreferences().beta_updates, "beta opt-in exported for persistence");
    check(model.TakeSelfUpdateRequests() == std::vector<std::string>{"betas-on"}, "enabling betas switches the track");
    activate(model, "settings-beta-updates");
    check(model.TakeSelfUpdateRequests() == std::vector<std::string>{"betas-off"}, "disabling betas switches back");
    LiveSelfUpdate update;
    update.current = "0.7.1-beta.1";
    model.UpdateSelfUpdate(update);
    check(find_row(model, "settings-beta-wait") &&
          find_row(model, "settings-beta-wait")->subtitle ==
              "Playden moves to the next stable version when it is out.",
          "opting out on a beta explains waiting for stable");
    // Settings › System › About names a nightly as such, with its build number and commit.
    update.current = "0.8.0-nightly.20261027.2";
    update.commit = "d94c0b384d";
    model.UpdateSelfUpdate(update);
    activate(model, "settings-about");
    check(find_row(model, "about-version") && find_row(model, "about-version")->value == "Playden 0.8.0 (Nightly)",
          "about: a nightly's version");
    check(find_row(model, "about-build") && find_row(model, "about-build")->value == "20261027.2 · d94c0b384d",
          "about: a nightly's build and commit");
    update.current = "0.7.1-beta.1";
    model.UpdateSelfUpdate(update);
    check(find_row(model, "about-version")->value == "Playden 0.7.1-beta.1 (Beta)" &&
              find_row(model, "about-build")->value == "d94c0b384d",
          "about: a beta's version and commit");
    model.action("circle");
    update.commit.clear();
    update.current = "0.2.0";
    model.UpdateSelfUpdate(update);
    check(find_row(model, "settings-update") && find_row(model, "settings-update")->value == "Check now",
          "update: Settings offers a check");
    activate(model, "settings-update");
    check(model.TakeSelfUpdateRequests() == std::vector<std::string>{"check"}, "update: the row asks for a check");

    update.phase = "checking";
    update.user_check = true;
    model.UpdateSelfUpdate(update);
    update.phase = "up-to-date";
    update.available = "0.2.0";
    model.UpdateSelfUpdate(update);
    check(std::any_of(model.state().notices.begin(), model.state().notices.end(),
                      [](const Notice& notice) { return notice.id == "self-update-check"; }),
          "update: a check from Settings says Playden is up to date");

    // A newer release: one prompt, with the download size.
    update.phase = "available";
    update.available = "0.3.0";
    update.download_bytes = 500000000;
    update.kit_needed = true;
    update.notes = "New things.";
    model.UpdateSelfUpdate(update);
    check(!model.state().navigation.modals.empty() &&
              model.state().navigation.modals.back().title == "Playden 0.3.0 is available" &&
              model.state().navigation.modals.back().body.find("runtime kit") != std::string::npos,
          "update: a newer release is offered");
    check(model.action("cross") && model.state().navigation.modals.empty() &&
              model.TakeSelfUpdateRequests() == std::vector<std::string>{"install"},
          "update: Download and install asks for the install");
    model.UpdateSelfUpdate(update);
    check(model.state().navigation.modals.empty(), "update: the same release is offered once");

    // Downloading and unpacking show on Downloads.
    update.phase = "downloading";
    update.part = "kit";
    update.done = 100;
    update.total = 400;
    model.UpdateSelfUpdate(update);
    const auto job = std::find_if(model.state().jobs.begin(), model.state().jobs.end(),
                                  [](const Job& item) { return item.id == "playden-update"; });
    check(job != model.state().jobs.end() && job->title == "Playden 0.3.0" &&
              job->stage_text == "Downloading the runtime kit" && job->completed_bytes == 100,
          "update: the download shows on Downloads");
    check(find_row(model, "settings-update")->value == "25%", "update: Settings shows the progress");
    model.UpdateInstalls({}, {});
    check(std::any_of(model.state().jobs.begin(), model.state().jobs.end(),
                      [](const Job& item) { return item.id == "playden-update"; }),
          "update: game downloads refreshing keep the update job");
    update.phase = "unpacking";
    update.part = "app";
    model.UpdateSelfUpdate(update);
    check(model.state().jobs.back().stage_text == "Unpacking Playden", "update: unpacking shows too");

    // Staged: the restart prompt; Restart asks to apply at quit and quits.
    update.phase = "staged";
    model.UpdateSelfUpdate(update);
    check(!model.state().navigation.modals.empty() &&
              model.state().navigation.modals.back().title == "Playden 0.3.0 is ready",
          "update: a staged update asks for a restart");
    check(model.action("cross") && model.state().quit_requested &&
              model.TakeSelfUpdateRequests() == std::vector<std::string>{"restart"},
          "update: Restart Playden applies the update at quit");

    // Go back: offered when a previous version is kept, confirmed, then Playden quits for it.
    auto going_back = make_live(base);
    going_back.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    check(going_back.UpdateLibrary({{}, false, {}, false, true, 100}), "update: library delivered");
    for (int i = 0; i < 6 && going_back.state().navigation.route != Route::Settings; ++i) going_back.action("r1");
    LiveSelfUpdate kept;
    kept.current = "0.3.0";
    kept.previous = "0.2.0";
    going_back.UpdateSelfUpdate(kept);
    check(find_row(going_back, "settings-update-back") &&
              find_row(going_back, "settings-update-back")->title == "Go back to Playden 0.2.0…",
          "update: Settings offers going back");
    activate(going_back, "settings-update-back");
    check(!going_back.state().navigation.modals.empty() &&
              going_back.state().navigation.modals.back().title == "Go back to Playden 0.2.0?" &&
              going_back.state().navigation.modals.back().focused_action == 1,
          "update: going back asks first, with Cancel focused");
    check(going_back.action("left") && going_back.action("cross") && going_back.state().quit_requested &&
              going_back.TakeSelfUpdateRequests() == std::vector<std::string>{"rollback"},
          "update: Go back puts the previous version back at quit");

    // A version the player went back from is listed in Settings but not offered in a dialog.
    auto declined = make_live(base);
    declined.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    check(declined.UpdateLibrary({{}, false, {}, false, true, 100}), "update: library delivered");
    LiveSelfUpdate quiet;
    quiet.current = "0.2.0";
    quiet.phase = "available";
    quiet.available = "0.2.1";
    quiet.quiet = true;
    declined.UpdateSelfUpdate(quiet);
    check(declined.state().navigation.modals.empty(), "update: no dialog for a version gone back from");

    // Skip this version (#1085): the offer stops, Settings keeps it, a newer version is offered again.
    auto skipping = make_live(base);
    skipping.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    check(skipping.UpdateLibrary({{}, false, {}, false, true, 100}), "update: library delivered");
    LiveSelfUpdate offer;
    offer.current = "0.2.0";
    offer.phase = "available";
    offer.available = "0.3.0";
    offer.download_bytes = 500000000;
    skipping.UpdateSelfUpdate(offer);
    check(!skipping.state().navigation.modals.empty() &&
              skipping.state().navigation.modals.back().action_keys ==
                  std::vector<std::string>{"self-update-install", "ready-later", "self-update-skip"} &&
              skipping.state().navigation.modals.back().focused_action == 0,
          "update: the offer can skip its version, with Download and install focused");
    check(skipping.action("right") && skipping.action("right") && skipping.action("cross") &&
              skipping.state().navigation.modals.empty() &&
              skipping.TakeSelfUpdateRequests() == std::vector<std::string>{"skip 0.3.0"},
          "update: Skip this version asks the service to skip it");
    offer.quiet = true;  // the service saved it
    skipping.UpdateSelfUpdate(offer);
    check(skipping.state().navigation.modals.empty() &&
              std::any_of(skipping.state().notices.begin(), skipping.state().notices.end(),
                          [](const Notice& notice) {
                              return notice.id == "self-update-skipped" && notice.message == "Playden 0.3.0 skipped";
                          }),
          "update: the skip is confirmed in a notice, without a dialog");
    for (int i = 0; i < 6 && skipping.state().navigation.route != Route::Settings; ++i) skipping.action("r1");
    check(find_row(skipping, "settings-update") && find_row(skipping, "settings-update")->value == "0.3.0 available",
          "update: Settings still lists the skipped version");
    activate(skipping, "settings-update");
    check(!skipping.state().navigation.modals.empty() &&
              skipping.state().navigation.modals.back().title == "Playden 0.3.0 is available" &&
              skipping.state().navigation.modals.back().action_keys ==
                  std::vector<std::string>{"self-update-install", "ready-later"},
          "update: Settings opens the skipped version's offer, without the skip");
    check(skipping.action("cross") && skipping.TakeSelfUpdateRequests() == std::vector<std::string>{"install"},
          "update: a skipped version still installs from Settings");
    // A check finds a newer version while the dialog shows an older one: Skip names the one shown.
    auto racing = make_live(base);
    racing.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    check(racing.UpdateLibrary({{}, false, {}, false, true, 100}), "update: library delivered");
    LiveSelfUpdate shown = offer;
    shown.quiet = false;
    racing.UpdateSelfUpdate(shown);
    LiveSelfUpdate found = shown;
    found.available = "0.3.1";
    racing.UpdateSelfUpdate(found);
    check(!racing.state().navigation.modals.empty() &&
              racing.state().navigation.modals.back().title == "Playden 0.3.0 is available" &&
              racing.action("focus:self-update-skip") && racing.action("cross") &&
              racing.TakeSelfUpdateRequests() == std::vector<std::string>{"skip 0.3.0"},
          "update: Skip this version names the version its dialog showed");
    // A start after the skip: the saved version is found quietly, so no dialog.
    auto restarted = make_live(base);
    restarted.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    check(restarted.UpdateLibrary({{}, false, {}, false, true, 100}), "update: library delivered");
    restarted.UpdateSelfUpdate(offer);
    check(restarted.state().navigation.modals.empty() && restarted.state().notices.empty(),
          "update: a skipped version stays quiet after a restart");
    LiveSelfUpdate newer = offer;
    newer.available = "0.4.0";
    newer.quiet = false;
    restarted.UpdateSelfUpdate(newer);
    check(!restarted.state().navigation.modals.empty() &&
              restarted.state().navigation.modals.back().title == "Playden 0.4.0 is available",
          "update: a newer version is offered again");

    // After an update: "What's new" with the notes and the release page as a QR link, once; the notes
    // stay in Settings › Release notes.
    auto updated = make_live(base);
    updated.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    check(updated.UpdateLibrary({{}, false, {}, false, true, 100}), "update: library delivered");
    for (int i = 0; i < 6 && updated.state().navigation.route != Route::Settings; ++i) updated.action("r1");
    LiveSelfUpdate fresh;
    fresh.current = "0.3.0";
    fresh.current_notes = "Faster downloads.";
    fresh.current_notes_url = "https://github.com/o/r/releases/tag/v0.3.0";
    fresh.finished_message = "Playden was updated to 0.3.0.";
    fresh.whats_new = true;
    updated.UpdateSelfUpdate(fresh);
    check(!updated.state().navigation.modals.empty() &&
              updated.state().navigation.modals.back().title == "What's new in Playden 0.3.0" &&
              updated.state().navigation.modals.back().body.find("Faster downloads.") != std::string::npos &&
              updated.state().navigation.modals.back().link == fresh.current_notes_url,
          "update: what's new opens with the notes and the release page");
    check(updated.TakeSelfUpdateRequests() == std::vector<std::string>{"acknowledge"}, "update: what's new is acknowledged");
    check(updated.action("cross") && updated.state().navigation.modals.empty(), "update: OK closes what's new");
    fresh.finished_message.clear();
    fresh.whats_new = false;
    updated.UpdateSelfUpdate(fresh);
    check(updated.state().navigation.modals.empty(), "update: what's new shows once");
    check(find_row(updated, "settings-release-notes") != nullptr, "update: Settings lists the release notes");
    activate(updated, "settings-release-notes");
    check(!updated.state().navigation.modals.empty() &&
              updated.state().navigation.modals.back().title == "Playden 0.3.0 release notes" &&
              updated.state().navigation.modals.back().link == fresh.current_notes_url,
          "update: the release notes open from Settings");

    // The library arriving after the dialog opened (the cached list, then each store's) leaves it open.
    {
        auto late = make_live(base);
        late.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
        check(late.UpdateLibrary({{}, false, {}, false, true, 100}), "update: empty library delivered");
        LiveSelfUpdate waiting;
        waiting.current = "0.3.0";
        waiting.finished_message = "Playden was updated to 0.3.0.";
        waiting.whats_new = true;
        late.UpdateSelfUpdate(waiting);
        check(!late.state().navigation.modals.empty() &&
                  late.state().navigation.modals.back().title == "What's new in Playden 0.3.0",
              "update: what's new opens before the games arrive");
        playden::GameSummary game;
        game.id = SteamId(220);
        game.title = "Half-Life 2";
        check(late.UpdateLibrary({{game}, false, {}, false, true, 100}), "update: games delivered");
        check(!late.state().navigation.modals.empty() &&
                  late.state().navigation.modals.back().title == "What's new in Playden 0.3.0",
              "update: the games arriving leave what's new open");
    }

    // The offer keeps its focus on Download when the selected game leaves the list under it.
    {
        auto offered = make_live(base);
        offered.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
        std::vector<playden::GameSummary> games;
        for (int i = 0; i < 4; ++i) {
            playden::GameSummary game;
            game.id = SteamId(220 + i);
            game.title = "Game " + std::to_string(i);
            games.push_back(game);
        }
        check(offered.UpdateLibrary({games, false, {}, false, true, 100}), "update: four games delivered");
        for (int i = 0; i < 3; ++i) offered.action("right");
        LiveSelfUpdate available;
        available.current = "0.2.0";
        available.phase = "available";
        available.available = "0.3.0";
        offered.UpdateSelfUpdate(available);
        check(!offered.state().navigation.modals.empty() &&
                  offered.state().navigation.modals.back().title == "Playden 0.3.0 is available",
              "update: the offer opens over the library");
        games.pop_back();
        games.erase(games.begin() + 2);
        check(offered.UpdateLibrary({games, false, {}, false, true, 100}), "update: the selected game leaves");
        check(offered.action("cross") && offered.TakeSelfUpdateRequests() == std::vector<std::string>{"install"},
              "update: Download and install still has the focus");
    }

    // A failed install says why; the previous run's result shows once.
    auto failing = make_live(base);
    failing.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    check(failing.UpdateLibrary({{}, false, {}, false, true, 100}), "update: library delivered");
    for (int i = 0; i < 6 && failing.state().navigation.route != Route::Settings; ++i) failing.action("r1");
    LiveSelfUpdate step;
    step.current = "0.2.0";
    step.phase = "downloading";
    failing.UpdateSelfUpdate(step);
    step.phase = "failed";
    step.error = "The runtime kit download failed.";
    failing.UpdateSelfUpdate(step);
    check(!failing.state().navigation.modals.empty() &&
              failing.state().navigation.modals.back().title == "Playden update stopped" &&
              failing.state().navigation.modals.back().body == "The runtime kit download failed.",
          "update: a failed install is reported");
    check(failing.action("cross") && failing.state().navigation.modals.empty(), "update: OK closes the report");
    step.phase = "idle";
    step.finished_message = "Playden was updated to 0.3.0.";
    failing.UpdateSelfUpdate(step);
    check(failing.TakeSelfUpdateRequests() == std::vector<std::string>{"acknowledge"} &&
              std::any_of(failing.state().notices.begin(), failing.state().notices.end(),
                          [](const Notice& notice) { return notice.id == "self-update-finished"; }),
          "update: the finished update is announced once");
}

// Without the root grant only "Root access is missing" shows; its one action quits to Home.
// A start with a saved account or imported games: while Steam restores and the other stores' libraries
// have not answered, Startup is a loading state, not the welcome. Only a player with nothing gets the welcome.
void live_startup_waits_before_the_welcome() {
    using playden::homebrew::LibraryUpdate;
    const auto row_of = [](const Simulation& model, const std::string& key) {
        const auto& rows = model.view().rows;
        return std::find_if(rows.begin(), rows.end(), [&](const auto& row) { return row.key == key; }) != rows.end();
    };
    const auto loading = [&](const Simulation& model) {
        return model.state().navigation.route == Route::Startup && row_of(model, "startup-loading") &&
               model.view().title.empty() && model.view().subtitle.empty() && !row_of(model, "startup-connect") &&
               !row_of(model, "startup-import") && !row_of(model, "startup-skip");
    };
    const auto welcome = [&](const Simulation& model) {
        const auto& view = model.view();
        return model.state().navigation.route == Route::Startup && view.title == "Welcome to Playden" &&
               !row_of(model, "startup-loading") && view.focused_row >= 0 &&
               view.rows[static_cast<std::size_t>(view.focused_row)].key == "startup-connect";
    };
    const auto local_loading = [] { LibraryUpdate update{{}, true}; update.source = playden::Store::kLocal; return update; };
    const auto local_answer = [](std::vector<playden::GameSummary> games) {
        LibraryUpdate update{std::move(games), false, {}, false, true, 100};
        update.source = playden::Store::kLocal;
        return update;
    };

    // As the controller starts: Steam restores, the imported games' library loads.
    {
        Simulation model({}, {}, ModelMode::Live);
        model.UpdateAccount({AuthState::Restoring, {}, {}, {}, {}, true});
        check(model.UpdateLibrary(local_loading()), "startup: the local library starts loading");
        check(loading(model), "startup: no welcome while Steam's saved sign-in restores");
        check(model.view().legends.empty(), "startup: the loading state offers nothing to select");
        model.UpdateAccount({AuthState::SignedIn, "76561198000000001", "Tester", {}, {}, false});
        check(model.state().navigation.route == Route::Home, "startup: a restored account opens Home");
    }
    // Steam has no saved sign-in, and the imported games answer later.
    {
        Simulation model({}, {}, ModelMode::Live);
        model.UpdateAccount({AuthState::Restoring, {}, {}, {}, {}, true});
        check(model.UpdateLibrary(local_loading()), "startup: the local library starts loading");
        model.UpdateAccount({AuthState::SignedOut, {}, {}, {}, {}, true});
        check(loading(model), "startup: no welcome while the imported games are still loading");
        playden::GameSummary game;
        game.id = playden::GameId::Local("6d1f3a52-0c55-4f3e-9b2a-5d1c7e0a9f11");
        game.title = "Night Sky";
        check(model.UpdateLibrary(local_answer({game})), "startup: the imported games arrive");
        check(model.state().navigation.route == Route::Home, "startup: imported games open Home, without the welcome");
    }
    // Nothing connected and nothing imported: the welcome, and a later refresh leaves it there.
    {
        Simulation model({}, {}, ModelMode::Live);
        model.UpdateAccount({AuthState::Restoring, {}, {}, {}, {}, true});
        check(model.UpdateLibrary(local_loading()), "startup: the local library starts loading");
        check(model.UpdateLibrary(local_answer({})), "startup: no imported games");
        check(loading(model), "startup: still loading while Steam restores");
        model.UpdateAccount({AuthState::SignedOut, {}, {}, {}, {}, true});
        check(welcome(model), "startup: a player with nothing gets the welcome, on Connect Steam");
        check(model.UpdateLibrary(local_loading()), "startup: a later refresh of the imported games");
        check(welcome(model), "startup: a refresh after the first answer keeps the welcome");
    }
    // The runtime kit offer waits for the loading to end, then shows on the welcome.
    {
        using playden::homebrew::LiveSelfUpdate;
        Simulation model({}, {}, ModelMode::Live);
        model.UpdateAccount({AuthState::Restoring, {}, {}, {}, {}, true});
        LiveSelfUpdate update;
        update.current = "0.6.0";
        update.kit_phase = "checking";
        model.UpdateSelfUpdate(update);
        update.kit_phase = "available";
        model.UpdateSelfUpdate(update);
        check(model.state().navigation.modals.empty() && loading(model), "startup: no runtime kit offer over the loading state");
        model.UpdateAccount({AuthState::SignedOut, {}, {}, {}, {}, true});
        model.UpdateSelfUpdate(update);  // the controller's next tick
        check(!model.state().navigation.modals.empty() &&
                  model.state().navigation.modals.back().title == "Download the runtime kit?",
              "startup: the runtime kit offer shows once the welcome does");
    }
    // A store whose first load fails ends the wait too.
    {
        Simulation model({}, {}, ModelMode::Live);
        model.UpdateAccount({AuthState::SignedOut, {}, {}, {}, {}, true});
        check(model.UpdateLibrary(local_loading()), "startup: the local library starts loading");
        check(loading(model), "startup: waits for the imported games without Steam");
        LibraryUpdate failed{{}, false, "Library is busy. Retry to refresh."};
        failed.source = playden::Store::kLocal;
        check(model.UpdateLibrary(failed), "startup: the local library fails");
        check(welcome(model), "startup: a failed first load gives the welcome");
    }
}

void live_root_access_missing() {
    Simulation model({}, {}, ModelMode::Live);
    const std::string error = "native data grant failed (code 2); helper stage=request status=unavailable error=2";
    model.ShowRootAccessMissing(error);
    const auto& view = model.view();
    check(model.state().navigation.route == Route::Startup && view.title == "Root access is missing",
          "root access: the screen shows its title");
    check(view.subtitle.find("Load kstuff and the autoloader, then open Playden again.") != std::string::npos,
          "root access: the body says how to fix it");
    const auto detail = std::find_if(view.rows.begin(), view.rows.end(),
                                     [](const auto& row) { return row.key == "root-detail"; });
    check(detail != view.rows.end() && detail->title == "Startup error: " + error && !detail->enabled,
          "root access: the startup error is a detail line");
    check(view.focused_row >= 0 && view.rows[static_cast<std::size_t>(view.focused_row)].key == "root-quit" &&
              view.rows[static_cast<std::size_t>(view.focused_row)].title == "Quit to Home",
          "root access: Quit to Home has focus");
    // Nothing else is reachable: no sign-in, Settings, search or tabs.
    for (const char* name : {"connect", "options", "circle", "triangle", "r1", "search", "route:settings", "down"})
        check(!model.action(name), "root access: other actions do nothing");
    check(model.TakeServiceActions().empty() && !model.state().quit_requested && !model.state().editor.active &&
              model.state().navigation.modals.empty() && model.state().navigation.route == Route::Startup,
          "root access: no service action, dialog or route change");
    check(model.action("cross") && model.state().quit_requested, "root access: Cross quits to Home");

    Simulation long_error({}, {}, ModelMode::Live);
    long_error.ShowRootAccessMissing(std::string(400, 'x'));
    const auto& rows = long_error.view().rows;
    const auto whole = std::find_if(rows.begin(), rows.end(), [](const auto& row) { return row.key == "root-detail"; });
    check(whole != rows.end() && whole->title.find(std::string(400, 'x')) != std::string::npos,
          "root access: a startup error with its diagnostics is shown whole");
    Simulation runaway_error({}, {}, ModelMode::Live);
    runaway_error.ShowRootAccessMissing(std::string(3000, 'x'));
    const auto& runaway_rows = runaway_error.view().rows;
    const auto shortened = std::find_if(runaway_rows.begin(), runaway_rows.end(), [](const auto& row) { return row.key == "root-detail"; });
    check(shortened != runaway_rows.end() && shortened->title.size() < 1100 && shortened->title.find("…") != std::string::npos,
          "root access: a runaway startup error is shortened");

    // Without the grant the FTP-made stubs fail the fallback's check too: that clause is left out.
    Simulation stubs({}, {}, ModelMode::Live);
    stubs.ShowRootAccessMissing("native data grant failed (code 13); launcher paths unavailable: existing Steam state "
                                "root is inaccessible; helper stage=target_preflight status=16 error=16");
    check(stubs.state().root_access_detail ==
              "native data grant failed (code 13); helper stage=target_preflight status=16 error=16",
          "root access: the helper diagnostic survives, the fallback path check does not");

    // The grant ran but its data failed: same screen, other words, no kstuff advice.
    Simulation granted({}, {}, ModelMode::Live);
    const std::string data_error = "managed runtime data root is inaccessible";
    granted.ShowRootAccessMissing(data_error, true);
    const auto& data_view = granted.view();
    check(data_view.title == "Playden can't start", "root access: a data failure after the grant has its own title");
    check(data_view.subtitle == "Playden has root access but can't use its data in /data/playden. "
                                "Restart Playden. Don't change permissions inside /data/playden over FTP: its private folders "
                                "must stay owner-only. If it stays, send logs/native-startup.log from Playden's app folder.",
          "root access: the body points at /data/playden");
    check(data_view.subtitle.find("kstuff") == std::string::npos, "root access: no kstuff advice after the grant");
    const auto data_detail = std::find_if(data_view.rows.begin(), data_view.rows.end(),
                                          [](const auto& row) { return row.key == "root-detail"; });
    check(data_detail != data_view.rows.end() && data_detail->title == "Startup error: " + data_error,
          "root access: the data failure keeps its detail line");
    check(data_view.focused_row >= 0 && data_view.rows[static_cast<std::size_t>(data_view.focused_row)].key == "root-quit",
          "root access: the data failure keeps Quit to Home");
    check(!granted.action("connect") && granted.action("cross") && granted.state().quit_requested,
          "root access: the data failure only quits to Home");

    // Each failed step has its own title and fix; the startup error stays as the detail line.
    struct Case { const char* error; bool granted; const char* title; const char* advice; };
    const Case cases[] = {
        {"native data grant failed (code 2); helper stage=find-helper status=unavailable error=2", false,
         "Playden's app folder is incomplete", "Copy the whole app folder"},
        {"launcher source identity is unavailable", false, "Playden's app folder is incomplete", "release zip"},
        {"launcher source is invalid: trust store is unavailable", false, "Playden's app folder is incomplete",
         "console_title_deploy.py"},
        {"native data grant failed (code 2); helper stage=open-helper status=unavailable error=2", false,
         "Playden's app folder is incomplete", "Copy the whole app folder"},
        {"native data grant failed (code 61); helper stage=connect status=unavailable error=61", false,
         "The ELF loader isn't running", "port 9021"},
        {"native data grant failed (code 50); helper stage=network status=unavailable error=50", false,
         "Playden can't start", "network did not start"},
        {"native data grant failed (code 55); helper stage=socket status=unavailable error=55", false,
         "Playden can't start", "network did not start"},
        {"native data grant failed (code 32); helper stage=stream-helper status=unavailable error=32", false,
         "Root access is missing", "Load the ELF loader again"},
        {"native data grant failed (code 60); helper stage=receive-prepare status=unavailable error=60", false,
         "Root access is missing", "firmware version"},
        {"native data grant failed (code 13); helper stage=helper-prepare status=6 error=1", false,
         "Root access is missing", "Load kstuff and the autoloader"},
        {"stable launcher source is invalid: assets root is unavailable", true, "Playden's app folder is incomplete",
         "Copy the whole app folder"},
        {"stable launcher source identity does not match", true, "Playden can't start", "restart the PS5"},
        {"launcher is not installed in /data/homebrew/FAKE77031; helper stage=done status=0 error=0", true,
         "Install Playden on console storage", "Playden runs only from /data/homebrew/FAKE77031, on the console's"},
        {"launcher is not installed in /data/homebrew/FAKE77031", false, "Install Playden on console storage",
         "set Settings > Install location to /data/homebrew, hold Uninstall"},
        {"launcher is not installed in /data/homebrew/FAKE77031", false, "Install Playden on console storage",
         "move the app folder to /data/homebrew."},
    };
    for (const auto& item : cases) {
        Simulation model_case({}, {}, ModelMode::Live);
        model_case.ShowRootAccessMissing(item.error, item.granted);
        const auto& case_view = model_case.view();
        const auto case_detail = std::find_if(case_view.rows.begin(), case_view.rows.end(),
                                              [](const auto& row) { return row.key == "root-detail"; });
        // The wrong-location screen says all there is to do; the others keep the error line for reports.
        const bool elsewhere = item.title == std::string("Install Playden on console storage");
        check(case_view.title == item.title && case_view.subtitle.find(item.advice) != std::string::npos &&
                  (elsewhere ? case_detail == case_view.rows.end()
                             : case_detail != case_view.rows.end() &&
                                   case_detail->title == std::string("Startup error: ") + item.error),
              (std::string("root access: ") + item.error + " has its own title and fix").c_str());
        check(item.granted || std::string(item.advice) != "Load kstuff and the autoloader" ||
                  case_view.subtitle.find("kstuff") != std::string::npos,
              "root access: a helper failure keeps the kstuff advice");
    }

    Simulation fixture({}, {}, ModelMode::Simulation);
    fixture.ShowRootAccessMissing(error);
    check(!fixture.state().root_access_missing, "root access: the fixture model ignores it");
}

const playden::homebrew::ViewRow* find_view_row(const Simulation& model, const std::string& key) {
    for (const auto& row : model.view().rows) if (row.key == key) return &row;
    return nullptr;
}

// An imported game's Game settings: Program, and a "Steam app ID" that takes plain decimal only,
// shows the game's own steam_appid.txt when that one wins, and clears when emptied.
// A linked game's recipe with an id over 64 bytes: the title and its record hold the alias (InstalledRecipeId); the model
// maps it back to the full id from its own records, so the applied recipe and its updates are known.
void live_linked_long_recipe_id(const std::filesystem::path& base) {
    namespace rt = playden::runtime;
    std::filesystem::create_directories(base);
    const auto id = playden::GameId::Local("6d1f3a52-0c55-4f3e-9b2a-5d1c7e0a9f11");
    const playden::GameRef long_game{"imported", std::string(48, 'a')};
    const auto long_id = rt::CommunityRecipeIdFor(long_game, std::string(32, 'z'));
    const auto rev = [](char digit) { return std::string(64, digit); };
    rt::GameSettingsRecord record;
    rt::ChooseCommunityRecipe(&record, long_id, rev('a'), long_game);
    std::string reason;
    std::filesystem::permissions(base, std::filesystem::perms::owner_all);
    const auto settings_file = base / "linked-settings.json";
    check(rt::SaveGameSettingsFile(settings_file.string(), {{id, record}}, &reason), "seed the linked choice");
    auto model = make_live(base);
    model.SetGameSettingsFile(settings_file);
    model.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {}}}, {});
    playden::GameSummary game;
    game.id = id;
    game.title = "Night Sky";
    playden::homebrew::LibraryUpdate update{{game}, false, {}, false, true, 100};
    update.source = playden::Store::kLocal;
    check(model.UpdateLibrary(update), "imported library delivered");
    model.UpdateExternalGames({{id, "usb0", true, ""}});
    playden::homebrew::CommunityCatalog catalog;
    catalog.release_tag = "r1";
    playden::homebrew::CommunityRecipeOffer offer;
    offer.id = long_id;
    offer.title = "Long";
    offer.status = "works";
    offer.revision = rev('b');  // newer than the chosen revision
    catalog.games[long_game] = {offer};
    catalog.names[long_game] = "Night Sky";
    model.UpdateCommunityCatalog(catalog);
    playden::homebrew::LiveRuntimeGame runtime;
    runtime.game_id = id;
    runtime.status = "Ready";
    runtime.ready = runtime.prepared = runtime.has_title = true;
    runtime.recipe_id = rt::InstalledRecipeId(long_id);
    check(runtime.recipe_id == "community-h-f924d923ba7c01f94c0a2b65", "the title holds the alias");
    // The title plays the chosen revision: the newer one is an update.
    runtime.recipe_version = rev('a').substr(0, 32);
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    auto applied = model.AppliedCommunityRecipe(id);
    check(applied && applied->recipe_id == long_id && applied->revision == rev('a'), "the alias maps back to the chosen recipe");
    check(model.action("details:" + playden::ToKey(id)), "imported game details");
    activate(model, "details-more");
    activate(model, "game-settings");
    check(find_view_row(model, "recipe-update") != nullptr, "the linked game's newer revision is an update");
    // The title already plays the newer revision (its record names the alias): no update, and that is the applied one.
    runtime.recipe_version = rev('b').substr(0, 32);
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    applied = model.AppliedCommunityRecipe(id);
    check(applied && applied->recipe_id == long_id && applied->revision == rev('b'), "the alias maps back through the catalog");
    while (!model.state().navigation.modals.empty()) model.action("circle");
    activate(model, "details-more");
    activate(model, "game-settings");
    check(find_view_row(model, "recipe-update") == nullptr, "the revision the title plays is not offered again");
}

void live_imported_game_steam_app_id(const std::filesystem::path& base) {
    std::filesystem::create_directories(base);
    auto model = make_live(base);
    model.SetGameSettingsFile(base / "imported-settings.json");
    model.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {}}}, {});
    const auto id = playden::GameId::Local("6d1f3a52-0c55-4f3e-9b2a-5d1c7e0a9f11");
    playden::GameSummary game;
    game.id = id;
    game.title = "Night Sky";
    playden::homebrew::LibraryUpdate update{{game}, false, {}, false, true, 100};
    update.source = playden::Store::kLocal;
    check(model.UpdateLibrary(update), "imported library delivered");
    model.UpdateExternalGames({{id, "usb0", true, ""}});
    playden::homebrew::LiveRuntimeGame runtime;
    runtime.game_id = id;
    runtime.status = "Ready";
    runtime.ready = runtime.prepared = runtime.has_title = true;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    check(model.action("details:" + playden::ToKey(id)), "imported game details");
    activate(model, "details-more");
    check(find_view_row(model, "game-settings") && find_view_row(model, "import-remove") &&
              !find_view_row(model, "uninstall") && !find_view_row(model, "manage-saves"),
          "an imported game playing in place has Game settings and Remove from library, no Saves link");
    activate(model, "game-settings");
    activate(model, "change-settings");
    const auto* row = find_view_row(model, "steam-app-id");
    check(row && row->title == "Steam app ID" && row->value == "None" &&
              row->subtitle == "Only for games that need Steam. Most run without it." && find_view_row(model, "setting-launch_option"),
          "Game settings lists Program and Steam app ID");
    activate(model, "steam-app-id");
    check(model.state().editor.active && model.state().editor.purpose == "Steam app ID" && model.state().editor.symbols,
          "Steam app ID opens the keyboard on its digits");
    model.SubmitEditorText("0440");
    const auto saved = [&] {
        const auto found = model.state().game_settings.find(id);
        return found == model.state().game_settings.end() ? 0u : found->second.steam_app_id;
    };
    check(saved() == 0 && std::any_of(model.state().notices.begin(), model.state().notices.end(),
                                      [](const auto& notice) { return notice.id == "setting-validation"; }),
          "a number that is not plain decimal is refused");
    model.SubmitEditorText("abc");
    check(saved() == 0, "letters are refused");
    model.SubmitEditorText("440");
    check(saved() == 440 && !model.state().editor.active && find_view_row(model, "steam-app-id")->value == "440" &&
              std::none_of(model.state().notices.begin(), model.state().notices.end(),
                           [](const auto& notice) { return notice.id == "setting-validation"; }),
          "a plain Steam app ID is saved");
    // The chooser's recipes come by the game's Steam app ID: one the settings gave at the last prepare follows them when
    // they change or are cleared; only the game's own steam_appid.txt overrides them.
    playden::homebrew::CommunityCatalog catalog;
    for (const std::uint32_t app : {440u, 456u, 620u}) {
        playden::homebrew::CommunityRecipeOffer offer;
        offer.id = "community-steam-" + std::to_string(app) + "-fast";
        offer.title = "Fast " + std::to_string(app);
        offer.status = "works";
        offer.revision = std::string(64, 'a');
        catalog.games[playden::GameRef::Steam(app)] = {offer};
    }
    model.UpdateCommunityCatalog(catalog);
    const auto offered = [&] {
        const auto offers = model.CommunityOffersFor(id);
        return offers.empty() ? std::string("none") : offers.front().id;
    };
    runtime.steam_app_id = 440;  // as the runtime read it from the settings when it prepared
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    check(offered() == "community-steam-440-fast", "the settings' Steam app ID picks the recipes");
    activate(model, "steam-app-id");
    model.SubmitEditorText("456");
    check(offered() == "community-steam-456-fast", "a changed Steam app ID in Game settings wins over the one cached at the last prepare");
    activate(model, "steam-app-id");
    model.SubmitEditorText("");
    check(offered() == "none", "a cleared Steam app ID leaves no Steam game");
    activate(model, "steam-app-id");
    model.SubmitEditorText("440");
    runtime.steam_app_id = 620;
    runtime.steam_app_from_game_file = true;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    check(offered() == "community-steam-620-fast", "the game's own steam_appid.txt wins over the settings");
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    row = find_view_row(model, "steam-app-id");
    check(row && row->value == "620" && row->subtitle == "From the game's steam_appid.txt",
          "the game's own steam_appid.txt shows when it wins");
    activate(model, "steam-app-id");
    model.SubmitEditorText("");
    check(saved() == 0, "an empty Steam app ID clears it");
}

// The program chosen when a game was imported goes into its Game settings only while it has none
// saved: a Program the player reset (or changed) in Game settings stays theirs at the next prepare.
void live_imported_program_seeds_once(const std::filesystem::path& base) {
    std::filesystem::create_directories(base);
    std::filesystem::permissions(base, std::filesystem::perms::owner_all);
    const auto file = base / "seed-settings.json";
    const auto fresh = playden::GameId::Local("1b4e28ba-2fa1-41d2-883f-0016d3cca427");
    const auto reset = playden::GameId::Local("6fa459ea-ee8a-4ca4-894e-db77e160355e");
    const auto chosen = playden::GameId::Local("16fd2706-8baf-433b-82eb-8c7fada847da");
    playden::runtime::GameSettingsRecord was_reset;  // Program reset to the recipe's: no override, saved
    was_reset.revision = 2;
    playden::runtime::GameSettingsRecord was_chosen;
    was_chosen.revision = 1;
    was_chosen.overrides["program"] = "Other.exe";
    std::string reason;
    check(playden::runtime::SaveGameSettingsFile(file.string(), {{reset, was_reset}, {chosen, was_chosen}}, &reason),
          "seed: settings written");
    auto model = make_live(base);
    model.SetGameSettingsFile(file);
    check(model.SeedGameProgram(fresh, "Bin/Game.exe") &&
              model.state().game_settings.at(fresh).overrides.at("program") == "Bin/Game.exe",
          "seed: a game with no saved settings gets its program");
    check(!model.SeedGameProgram(fresh, "Bin/Other.exe") &&
              model.state().game_settings.at(fresh).overrides.at("program") == "Bin/Game.exe",
          "seed: written once");
    check(!model.SeedGameProgram(reset, "Bin/Game.exe") && !model.state().game_settings.at(reset).overrides.count("program") &&
              model.state().game_settings.at(reset).revision == 2,
          "seed: a Program the player reset stays reset");
    check(!model.SeedGameProgram(chosen, "Bin/Game.exe") &&
              model.state().game_settings.at(chosen).overrides.at("program") == "Other.exe",
          "seed: a Program the player chose stays");
    std::map<playden::GameId, playden::runtime::GameSettingsRecord> loaded;
    check(playden::runtime::LoadGameSettingsFile(file.string(), &loaded, &reason) &&
              loaded.at(fresh).overrides.at("program") == "Bin/Game.exe" && !loaded.at(reset).overrides.count("program"),
          "seed: saved at once");
    // Reset goes back to the import's program, so it waits until the Local store has said which one that is.
    check(!model.can_reset_settings(chosen), "reset: not before the imported programs are known");
    model.UpdateImportedPrograms({{chosen, "Bin/Game.exe"}, {fresh, "Bin/Game.exe"}});
    check(model.can_reset_settings(chosen), "reset: a program other than the import's can be reset");
    check(!model.can_reset_settings(fresh), "reset: the import's own program is nothing to reset");
}

// Steam options only for other branches don't say which program starts the game: once the download is
// there, setting up waits for the player's choice. The sheet lists installers and tools last, and the
// choice is kept as Steam's option (steam_launch), not as a Program, and sets the game up again.
void live_setup_asks_for_a_steam_program(const std::filesystem::path& base) {
    using playden::homebrew::LiveGameSetup;
    std::filesystem::create_directories(base);
    auto model = make_live(base);
    model.SetGameSettingsFile(base / "steam-program-settings.json");
    model.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    playden::GameSummary monster;
    monster.id = SteamId(449610);
    monster.title = "Monster Boy";
    playden::GameSummary other;
    other.id = SteamId(220);
    other.title = "Half-Life 2";
    check(model.UpdateLibrary({{monster, other}, false, {}, false, true, 100}), "steam program: library delivered");
    model.UpdateInstalls({}, {{SteamId(449610), 1024, "internal", true}});
    playden::homebrew::LiveRuntimeGame runtime;
    runtime.game_id = SteamId(449610);
    runtime.status = "Not prepared";
    runtime.can_prepare = true;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    LiveGameSetup setup;
    setup.steam_choices = {{"x86/Setup.exe", true}, {"x64/Launcher64.exe", false}, {"x86/Launcher.exe", false}};

    // Elsewhere, a notification says so; the game's Play row asks.
    check(model.action("details:220"), "steam program: another page");
    model.SetGameSetups({{SteamId(449610), setup}});
    check(std::any_of(model.state().notices.begin(), model.state().notices.end(),
                      [](const auto& notice) { return notice.id.rfind("steam-programs-", 0) == 0; }) &&
              model.state().navigation.modals.empty(),
          "steam program: a notification away from the game's page");
    check(model.action("details:449610"), "steam program: its page");
    const auto play = std::find_if(model.view().rows.begin(), model.view().rows.end(),
                                   [](const auto& row) { return row.key == "details-play"; });
    check(play != model.view().rows.end() && play->title == "Choose program…" && play->enabled, "steam program: Play asks");
    activate(model, "details-play");
    check(model.view().surface == "steam-programs" && model.state().navigation.modals.back().action_keys.size() == 4,
          "steam program: every program and Cancel");
    const auto title = [&](const std::string& key) {
        for (const auto& row : model.view().rows) if (row.action == key) return row.title;
        return std::string();
    };
    check(title("steam-program-0") == "Launcher64.exe" && title("steam-program-2") == "Setup.exe",
          "steam program: installers and tools last");
    check(find_row(model, "steam-program-0")->subtitle == "x64" &&
              find_row(model, "steam-program-2")->subtitle == "x86 · Installer or tool",
          "steam program: the folder sits under the file name");
    activate(model, "steam-program-1");
    const auto& record = model.state().game_settings.at(SteamId(449610));
    check(record.steam_launch == "x86/Launcher.exe" && record.overrides.empty(),
          "steam program: kept as Steam's option, not as a Program");
    const auto prepares = model.TakeRuntimePrepareRequests();
    check(std::count(prepares.begin(), prepares.end(), SteamId(449610)) == 1, "steam program: the game is set up again");
    check(model.view().surface != "steam-programs", "steam program: the sheet closes");
    // The runtime still reports the old wait until it takes the new request: no second question.
    model.SetGameSetups({{SteamId(449610), setup}});
    check(model.view().surface != "steam-programs", "steam program: a stale wait doesn't ask again");

    // Over the game's own page, the sheet opens by itself.
    model.SetGameSetups({});
    model.SetGameSetups({{SteamId(449610), setup}});
    check(model.view().surface == "steam-programs", "steam program: the sheet opens over the game's page");
}

// Publisher accounts (Rockstar Games): the Settings row, the phone sign-in screen in each state,
// the game page's account line and Play's sign-in prompt, and Maintenance's publisher repair.
void live_publisher_accounts(const std::filesystem::path& base) {
    using namespace playden::homebrew;
    using Requests = std::vector<PublisherRequest>;
    std::filesystem::create_directories(base);
    auto model = make_live(base);
    model.SetWallClock(1'800'000'000);
    model.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    playden::GameSummary game;
    game.id = SteamId(12210);
    game.title = "Example Heist";
    check(model.UpdateLibrary({{game}, false, {}, false, true, 100}), "publisher: library delivered");
    for (int i = 0; i < 6 && model.state().navigation.route != Route::Settings; ++i) model.action("r1");
    check(model.state().navigation.route == Route::Settings, "publisher: settings open");

    LivePublishers publishers;
    publishers.publishers.push_back({"rockstar", "Rockstar Games", "Rockstar", PublisherAccountState::SignedOut, {}, 0, false});
    model.SetPublishers(publishers);
    check(!find_row(model, "settings-publisher-rockstar"), "publisher: no row while nothing needs the account");
    publishers.publishers[0].shown = true;
    model.SetPublishers(publishers);
    const auto* row = find_row(model, "settings-publisher-rockstar");
    check(row && row->title == "Rockstar Games" && row->value == "Not signed in" && row->section == "Accounts",
          "publisher: Settings › Account offers the sign-in");

    // Sign in: the screen opens at once and asks for the page.
    activate(model, "settings-publisher-rockstar");
    check(model.state().navigation.route == Route::PublisherSignIn && model.view().title == "Sign in to Rockstar Games",
          "publisher: Sign in opens the sign-in screen");
    check(model.TakePublisherRequests() == Requests{{PublisherRequestKind::SignIn, "rockstar"}},
          "publisher: the screen asks for the phone page");
    check(find_row(model, "publisher-status")->title == "Opening the sign-in page…", "publisher: starting");
    check(find_row(model, "publisher-step-1")->title == "Scan the code, or type the address in a browser" &&
              find_row(model, "publisher-step-2")->title == "Follow the steps there to sign in" &&
              find_row(model, "publisher-step-3")->title == "Playden continues here",
          "publisher: three numbered steps");
    check(model.action("r1") && model.state().navigation.route == Route::PublisherSignIn,
          "publisher: L1/R1 don't leave a sign-in that is under way");

    // The pack that has the page isn't loaded yet: the screen says what it waits for, with no steps to follow.
    publishers.sign_in = {"rockstar", PublisherSignInState::GettingPack, {}, 0, {}, "Downloading the Rockstar Games pack"};
    model.SetPublishers(publishers);
    check(find_row(model, "publisher-status")->title == "Downloading the Rockstar Games pack" &&
              find_row(model, "publisher-status")->tone == "busy" && !find_row(model, "publisher-step-1") &&
              model.view().subtitle == "Signing in needs the Rockstar Games pack. The code shows here once the pack is ready." &&
              model.state().navigation.focus_key == "publisher-cancel" && !find_row(model, "publisher-retry"),
          "publisher: waits for the pack");

    publishers.sign_in = {"rockstar", PublisherSignInState::Waiting, "http://192.168.1.20:8099/s/abc", 1'800'000'600, {}, {}};
    model.SetPublishers(publishers);
    check(find_row(model, "publisher-status")->title == "Waiting for the page to open" &&
              find_row(model, "publisher-status")->value == "Code expires in 10:00",
          "publisher: waiting, with the countdown");
    // A publisher whose page the player copies and pastes (EA): the steps say so, like GOG's.
    publishers.publishers[0].paste_signin = true;
    model.SetPublishers(publishers);
    check(find_row(model, "publisher-step-1")->title == "Scan with your phone" &&
              find_row(model, "publisher-step-2")->title == "Sign in to Rockstar" &&
              find_row(model, "publisher-step-3")->title == "Copy what Rockstar shows and paste it",
          "publisher: a paste sign-in says what to copy");
    publishers.publishers[0].paste_signin = false;
    model.SetPublishers(publishers);
    model.SetWallClock(1'800'000'061);
    check(find_row(model, "publisher-status")->value == "Code expires in 8:59", "publisher: the countdown runs");
    publishers.sign_in.state = PublisherSignInState::Connected;
    model.SetPublishers(publishers);
    check(find_row(model, "publisher-status")->title == "Page opened", "publisher: phone connected");
    publishers.sign_in.state = PublisherSignInState::Checking;
    model.SetPublishers(publishers);
    check(find_row(model, "publisher-status")->title == "Checking your Rockstar Games account", "publisher: checking");
    check(model.state().navigation.focus_key == "publisher-cancel" && !find_row(model, "publisher-retry"),
          "publisher: only Cancel while it works");

    // Refused: the reason, Try again (a new code) and Cancel.
    publishers.sign_in.state = PublisherSignInState::Refused;
    publishers.sign_in.message = "That sign-in has expired.";
    model.SetPublishers(publishers);
    check(find_row(model, "publisher-status")->title == "That sign-in has expired." &&
              find_row(model, "publisher-status")->tone == "problem" &&
              model.state().navigation.focus_key == "publisher-retry" && find_row(model, "publisher-retry")->title == "Try again",
          "publisher: a refused sign-in says why and offers Try again");
    model.action("cross");
    check(model.TakePublisherRequests() == Requests{{PublisherRequestKind::SignIn, "rockstar"}} &&
              model.state().navigation.route == Route::PublisherSignIn,
          "publisher: Try again asks for a new page");

    // Expired code: New code.
    publishers.sign_in = {"rockstar", PublisherSignInState::Expired, {}, 0, {}, {}};
    model.SetPublishers(publishers);
    check(find_row(model, "publisher-status")->title == "The code expired" &&
              find_row(model, "publisher-retry")->title == "New code" && find_row(model, "publisher-cancel"),
          "publisher: an expired code offers a new one");
    check(!find_row(model, "publisher-step-1"), "publisher: no steps without a code");

    // No network address: explained, with Cancel.
    publishers.sign_in = {"rockstar", PublisherSignInState::NoNetwork, {}, 0, {}, {}};
    model.SetPublishers(publishers);
    check(model.view().subtitle.find("Connect it to Wi-Fi or a network cable") != std::string::npos &&
              find_row(model, "publisher-cancel"),
          "publisher: no network is explained");

    // Circle cancels: back to the row, and the page closes.
    model.action("circle");
    check(model.state().navigation.route == Route::Settings &&
              model.state().navigation.focus_key == "settings-publisher-rockstar" &&
              model.TakePublisherRequests() == Requests{{PublisherRequestKind::Cancel, "rockstar"}},
          "publisher: Cancel closes the page and returns to Settings");

    // Signed in: shown for two seconds, then the screen closes by itself.
    activate(model, "settings-publisher-rockstar");
    (void)model.TakePublisherRequests();
    publishers.sign_in = {"rockstar", PublisherSignInState::SignedIn, {}, 0, "Player One", {}};
    model.SetPublishers(publishers);
    check(find_row(model, "publisher-status")->title == "Signed in as Player One" &&
              model.state().navigation.focus_key == "publisher-done",
          "publisher: the account's name is shown");
    model.SetWallClock(1'800'000'062);
    check(model.state().navigation.route == Route::PublisherSignIn, "publisher: it stays a moment");
    model.SetWallClock(1'800'000'063);
    check(model.state().navigation.route == Route::Settings &&
              model.TakePublisherRequests() == Requests{{PublisherRequestKind::Cancel, "rockstar"}},
          "publisher: a finished sign-in closes the screen");

    // The account row once signed in: Sign in again, Sign out (confirmed), Cancel.
    publishers.sign_in = {};
    publishers.publishers[0].account = PublisherAccountState::SignedIn;
    publishers.publishers[0].display = "Player One";
    publishers.publishers[0].obtained_at = 1'800'000'000;
    model.SetPublishers(publishers);
    row = find_row(model, "settings-publisher-rockstar");
    check(row->value == "Signed in as Player One" && row->subtitle == "Since 2027-01-15",
          "publisher: the row names the account and since when");
    activate(model, "settings-publisher-rockstar");
    check(!model.state().navigation.modals.empty() && model.state().navigation.modals.back().title == "Rockstar Games" &&
              find_row(model, "publisher-sign-in:rockstar")->title == "Sign in again" &&
              find_row(model, "publisher-sign-out:rockstar")->title == "Sign out…" && find_row(model, "cancel"),
          "publisher: a signed-in account offers Sign in again and Sign out");
    check(model.TakePublisherRequests().empty(), "publisher: no request until a choice");
    activate(model, "publisher-sign-out:rockstar");
    check(model.state().navigation.modals.back().title == "Sign out of Rockstar Games?", "publisher: sign out asks first");
    activate(model, "confirm-destructive");
    check(model.state().navigation.modals.empty() &&
              model.TakePublisherRequests() == Requests{{PublisherRequestKind::SignOut, "rockstar"}},
          "publisher: a confirmed sign-out goes to the runtime");

    publishers.publishers[0].account = PublisherAccountState::Expired;
    model.SetPublishers(publishers);
    check(find_row(model, "settings-publisher-rockstar")->value == "Sign-in expired", "publisher: an expired sign-in");
    activate(model, "settings-publisher-rockstar");
    check(model.state().navigation.route == Route::PublisherSignIn &&
              model.TakePublisherRequests() == Requests{{PublisherRequestKind::SignIn, "rockstar"}},
          "publisher: an expired sign-in signs in again directly");
    model.action("circle");
    (void)model.TakePublisherRequests();

    // The game page: its account line, Play's prompt, and Play once signed in.
    model.UpdateInstalls({}, {{SteamId(12210), 1024, "internal", true}});
    LiveRuntimeGame runtime;
    runtime.game_id = SteamId(12210);
    runtime.status = "Ready";
    runtime.ready = runtime.prepared = runtime.has_title = runtime.can_play = true;
    runtime.activity = TitleActivity::Stopped;
    model.UpdateRuntime(RuntimeState::Ready, {runtime});
    publishers.games[SteamId(12210)] = "rockstar";
    publishers.publishers[0].account = PublisherAccountState::SignedOut;
    model.SetPublishers(publishers);
    check(model.action("details:12210"), "publisher: open the game");
    row = find_row(model, "details-publisher");
    check(row && row->title == "Rockstar Games account" && row->value == "Sign in required",
          "publisher: the game page says an account is needed");
    model.NotifyPublisherSignInNeeded(SteamId(12210));
    check(!model.state().navigation.modals.empty() &&
              model.state().navigation.modals.back().title == "Example Heist needs a Rockstar Games account" &&
              find_row(model, "publisher-sign-in-play:rockstar")->title == "Sign in",
          "publisher: a refused Play asks to sign in");
    activate(model, "publisher-sign-in-play:rockstar");
    check(model.state().navigation.route == Route::PublisherSignIn &&
              model.TakePublisherRequests() == Requests{{PublisherRequestKind::SignIn, "rockstar"}},
          "publisher: Sign in opens the sign-in screen from the game");
    publishers.sign_in = {"rockstar", PublisherSignInState::SignedIn, {}, 0, "Player One", {}};
    model.SetPublishers(publishers);
    activate(model, "publisher-done");
    check(model.state().navigation.route == Route::Details && model.state().navigation.focus_key == "details-play" &&
              model.TakeRuntimePlayRequests() == std::vector<GameId>{SteamId(12210)} &&
              model.TakePublisherRequests() == Requests{{PublisherRequestKind::Cancel, "rockstar"}},
          "publisher: once signed in, Play goes on");
    publishers.sign_in = {};
    publishers.publishers[0].account = PublisherAccountState::SignedIn;
    model.SetPublishers(publishers);
    check(find_row(model, "details-publisher")->value == "Player One", "publisher: the game page names the account");
    // The open page of a signed-in publisher game asks for its account to be checked (the runtime renews it then);
    // an account the check finds expired says so.
    check(model.DetailsPublisherCheck() == std::make_pair(std::string("rockstar"), SteamId(12210)),
          "publisher: the game page has its account checked");
    publishers.publishers[0].account = PublisherAccountState::Expired;
    model.SetPublishers(publishers);
    check(find_row(model, "details-publisher")->value == "Sign-in expired" && model.DetailsPublisherCheck().first.empty(),
          "publisher: the game page says the sign-in expired, and checks no more");
    publishers.publishers[0].account = PublisherAccountState::SignedIn;
    model.SetPublishers(publishers);

    // Cancel at the prompt starts nothing.
    model.NotifyPublisherSignInNeeded(SteamId(12210));
    activate(model, "cancel");
    check(model.state().navigation.modals.empty() && model.TakePublisherRequests().empty() &&
              model.TakeRuntimePlayRequests().empty(),
          "publisher: Cancel at the prompt starts nothing");

    // A game the pack marks as not tested yet: Play's refusal says so once, Play goes on and tells the runtime the
    // player was told; Cancel starts nothing.
    model.NotifyPublisherUntested(SteamId(12210));
    check(!model.state().navigation.modals.empty() &&
              model.state().navigation.modals.back().title == "Example Heist hasn't been tested yet" &&
              model.state().navigation.modals.back().body ==
                  "This game hasn't been tested with Playden yet. If it doesn't start, report it with Share feedback… "
                  "in the game's actions." &&
              find_row(model, "publisher-untested-play:" + ToKey(SteamId(12210)))->title == "Play",
          "publisher: an untested game's first Play says so");
    activate(model, "cancel");
    check(model.state().navigation.modals.empty() && model.TakeRuntimePlayRequests().empty() &&
              model.TakeRuntimeUntestedSeen().empty(),
          "publisher: Cancel at the untested notice starts nothing");
    model.NotifyPublisherUntested(SteamId(12210));
    activate(model, "publisher-untested-play:" + ToKey(SteamId(12210)));
    check(model.state().navigation.modals.empty() &&
              model.TakeRuntimePlayRequests() == std::vector<GameId>{SteamId(12210)} &&
              model.TakeRuntimeUntestedSeen() == std::set<GameId>{SteamId(12210)},
          "publisher: Play at the untested notice goes on, past the notice");
    // A plain Play afterwards carries nothing more.
    model.action("focus:details-play");
    model.action("cross");
    check(model.TakeRuntimeUntestedSeen().empty(), "publisher: a later Play isn't marked");
    (void)model.TakeRuntimePlayRequests();
    // Two notices at once (two refused Plays in one tick): each Play starts its own game.
    model.NotifyPublisherUntested(SteamId(12210));
    model.NotifyPublisherUntested(SteamId(99));
    activate(model, "cancel");  // the second notice, for a game not in the library: nothing starts
    check(model.TakeRuntimePlayRequests().empty(), "publisher: Cancel on the top notice starts nothing");
    activate(model, "publisher-untested-play:" + ToKey(SteamId(12210)));
    check(model.state().navigation.modals.empty() &&
              model.TakeRuntimePlayRequests() == std::vector<GameId>{SteamId(12210)} &&
              model.TakeRuntimeUntestedSeen() == std::set<GameId>{SteamId(12210)},
          "publisher: the notice below still starts its own game");

    // Maintenance: Repair Rockstar files, confirmed, goes to the runtime.
    activate(model, "details-more");
    activate(model, "game-maintenance");
    (void)model.TakeActivityRequests();
    model.UpdateRuntime(RuntimeState::Ready, {runtime});
    row = find_row(model, "maintenance-publisher");
    check(row && row->title == "Repair Rockstar files…" && row->enabled, "publisher: Maintenance offers the publisher repair");
    activate(model, "maintenance-publisher");
    check(model.state().navigation.modals.back().title == "Repair the Rockstar Games files?",
          "publisher: the repair asks first");
    activate(model, "confirm-destructive");
    check(model.TakeMaintenanceRequests() ==
              std::vector<std::pair<GameId, MaintenanceKind>>{{SteamId(12210), MaintenanceKind::RepairPublisher}},
          "publisher: the repair goes to the runtime");
}
} // namespace

// The installed games' update check: the list asks for one at most once a day (the wall clock), Check for
// updates at once; results and the time are saved per account and survive a restart.
void live_update_check(const std::filesystem::path& base) {
    using playden::homebrew::GameUpdate;
    constexpr std::int64_t kNow = 1'800'000'000;
    constexpr std::uint64_t kAccount = 76561198000000001ull;
    auto model = make_live(base);
    model.SetWallClock(kNow);
    model.UpdateAccount({AuthState::SignedIn, std::to_string(kAccount), "Owner", {}, {}, false});
    check(model.UpdateLibrary({{{SteamId(10), "Portal", "", "", ""}, {SteamId(20), "Stray", "", "", ""}}, false, {},
                               false, true, kNow}),
          "update check: library delivered");
    model.UpdateInstalls({}, {{SteamId(10), 1000, "internal"}, {SteamId(20), 2000, "internal"}});
    const auto open_list = [&model] {
        while (!model.state().navigation.modals.empty() || model.state().navigation.route == Route::ManageGames)
            model.action("circle");
        for (int i = 0; i < 6 && model.state().navigation.route != Route::Settings; ++i) model.action("r1");
        activate(model, "settings-installed");
    };

    // Before the account's saved check is read, opening the list waits for it.
    model.BeginUpdateCheckLoad(kAccount);
    open_list();
    check(!model.TakeUpdateCheckRequest() && !model.state().update_check.checking,
          "update check: nothing starts before the saved check is read");
    playden::SavedUpdateCheck saved;
    saved.checked_at = kNow - 23 * 60 * 60;
    saved.games[SteamId(10)] = {true, false, 500};
    model.ApplyUpdateCheck(kAccount, saved);
    const auto& check_state = model.state().update_check;
    check(check_state.loaded && check_state.checked_at == saved.checked_at && check_state.games.size() == 1 &&
              check_state.games.at(SteamId(10)) == (GameUpdate{true, false, 500}),
          "update check: the saved results are the list's");
    check(!model.TakeUpdateCheckRequest() && !check_state.checking,
          "update check: checked 23 hours ago, the list doesn't ask again");

    // A day later, opening the list asks once.
    model.SetWallClock(kNow + 2 * 60 * 60);
    open_list();
    check(check_state.checking && model.TakeUpdateCheckRequest() && !model.TakeUpdateCheckRequest(),
          "update check: 25 hours later, opening the list asks Steam once");
    open_list();
    check(!model.TakeUpdateCheckRequest(), "update check: a running check isn't asked for again");
    model.UpdateCheckProgress(8, 2, 2);
    check(check_state.asked == 8 && check_state.answered == 2 && check_state.total == 2, "update check: progress shows");
    // Answers replace what was saved: Portal is up to date now, Stray has new DLC.
    model.UpdateAppDetails(SteamId(10), 1, 1, true, {}, {}, {}, {});
    model.UpdateAppDetails(SteamId(20), 1, 1, true, {}, {}, {}, GameUpdate{false, true, 70});
    model.FinishUpdateCheck(false);
    check(!check_state.checking && !check_state.failed && check_state.checked_at == kNow + 2 * 60 * 60 &&
              check_state.games.size() == 1 && check_state.games.at(SteamId(20)).new_dlc,
          "update check: a finished check sets the time and the list");
    check(model.UpdateCheckDirty(), "update check: the result is saved");
    const auto exported = model.ExportUpdateCheck();
    check(exported.checked_at == kNow + 2 * 60 * 60 && exported.games.size() == 1 && exported.games.count(SteamId(20)),
          "update check: what is saved");
    model.UpdateCheckSaveResult(kAccount, model.UpdateCheckRevision(), playden::StorageError::kNone);
    check(!model.UpdateCheckDirty(), "update check: saved");

    // Check for updates asks at once, even right after one.
    check(model.action("update-check") && model.TakeUpdateCheckRequest(), "update check: the button always asks");
    // Steam unreachable: the time and the saved results stay, and the list says it couldn't check.
    model.FinishUpdateCheck(true);
    check(check_state.failed && check_state.checked_at == kNow + 2 * 60 * 60 && check_state.games.count(SteamId(20)),
          "update check: a failed check keeps the last results");
    // A failed check doesn't count as the day's: the next open asks again only when it's due.
    open_list();
    check(!model.TakeUpdateCheckRequest(), "update check: the last full check is still recent");

    // A finished update and an uninstall take games off the list.
    model.UpdateAppDetails(SteamId(10), 1, 1, true, {}, {}, {}, GameUpdate{true, false, 5});
    check(check_state.games.size() == 2, "update check: a game's page refreshes its entry");
    playden::homebrew::LiveInstallJob job;
    job.game_id = SteamId(10);
    job.state = playden::homebrew::JobState::Downloading;
    job.update = true;
    model.UpdateInstalls({job}, {{SteamId(10), 1000, "internal"}, {SteamId(20), 2000, "internal"}});
    model.UpdateInstalls({}, {{SteamId(10), 1000, "internal"}, {SteamId(20), 2000, "internal"}});
    check(!check_state.games.count(SteamId(10)), "update check: a finished update leaves the list");
    model.UpdateInstalls({}, {{SteamId(10), 1000, "internal"}});
    check(check_state.games.empty(), "update check: an uninstalled game leaves the list");

    // Another account starts from its own saved check; never checked asks on the first open.
    model.ResetUpdateCheck();
    check(!model.state().update_check.loaded && model.state().update_check.games.empty(),
          "update check: an account leaving clears the list");
    model.BeginUpdateCheckLoad(kAccount + 1);
    model.ApplyUpdateCheck(kAccount + 1, std::nullopt);
    check(model.state().update_check.loaded && model.state().update_check.checked_at == 0, "update check: never checked");
    open_list();
    check(model.TakeUpdateCheckRequest(), "update check: never checked, opening the list asks");
    model.ApplyUpdateCheck(kAccount, saved);
    check(model.state().update_check.games.empty(), "update check: another account's load is ignored");

    // Without a wall clock, the day can't be told: opening doesn't ask.
    auto unclocked = make_live(base / "unclocked");
    unclocked.UpdateAccount({AuthState::SignedIn, std::to_string(kAccount), "Owner", {}, {}, false});
    unclocked.BeginUpdateCheckLoad(kAccount);
    unclocked.ApplyUpdateCheck(kAccount, std::nullopt);
    check(unclocked.action("update-check") && unclocked.TakeUpdateCheckRequest(), "update check: the button works without a clock");
    unclocked.FinishUpdateCheck(false);
    check(unclocked.state().update_check.checked_at == 0, "update check: no clock, no time saved");
}

// Steam's and GOG's update checks side by side: each store's saved file holds its own games, the list shows both,
// the copy names the stores checked or failing, and one store's sign-out keeps the other's updates.
void live_update_check_stores(const std::filesystem::path& base) {
    using playden::GameId;
    using playden::Store;
    using playden::homebrew::GameUpdate;
    using playden::homebrew::ManageTab;
    constexpr std::int64_t kNow = 1'800'000'000;
    constexpr std::uint64_t kSteamAccount = 76561198000000003ull;
    constexpr std::uint64_t kGogAccount = 0x8000000000000abcull;
    constexpr std::uint64_t gb = 1'000'000'000;
    const auto witcher = GameId::Gog(1207658924), gwent = GameId::Gog(1207658925), idle = GameId::Gog(1207658926);
    const auto setup = [&](Simulation& model, bool steam, bool clock = true) {
        if (clock) model.SetWallClock(kNow);
        model.SetGogStoreEnabled(true);
        model.UpdateVolumes({{"internal", "Console storage", true, 800 * gb, 500 * gb}}, "internal");
        std::vector<playden::homebrew::LiveInstalledGame> installed{{witcher, 10 * gb, "internal"}, {gwent, 20 * gb, "internal"},
                                                                    {idle, 5 * gb, "internal"}};
        if (steam) {
            model.UpdateAccount({AuthState::SignedIn, std::to_string(kSteamAccount), "Owner", {}, {}, false});
            check(model.UpdateLibrary({{{SteamId(10), "Portal", "", "", ""}, {SteamId(20), "Stray", "", "", ""}}, false, {},
                                       false, true, kNow}),
                  "stores: Steam's library delivered");
            installed.push_back({SteamId(10), 30 * gb, "internal"});
            installed.push_back({SteamId(20), 40 * gb, "internal"});
        }
        AccountUpdate gog;
        gog.store = Store::kGog;
        gog.authentication = AuthState::SignedIn;
        gog.id = "8000000000000abc";
        gog.display_name = "Synthetic GOG";
        model.UpdateAccount(gog);
        playden::homebrew::LibraryUpdate library;
        library.games = {playden::GameSummary{witcher, "Witcher", {}, {}, {}}, playden::GameSummary{gwent, "Gwent", {}, {}, {}},
                         playden::GameSummary{idle, "Idle", {}, {}, {}}};
        library.source = Store::kGog;
        library.retrieved_at = kNow;
        check(model.UpdateLibrary(library), "stores: GOG's library delivered");
        model.UpdateInstalls({}, installed);
    };
    const auto open_updates = [](Simulation& model) {
        while (!model.state().navigation.modals.empty() || model.state().navigation.route == Route::ManageGames)
            model.action("circle");
        for (int i = 0; i < 6 && model.state().navigation.route != Route::Settings; ++i) model.action("r1");
        activate(model, "settings-game-updates");
        check(model.state().navigation.manage_tab == ManageTab::Updates, "stores: Manage opens on Updates");
    };
    const auto settings_row = [](Simulation& model) {
        while (!model.state().navigation.modals.empty() || model.state().navigation.route == Route::ManageGames)
            model.action("circle");
        for (int i = 0; i < 6 && model.state().navigation.route != Route::Settings; ++i) model.action("r1");
        const auto* found = find_row(model, "settings-game-updates");
        check(found, "stores: the Game updates row is there");
        return *found;
    };

    auto model = make_live(base / "both");
    setup(model, true);
    const auto& check_state = model.state().update_check;
    model.BeginUpdateCheckLoad(kSteamAccount);
    model.BeginUpdateCheckLoad(Store::kGog, kGogAccount);
    check(model.UpdateCheckAccount(Store::kGog) == kGogAccount && model.UpdateCheckAccount() == kSteamAccount,
          "stores: each store has its account");
    // A GOG page that answers before GOG's file is read wins once it is.
    model.UpdateAppDetails(gwent, 1, 1, true, {}, {}, {}, GameUpdate{true, false, 3 * gb, 3 * gb, 4, true});
    check(!check_state.games.count(gwent), "stores: an early GOG answer waits for GOG's file");
    playden::SavedUpdateCheck steam_saved;
    steam_saved.checked_at = kNow - 2 * 60 * 60;
    steam_saved.games[SteamId(10)] = {true, false, 2 * gb, 2 * gb, 1, true};
    model.ApplyUpdateCheck(kSteamAccount, steam_saved);
    check(!check_state.loaded && check_state.stores.at(Store::kSteam).loaded, "stores: loaded only when every store is");
    playden::SavedUpdateCheck gog_saved;
    gog_saved.checked_at = kNow - 5 * 60 * 60;
    gog_saved.games[witcher] = {true, false, 1 * gb, 1 * gb, 3, true};
    gog_saved.games[gwent] = {false, true, 1, 1, 2, true};
    gog_saved.games[SteamId(20)] = {true, false, 9 * gb, 9 * gb, 9, true};  // not GOG's
    model.ApplyUpdateCheck(Store::kSteam, kGogAccount, gog_saved);
    check(!check_state.stores.at(Store::kGog).loaded, "stores: a file read for another store's account is ignored");
    model.ApplyUpdateCheck(Store::kGog, kGogAccount, gog_saved);
    check(check_state.loaded && check_state.games.size() == 3 && check_state.games.count(SteamId(10)) &&
              check_state.games.count(witcher) && !check_state.games.count(SteamId(20)),
          "stores: GOG's file gives GOG's games only");
    check(check_state.games.at(gwent) == (GameUpdate{true, false, 3 * gb, 3 * gb, 4, true}),
          "stores: the early GOG answer is applied after GOG's file");
    check(check_state.checked_at == kNow - 5 * 60 * 60, "stores: the oldest store's check is shown");
    check(model.UpdateCheckDirty(Store::kGog) && !model.UpdateCheckDirty(), "stores: only GOG changed");

    // Each store's export holds only its games: Steam's file never gets a gog- key.
    const auto steam_export = model.ExportUpdateCheck();
    const auto gog_export = model.ExportUpdateCheck(Store::kGog);
    check(steam_export.checked_at == steam_saved.checked_at && steam_export.games.size() == 1 && steam_export.games.count(SteamId(10)),
          "stores: Steam's export is Steam's");
    check(gog_export.checked_at == gog_saved.checked_at && gog_export.games.size() == 2 && gog_export.games.count(witcher) &&
              gog_export.games.count(gwent),
          "stores: GOG's export is GOG's");
    model.UpdateCheckSaveResult(Store::kGog, kGogAccount, model.UpdateCheckRevision(Store::kGog), playden::StorageError::kNone);
    check(!model.UpdateCheckDirty(Store::kGog), "stores: GOG's saved");

    // Manage Updates lists both stores' games; neither is due, so opening asks nothing.
    open_updates(model);
    check(!model.TakeUpdateCheckRequest() && !model.TakeUpdateCheckRequest(Store::kGog), "stores: neither store is due");
    check(find_row(model, "manage-toggle-10") && find_row(model, "manage-toggle-" + playden::ToKey(witcher)) &&
              find_row(model, "manage-toggle-" + playden::ToKey(gwent)) && !find_row(model, "manage-toggle-20") &&
              !find_row(model, "manage-toggle-" + playden::ToKey(idle)),
          "stores: Updates lists Steam's and GOG's games with an update");
    check(model.view().subtitle == "Checked 5 h ago · only games with an update or new DLC", "stores: the oldest check is the list's");

    // Check for updates asks both stores; progress adds up, and the copy names them.
    activate(model, "manage-check");
    check(model.TakeUpdateCheckRequest() && model.TakeUpdateCheckRequest(Store::kGog), "stores: both are asked");
    check(check_state.checking && model.view().subtitle == "Checking Steam and GOG…", "stores: both are checked");
    const auto more = [](Simulation& model) {
        const auto* row = find_row(model, "manage-more");
        return row ? row->title : std::string();
    };
    check(more(model) == "More games show up here as Steam and GOG answer.", "stores: the footer names both stores (#1480)");
    model.UpdateCheckProgress(3, 1, 3);
    model.UpdateCheckProgress(Store::kGog, 6, 2, 6);
    check(check_state.asked == 9 && check_state.answered == 3 && check_state.total == 9, "stores: progress sums");
    check(model.view().subtitle == "Checking Steam and GOG · 3 of 9", "stores: the sums are shown");
    model.FinishUpdateCheck(false);
    check(check_state.checking && model.view().subtitle == "Checking Steam and GOG · 2 of 6",
          "stores: GOG still checks, and the heading still names every signed-in store (#1480)");
    check(more(model) == "More games show up here as GOG answers.", "stores: the footer names the store still answering");
    model.FinishUpdateCheck(Store::kGog, true);
    check(!check_state.checking && check_state.failed && check_state.stores.at(Store::kSteam).checked_at == kNow &&
              check_state.stores.at(Store::kGog).checked_at == gog_saved.checked_at,
          "stores: Steam's check moves on, GOG's stays");
    check(model.view().subtitle == "Couldn't check GOG · last checked 5 h ago", "stores: the list names the store that failed");
    const auto failed_row = settings_row(model);
    check(failed_row.value == "Couldn't check" && failed_row.subtitle == "GOG didn't answer · last checked 5 h ago",
          "stores: Settings names the store that failed");

    // Steam signs out: GOG's updates and its loaded state stay.
    model.ResetUpdateCheck();
    check(check_state.loaded && !check_state.stores.count(Store::kSteam) && check_state.games.size() == 2 &&
              check_state.games.count(witcher) && check_state.games.count(gwent) && !check_state.games.count(SteamId(10)),
          "stores: Steam's sign-out keeps GOG's updates");
    check(model.UpdateCheckAccount(Store::kGog) == kGogAccount && model.ExportUpdateCheck(Store::kGog).games.size() == 2,
          "stores: GOG's account stays");
    open_updates(model);
    check(find_row(model, "manage-toggle-" + playden::ToKey(witcher)) && !find_row(model, "manage-toggle-10"),
          "stores: the list keeps GOG's games");

    // Steam and GOG signed in, no GOG game installed: GOG's check ends as soon as it is asked, and the heading still
    // names GOG (#1480).
    auto none = make_live(base / "gog-none");
    setup(none, true);
    none.UpdateInstalls({}, {{SteamId(10), 30 * gb, "internal"}, {SteamId(20), 40 * gb, "internal"}});
    none.BeginUpdateCheckLoad(kSteamAccount);
    none.ApplyUpdateCheck(kSteamAccount, std::nullopt);
    none.BeginUpdateCheckLoad(Store::kGog, kGogAccount);
    none.ApplyUpdateCheck(Store::kGog, kGogAccount, std::nullopt);
    open_updates(none);
    check(none.TakeUpdateCheckRequest() && none.TakeUpdateCheckRequest(Store::kGog), "gog none: opening asks both stores");
    none.FinishUpdateCheck(Store::kGog, false);
    none.UpdateCheckProgress(5, 1, 50);
    const auto& none_check = none.state().update_check;
    check(none_check.checking && !none_check.stores.at(Store::kGog).pending && none_check.stores.at(Store::kGog).checked_at == kNow,
          "gog none: GOG's check is over, Steam's runs");
    check(none.view().subtitle == "Checking Steam and GOG · 1 of 50", "gog none: the heading names GOG too");
    check(more(none) == "More games show up here as Steam answers.", "gog none: the footer names Steam, still answering");
    none.FinishUpdateCheck(false);
    check(!none_check.checking && !find_row(none, "manage-more"), "gog none: the footer goes with the check");
    // GOG's saved check not read yet while Steam checks: GOG waits, and is named all the same.
    auto unread = make_live(base / "gog-unread");
    setup(unread, true);
    unread.BeginUpdateCheckLoad(kSteamAccount);
    unread.ApplyUpdateCheck(kSteamAccount, std::nullopt);
    unread.BeginUpdateCheckLoad(Store::kGog, kGogAccount);
    open_updates(unread);
    check(unread.TakeUpdateCheckRequest() && !unread.TakeUpdateCheckRequest(Store::kGog), "gog unread: Steam is asked, GOG waits");
    check(unread.view().subtitle == "Checking Steam and GOG…" && more(unread) == "More games show up here as Steam answers.",
          "gog unread: the heading names GOG, the footer Steam");
    // GOG's file arrives: its check joins, and it fails at once (offline); the heading still names it.
    unread.ApplyUpdateCheck(Store::kGog, kGogAccount, std::nullopt);
    check(unread.TakeUpdateCheckRequest(Store::kGog), "gog unread: GOG is asked once its file is read");
    unread.FinishUpdateCheck(Store::kGog, true);
    check(unread.view().subtitle == "Checking Steam and GOG…" && more(unread) == "More games show up here as Steam answers.",
          "gog unread: a GOG check that failed at once is still named");

    // GOG only, no Steam account: the list asks GOG, and only GOG's finish counts.
    auto only = make_live(base / "gog-only");
    setup(only, false);
    only.BeginUpdateCheckLoad(Store::kGog, kGogAccount);
    only.ApplyUpdateCheck(Store::kGog, kGogAccount, std::nullopt);
    open_updates(only);
    check(!only.TakeUpdateCheckRequest() && only.TakeUpdateCheckRequest(Store::kGog), "gog only: opening the list asks GOG");
    check(only.view().subtitle == "Checking GOG…", "gog only: the list says GOG is checked");
    only.FinishUpdateCheck(false);
    check(only.state().update_check.checking, "gog only: a Steam finish is ignored");
    only.UpdateAppDetails(witcher, 1, 1, true, {}, {}, {}, GameUpdate{true, false, 2 * gb});
    only.FinishUpdateCheck(Store::kGog, false);
    check(!only.state().update_check.checking && only.state().update_check.stores.at(Store::kGog).checked_at == kNow &&
              only.state().update_check.checked_at == kNow && only.UpdateCheckDirty(Store::kGog),
          "gog only: GOG's finish sets its time");
    check(only.ExportUpdateCheck(Store::kGog).checked_at == kNow && only.ExportUpdateCheck(Store::kGog).games.count(witcher),
          "gog only: GOG's export has the time and the game");
    check(find_row(only, "manage-toggle-" + playden::ToKey(witcher)), "gog only: the game is listed");
    only.UpdateAppDetails(witcher, 1, 1, true, {}, {}, {}, {});
    activate(only, "manage-check");
    check(only.TakeUpdateCheckRequest(Store::kGog), "gog only: the button asks GOG");
    only.FinishUpdateCheck(Store::kGog, true);
    const auto* empty = find_row(only, "manage-empty");
    check(empty && empty->title == "Couldn't check" && empty->subtitle == "GOG didn't answer. Check for updates to try again.",
          "gog only: the empty list names GOG");
    check(only.view().subtitle.rfind("Couldn't check GOG · last checked", 0) == 0, "gog only: the subtitle names GOG");

    // Not checked yet, with no clock: the copy names the stores; with only Steam it is as before.
    auto steam_only = make_live(base / "steam-only");
    steam_only.UpdateAccount({AuthState::SignedIn, std::to_string(kSteamAccount), "Owner", {}, {}, false});
    check(steam_only.UpdateLibrary({{{SteamId(10), "Portal", "", "", ""}}, false, {}, false, true, kNow}),
          "steam only: library delivered");
    steam_only.UpdateInstalls({}, {{SteamId(10), 30 * gb, "internal"}});
    steam_only.BeginUpdateCheckLoad(kSteamAccount);
    steam_only.ApplyUpdateCheck(kSteamAccount, std::nullopt);
    check(settings_row(steam_only).subtitle == "Steam is checked once a day when you open it", "steam only: Settings as before");
    open_updates(steam_only);
    const auto* never = find_row(steam_only, "manage-empty");
    check(never && never->title == "Not checked" &&
              never->subtitle == "Check for updates to ask Steam about your installed games." &&
              steam_only.view().subtitle == "Not checked yet",
          "steam only: the list as before");
    auto unclocked = make_live(base / "unclocked");
    setup(unclocked, true, false);
    unclocked.BeginUpdateCheckLoad(kSteamAccount);
    unclocked.ApplyUpdateCheck(kSteamAccount, std::nullopt);
    unclocked.BeginUpdateCheckLoad(Store::kGog, kGogAccount);
    unclocked.ApplyUpdateCheck(Store::kGog, kGogAccount, std::nullopt);
    check(settings_row(unclocked).subtitle == "Steam and GOG are checked once a day when you open it",
          "stores: Settings names both stores");
    open_updates(unclocked);
    const auto* both_never = find_row(unclocked, "manage-empty");
    check(both_never && both_never->subtitle == "Check for updates to ask Steam and GOG about your installed games.",
          "stores: the empty list names both stores");
    // A store's finish when it isn't checking is ignored.
    unclocked.FinishUpdateCheck(Store::kGog, true);
    check(!unclocked.state().update_check.failed, "stores: a finish without a check is ignored");
}

// Manage installed games: L1/R1 switch between Updates and Uninstall, each tab keeps its own selection and
// focus, Updates lists only installed Steam games with an update (all checked), and says how the check went.
void live_manage_games_tabs(const std::filesystem::path& base) {
    using playden::homebrew::GameUpdate;
    using playden::homebrew::ManageTab;
    constexpr std::int64_t kNow = 1'800'000'000;
    constexpr std::uint64_t kAccount = 76561198000000002ull;
    constexpr std::uint64_t gb = 1'000'000'000;
    auto model = make_live(base);
    model.SetWallClock(kNow);
    model.UpdateAccount({AuthState::SignedIn, std::to_string(kAccount), "Owner", {}, {}, false});
    check(model.UpdateLibrary({{{SteamId(10), "Portal", "", "", ""}, {SteamId(20), "Stray", "", "", ""},
                                {SteamId(30), "Tunic", "", "", ""}}, false, {}, false, true, kNow}),
          "manage: library delivered");
    model.UpdateVolumes({{"internal", "Console storage", true, 800 * gb, 500 * gb}}, "internal");
    model.UpdateInstalls({}, {{SteamId(10), 10 * gb, "internal"}, {SteamId(20), 20 * gb, "internal"},
                              {SteamId(30), 30 * gb, "internal"}});
    model.BeginUpdateCheckLoad(kAccount);
    playden::SavedUpdateCheck saved;
    saved.checked_at = kNow - 2 * 60 * 60;
    saved.games[SteamId(10)] = {true, false, 2 * gb, 2 * gb, 1, true};
    saved.games[SteamId(20)] = {false, true, 120'000'000, 120'000'000, 2, true};
    model.ApplyUpdateCheck(kAccount, saved);
    for (int i = 0; i < 6 && model.state().navigation.route != Route::Settings; ++i) model.action("r1");
    activate(model, "settings-installed");
    const auto& navigation = model.state().navigation;
    check(navigation.route == Route::ManageGames && navigation.manage_tab == ManageTab::Uninstall,
          "manage: Settings opens the Uninstall tab");
    check(!model.TakeUpdateCheckRequest(), "manage: checked 2 hours ago, opening doesn't ask Steam");
    const auto tab = [&model](const char* key) {
        for (const auto& item : model.view().tabs) if (item.key == key) return item;
        return playden::homebrew::ViewRow{};
    };
    check(model.view().tabs.size() == 4 && model.view().tabs[1].key == "manage-tab-runtimes" && model.view().tabs[2].key == "manage-tab-move" &&
              tab("manage-tab-updates").value == "2" && tab("manage-tab-uninstall").selected,
          "manage: four tabs, Runtimes after Updates, Updates counts its games");
    check(model.view().aside == "Console storage 500.0 GB free", "manage: each drive's free space");
    activate(model, "manage-toggle-30");
    check(find_row(model, "manage-toggle-30")->selected && model.view().footer == "1 selected · frees 30.0 GB",
          "manage: a game is checked on Uninstall");

    // R1 (and L1, both ways round) switch tabs; Updates has its own list, all checked.
    model.action("r1");
    check(navigation.manage_tab == ManageTab::Updates, "manage: R1 wraps round to Updates");
    check(!find_row(model, "manage-toggle-30") && find_row(model, "manage-toggle-10") && find_row(model, "manage-toggle-20"),
          "manage: Updates lists only games with an update");
    const auto* portal = find_row(model, "manage-toggle-10");
    const auto* stray = find_row(model, "manage-toggle-20");
    check(portal->selected && stray->selected, "manage: every update is checked to start with");
    check(portal->value == "2.0 GB" && portal->subtitle == "Update · 10.0 GB installed" && stray->subtitle == "New DLC · 20.0 GB installed",
          "manage: the size is the download, the note says what it brings");
    check(model.view().title == "Update games" && model.view().subtitle == "Checked 2 h ago · only games with an update or new DLC",
          "manage: Updates says when Steam was checked");
    check(model.view().footer == "2 selected · 2.1 GB to download · 500.0 GB free on Console storage" &&
              find_row(model, "manage-primary")->title == "Update 2",
          "manage: the footer sums the downloads and the drive's free space");
    check(navigation.focus_key == "manage-toggle-10", "manage: Updates opens on its first game");
    model.action("square");
    check(!find_row(model, "manage-toggle-10")->selected && !find_row(model, "manage-toggle-20")->selected,
          "manage: Square clears the tab's selection");
    model.action("down");
    model.action("triangle");
    check(model.state().navigation.modals.empty() && model.TakeInstallRequests().empty() &&
              navigation.route == Route::ManageGames,
          "manage: Triangle on Updates never uninstalls, and with nothing checked does nothing");
    model.action("l1");
    check(navigation.manage_tab == ManageTab::Uninstall && navigation.focus_key == "manage-toggle-30" &&
              find_row(model, "manage-toggle-30")->selected && !find_row(model, "manage-toggle-10")->selected,
          "manage: Uninstall comes back with its own selection and focus");
    model.action("r1");
    check(navigation.focus_key == "manage-toggle-20", "manage: Updates comes back on its row");
    // With one drive there is nowhere to move to: the Move tab stays and says so.
    model.action("r1");
    model.action("r1");
    const auto* only = find_row(model, "manage-empty");
    check(navigation.manage_tab == ManageTab::Move && only && only->title == "Only one drive" && !find_row(model, "manage-toggle-10") &&
              !find_row(model, "manage-move-to")->enabled && navigation.focus_key == "manage-sort",
          "manage: Move with a single drive explains why it is empty, and the focus is on a button that works");
    model.action("l1");
    model.action("l1");

    // Check for updates: the button waits while Steam answers, games show up checked as they do.
    activate(model, "manage-check");
    check(model.TakeUpdateCheckRequest(), "manage: Check for updates asks Steam");
    model.UpdateCheckProgress(3, 1, 3);
    check(model.view().subtitle == "Checking Steam · 1 of 3" && !find_row(model, "manage-check")->enabled &&
              find_row(model, "manage-check")->title == "Checking…" && find_row(model, "manage-more"),
          "manage: a running check shows its progress");
    check(navigation.focus_key == "manage-sort", "manage: the focus leaves the button the check turned off");
    model.UpdateAppDetails(SteamId(30), 1, 1, true, {}, {}, {}, GameUpdate{true, false, 500'000'000});
    check(find_row(model, "manage-toggle-30") && find_row(model, "manage-toggle-30")->selected,
          "manage: a game found while checking shows up checked");
    check(navigation.focus_key == "manage-sort", "manage: a game found meanwhile doesn't take the focus");
    model.UpdateAppDetails(SteamId(10), 1, 1, true, {}, {}, {}, {});
    model.UpdateAppDetails(SteamId(20), 1, 1, true, {}, {}, {}, {});
    model.FinishUpdateCheck(false);
    check(!find_row(model, "manage-toggle-10") && find_row(model, "manage-toggle-30") &&
              model.view().subtitle == "Checked just now · only games with an update or new DLC",
          "manage: games without an update leave the list");
    model.UpdateAppDetails(SteamId(30), 1, 1, true, {}, {}, {}, {});
    const auto* empty = find_row(model, "manage-empty");
    check(empty && empty->title == "Up to date" && navigation.focus_key == "manage-sort", "manage: nothing to update says so");
    activate(model, "manage-check");
    check(model.TakeUpdateCheckRequest(), "manage: the button asks again");
    model.FinishUpdateCheck(true);
    check(find_row(model, "manage-empty")->title == "Couldn't check" &&
              model.view().subtitle.rfind("Couldn't check Steam · last checked", 0) == 0,
          "manage: Steam unreachable says so");

    // Circle closes back to the Settings row; the check is not the screen's to stop.
    model.action("circle");
    check(navigation.route == Route::Settings && navigation.focus_key == "settings-installed", "manage: Circle closes");

    // Never checked: opening asks Steam at once, and Updates waits for the first answers.
    model.ResetUpdateCheck();
    model.BeginUpdateCheckLoad(kAccount + 1);
    model.ApplyUpdateCheck(kAccount + 1, std::nullopt);
    activate(model, "settings-installed");
    check(model.TakeUpdateCheckRequest(), "manage: never checked, opening asks Steam");
    model.action("r1");
    check(model.view().subtitle == "Checking Steam…" && find_row(model, "manage-more") && !find_row(model, "manage-empty"),
          "manage: the first check shows it is under way");
    check(navigation.focus_key == "manage-sort" && find_row(model, "manage-sort")->enabled,
          "manage: Updates opens on a button that works while it checks");
    model.FinishUpdateCheck(true);
    check(find_row(model, "manage-empty")->title == "Couldn't check" && model.view().subtitle == "Couldn't check Steam",
          "manage: a first check that fails says so");
}

// Update selected: the checked games go to the Queue in the list's order, blocked games never do, and a
// selection a drive hasn't room for is refused with the drive and the room missing.
void live_manage_update_selected(const std::filesystem::path& base) {
    using playden::homebrew::InstallRequestKind;
    using playden::homebrew::ManageTab;
    constexpr std::int64_t kNow = 1'800'000'000;
    constexpr std::uint64_t kAccount = 76561198000000002ull;
    constexpr std::uint64_t gb = 1'000'000'000;
    auto model = make_live(base);
    model.SetWallClock(kNow);
    model.UpdateAccount({AuthState::SignedIn, std::to_string(kAccount), "Owner", {}, {}, false});
    check(model.UpdateLibrary({{{SteamId(10), "Portal", "", "", ""}, {SteamId(20), "Stray", "", "", ""},
                                {SteamId(30), "Tunic", "", "", ""}, {SteamId(40), "Celeste", "", "", ""}},
                               false, {}, false, true, kNow}),
          "update selected: library delivered");
    model.UpdateVolumes({{"internal", "Console storage", true, 800 * gb, 500 * gb},
                         {"usb", "USB Drive", true, 100 * gb, 2 * gb}}, "internal");
    // Celeste is downloading already: it is listed but can't be picked.
    playden::homebrew::LiveInstallJob job;
    job.game_id = SteamId(40);
    job.state = playden::homebrew::JobState::Queued;
    job.update = true;
    model.UpdateInstalls({job}, {{SteamId(10), 10 * gb, "internal"}, {SteamId(20), 20 * gb, "internal"},
                                 {SteamId(30), 30 * gb, "usb"}, {SteamId(40), 40 * gb, "internal"}});
    model.BeginUpdateCheckLoad(kAccount);
    playden::SavedUpdateCheck saved;
    saved.checked_at = kNow - 60 * 60;
    saved.games[SteamId(10)] = {true, false, 2 * gb, 2 * gb, 1, true};
    saved.games[SteamId(20)] = {false, true, 1 * gb, 1 * gb, 2, true};
    saved.games[SteamId(30)] = {true, false, 3 * gb, 3 * gb, 3, true};
    saved.games[SteamId(40)] = {true, false, 4 * gb, 4 * gb, 4, true};
    model.ApplyUpdateCheck(kAccount, saved);
    for (int i = 0; i < 6 && model.state().navigation.route != Route::Settings; ++i) model.action("r1");
    activate(model, "settings-installed");
    model.action("r1");
    const auto& navigation = model.state().navigation;
    check(navigation.route == Route::ManageGames && navigation.manage_tab == ManageTab::Updates, "update selected: Updates open");
    const auto* celeste = find_row(model, "manage-toggle-40");
    check(celeste && !celeste->enabled && !celeste->selected && celeste->subtitle == "In Queue",
          "update selected: a game in the Queue is listed, not checked");
    activate(model, "manage-toggle-40");
    check(!find_row(model, "manage-toggle-40")->selected, "update selected: a game in the Queue can't be checked");

    // Tunic's 3 GB of changed files and the install margin don't fit in the USB drive's 2 GB: Triangle warns
    // first, and Cancel queues nothing.
    check(model.view().footer == "3 selected · 6.0 GB to download · needs 1.1 GB more on USB Drive",
          "update selected: the footer names the drive that lacks room");
    check(find_row(model, "manage-primary")->title == "Update 3…", "update selected: the button says it asks first");
    model.action("triangle");
    check(model.TakeInstallRequests().empty(), "update selected: the warning comes before anything is queued");
    check(!navigation.modals.empty() && navigation.modals.back().title == "Update anyway?" &&
              navigation.modals.back().body.find("need 1.1 GB more on USB Drive") != std::string::npos,
          "update selected: the warning names the drive and the room it may lack");
    activate(model, "cancel");
    check(navigation.route == Route::ManageGames && navigation.modals.empty() && model.TakeInstallRequests().empty(),
          "update selected: Cancel returns to the list and queues nothing");

    // With room on every drive the footer names each drive's free space.
    model.UpdateVolumes({{"internal", "Console storage", true, 800 * gb, 500 * gb},
                         {"usb", "USB Drive", true, 100 * gb, 50 * gb}}, "internal");
    check(model.view().footer == "3 selected · 6.0 GB to download · 500.0 GB free on Console storage, 50.0 GB free on USB Drive",
          "update selected: several drives each say their free space");
    // The USB drive unplugged: Tunic can't update now, so it leaves the selection and the footer.
    model.UpdateVolumes({{"internal", "Console storage", true, 800 * gb, 500 * gb},
                         {"usb", "USB Drive", false, 100 * gb, 50 * gb}}, "internal");
    const auto* tunic = find_row(model, "manage-toggle-30");
    check(tunic && !tunic->enabled && !tunic->selected && tunic->subtitle == "Drive disconnected",
          "update selected: a game on a disconnected drive can't be picked");
    check(model.view().footer == "2 selected · 3.0 GB to download · 500.0 GB free on Console storage",
          "update selected: the footer follows the selection");

    // The footer button queues the checked games in the list's order (largest download first), then the
    // screen closes back to Settings and the notice points to Queue.
    activate(model, "manage-primary");
    const auto requests = model.TakeInstallRequests();
    check(requests.size() == 2 && requests[0].kind == InstallRequestKind::Update && requests[0].game_id == SteamId(10) &&
              requests[1].kind == InstallRequestKind::Update && requests[1].game_id == SteamId(20),
          "update selected: the batch queues each checked game's update in the list's order");
    check(requests[0].install_bytes == std::optional<std::uint64_t>(2 * gb) &&
              requests[1].install_bytes == std::optional<std::uint64_t>(1 * gb),
          "update selected: each update carries its changed files for its drive to reserve (#1208)");
    check(navigation.route == Route::Downloads, "update selected: the screen closes on the Queue");
    const auto notice = std::find_if(model.state().notices.begin(), model.state().notices.end(),
                                     [](const auto& value) { return value.id == "update-batch"; });
    check(notice != model.state().notices.end() && notice->message == "2 updates queued" && notice->detail.empty(),
          "update selected: the notice says how many");

    // Sorted by last played, the order follows; a game that started playing meanwhile is skipped.
    model.UpdateVolumes({{"internal", "Console storage", true, 800 * gb, 500 * gb},
                         {"usb", "USB Drive", true, 100 * gb, 50 * gb}}, "internal");
    for (int i = 0; i < 6 && model.state().navigation.route != Route::Settings; ++i) model.action("r1");
    activate(model, "settings-installed");
    model.action("r1");
    activate(model, "manage-sort");
    check(find_row(model, "manage-toggle-10")->selected && find_row(model, "manage-toggle-30")->selected,
          "update selected: a new visit checks every update again");
    activate(model, "manage-toggle-30");
    playden::homebrew::LiveRuntimeGame playing;
    playing.game_id = SteamId(20);
    playing.activity = playden::homebrew::TitleActivity::Running;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {playing});
    check(!find_row(model, "manage-toggle-20")->enabled && find_row(model, "manage-toggle-20")->subtitle == "Playing: close it to update",
          "update selected: a running game can't be updated");
    model.action("triangle");
    const auto one = model.TakeInstallRequests();
    check(one.size() == 1 && one[0].game_id == SteamId(10), "update selected: a blocked game is skipped");
    const auto single = std::find_if(model.state().notices.begin(), model.state().notices.end(),
                                     [](const auto& value) { return value.id == "update-batch"; });
    check(single != model.state().notices.end() && single->message == "Portal update queued", "update selected: one game is named");

    // Short of room by Steam's estimate, Update anyway still queues Tunic on the USB drive.
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {});
    model.UpdateVolumes({{"internal", "Console storage", true, 800 * gb, 500 * gb},
                         {"usb", "USB Drive", true, 100 * gb, 2 * gb}}, "internal");
    for (int i = 0; i < 6 && model.state().navigation.route != Route::Settings; ++i) model.action("r1");
    activate(model, "settings-installed");
    model.action("r1");
    model.action("triangle");
    check(!navigation.modals.empty() && navigation.modals.back().title == "Update anyway?", "update selected: the warning opens");
    activate(model, "confirm-destructive");
    const auto anyway = model.TakeInstallRequests();
    check(std::any_of(anyway.begin(), anyway.end(), [](const auto& request) { return request.game_id == SteamId(30); }) &&
              navigation.route == Route::Downloads,
          "update selected: Update anyway queues the games the drive may lack room for");
}

// Manage installed games › Uninstall: a game whose uninstall stopped part way finishes it as it was started (#1441),
// whatever the dialog's choice about saves, and the dialog says so.
void live_manage_uninstall_finishes_unfinished_removals(const std::filesystem::path& base) {
    constexpr std::uint64_t gb = 1'000'000'000;
    for (const bool delete_choice : {false, true}) {
        auto model = make_live(base);
        model.UpdateAccount({AuthState::SignedIn, "76561198000000002", "Owner", {}, {}, false});
        check(model.UpdateLibrary({{{SteamId(10), "Portal", "", "", ""}, {SteamId(20), "Stray", "", "", ""},
                                    {SteamId(30), "Tunic", "", "", ""}}, false, {}, false, true, 1}),
              "unfinished batch: library delivered");
        model.UpdateVolumes({{"internal", "Console storage", true, 800 * gb, 500 * gb}}, "internal");
        model.UpdateInstalls({}, {{SteamId(10), 10 * gb, "internal"}, {SteamId(20), 20 * gb, "internal"},
                                  {SteamId(30), 30 * gb, "internal"}});
        playden::homebrew::LiveRuntimeGame portal, stray, tunic;
        portal.game_id = SteamId(10); portal.has_title = true;
        stray.game_id = SteamId(20); stray.has_title = true;
        tunic.game_id = SteamId(30); tunic.has_title = true;
        model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {portal, stray, tunic});
        model.UpdateUnfinishedRemovals({{SteamId(20), true}, {SteamId(30), false}});
        for (int i = 0; i < 6 && model.state().navigation.route != Route::Settings; ++i) model.action("r1");
        activate(model, "settings-installed");
        activate(model, "manage-toggle-10");
        activate(model, "manage-toggle-20");
        activate(model, "manage-toggle-30");
        model.action("triangle");
        const auto& navigation = model.state().navigation;
        check(!navigation.modals.empty() && navigation.modals.back().body.find(
                  "An uninstall of Stray that deletes saves stopped part way: finishing it deletes them.") != std::string::npos &&
                  navigation.modals.back().body.find(
                      "An uninstall of Tunic that keeps saves stopped part way: finishing it keeps them.") != std::string::npos,
              "unfinished batch: the dialog names what finishing each unfinished uninstall does to its saves");
        if (delete_choice) activate(model, "uninstall-delete-saves");
        activate(model, "confirm-destructive");
        const auto requests = model.TakeInstallRequests();
        const auto saves = [&requests](playden::GameId id) {
            for (const auto& request : requests) if (request.game_id == id) return std::optional<bool>(request.delete_saves);
            return std::optional<bool>();
        };
        check(requests.size() == 3 && saves(SteamId(10)) == delete_choice && saves(SteamId(20)) == true &&
                  saves(SteamId(30)) == false,
              "unfinished batch: each unfinished uninstall keeps its own choice; the others take the dialog's");
    }
}

// An installation whose size isn't known (its install record names none, or its drive is absent and the registry has
// none) is installed all the same, as its tile and page show it: Game actions has an installed game's rows and offers Uninstall.
void live_unknown_size_is_installed(const std::filesystem::path& base) {
    const auto offers = [](const Simulation& model, const std::string& key) {
        const auto& modals = model.state().navigation.modals;
        return !modals.empty() && modals.back().id == "context" &&
               std::find(modals.back().action_keys.begin(), modals.back().action_keys.end(), key) != modals.back().action_keys.end();
    };
    const auto uninstall_enabled = [](const Simulation& model) {
        const auto& rows = model.view().rows;
        const auto found = std::find_if(rows.begin(), rows.end(), [](const auto& row) { return row.key == "uninstall"; });
        return found != rows.end() && found->enabled;
    };
    auto model = make_live(base);
    model.UpdateAccount({AuthState::SignedIn, "76561198000000002", "Owner", {}, {}, false});
    check(model.UpdateLibrary({{{SteamId(20), "Stray", "", "", ""}}, false, {}, false, true, 1}), "unknown size: library delivered");
    check(model.action("details:20"), "unknown size: the game's page opens");
    activate(model, "details-more");
    check(!offers(model, "share-feedback") && !offers(model, "manage-saves") && !uninstall_enabled(model),
          "unknown size: a game without an installation has none of an installed game's rows");
    model.action("circle");

    // Before the runtime says anything about its title, as right after Playden starts; on a connected drive and an absent one.
    for (const bool available : {false, true}) {
        model.UpdateInstalls({}, {{SteamId(20), 0, available ? "internal" : "usb0", available}});
        activate(model, "details-more");
        for (const char* key : {"game-settings", "game-maintenance", "manage-saves", "share-feedback"})
            check(offers(model, key), "unknown size: Game actions has the installed game's rows before its title is known");
        check(uninstall_enabled(model), "unknown size: Uninstall is offered before the title is known");
        model.action("circle");
    }

    playden::homebrew::LiveRuntimeGame stray;
    stray.game_id = SteamId(20);
    stray.prepared = stray.ready = stray.has_title = true;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {stray});
    activate(model, "details-more");
    check(offers(model, "manage-saves") && offers(model, "share-feedback"), "unknown size: a ready game keeps the rows");
    check(uninstall_enabled(model), "unknown size: a ready game can be uninstalled");
    activate(model, "uninstall");
    activate(model, "confirm-destructive");
    const auto requests = model.TakeInstallRequests();
    check(requests.size() == 1 && requests[0].kind == playden::homebrew::InstallRequestKind::Uninstall &&
              requests[0].game_id == SteamId(20),
          "unknown size: Uninstall asks for the game's uninstall");
}

// Settings › Games: Manage installed games counts the saved check's updates and opens on Uninstall;
// Game updates says how the check stands and opens on Updates. Both read the saved result without asking Steam.
// The Runtimes tab: what is due, what it skips and why, and a batch that goes one game at a time and stops before
// console storage runs too low.
// Share runtime kit files (#1001): a row in Settings › Games › PS5 titles while some titles still carry their own copy
// of the runtime kit's files, not in the Runtimes tab; it asks once, runs on the runtime host, and its result is a notice.
void live_share_runtime_files(const std::filesystem::path& base) {
    using playden::homebrew::LiveRuntimeGame;
    using playden::homebrew::TitleActivity;
    constexpr std::int64_t kNow = 1'800'000'000;
    constexpr std::uint64_t gb = 1'000'000'000;
    auto model = make_live(base);
    model.SetWallClock(kNow);
    model.UpdateAccount({AuthState::SignedIn, "76561198000000002", "Owner", {}, {}, false});
    check(model.UpdateLibrary({{{SteamId(10), "Ten", "", "", ""}}, false, {}, false, true, kNow}), "share: library delivered");
    model.UpdateVolumes({{"internal", "Console storage", true, 800 * gb, 500 * gb}}, "internal");
    model.UpdateInstalls({}, {{SteamId(10), 40 * gb, "internal", true}});
    LiveRuntimeGame current;
    current.game_id = SteamId(10);
    current.status = "Ready";
    current.prepared = current.has_title = current.can_prepare = current.ready = true;
    current.activity = TitleActivity::Stopped;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {current});
    model.SetRuntimeCopies(0, 0, false, false, "", 0);
    for (int i = 0; i < 6 && model.state().navigation.route != playden::homebrew::Route::Settings; ++i) model.action("r1");
    check(!find_row(model, "settings-share-runtime"), "no row while every title shares the files");

    // One game and no shared folder yet: its copy moves there, nothing is freed, and no size is named.
    model.SetRuntimeCopies(1, 0, false, false, "", 0);
    check(find_row(model, "settings-share-runtime") && find_row(model, "settings-share-runtime")->value == "1 game",
          "no size when nothing is freed");
    check(model.action("focus:settings-share-runtime") && model.action("cross") &&
              model.state().navigation.modals.back().body.find("frees") == std::string::npos &&
              model.state().navigation.modals.back().body.find("1 game's PS5 title carries its own copy") == 0 &&
              model.state().navigation.modals.back().body.find("It will use one shared copy") != std::string::npos,
          "the question promises no space");
    check(model.action("circle"), "not now");

    // The question was asked, then the games shared another way: the answer asks for nothing.
    check(model.action("focus:settings-share-runtime") && model.action("cross"), "asked again");
    model.SetRuntimeCopies(0, 0, false, false, "", 0);
    check(model.action("cross") && !model.TakeShareRuntimeRequest() && !find_row(model, "settings-share-runtime"),
          "a stale answer starts nothing");

    model.SetRuntimeCopies(3, 1'470'000'000, false, false, "", 0);
    activate(model, "settings-installed");
    while (model.state().navigation.manage_tab != playden::homebrew::ManageTab::Runtimes) check(model.action("r1"), "tabs go round");
    check(!find_row(model, "settings-share-runtime") && !find_row(model, "manage-share-runtime"),
          "the Runtimes tab acts on the checked games only: no share button there");
    check(model.action("circle") && model.state().navigation.route == playden::homebrew::Route::Settings, "back to Settings");
    const auto* share = find_row(model, "settings-share-runtime");
    check(share && share->enabled && share->title == "Share runtime kit files" && share->value == "3 games · 1.5 GB",
          "the row says how many games and how much it frees");
    check(model.state().navigation.focus_key == "settings-share-runtime" || find_row(model, model.state().navigation.focus_key),
          "focus stays on a row");
    check(model.action("focus:settings-share-runtime") && model.action("cross"), "the row opens its question");
    check(model.state().navigation.modals.back().id == "confirmation" &&
              model.state().navigation.modals.back().title == "Share runtime kit files?" &&
              model.state().navigation.modals.back().body.find("1.5 GB") != std::string::npos &&
              model.state().navigation.modals.back().body.find("3 games' PS5 titles each carry their own copy") == 0,
          "it asks first and says what it frees");
    check(!model.TakeShareRuntimeRequest(), "nothing runs before the answer");
    check(model.action("cross"), "Share files confirms");
    check(model.TakeShareRuntimeRequest() && !model.TakeShareRuntimeRequest(), "one request");
    share = find_row(model, "settings-share-runtime");
    check(share && !share->enabled && share->title == "Sharing runtime kit files…", "it shows that it runs");
    model.SetRuntimeCopies(3, 1'470'000'000, true, false, "", 0);
    const auto section = find_row(model, "settings-share-runtime")->section;
    check(model.action("left") && model.state().navigation.settings_rail_focused, "the rail takes focus while it runs");
    model.SetRuntimeCopies(0, 0, false, true, "3 games now share the runtime kit's files · 1.5 GB freed.", 1);
    check(model.state().navigation.settings_rail_focused && find_row(model, model.state().navigation.focus_key) &&
              find_row(model, model.state().navigation.focus_key)->section == section,
          "the rail stays on the section when the row goes");
    check(!find_row(model, "settings-share-runtime"), "nothing left to share: the row goes");
    check(find_row(model, model.state().navigation.focus_key) != nullptr, "focus moves to a row that is there");
    const auto& notices = model.state().notices;
    const auto done = std::find_if(notices.begin(), notices.end(), [](const auto& notice) { return notice.id == "runtime-share"; });
    check(done != notices.end() && done->message == "Runtime kit files shared" && done->detail.find("1.5 GB freed") != std::string::npos, "the result is a notice");
}

void live_manage_runtimes(const std::filesystem::path& base) {
    using playden::homebrew::LiveRuntimeGame;
    using playden::homebrew::MaintenanceKind;
    using playden::homebrew::TitleActivity;
    constexpr std::int64_t kNow = 1'800'000'000;
    constexpr std::uint64_t gb = 1'000'000'000;
    auto model = make_live(base);
    model.SetWallClock(kNow);
    model.UpdateAccount({AuthState::SignedIn, "76561198000000002", "Owner", {}, {}, false});
    check(model.UpdateLibrary({{{SteamId(10), "Ten", "", "", ""}, {SteamId(20), "Twenty", "", "", ""}, {SteamId(30), "Thirty", "", "", ""},
                                {SteamId(40), "Forty", "", "", ""}, {SteamId(50), "Fifty", "", "", ""}, {SteamId(60), "Sixty", "", "", ""},
                                {SteamId(70), "Seventy", "", "", ""}, {SteamId(80), "Eighty", "", "", ""}},
                               false, {}, false, true, kNow}),
          "runtimes: library delivered");
    model.UpdateVolumes({{"internal", "Console storage", true, 800 * gb, 500 * gb}, {"usb", "USB Drive", false, 800 * gb, 500 * gb}}, "internal");
    model.UpdateInstalls({}, {{SteamId(10), 40 * gb, "internal", true}, {SteamId(20), 30 * gb, "internal", true},
                              {SteamId(30), 20 * gb, "internal", true}, {SteamId(40), 10 * gb, "internal", true},
                              {SteamId(50), 9 * gb, "internal", true}, {SteamId(60), 8 * gb, "usb", false},
                              {SteamId(70), 7 * gb, "internal", true}, {SteamId(80), 6 * gb, "internal", true}});
    const auto game = [](int id, const char* status) {
        LiveRuntimeGame runtime;
        runtime.game_id = SteamId(id);
        runtime.status = status;
        runtime.prepared = runtime.has_title = runtime.can_prepare = true;
        runtime.activity = TitleActivity::Stopped;
        return runtime;
    };
    auto stale = game(10, "Runtime kit update available");
    auto repair = game(20, "Needs repair");
    auto later = game(30, "Runtime kit update available");
    auto current = game(40, "Ready");
    current.ready = true;
    auto recreate = game(50, "Not prepared");
    recreate.setup_other_kit = true;
    auto unplugged = game(60, "Runtime kit update available");
    auto moving = game(70, "Needs repair");
    moving.moving = true;
    auto playing = game(80, "Runtime kit update available");
    playing.activity = TitleActivity::Running;
    const auto all = [&] { return std::vector<LiveRuntimeGame>{stale, repair, later, current, recreate, unplugged, moving, playing}; };
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, all());
    for (int i = 0; i < 6 && model.state().navigation.route != playden::homebrew::Route::Settings; ++i) model.action("r1");
    activate(model, "settings-installed");
    check(model.state().navigation.route == playden::homebrew::Route::ManageGames, "Manage installed games opens");
    while (model.state().navigation.manage_tab != playden::homebrew::ManageTab::Runtimes) check(model.action("r1"), "tabs go round");
    check(model.view().title == "Update to the new runtime kit", "the tab is Runtimes");

    const auto toggle = [&](int id) { return find_row(model, "manage-toggle-" + playden::ToKey(SteamId(id))); };
    check(toggle(10) && toggle(10)->enabled && toggle(10)->selected && toggle(10)->value == "Runtime kit" &&
              toggle(10)->subtitle == "Runtime kit update available · Console storage",
          "a stale title is listed, chosen, and says what changes");
    check(toggle(20) && toggle(20)->enabled && toggle(20)->selected && toggle(20)->value == "Repair", "a repair is listed too");
    check(!toggle(40), "a current game isn't listed");
    check(toggle(50) && !toggle(50)->enabled && toggle(50)->value == "Skipped" && toggle(50)->subtitle.find("Recreate") != std::string::npos,
          "only Recreate can fix this one, and the batch doesn't run it");
    check(toggle(60) && !toggle(60)->enabled && toggle(60)->subtitle.find("Drive disconnected") == 0, "an unplugged drive is skipped");
    check(toggle(70) && !toggle(70)->enabled && toggle(70)->subtitle.find("Moving") == 0, "a stopped move isn't repaired");
    check(toggle(80) && !toggle(80)->enabled && toggle(80)->subtitle == "Playing: close it to update", "a running game is skipped");
    const auto primary = find_row(model, "manage-primary");
    check(primary && primary->enabled && primary->title == "Update 3" && primary->action == "manage-runtimes", "Update counts the three");

    // Triangle runs this tab's Update, not the Updates tab's downloads. These aren't install jobs, so the Queue's
    // limit doesn't apply either.
    model.TakeMaintenanceRequests();
    check(model.action("triangle"), "Triangle starts it");
    check(model.TakeInstallRequests().empty(), "Triangle asks for no downloads");
    check(model.state().navigation.route == playden::homebrew::Route::Downloads, "it goes to Queue");
    auto sent = model.TakeMaintenanceRequests();
    check(sent.size() == 1 && sent[0].first == SteamId(10) && sent[0].second == MaintenanceKind::UpdateRuntime, "one game at a time");
    const auto& waiting = model.state().preparation_queue.waiting;
    check(std::find(waiting.begin(), waiting.end(), SteamId(20)) != waiting.end() &&
              std::find(waiting.begin(), waiting.end(), SteamId(30)) != waiting.end(),
          "Queue lists the games still to come");
    check(model.TakeMaintenanceRequests().empty(), "nothing else goes while it works");
    stale.status = "Preparing";
    stale.maintenance = MaintenanceKind::UpdateRuntime;
    stale.maintenance_running = true;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, all());
    check(model.TakeMaintenanceRequests().empty(), "nothing else goes while it prepares");

    stale.status = "Ready";
    stale.ready = true;
    stale.maintenance_running = false;
    stale.maintenance_ok = true;
    stale.maintenance_message = "Runtime kit updated.";
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, all());
    sent = model.TakeMaintenanceRequests();
    check(sent.size() == 1 && sent[0].first == SteamId(20) && sent[0].second == MaintenanceKind::Repair, "the repair is next");

    // Room runs short: the next game could cross the floor, so the rest stay as they are and the player can free some.
    repair.status = "Ready";
    repair.ready = true;
    repair.maintenance = MaintenanceKind::Repair;
    repair.maintenance_ok = true;
    repair.maintenance_message = "Repaired.";
    model.UpdateVolumes({{"internal", "Console storage", true, 800 * gb, 9 * gb}, {"usb", "USB Drive", false, 800 * gb, 500 * gb}}, "internal");
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, all());
    check(model.TakeMaintenanceRequests().empty(), "below the floor no other game starts");
    check(!model.state().navigation.modals.empty() && model.state().navigation.modals.back().title == "Runtime kit update stopped",
          "the player is told why it stopped");
    check(model.state().navigation.modals.back().body.find("2 of 3 games are done") != std::string::npos, "and how far it got");
    const auto& after = model.state().preparation_queue.waiting;
    check(std::find(after.begin(), after.end(), SteamId(30)) == after.end(), "Queue no longer lists the rest");
    activate(model, "runtime-batch-free");
    check(model.state().navigation.manage_tab == playden::homebrew::ManageTab::Uninstall, "Free up space opens Uninstall");

    // Room again: a game left over can be sent, and a failure says why and can go again.
    model.UpdateVolumes({{"internal", "Console storage", true, 800 * gb, 50 * gb}, {"usb", "USB Drive", false, 800 * gb, 500 * gb}}, "internal");
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, all());
    while (model.state().navigation.manage_tab != playden::homebrew::ManageTab::Runtimes) check(model.action("r1"), "tabs go round");
    check(toggle(30) && toggle(30)->enabled && !toggle(10) && !toggle(20), "only what is still due is listed");
    if (!toggle(30)->selected) activate(model, "manage-toggle-" + playden::ToKey(SteamId(30)));
    activate(model, "manage-primary");
    sent = model.TakeMaintenanceRequests();
    check(sent.size() == 1 && sent[0].first == SteamId(30), "the last one goes");
    later.maintenance = MaintenanceKind::UpdateRuntime;
    later.maintenance_message = "The runtime kit could not be updated.";
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, all());
    const auto notice = std::find_if(model.state().notices.begin(), model.state().notices.end(),
                                     [](const auto& item) { return item.id == "runtime-batch"; });
    check(notice != model.state().notices.end() && notice->message == "Runtime kit updated with problems", "the end says it wasn't all good");
    for (int i = 0; i < 6 && model.state().navigation.route != playden::homebrew::Route::Settings; ++i) model.action("r1");
    activate(model, "settings-installed");
    while (model.state().navigation.manage_tab != playden::homebrew::ManageTab::Runtimes) check(model.action("r1"), "tabs go round");
    check(toggle(30) && toggle(30)->enabled && toggle(30)->tone == "problem" &&
              toggle(30)->subtitle == "Failed: The runtime kit could not be updated.",
          "the failure stays on its row, ready to try again");

    // A refusal may pass (a game still closing), so it says why and can go again.
    later.maintenance.reset();
    later.maintenance_message.clear();
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, all());
    playden::homebrew::PreparationQueue refusing;
    refusing.refused[SteamId(30)] = "Close the game first.";
    model.UpdatePreparationQueue(refusing);
    check(toggle(30) && toggle(30)->enabled && toggle(30)->value == "Runtime kit" && toggle(30)->subtitle == "Refused: Close the game first.",
          "a refused game can be chosen again");
    model.UpdatePreparationQueue({});

    // Waiting games are looked at again when their turn comes: one that has since started stays on the tab.
    auto second = game(40, "Runtime kit update available");
    current = second;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, all());
    if (!toggle(30)->selected) activate(model, "manage-toggle-" + playden::ToKey(SteamId(30)));
    if (!toggle(40)->selected) activate(model, "manage-toggle-" + playden::ToKey(SteamId(40)));
    model.TakeMaintenanceRequests();
    check(model.action("triangle"), "Update goes again");
    sent = model.TakeMaintenanceRequests();
    check(sent.size() == 1, "one goes first");
    auto& first = sent[0].first == SteamId(30) ? later : current;
    auto& waiting_one = sent[0].first == SteamId(30) ? current : later;
    waiting_one.activity = TitleActivity::Running;
    first.status = "Ready";
    first.ready = true;
    first.maintenance = MaintenanceKind::UpdateRuntime;
    first.maintenance_running = false;
    first.maintenance_ok = true;
    first.maintenance_message = "Runtime kit updated.";
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, all());
    check(model.TakeMaintenanceRequests().empty(), "the game that started isn't sent");
}

// Queue: a waiting preparation's sheet cancels that game or every waiting one, and its last row only closes it.
// A game the Runtimes batch holds leaves the batch; one the runtime has queued is withdrawn there.
void live_queue_cancel_preparations(const std::filesystem::path& base) {
    using playden::GameId;
    using playden::homebrew::LiveRuntimeGame;
    using playden::homebrew::MaintenanceKind;
    using playden::homebrew::TitleActivity;
    constexpr std::int64_t kNow = 1'800'000'000;
    constexpr std::uint64_t gb = 1'000'000'000;
    auto model = make_live(base);
    model.SetWallClock(kNow);
    model.UpdateAccount({AuthState::SignedIn, "76561198000000002", "Owner", {}, {}, false});
    check(model.UpdateLibrary({{{SteamId(10), "Ten", "", "", ""}, {SteamId(20), "Twenty", "", "", ""}, {SteamId(30), "Thirty", "", "", ""},
                                {SteamId(40), "Forty", "", "", ""}, {SteamId(50), "Fifty", "", "", ""}},
                               false, {}, false, true, kNow}),
          "cancel: library delivered");
    model.UpdateVolumes({{"internal", "Console storage", true, 800 * gb, 500 * gb}}, "internal");
    model.UpdateInstalls({}, {{SteamId(10), 4 * gb, "internal", true}, {SteamId(20), 3 * gb, "internal", true},
                              {SteamId(30), 2 * gb, "internal", true}, {SteamId(40), 1 * gb, "internal", true},
                              {SteamId(50), 1 * gb, "internal", true}});
    const auto game = [](int id, const char* status) {
        LiveRuntimeGame runtime;
        runtime.game_id = SteamId(id);
        runtime.status = status;
        runtime.prepared = runtime.has_title = runtime.can_prepare = true;
        runtime.activity = TitleActivity::Stopped;
        return runtime;
    };
    auto first = game(10, "Runtime kit update available");
    auto ready = game(50, "Not prepared");
    ready.prepared = ready.has_title = false;
    const auto all = [&] {
        return std::vector<LiveRuntimeGame>{first, game(20, "Runtime kit update available"), game(30, "Runtime kit update available"),
                                            game(40, "Runtime kit update available"), ready};
    };
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, all());
    for (int i = 0; i < 6 && model.state().navigation.route != playden::homebrew::Route::Settings; ++i) model.action("r1");
    activate(model, "settings-installed");
    while (model.state().navigation.manage_tab != playden::homebrew::ManageTab::Runtimes) check(model.action("r1"), "cancel: tabs go round");
    (void)model.TakeMaintenanceRequests();
    check(model.action("triangle"), "cancel: the Runtimes batch starts");
    auto sent = model.TakeMaintenanceRequests();
    check(sent.size() == 1 && sent[0].first == SteamId(10), "cancel: the first game goes");
    // The runtime prepares the first game and has another game of its own waiting.
    first.status = "Preparing";
    first.maintenance = MaintenanceKind::UpdateRuntime;
    first.maintenance_running = true;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, all());
    model.UpdatePreparationQueue({SteamId(10), {SteamId(50)}, {}, {}});
    const auto waiting = [&] { return model.state().preparation_queue.waiting; };
    check((waiting() == std::vector<GameId>{SteamId(50), SteamId(20), SteamId(30), SteamId(40)}),
          "the runtime's waiting game comes first, then the batch");

    activate(model, "prep-30");
    check(find_row(model, "prep-cancel-30") && find_row(model, "prep-cancel-30")->title == "Cancel", "a waiting game offers Cancel");
    check(find_row(model, "prep-cancel-all") && find_row(model, "prep-cancel-all")->title == "Cancel all", "and Cancel all");
    const auto* close = find_row(model, "cancel");
    check(close && close->title == "Close", "the last row says Close: it only closes the sheet");
    check(std::find(model.view().legends.begin(), model.view().legends.end(), "Circle Close") != model.view().legends.end(),
          "and Circle says Close too");
    model.action("circle");
    check(waiting().size() == 4, "Close cancels nothing");

    activate(model, "prep-30");
    activate(model, "prep-cancel-30");
    check((waiting() == std::vector<GameId>{SteamId(50), SteamId(20), SteamId(40)}), "Cancel takes the game out of the queue");
    check(model.TakePrepareCancels().empty(), "a game only the batch held asks nothing of the runtime");
    {
        const auto running = std::find_if(model.state().notices.begin(), model.state().notices.end(),
                                          [](const auto& item) { return item.id == "runtime-batch"; });
        check(running != model.state().notices.end() && running->detail == "0 of 3 games", "the running notice counts the smaller total");
    }
    check(model.state().navigation.focus_key == "queue-preparation", "focus goes to the section heading");

    activate(model, "prep-50");
    activate(model, "prep-cancel-50");
    check(model.TakePrepareCancels() == std::vector<GameId>{SteamId(50)}, "a game the runtime queued is withdrawn there");
    check((waiting() == std::vector<GameId>{SteamId(20), SteamId(40)}), "and leaves the list at once");
    model.UpdatePreparationQueue({SteamId(10), {SteamId(50)}, {}, {}});
    check((waiting() == std::vector<GameId>{SteamId(20), SteamId(40)}), "a snapshot from before the withdrawal doesn't bring it back");
    model.UpdatePreparationQueue({SteamId(10), {}, {}, {}});
    model.UpdatePreparationQueue({SteamId(10), {SteamId(50)}, {}, {}});
    check((waiting() == std::vector<GameId>{SteamId(50), SteamId(20), SteamId(40)}), "queued again later, it is listed again");
    model.UpdatePreparationQueue({SteamId(10), {}, {}, {}});

    activate(model, "prep-active-10");
    check(find_row(model, "prep-cancel-all") && !find_row(model, "prep-cancel-10"),
          "the game being prepared can't be canceled, but its sheet offers Cancel all for the rest");
    activate(model, "prep-cancel-all");
    check(waiting().empty(), "Cancel all empties the waiting list");
    check(model.TakePrepareCancels().empty(), "with nothing of the runtime's waiting");

    // The game being prepared finishes; the batch ends there.
    first.status = "Ready";
    first.ready = true;
    first.maintenance_running = false;
    first.maintenance_ok = true;
    first.maintenance_message = "Runtime kit updated.";
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, all());
    check(model.TakeMaintenanceRequests().empty(), "no canceled game is sent");
    const auto notice = std::find_if(model.state().notices.begin(), model.state().notices.end(),
                                     [](const auto& item) { return item.id == "runtime-batch"; });
    check(notice != model.state().notices.end() && notice->message == "Runtime kit updated" && notice->detail == "1 game",
          "the end counts only the game that was updated");
}

// Pause all in Queue › Preparation (#880): the game being prepared finishes ("Pausing after this game"), then the
// section says Paused; waiting games keep their order and a game that joins waits too; Resume all stays reachable
// with nothing waiting; a Runtimes batch sends no next game while paused; a quit doesn't wait for a paused queue.
void live_queue_pause_preparations(const std::filesystem::path& base) {
    using playden::GameId;
    using playden::homebrew::LiveRuntimeGame;
    using playden::homebrew::MaintenanceKind;
    using playden::homebrew::Route;
    using playden::homebrew::TitleActivity;
    constexpr std::int64_t kNow = 1'800'000'000;
    constexpr std::uint64_t gb = 1'000'000'000;
    auto model = make_live(base);
    model.SetWallClock(kNow);
    model.UpdateAccount({AuthState::SignedIn, "76561198000000002", "Owner", {}, {}, false});
    check(model.UpdateLibrary({{{SteamId(10), "Ten", "", "", ""}, {SteamId(20), "Twenty", "", "", ""}, {SteamId(30), "Thirty", "", "", ""},
                                {SteamId(40), "Forty", "", "", ""}, {SteamId(50), "Fifty", "", "", ""}},
                               false, {}, false, true, kNow}),
          "pause: library delivered");
    model.UpdateVolumes({{"internal", "Console storage", true, 800 * gb, 500 * gb}}, "internal");
    model.UpdateInstalls({}, {{SteamId(10), 4 * gb, "internal", true}, {SteamId(20), 3 * gb, "internal", true},
                              {SteamId(30), 2 * gb, "internal", true}, {SteamId(40), 1 * gb, "internal", true},
                              {SteamId(50), 1 * gb, "internal", true}});
    const auto game = [](int id, const char* status) {
        LiveRuntimeGame runtime;
        runtime.game_id = SteamId(id);
        runtime.status = status;
        runtime.prepared = runtime.has_title = runtime.can_prepare = true;
        runtime.activity = TitleActivity::Stopped;
        return runtime;
    };
    // The Runtimes batch: 40 and 50 get the new runtime kit, one at a time.
    auto forty = game(40, "Runtime kit update available");
    auto fifty = game(50, "Runtime kit update available");
    auto ten = game(10, "Preparing");
    auto twenty = game(20, "Not prepared");
    twenty.prepared = twenty.has_title = false;
    twenty.queued = true;
    auto thirty = twenty;
    thirty.game_id = SteamId(30);
    const auto all = [&] { return std::vector<LiveRuntimeGame>{ten, twenty, thirty, forty, fifty}; };
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, all());
    model.UpdatePreparationQueue({SteamId(10), {SteamId(20)}, {}, {}});
    for (int i = 0; i < 6 && model.state().navigation.route != Route::Downloads; ++i) model.action("r1");
    check(model.state().navigation.route == Route::Downloads, "pause: R1 reaches the Queue");

    activate(model, "prep-active-10");
    check(find_row(model, "prep-pause-all") && find_row(model, "prep-pause-all")->title == "Pause all" &&
              !find_row(model, "prep-resume-all"),
          "pause: the game being prepared offers Pause all");
    activate(model, "prep-pause-all");
    check(model.state().preparation_paused, "pause: Pause all pauses the queue");
    check(model.state().navigation.modals.empty(), "pause: the sheet closes");
    const auto heading = [&] { const auto* row = find_row(model, "queue-preparation"); return row ? row->value : std::string(); };
    check(heading().rfind("Pausing after this game", 0) == 0, "pause: the heading says it pauses after this game");
    check(find_row(model, "prep-active-10") && find_row(model, "prep-active-10")->value == "Pausing after this game",
          "pause: so does the card");
    check(find_row(model, "prep-20") && find_row(model, "prep-20")->value == "Paused", "pause: a waiting game says Paused");
    check(!find_row(model, "prep-paused"), "pause: no paused row while a game is still being prepared");
    check(model.view().subtitle.find("Preparation pausing") != std::string::npos, "pause: the Queue's summary says so");

    // 10 finishes; 30 finished downloading and joins the queue, after 20.
    ten.status = "Ready";
    ten.ready = true;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, all());
    model.UpdatePreparationQueue({std::nullopt, {SteamId(20), SteamId(30)}, {}, {}});
    check(heading().rfind("Paused", 0) == 0, "paused: the heading says Paused once the game is done");
    const auto* paused_row = find_row(model, "prep-paused");
    check(paused_row && paused_row->value == "Paused" && paused_row->subtitle == "The waiting games start when you resume",
          "paused: a row says the preparation is paused");
    check(find_row(model, "prep-30") && find_row(model, "prep-30")->value == "Paused", "paused: a game that joins waits too");
    check((model.state().preparation_queue.waiting == std::vector<GameId>{SteamId(20), SteamId(30)}),
          "paused: the waiting games keep their order");
    activate(model, "prep-30");
    check(find_row(model, "prep-resume-all") && find_row(model, "prep-resume-all")->title == "Resume all" &&
              !find_row(model, "prep-pause-all"),
          "paused: a waiting game offers Resume all");
    model.action("circle");

    // Prepare next on a paused queue says it starts on resume.
    activate(model, "prep-30");
    activate(model, "prep-next-30");
    check((model.TakePrepareNextRequests() == std::vector<GameId>{SteamId(30)}), "paused: Prepare next still reorders");
    {
        const auto next = std::find_if(model.state().notices.begin(), model.state().notices.end(),
                                       [](const auto& item) { return item.id == "prepare-next"; });
        check(next != model.state().notices.end() && next->detail == "It starts first when you resume",
              "paused: Prepare next says it starts on resume");
    }
    model.UpdatePreparationQueue({std::nullopt, {SteamId(30), SteamId(20)}, {}, {}});

    // The game page of a waiting game says it is paused, and how to go on.
    activate(model, "prep-20");
    activate(model, "prep-open-20");
    check(model.state().navigation.route == Route::Details, "paused: Game details opens the page");
    check(find_row(model, "details-setup") && find_row(model, "details-setup")->value == "Paused",
          "paused: the page's Setup says Paused");
    check(find_row(model, "details-hint") &&
              find_row(model, "details-hint")->title.find("Preparation is paused. Resume all in Queue sets it up.") != std::string::npos,
          "paused: and says how to resume");
    model.action("circle");
    for (int i = 0; i < 6 && model.state().navigation.route != Route::Downloads; ++i) model.action("r1");

    // Cancel all from the paused row: nothing waits, yet Resume all stays reachable.
    activate(model, "prep-paused");
    check(find_row(model, "prep-resume-all") && find_row(model, "prep-cancel-all"), "paused row: Resume all and Cancel all");
    activate(model, "prep-cancel-all");
    check((model.TakePrepareCancels() == std::vector<GameId>{SteamId(30), SteamId(20)}), "paused row: Cancel all withdraws both");
    model.UpdatePreparationQueue({std::nullopt, {}, {}, {}});
    paused_row = find_row(model, "prep-paused");
    check(paused_row && paused_row->subtitle == "Games that finish downloading wait here until you resume",
          "paused: with nothing waiting the row stays, to resume from");
    check(model.state().preparation_paused, "paused: emptying the queue keeps the pause");

    // A Runtimes batch started while paused sends nothing; its games wait in the queue.
    for (int i = 0; i < 6 && model.state().navigation.route != Route::Settings; ++i) model.action("r1");
    activate(model, "settings-installed");
    while (model.state().navigation.manage_tab != playden::homebrew::ManageTab::Runtimes) check(model.action("r1"), "batch: tabs go round");
    (void)model.TakeMaintenanceRequests();
    check(model.action("triangle"), "batch: the Runtimes batch starts");
    check(model.TakeMaintenanceRequests().empty(), "batch: a paused queue sends no game");
    check((model.state().preparation_queue.waiting == std::vector<GameId>{SteamId(50), SteamId(40)}), "batch: both wait in the queue");

    // Resume all from the paused row: the batch starts.
    for (int i = 0; i < 6 && model.state().navigation.route != Route::Downloads; ++i) model.action("r1");
    activate(model, "prep-paused");
    activate(model, "prep-resume-all");
    check(!model.state().preparation_paused, "resume: Resume all ends the pause");
    check(!find_row(model, "prep-paused"), "resume: the paused row goes");
    auto sent = model.TakeMaintenanceRequests();
    check(sent.size() == 1 && sent[0].first == SteamId(50), "resume: the batch sends its first game");
    check(find_row(model, "prep-40") && find_row(model, "prep-40")->value != "Paused", "resume: waiting games no longer say Paused");
    fifty.status = "Preparing";
    fifty.maintenance = MaintenanceKind::UpdateRuntime;
    fifty.maintenance_running = true;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, all());
    model.UpdatePreparationQueue({SteamId(50), {}, {}, {}});

    // Paused while 50 runs: 50 finishes, and the batch sends no next game until Resume all.
    activate(model, "prep-active-50");
    activate(model, "prep-pause-all");
    fifty.status = "Ready";
    fifty.ready = true;
    fifty.maintenance_running = false;
    fifty.maintenance_ok = true;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, all());
    model.UpdatePreparationQueue({std::nullopt, {}, {}, {}});
    check(model.TakeMaintenanceRequests().empty(), "batch: a paused queue sends no next game");
    check((model.state().preparation_queue.waiting == std::vector<GameId>{SteamId(40)}), "batch: 40 waits in the queue");
    {
        const auto notice = std::find_if(model.state().notices.begin(), model.state().notices.end(),
                                         [](const auto& item) { return item.id == "runtime-batch"; });
        check(notice != model.state().notices.end() && notice->message == "Runtime kit update paused" &&
                  notice->detail == "1 of 2 games · Resume all in Queue continues",
              "batch: its notice says it is paused and counts the game done");
    }
    activate(model, "prep-paused");
    activate(model, "prep-resume-all");
    sent = model.TakeMaintenanceRequests();
    check(sent.size() == 1 && sent[0].first == SteamId(40), "resume: the batch sends its next game");

    // Paused with a game waiting and none being prepared, a quit to Home doesn't wait for the queue.
    model.UpdatePreparationQueue({std::nullopt, {SteamId(20)}, {}, {}});
    activate(model, "prep-20");
    activate(model, "prep-pause-all");
    model.RequestQuit();
    check(model.state().quit_requested && !model.state().quit_waiting, "quit: a paused queue lets Playden quit at once");
}

// A GOG game that finishes installing while Preparation is paused (#880) waits like a Steam game, with only GOG signed
// in: its row and its game page say Paused and how to go on, and Resume all lets it start.
void live_queue_pause_gog_preparation(const std::filesystem::path& base) {
    using playden::GameId;
    using playden::Store;
    using playden::homebrew::LiveRuntimeGame;
    using playden::homebrew::TitleActivity;
    constexpr std::int64_t kNow = 1'800'000'000;
    constexpr std::uint64_t gb = 1'000'000'000;
    const auto witcher = GameId::Gog(1207658924), gwent = GameId::Gog(1207658925);
    const auto witcher_key = playden::ToKey(witcher), gwent_key = playden::ToKey(gwent);
    auto model = make_live(base);
    model.SetWallClock(kNow);
    model.SetGogStoreEnabled(true);
    model.UpdateVolumes({{"internal", "Console storage", true, 800 * gb, 500 * gb}}, "internal");
    AccountUpdate gog;
    gog.store = Store::kGog;
    gog.authentication = AuthState::SignedIn;
    gog.id = "8000000000000abc";
    gog.display_name = "Synthetic GOG";
    model.UpdateAccount(gog);
    playden::homebrew::LibraryUpdate library;
    library.games = {playden::GameSummary{witcher, "Witcher", {}, {}, {}}, playden::GameSummary{gwent, "Gwent", {}, {}, {}}};
    library.source = Store::kGog;
    library.retrieved_at = kNow;
    check(model.UpdateLibrary(library), "gog pause: GOG's library delivered");
    model.UpdateInstalls({}, {{witcher, 10 * gb, "internal"}, {gwent, 2 * gb, "internal"}});
    const auto waiting = [](GameId id) {
        LiveRuntimeGame runtime;
        runtime.game_id = id;
        runtime.status = "Not prepared";
        runtime.can_prepare = runtime.queued = true;
        runtime.activity = TitleActivity::Stopped;
        return runtime;
    };
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {waiting(witcher), waiting(gwent)});
    model.UpdatePreparationQueue({std::nullopt, {witcher}, {}, {}});
    for (int i = 0; i < 6 && model.state().navigation.route != Route::Downloads; ++i) model.action("r1");
    check(model.state().navigation.route == Route::Downloads, "gog pause: R1 reaches the Queue");

    activate(model, "prep-" + witcher_key);
    activate(model, "prep-pause-all");
    check(model.state().preparation_paused, "gog pause: Pause all from a GOG game pauses the queue");
    // Gwent finishes installing and joins the queue behind Witcher; both wait.
    model.UpdatePreparationQueue({std::nullopt, {witcher, gwent}, {}, {}});
    check(find_row(model, "prep-paused") && find_row(model, "prep-paused")->subtitle == "The waiting games start when you resume",
          "gog pause: the paused row shows");
    check(find_row(model, "prep-" + witcher_key) && find_row(model, "prep-" + witcher_key)->value == "Paused" &&
              find_row(model, "prep-" + gwent_key) && find_row(model, "prep-" + gwent_key)->value == "Paused",
          "gog pause: both GOG games say Paused");

    activate(model, "prep-" + gwent_key);
    activate(model, "prep-open-" + gwent_key);
    check(model.state().navigation.route == Route::Details, "gog pause: Game details opens the GOG game's page");
    check(find_row(model, "details-setup") && find_row(model, "details-setup")->value == "Paused",
          "gog pause: the page's Setup says Paused");
    check(find_row(model, "details-hint") &&
              find_row(model, "details-hint")->title.find("Preparation is paused. Resume all in Queue sets it up.") != std::string::npos,
          "gog pause: and says how to resume");
    model.action("circle");
    for (int i = 0; i < 6 && model.state().navigation.route != Route::Downloads; ++i) model.action("r1");

    activate(model, "prep-paused");
    activate(model, "prep-resume-all");
    check(!model.state().preparation_paused, "gog resume: Resume all ends the pause");
    check(!find_row(model, "prep-paused") && find_row(model, "prep-" + witcher_key) &&
              find_row(model, "prep-" + witcher_key)->value == "Up next",
          "gog resume: the first GOG game is up next");
}

// The runtime kit prompt: once per kit, only when a kit update is due, and never over What's new or another dialog.
void live_runtime_prompt(const std::filesystem::path& base) {
    using playden::homebrew::LiveRuntimeGame;
    using playden::homebrew::MaintenanceKind;
    using playden::homebrew::TitleActivity;
    constexpr std::int64_t kNow = 1'800'000'000;
    constexpr std::uint64_t gb = 1'000'000'000;
    auto model = make_live(base);
    check(model.ApplyPreferences(model.BeginPreferencesLoad(), {playden::Preferences{}, playden::PreferencesLoadStatus::kDefaultMissing, ""}),
          "prompt: preferences loaded");
    model.SetWallClock(kNow);
    model.UpdateAccount({AuthState::SignedIn, "76561198000000002", "Owner", {}, {}, false});
    check(model.UpdateLibrary({{{SteamId(10), "Ten", "", "", ""}, {SteamId(20), "Twenty", "", "", ""}}, false, {}, false, true, kNow}), "prompt: library");
    model.UpdateVolumes({{"internal", "Console storage", true, 800 * gb, 500 * gb}}, "internal");
    model.UpdateInstalls({}, {{SteamId(10), 40 * gb, "internal", true}, {SteamId(20), 30 * gb, "internal", true}});
    const auto game = [](int id, const char* status) {
        LiveRuntimeGame runtime;
        runtime.game_id = SteamId(id);
        runtime.status = status;
        runtime.prepared = runtime.has_title = runtime.can_prepare = true;
        runtime.activity = TitleActivity::Stopped;
        return runtime;
    };
    const auto open_title = [&]() {
        const auto& modals = model.state().navigation.modals;
        return modals.empty() ? std::string() : modals.back().title;
    };
    const std::string kit_a(64, 'a'), kit_b(64, 'b');
    playden::homebrew::LiveKitInfo kit;
    kit.manifest_sha256 = kit_a;
    model.SetKitInfo(kit);

    // A repair alone says nothing about the kit.
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {game(10, "Needs repair"), game(20, "Ready")});
    check(open_title().empty(), "a repair alone doesn't ask");
    check(model.ExportPreferences().runtime_prompt_kit.empty(), "and isn't recorded as asked");

    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {game(10, "Needs repair"), game(20, "Runtime kit update available")});
    check(open_title() == "Update games to the new runtime kit?", "a kit update asks");
    {
        const auto* button = find_row(model, "runtime-prompt-update");
        check(button && button->title == "Update 2 games", "the prompt's button counts the kit update and the repair");
        check(model.state().navigation.modals.back().body.find("Nothing is downloaded from Steam") != std::string::npos,
              "the prompt says this isn't a Steam update");
    }
    check(model.state().navigation.modals.back().body.find("1 game uses an older version of the runtime kit, and 1 needs a repair") == 0, "with what is due");
    check(model.state().navigation.modals.back().body.find("USB games") == std::string::npos, "and no promise about USB drives");
    check(model.state().navigation.modals.back().focused_action == 0, "Later has the focus: a stray Cross starts nothing");
    check(model.ExportPreferences().runtime_prompt_kit.empty(), "not recorded until it is answered: closing Playden asks again");
    activate(model, "ready-later");
    check(open_title().empty() && model.TakeMaintenanceRequests().empty(), "Later changes nothing");
    check(model.ExportPreferences().runtime_prompt_kit == kit_a, "Later records the kit");
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {game(10, "Needs repair"), game(20, "Runtime kit update available")});
    check(open_title().empty(), "once per kit");

    // The next kit asks again; its button takes every game that can go, and says how many.
    kit.manifest_sha256 = kit_b;
    model.SetKitInfo(kit);
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {game(10, "Runtime kit update available"), game(20, "Runtime kit update available")});
    check(open_title() == "Update games to the new runtime kit?", "a new kit asks again");
    // Circle answers it too, and a kit the player answered doesn't ask again.
    check(model.action("circle"), "Circle closes the prompt");
    check(open_title().empty() && model.ExportPreferences().runtime_prompt_kit == kit_b, "Circle records the kit");
    const std::string kit_c(64, 'c');
    kit.manifest_sha256 = kit_c;
    model.SetKitInfo(kit);
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {game(10, "Runtime kit update available"), game(20, "Runtime kit update available")});
    check(open_title() == "Update games to the new runtime kit?", "the next kit asks");
    activate(model, "runtime-prompt-update");
    check(model.ExportPreferences().runtime_prompt_kit == kit_c, "Update records the kit");
    const auto sent = model.TakeMaintenanceRequests();
    check(sent.size() == 1 && sent[0].second == MaintenanceKind::UpdateRuntime, "Update all starts the batch");
    check(model.state().navigation.route == playden::homebrew::Route::Downloads, "and goes to Queue");
}

void live_runtime_prompt_survives_library(const std::filesystem::path& base) {
    using playden::homebrew::LiveRuntimeGame;
    using playden::homebrew::TitleActivity;
    constexpr std::int64_t kNow = 1'800'000'000;
    constexpr std::uint64_t gb = 1'000'000'000;
    auto model = make_live(base);
    check(model.ApplyPreferences(model.BeginPreferencesLoad(), {playden::Preferences{}, playden::PreferencesLoadStatus::kDefaultMissing, ""}),
          "library prompt: preferences loaded");
    model.SetWallClock(kNow);
    model.UpdateAccount({AuthState::SignedIn, "76561198000000002", "Owner", {}, {}, false});
    check(model.UpdateLibrary({{{SteamId(10), "Ten", "", "", ""}, {SteamId(20), "Twenty", "", "", ""}}, false, {}, false, true, kNow}), "library prompt: library");
    model.UpdateVolumes({{"internal", "Console storage", true, 800 * gb, 500 * gb}}, "internal");
    model.UpdateInstalls({}, {{SteamId(10), 40 * gb, "internal", true}, {SteamId(20), 30 * gb, "internal", true}});
    playden::homebrew::LiveKitInfo kit;
    kit.manifest_sha256 = std::string(64, 'a');
    model.SetKitInfo(kit);
    LiveRuntimeGame runtime;
    runtime.game_id = SteamId(10);
    runtime.status = "Runtime kit update available";
    runtime.prepared = runtime.has_title = runtime.can_prepare = true;
    runtime.activity = TitleActivity::Stopped;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {runtime});
    const auto& modals = model.state().navigation.modals;
    check(!modals.empty() && modals.back().title == "Update games to the new runtime kit?", "library prompt: asks");
    check(model.UpdateLibrary({{{SteamId(30), "Thirty", "", "", ""}}, false, {}, false, true, kNow}), "library prompt: replaced");
    check(!modals.empty() && modals.back().title == "Update games to the new runtime kit?", "a library refresh leaves the prompt open");
    check(model.ExportPreferences().runtime_prompt_kit.empty(), "and doesn't answer it");
}

void live_settings_manage_rows(const std::filesystem::path& base) {
    using playden::homebrew::ManageTab;
    constexpr std::int64_t kNow = 1'800'000'000;
    constexpr std::uint64_t kAccount = 76561198000000004ull;
    constexpr std::uint64_t gb = 1'000'000'000;
    auto model = make_live(base);
    model.SetWallClock(kNow);
    model.UpdateAccount({AuthState::SignedIn, std::to_string(kAccount), "Owner", {}, {}, false});
    check(model.UpdateLibrary({{{SteamId(10), "Portal", "", "", ""}, {SteamId(20), "Stray", "", "", ""},
                                {SteamId(30), "Tunic", "", "", ""}}, false, {}, false, true, kNow}),
          "settings rows: library delivered");
    for (int i = 0; i < 6 && model.state().navigation.route != Route::Settings; ++i) model.action("r1");
    const auto value = [&model](const char* key) {
        const auto* row = find_row(model, key);
        return row ? row->value : std::string("(missing)");
    };
    const auto subtitle = [&model](const char* key) {
        const auto* row = find_row(model, key);
        return row ? row->subtitle : std::string("(missing)");
    };

    // Nothing installed: both rows say so and open nothing.
    check(value("settings-installed") == "None" && !find_row(model, "settings-installed")->enabled &&
              value("settings-game-updates") == "None" && !find_row(model, "settings-game-updates")->enabled,
          "settings rows: nothing installed");

    model.UpdateInstalls({}, {{SteamId(10), 10 * gb, "internal"}, {SteamId(20), 20 * gb, "internal"},
                              {SteamId(30), 30 * gb, "internal"}});
    check(find_row(model, "settings-installed")->title == "Manage installed games", "settings rows: the Storage row's name");
    // Before the account's saved check is read, the row waits quietly.
    model.BeginUpdateCheckLoad(kAccount);
    check(value("settings-game-updates").empty(), "settings rows: no value before the saved check is read");
    // Never checked.
    model.ApplyUpdateCheck(kAccount, std::nullopt);
    check(value("settings-installed") == "3 games · 60.0 GB" && value("settings-game-updates") == "Not checked",
          "settings rows: never checked");
    check(!model.TakeUpdateCheckRequest(), "settings rows: showing them doesn't ask Steam");

    // Opening Game updates goes to the Updates tab and starts the day's check; Checking N of M follows it.
    activate(model, "settings-game-updates");
    check(model.state().navigation.route == Route::ManageGames && model.state().navigation.manage_tab == ManageTab::Updates,
          "settings rows: Game updates opens the Updates tab");
    check(model.TakeUpdateCheckRequest(), "settings rows: opening it starts a check when none is saved");
    model.action("circle");
    check(model.state().navigation.route == Route::Settings && model.state().navigation.focus_key == "settings-game-updates",
          "settings rows: Circle comes back to the row");
    check(value("settings-game-updates") == "Checking…", "settings rows: checking, nothing counted yet");
    model.UpdateCheckProgress(32, 24, 40);
    check(value("settings-game-updates") == "Checking 24 of 40…", "settings rows: checking with progress");

    // Found: two updates, their sizes not measured yet.
    model.UpdateAppDetails(SteamId(10), 1, 1, true, {}, {}, {}, playden::homebrew::GameUpdate{true, false, 0, 0, 11});
    model.UpdateAppDetails(SteamId(20), 1, 1, true, {}, {}, {}, playden::homebrew::GameUpdate{false, true, 0, 0, 21});
    model.FinishUpdateCheck(false);
    check(value("settings-game-updates") == "2 updates" && subtitle("settings-game-updates") == "Checked just now",
          "settings rows: updates found");
    // Each update's size is asked once; one for another target than the saved update's is dropped.
    auto sizes = model.TakeUpdateSizeChecks();
    check(sizes == std::vector<playden::GameId>{SteamId(10), SteamId(20)} && model.TakeUpdateSizeChecks().empty(),
          "settings rows: each update's size is asked once");
    check(!model.UpdateMeasuredUpdate(SteamId(10), true, 11, 2'100'000'000, 2'500'000'000), "settings rows: a size is kept");
    check(model.UpdateMeasuredUpdate(SteamId(20), true, 99, 200'000'000, 200'000'000),
          "settings rows: a size for a newer update asks Steam about the game again");
    check(value("settings-game-updates") == "2 updates" && model.TakeUpdateSizeChecks().empty(),
          "settings rows: a size for another update isn't used or asked again");
    // Steam answers for the game again (the same update): its size is asked again, and a size stays with its update.
    model.UpdateAppDetails(SteamId(20), 1, 1, true, {}, {}, {}, playden::homebrew::GameUpdate{false, true, 0, 0, 21});
    model.UpdateAppDetails(SteamId(10), 1, 1, true, {}, {}, {}, playden::homebrew::GameUpdate{true, false, 0, 0, 11});
    sizes = model.TakeUpdateSizeChecks();
    check(sizes == std::vector<playden::GameId>{SteamId(20)}, "settings rows: Steam's answer asks an unmeasured size again");
    model.UpdateMeasuredUpdate(SteamId(20), true, 21, 200'000'000, 200'000'000);
    check(value("settings-game-updates") == "2 updates · 2.3 GB", "settings rows: measured sizes add up");
    check(model.state().update_check.games.at(SteamId(10)).staged_bytes == 2'500'000'000 &&
              model.ExportUpdateCheck().games.at(SteamId(10)).sized,
          "settings rows: the staged bytes are kept and saved");
    check(value("settings-installed") == "3 games · 60.0 GB · 2 updates", "settings rows: Storage counts the updates");
    model.SetWallClock(kNow + 2 * 60 * 60);
    check(subtitle("settings-game-updates") == "Checked 2 h ago", "settings rows: when it was checked");

    // Opening Manage installed games goes to Uninstall; checked 2 hours ago, it doesn't ask again.
    activate(model, "settings-installed");
    check(model.state().navigation.route == Route::ManageGames && model.state().navigation.manage_tab == ManageTab::Uninstall,
          "settings rows: Manage installed games opens the Uninstall tab");
    check(!model.TakeUpdateCheckRequest(), "settings rows: a recent check isn't asked again");
    model.action("circle");

    // Steam unreachable: the row says so and the saved updates stay counted on Storage.
    check(model.action("update-check") && model.TakeUpdateCheckRequest(), "settings rows: check again");
    model.FinishUpdateCheck(true);
    check(value("settings-game-updates") == "Couldn't check" &&
              subtitle("settings-game-updates") == "Steam didn't answer · last checked 2 h ago",
          "settings rows: couldn't check");
    check(value("settings-installed") == "3 games · 60.0 GB · 2 updates", "settings rows: the last result is kept");

    // Nothing new: Up to date, and Storage shows no update part.
    model.action("update-check");
    check(model.TakeUpdateCheckRequest(), "settings rows: checked again");
    model.UpdateAppDetails(SteamId(10), 1, 1, true, {}, {}, {}, {});
    model.UpdateAppDetails(SteamId(20), 1, 1, true, {}, {}, {}, {});
    model.FinishUpdateCheck(false);
    check(value("settings-game-updates") == "Up to date" && value("settings-installed") == "3 games · 60.0 GB",
          "settings rows: up to date");

    // One update is singular.
    model.UpdateAppDetails(SteamId(30), 1, 1, true, {}, {}, {}, playden::homebrew::GameUpdate{true, false, 48'000'000, 48'000'000, 5, true});
    check(value("settings-game-updates") == "1 update · 48 MB" && value("settings-installed") == "3 games · 60.0 GB · 1 update",
          "settings rows: one update");
}


// An installed Epic game with Epic off (no epic-store line: nothing calls SetEpicStoreEnabled) is on no Manage list:
// without Epic's runner its files can't be deleted, so Uninstall would remove only its title. With Epic on it's listed.
void live_manage_hides_epic_without_the_store(const std::filesystem::path& base) {
    constexpr std::int64_t kNow = 1'800'000'000;
    constexpr std::uint64_t gb = 1'000'000'000;
    const auto epic = playden::GameId::Epic("7f3c2a1b9d8e4f60a1b2c3d4e5f60718");
    check(epic.valid(), "epic manage: the Epic id is valid");
    for (const bool enabled : {false, true}) {
        auto model = make_live(base / (enabled ? "on" : "off"));
        if (enabled) model.SetEpicStoreEnabled(true);
        model.SetWallClock(kNow);
        model.UpdateAccount({AuthState::SignedIn, "76561198000000002", "Owner", {}, {}, false});
        check(model.UpdateLibrary({{{SteamId(10), "Portal", "", "", ""}}, false, {}, false, true, kNow}),
              "epic manage: library delivered");
        model.UpdateVolumes({{"internal", "Console storage", true, 800 * gb, 80 * gb}}, "internal");
        model.UpdateInstalls({}, {{SteamId(10), 10 * gb, "internal"}, {epic, 5 * gb, "internal"}});
        for (int i = 0; i < 6 && model.state().navigation.route != Route::Settings; ++i) model.action("r1");
        activate(model, "settings-installed");
        check(model.state().navigation.route == Route::ManageGames && find_row(model, "manage-toggle-10"),
              "epic manage: Uninstall lists the Steam game");
        check((find_row(model, "manage-toggle-" + playden::ToKey(epic)) != nullptr) == enabled,
              enabled ? "epic manage: with Epic on, Uninstall lists the Epic game"
                      : "epic manage: without Epic, Uninstall leaves the Epic game out");
    }
}

// Uninstall's Drive narrows the list to one drive's games (imported ones too), to free room on that drive: All
// drives, then each connected drive with games, then All drives again. Games off the list leave the selection.
void live_manage_uninstall_drive(const std::filesystem::path& base) {
    using playden::homebrew::ManageTab;
    constexpr std::int64_t kNow = 1'800'000'000;
    constexpr std::uint64_t gb = 1'000'000'000;
    auto model = make_live(base);
    model.SetWallClock(kNow);
    model.UpdateAccount({AuthState::SignedIn, "76561198000000002", "Owner", {}, {}, false});
    check(model.UpdateLibrary({{{SteamId(10), "Portal", "", "", ""}, {SteamId(20), "Stray", "", "", ""},
                                {SteamId(30), "Tunic", "", "", ""}},
                               false, {}, false, true, kNow}),
          "uninstall drive: library delivered");
    const auto imported = playden::GameId::Local("6d1f3a52-0c55-4f3e-9b2a-5d1c7e0a9f11");
    model.UpdateVolumes({{"internal", "Console storage", true, 800 * gb, 80 * gb},
                         {"m2", "M.2 SSD", true, 1000 * gb, 100 * gb},
                         {"usb", "USB Drive", true, 1000 * gb, 0}}, "internal");
    model.UpdateInstalls({}, {{SteamId(10), 10 * gb, "internal"}, {SteamId(20), 20 * gb, "m2"},
                              {SteamId(30), 30 * gb, "internal"}, {imported, 5 * gb, "m2"}});
    for (int i = 0; i < 6 && model.state().navigation.route != Route::Settings; ++i) model.action("r1");
    activate(model, "settings-installed");
    const auto& navigation = model.state().navigation;
    check(navigation.route == Route::ManageGames && navigation.manage_tab == ManageTab::Uninstall, "uninstall drive: opens on Uninstall");
    const auto* drive = find_row(model, "manage-uninstall-from");
    check(drive && drive->enabled && drive->value == "All drives" && find_row(model, "manage-toggle-10") &&
              find_row(model, "manage-toggle-20"),
          "uninstall drive: Drive starts on All drives and lists every game");
    check(!find_row(model, "manage-move-from") && !find_row(model, "manage-move-to"), "uninstall drive: no Move rows");

    // Checked games on another drive leave the selection when Drive narrows the list.
    activate(model, "manage-toggle-10");
    activate(model, "manage-toggle-20");
    activate(model, "manage-uninstall-from");
    check(find_row(model, "manage-uninstall-from")->value == "Console storage" && find_row(model, "manage-toggle-10") &&
              find_row(model, "manage-toggle-30") && !find_row(model, "manage-toggle-20"),
          "uninstall drive: Console storage lists only its games");
    check(navigation.focus_key == "manage-uninstall-from", "uninstall drive: focus stays on Drive");
    check(model.view().footer == "1 selected · frees 10.0 GB on Console storage", "uninstall drive: the footer names the drive");
    activate(model, "manage-uninstall-from");
    check(find_row(model, "manage-uninstall-from")->value == "M.2 SSD" && find_row(model, "manage-toggle-20") &&
              find_row(model, "manage-toggle-" + playden::ToKey(imported)) && !find_row(model, "manage-toggle-10") &&
              !find_row(model, "manage-toggle-20")->selected,
          "uninstall drive: M.2 SSD lists its games, imported ones too; the earlier choices are gone");
    activate(model, "manage-uninstall-from");
    check(find_row(model, "manage-uninstall-from")->value == "All drives" && find_row(model, "manage-toggle-10") &&
              find_row(model, "manage-toggle-20"),
          "uninstall drive: an empty drive is skipped and the cycle goes back to All drives");

    // Select all checks only the listed drive's games.
    activate(model, "manage-uninstall-from");
    activate(model, "manage-uninstall-from");
    check(find_row(model, "manage-uninstall-from")->value == "M.2 SSD", "uninstall drive: M.2 SSD again");
    model.action("square");
    check(find_row(model, "manage-toggle-20")->selected && find_row(model, "manage-toggle-" + playden::ToKey(imported))->selected &&
              model.view().footer == "2 selected · frees 25.0 GB on M.2 SSD",
          "uninstall drive: Select all checks the drive's games only");
    model.action("square");

    // Another drive going doesn't change the chosen one.
    model.UpdateVolumes({{"internal", "Console storage", true, 800 * gb, 80 * gb},
                         {"m2", "M.2 SSD", true, 1000 * gb, 100 * gb}}, "internal");
    check(find_row(model, "manage-uninstall-from")->value == "M.2 SSD" && !find_row(model, "manage-toggle-10"),
          "uninstall drive: another drive going keeps the filter");

    // The drive's last games uninstalled: the filter stays and says the drive is empty.
    model.UpdateInstalls({}, {{SteamId(10), 10 * gb, "internal"}, {SteamId(30), 30 * gb, "internal"}});
    check(find_row(model, "manage-uninstall-from") && find_row(model, "manage-uninstall-from")->value == "M.2 SSD" &&
              find_row(model, "manage-empty") && find_row(model, "manage-empty")->subtitle == "No games on M.2 SSD." &&
              !find_row(model, "manage-toggle-10"),
          "uninstall drive: an emptied drive stays chosen and says it has no games");
    activate(model, "manage-uninstall-from");
    check(!find_row(model, "manage-uninstall-from") && find_row(model, "manage-toggle-10") && find_row(model, "manage-toggle-30"),
          "uninstall drive: Drive goes back to All drives, then hides with one drive of games");

    // A chosen drive that goes lists every drive again.
    model.UpdateInstalls({}, {{SteamId(10), 10 * gb, "internal"}, {SteamId(20), 20 * gb, "m2"}});
    activate(model, "manage-uninstall-from");
    activate(model, "manage-uninstall-from");
    check(find_row(model, "manage-uninstall-from")->value == "M.2 SSD", "uninstall drive: M.2 SSD chosen");
    model.UpdateVolumes({{"internal", "Console storage", true, 800 * gb, 80 * gb},
                         {"m2", "M.2 SSD", false, 1000 * gb, 100 * gb}}, "internal");
    check(!find_row(model, "manage-uninstall-from") && find_row(model, "manage-toggle-10") && find_row(model, "manage-toggle-20"),
          "uninstall drive: the chosen drive going lists every game again, the disconnected drive's too");
}

// Move: the checked games go to the chosen drive, each from where it is. Imported games aren't listed, games
// already there or running can't be picked, a selection the drive hasn't room for is refused, and a game's
// Maintenance queues the same move for that game.
void live_manage_move(const std::filesystem::path& base) {
    using playden::homebrew::InstallRequestKind;
    using playden::homebrew::ManageTab;
    constexpr std::int64_t kNow = 1'800'000'000;
    constexpr std::uint64_t gb = 1'000'000'000;
    auto model = make_live(base);
    model.SetWallClock(kNow);
    model.UpdateAccount({AuthState::SignedIn, "76561198000000002", "Owner", {}, {}, false});
    check(model.UpdateLibrary({{{SteamId(10), "Portal", "", "", ""}, {SteamId(20), "Stray", "", "", ""},
                                {SteamId(30), "Tunic", "", "", ""}, {SteamId(40), "Celeste", "", "", ""}},
                               false, {}, false, true, kNow}),
          "move: library delivered");
    const auto imported = playden::GameId::Local("6d1f3a52-0c55-4f3e-9b2a-5d1c7e0a9f11");
    model.UpdateVolumes({{"internal", "Console storage", true, 800 * gb, 80 * gb},
                         {"usb", "USB Drive", true, 1000 * gb, 100 * gb},
                         {"archive", "Archive", true, 1000 * gb, 900 * gb, false}}, "internal");
    model.UpdateInstalls({}, {{SteamId(10), 10 * gb, "internal"}, {SteamId(20), 20 * gb, "internal"},
                              {SteamId(30), 30 * gb, "usb"}, {SteamId(40), 40 * gb, "internal"}, {imported, 5 * gb, "internal"}});
    playden::homebrew::LiveRuntimeGame playing;
    playing.game_id = SteamId(40);
    playing.activity = playden::homebrew::TitleActivity::Running;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {playing});
    for (int i = 0; i < 6 && model.state().navigation.route != Route::Settings; ++i) model.action("r1");
    check(find_row(model, "settings-installed")->subtitle.find("move them to another drive") != std::string::npos,
          "move: the Settings row mentions moving");
    activate(model, "settings-installed");
    model.action("l1");
    const auto& navigation = model.state().navigation;
    check(navigation.route == Route::ManageGames && navigation.manage_tab == ManageTab::Move, "move: L1 from Uninstall opens Move");
    check(model.view().title == "Move games" && find_row(model, "manage-move-to")->value == "USB Drive" &&
              navigation.focus_key == "manage-toggle-40",
          "move: the usable drive with the most free space is the destination, not the read-only one");
    check(!find_row(model, "manage-toggle-" + playden::ToKey(imported)), "move: imported games are not listed");
    const auto* tunic = find_row(model, "manage-toggle-30");
    check(tunic && !tunic->enabled && tunic->subtitle == "Already on USB Drive", "move: a game on the destination can't be picked");
    const auto* celeste = find_row(model, "manage-toggle-40");
    check(celeste && !celeste->enabled && celeste->subtitle == "Playing: close it to move", "move: a running game can't be picked");
    check(find_row(model, "manage-toggle-10")->subtitle == "Console storage" && find_row(model, "manage-toggle-10")->enabled,
          "move: a game says the drive it is on");
    model.action("square");
    check(find_row(model, "manage-toggle-10")->selected && find_row(model, "manage-toggle-20")->selected &&
              !find_row(model, "manage-toggle-30")->selected,
          "move: Select all checks only games that can move");
    check(model.view().footer == "2 selected · 30.0 GB to USB Drive · 70.0 GB free after" &&
              find_row(model, "manage-primary")->title == "Move 2",
          "move: the footer sums the games and the space left after");

    // Move to: the picker lists usable drives; a read-only drive can't be chosen. Choosing the console's
    // drive drops the games already there from the selection.
    activate(model, "manage-move-to");
    check(model.view().surface == "move-storage" && navigation.focus_key == "volume-usb" &&
              !find_row(model, "volume-archive")->enabled,
          "move: Move to opens the drive picker on the current choice");
    activate(model, "volume-internal");
    check(navigation.modals.empty() && find_row(model, "manage-move-to")->value == "Console storage" &&
              navigation.focus_key == "manage-move-to",
          "move: the chosen drive becomes the destination");
    check(!find_row(model, "manage-toggle-10")->selected && find_row(model, "manage-toggle-10")->subtitle == "Already on Console storage" &&
              find_row(model, "manage-toggle-30")->enabled,
          "move: the destination's own games leave the selection");
    activate(model, "manage-move-to");
    activate(model, "volume-usb");

    // Move from lists one drive's games: All drives, then each drive with games (not the read-only one without
    // any), then All drives again. Picking the destination's drive sends the games to another one.
    check(find_row(model, "manage-move-from")->value == "All drives" && find_row(model, "manage-move-from")->enabled,
          "move: Move from starts on All drives");
    activate(model, "manage-move-from");
    check(find_row(model, "manage-move-from")->value == "Console storage" && find_row(model, "manage-move-to")->value == "USB Drive" &&
              find_row(model, "manage-toggle-10") && !find_row(model, "manage-toggle-30"),
          "move: Move from Console storage lists only its games");
    activate(model, "manage-move-from");
    check(find_row(model, "manage-move-from")->value == "USB Drive" && find_row(model, "manage-move-to")->value == "Console storage" &&
              find_row(model, "manage-toggle-30") && find_row(model, "manage-toggle-30")->enabled && !find_row(model, "manage-toggle-10"),
          "move: Move from the destination's drive moves the games to another drive");
    activate(model, "manage-move-to");
    activate(model, "volume-usb");
    check(find_row(model, "manage-move-from")->value == "All drives" && find_row(model, "manage-toggle-10"),
          "move: a destination the same as Move from lists every drive again");
    activate(model, "manage-move-from");
    activate(model, "manage-move-from");
    activate(model, "manage-move-from");
    check(find_row(model, "manage-move-from")->value == "All drives" && find_row(model, "manage-move-to")->value == "Console storage",
          "move: Move from goes round to All drives, the destination as it was left");
    activate(model, "manage-move-to");
    activate(model, "volume-usb");

    // Not enough room: nothing is queued and the dialog names the drive.
    model.UpdateVolumes({{"internal", "Console storage", true, 800 * gb, 500 * gb},
                         {"usb", "USB Drive", true, 1000 * gb, 25 * gb},
                         {"archive", "Archive", true, 1000 * gb, 900 * gb, false}}, "internal");
    activate(model, "manage-toggle-10");
    activate(model, "manage-toggle-20");
    check(model.view().footer.find("more needed on USB Drive") != std::string::npos, "move: the footer says the drive is short");
    model.action("triangle");
    check(model.TakeInstallRequests().empty() && !navigation.modals.empty() &&
              navigation.modals.back().title == "Not enough space on USB Drive",
          "move: a selection that doesn't fit queues nothing");
    activate(model, "alert-ok");
    model.UpdateVolumes({{"internal", "Console storage", true, 800 * gb, 500 * gb},
                         {"usb", "USB Drive", true, 1000 * gb, 100 * gb},
                         {"archive", "Archive", true, 1000 * gb, 900 * gb, false}}, "internal");
    model.action("triangle");
    const auto requests = model.TakeInstallRequests();
    check(requests.size() == 2 && requests[0].kind == InstallRequestKind::Move && requests[0].game_id == SteamId(20) &&
              requests[0].volume_id == "usb" && requests[1].game_id == SteamId(10) && requests[1].volume_id == "usb",
          "move: each checked game is its own move, in the list's order");
    const auto notice = std::find_if(model.state().notices.begin(), model.state().notices.end(),
                                     [](const auto& value) { return value.id == "move-batch"; });
    check(navigation.route == Route::Downloads && notice != model.state().notices.end() && notice->message == "2 moves queued",
          "move: the screen closes on the Queue, with a notice");

    // The game page: Game actions has Move to…, for installed Steam games only, and it queues the same move.
    check(model.action("details:20"), "move: game page");
    activate(model, "details-more");
    const auto* entry = find_row(model, "game-move");
    check(entry && entry->enabled && entry->value == "Console storage", "move: Game actions offers Move to…");
    activate(model, "game-move");
    check(model.view().surface == "move-storage" && !find_row(model, "volume-internal")->enabled &&
              find_row(model, "volume-internal")->subtitle == "The game is here" && navigation.focus_key == "volume-usb",
          "move: the game's own drive can't be chosen");
    activate(model, "volume-usb");
    const auto one = model.TakeInstallRequests();
    check(one.size() == 1 && one[0].kind == InstallRequestKind::Move && one[0].game_id == SteamId(20) && one[0].volume_id == "usb" &&
              navigation.modals.empty() && navigation.route == Route::Details,
          "move: choosing a drive queues the game's move and returns to its page");
    // Last known stopped: the row still waits for the console's answer, which says it runs now.
    auto stopped = playing;
    stopped.activity = playden::homebrew::TitleActivity::Stopped;
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {stopped});
    check(model.action("details:40"), "move: running game page");
    model.TakeActivityRequests();
    activate(model, "details-more");
    check(model.TakeActivityRequests() == std::vector<playden::GameId>{SteamId(40)},
          "move: Game actions asks whether the game runs");
    check(!find_row(model, "game-move")->enabled && find_row(model, "game-move")->value == "Checking…",
          "move: Game actions waits to hear whether the game runs");
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, {playing});
    check(find_row(model, "game-move") && !find_row(model, "game-move")->enabled &&
              find_row(model, "game-move")->subtitle == "Quit Celeste to move it." &&
              find_row(model, "game-move")->value == "Quit the game first",
          "move: a running game can't move from Game actions, and the row says why");
    activate(model, "game-move");
    check(model.view().surface == "context" && model.TakeInstallRequests().empty(), "move: the disabled row does nothing");
}

// The Queue holds 64 jobs: a batch of updates or moves that doesn't fit is not queued, the games stay
// checked, and the alert says how many more it takes.
void live_manage_queue_full(const std::filesystem::path& base) {
    using playden::homebrew::InstallRequestKind;
    using playden::homebrew::ManageTab;
    constexpr std::int64_t kNow = 1'800'000'000;
    constexpr std::uint64_t kAccount = 76561198000000002ull;
    constexpr std::uint64_t gb = 1'000'000'000;
    auto model = make_live(base);
    model.SetWallClock(kNow);
    model.UpdateAccount({AuthState::SignedIn, std::to_string(kAccount), "Owner", {}, {}, false});
    check(model.UpdateLibrary({{{SteamId(10), "Portal", "", "", ""}, {SteamId(20), "Stray", "", "", ""}}, false, {}, false, true, kNow}),
          "queue full: library delivered");
    // An empty M.2 SSD with little room, and a USB drive with plenty.
    model.UpdateVolumes({{"internal", "Console storage", true, 800 * gb, 500 * gb},
                         {"m2", "M.2 SSD", true, 100 * gb, 9 * gb},
                         {"usb", "USB Drive", true, 1000 * gb, 600 * gb}}, "internal");
    const std::vector<playden::homebrew::LiveInstalledGame> installed{{SteamId(10), 10 * gb, "internal"},
                                                                      {SteamId(20), 20 * gb, "internal"}};
    const auto queue = [&](std::size_t count) {
        std::vector<playden::homebrew::LiveInstallJob> jobs(count);
        for (std::size_t index = 0; index < count; ++index) jobs[index].game_id = SteamId(static_cast<std::uint32_t>(1000 + index));
        model.UpdateInstalls(jobs, installed);
    };
    queue(63);
    model.BeginUpdateCheckLoad(kAccount);
    playden::SavedUpdateCheck saved;
    saved.checked_at = kNow - 60 * 60;
    saved.games[SteamId(10)] = {true, false, 2 * gb, 2 * gb, 1, true};
    saved.games[SteamId(20)] = {true, false, 1 * gb};
    model.ApplyUpdateCheck(kAccount, saved);
    for (int i = 0; i < 6 && model.state().navigation.route != Route::Settings; ++i) model.action("r1");
    activate(model, "settings-installed");
    model.action("r1");
    const auto& navigation = model.state().navigation;
    check(navigation.manage_tab == ManageTab::Updates, "queue full: Updates open");
    model.action("triangle");
    check(model.TakeInstallRequests().empty() && !navigation.modals.empty() && navigation.modals.back().title == "The Queue is full" &&
              navigation.modals.back().body.find("room for 1 more") != std::string::npos,
          "queue full: two updates with room for one queue nothing and say so");
    activate(model, "alert-ok");
    check(navigation.route == Route::ManageGames && find_row(model, "manage-toggle-10")->selected &&
              find_row(model, "manage-toggle-20")->selected,
          "queue full: the screen stays with the games checked");

    // Moves count the same way, with what was asked for and not yet queued.
    model.action("r1");
    model.action("r1");
    check(navigation.manage_tab == ManageTab::Move, "queue full: Move open");
    check(find_row(model, "manage-move-to")->value == "USB Drive", "queue full: Move picks the drive with the most free space");
    model.action("square");
    model.action("triangle");
    check(model.TakeInstallRequests().empty() && navigation.modals.back().title == "The Queue is full",
          "queue full: two moves with room for one queue nothing");
    activate(model, "alert-ok");
    queue(62);
    model.action("triangle");
    const auto moves = model.TakeInstallRequests();
    check(moves.size() == 2 && moves[0].kind == InstallRequestKind::Move && navigation.route == Route::Downloads,
          "queue full: with room for both they go");
}

int main() {
    live_root_access_missing();
    live_startup_waits_before_the_welcome();
    live_download_telemetry();
    const auto base = std::filesystem::canonical(std::filesystem::temp_directory_path())
        / ("playden-homebrew-live-model-test-" + std::to_string(getpid()));
    std::error_code error;
    std::filesystem::remove_all(base, error);

    settings_survive_account_restore_and_cache_action_is_honest(base);
    live_settings_follow_the_prepared_title(base);
    live_120hz_waits_for_the_title_update(base / "display");
    live_vac_warns_on_online(base / "vac");
    live_controller_panel_follows_runtime_update(base / "controller-panel");
    live_workshop_items_follow_steam_features(base / "workshop");
    live_friends_join_and_invite(base / "friends");
    live_refresh_rate_keeps_off_over_a_preset_cap(base / "capped");
    live_update_runtime_from_maintenance(base / "update-runtime");
    live_saved_settings_stay_ahead_of_the_title(base / "behind");
    live_program_change_applies_like_other_settings(base);
    live_my_presets(base / "my-presets");
    live_my_presets_from_game(base / "my-presets-from-game");
    live_my_presets_sheets(base / "my-presets-sheets");
    live_names_program_found_instead_of_steam_default(base);
    live_names_program_found_instead_of_epic_default(base / "epic-swap");
    live_ea_size_estimate(base / "ea-size");
    live_runs_setup_program_once(base);
    live_setting_suggestion_outlives_the_library(base / "setting-suggestion");
    live_imported_game_steam_app_id(base);
    live_linked_long_recipe_id(base / "linked");
    live_imported_program_seeds_once(base);
    live_setup_asks_for_a_steam_program(base);
    live_starts_clean_and_never_reads_or_writes_fixtures(base);
    live_dispatches_bounded_service_effects_and_replaces_challenges(base);
    failed_signout_preserves_account_until_external_clear(base);
    account_commands_dispatch_refresh_and_switch_barriers(base);
    live_self_update(base);
    live_update_track(base / "update-track");
    live_kit_install(base / "kit");
    live_kit_reinstall(base / "kit-reinstall");
    live_publisher_pack(base / "pack");
    live_update_check(base / "update-check");
    live_update_check_stores(base / "update-check-stores");
    live_manage_games_tabs(base / "manage-games");
    live_manage_uninstall_finishes_unfinished_removals(base / "manage-unfinished");
    live_unknown_size_is_installed(base / "unknown-size");
    live_manage_update_selected(base / "update-selected");
    live_manage_runtimes(base / "manage-runtimes");
    live_share_runtime_files(base / "share-runtime-files");
    live_queue_cancel_preparations(base / "queue-cancel-preparations");
    live_queue_pause_preparations(base / "queue-pause-preparations");
    live_queue_pause_gog_preparation(base / "queue-pause-gog-preparation");
    live_runtime_prompt(base / "runtime-prompt");
    live_runtime_prompt_survives_library(base / "runtime-prompt");
    live_manage_move(base / "manage-move");
    live_manage_uninstall_drive(base / "manage-uninstall-drive");
    live_manage_hides_epic_without_the_store(base / "manage-epic-off");
    live_manage_queue_full(base / "queue-full");
    live_settings_manage_rows(base / "settings-manage-rows");
    live_publisher_accounts(base);

    std::filesystem::remove_all(base, error);
    std::cout << "homebrew_live_model_test passed\n";
    return 0;
}
