// homebrew_simulation_test.cpp - Deterministic Playden UI simulation acceptance tests.
// Copyright (c) 2026 Playden contributors
// SPDX-License-Identifier: MIT

#include "homebrew/browse.hpp"
#include "homebrew/simulation.hpp"
#include "runtime/game_settings.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <set>
#include <string>
#include <unistd.h>
#include "steam_id.h"

namespace {

void check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

std::filesystem::path temp_profile() {
    // A folder of its own: Playden refuses to save in one that everyone can write, as Linux's /tmp is.
    const auto folder = std::filesystem::canonical(std::filesystem::temp_directory_path()) /
                        ("playden-homebrew-simulation-test-" + std::to_string(getpid()));
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);
    return folder / "profile.json";
}

void t01_authentication_ignores_late_approval(const std::filesystem::path& fixtures,
                                               const std::filesystem::path& profile) {
    playden::homebrew::Simulation simulation(fixtures, profile);
    simulation.scenario("startup-loading");
    check(simulation.view().rows.front().key == "startup-loading", "T01 startup exposes deterministic loading");
    simulation.tick(1);
    check(simulation.view().rows.front().key == "startup-connect", "T01 advancing the clock completes startup loading");
    simulation.scenario("signed-out");
    check(simulation.state().navigation.route == playden::homebrew::Route::Startup,
          "T01 signed-out scenario starts at first run");
    simulation.action("cross");
    check(simulation.state().account().authentication == playden::homebrew::AuthState::Waiting,
          "T01 Connect Steam opens a waiting challenge");
    playden::homebrew::Simulation waiting_restart(fixtures, profile);
    check(waiting_restart.state().account().authentication == playden::homebrew::AuthState::SignedOut
              && waiting_restart.state().navigation.route == playden::homebrew::Route::Startup
              && waiting_restart.state().account().id.empty() && waiting_restart.state().account().display_name.empty()
              && !waiting_restart.state().account().cache_available,
          "T01 restarting an anonymous waiting challenge invalidates it without leaking catalog identity");
    simulation.scenario("qr-expired");
    check(simulation.state().account().authentication == playden::homebrew::AuthState::Expired,
          "T01 injected QR expiry is visible");
    simulation.action("cross");
    simulation.scenario("qr-approved");
    simulation.tick(1);
    check(simulation.state().navigation.route == playden::homebrew::Route::Home,
          "T01 approved refreshed challenge reaches Home");
    simulation.scenario("signed-out");
    simulation.action("cross");
    simulation.action("circle");
    simulation.scenario("late-approval");
    simulation.tick(5);
    check(simulation.state().account().authentication == playden::homebrew::AuthState::Cancelled,
          "T01 late approval cannot revive a cancelled challenge");
    simulation.scenario("signed-out"); simulation.action("focus:startup-skip"); simulation.action("cross");
    check(std::any_of(simulation.view().rows.begin(), simulation.view().rows.end(),
                      [](const playden::homebrew::ViewRow& row) { return row.key == "home-connect"; }),
          "T01 empty signed-out Home offers both Library and Connect");
    simulation.scenario("signed-out"); simulation.action("cross"); simulation.action("inject:qr-approved");
    playden::homebrew::Simulation syncing_restart(fixtures, profile);
    check(syncing_restart.state().account().authentication == playden::homebrew::AuthState::Failed
              && syncing_restart.state().navigation.route == playden::homebrew::Route::SignIn
              && syncing_restart.state().navigation.focus_key == "qr-retry",
          "T01 interrupted sync restarts at a controller-recoverable retry state");
    syncing_restart.action("cross");
    check(syncing_restart.state().account().authentication == playden::homebrew::AuthState::Waiting,
          "T01 retry creates a fresh challenge after interrupted sync");
}

void activate(playden::homebrew::Simulation& simulation, const std::string& key);

// The fixture's Game actions follow the same layout as Live: a tile's rows are the page's, in its order; its own Verify
// files and Open logs stay above the divider; Cancel download is the Queue's Cancel.
void fixture_game_menus(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    playden::homebrew::Simulation simulation(fixtures, profile);
    simulation.scenario("default");
    const auto keys = [&] {
        std::vector<std::string> result;
        for (const auto& row : simulation.view().rows) result.push_back(row.key);
        return result;
    };
    const auto in_order = [](const std::vector<std::string>& part, const std::vector<std::string>& whole) {
        auto at = whole.begin();
        for (const auto& key : part) {
            at = std::find(at, whole.end(), key);
            if (at == whole.end()) return false;
            ++at;
        }
        return true;
    };
    const auto index = [](const std::vector<std::string>& rows, const char* key) {
        return std::find(rows.begin(), rows.end(), key) - rows.begin();
    };
    check(simulation.action("details:900001") && simulation.action("options"), "menus fixture: the page's Game actions open");
    const auto page = keys();
    check(page.size() > 3 && page[page.size() - 3] == "divider" && page[page.size() - 2] == "uninstall" && page.back() == "cancel",
          "menus fixture: Uninstall… and Cancel come last, below a divider");
    check(index(page, "verify") < index(page, "divider") && index(page, "logs") < index(page, "divider") &&
              index(page, "game-maintenance") < index(page, "heading-library") &&
              index(page, "compatibility") < index(page, "share-feedback"),
          "menus fixture: the fixture's rows stay above the divider; Compatibility before Share feedback…");
    check(std::find(page.begin(), page.end(), "heading-start") == page.end(), "menus fixture: no Start heading without its rows");
    simulation.action("circle");
    simulation.action("circle");
    check(simulation.action("select:900001") && simulation.action("options"), "menus fixture: a tile's Game actions open");
    const auto tile = keys();
    check(in_order(tile, page) && std::find(tile.begin(), tile.end(), "game-settings") == tile.end() &&
              std::find(tile.begin(), tile.end(), "verify") == tile.end(),
          "menus fixture: a tile's rows are the page's, in its order, without Game settings");
    simulation.action("circle");
    // The fixture's downloading game: Cancel download… on its tile asks the Queue's question.
    // A failed download (the 0.11.0 QA case: only Queue had Cancel), on a fresh fixture's Home.
    std::error_code removed;
    std::filesystem::remove(profile, removed);  // the fixture's own Queue, not the one saved above
    playden::homebrew::Simulation downloads(fixtures, profile);
    downloads.scenario("default");
    check(downloads.action("job:fail:job-1:download"), "menus fixture: the fixture's download fails");
    const auto* job = &downloads.state().jobs.front();
    const auto game = job->game_id;
    const auto id = job->id;
    check(downloads.action("select:" + playden::ToKey(game)) && downloads.action("options"), "menus fixture: the failed tile");
    check(downloads.view().rows.front().key == "cancel-download" && downloads.state().navigation.focus_key == "cancel-download",
          "menus fixture: Cancel download… comes first and takes the focus");
    const auto opener = downloads.state().navigation.modals.front().opener_focus_key;
    activate(downloads, "cancel-download");
    check(downloads.state().navigation.modals.back().title == "Cancel download?", "menus fixture: it asks first");
    activate(downloads, "confirm-destructive");
    const auto canceled = std::find_if(downloads.state().jobs.begin(), downloads.state().jobs.end(),
                                       [&id](const playden::homebrew::Job& value) { return value.id == id; });
    check(canceled != downloads.state().jobs.end() && canceled->state == playden::homebrew::JobState::Cancelled &&
              downloads.state().navigation.modals.empty() && downloads.state().navigation.focus_key == opener &&
              opener == "game-" + playden::ToKey(game),
          "menus fixture: the download is canceled and focus returns to the tile");
}

void t02_focus_and_nested_modal_restoration(const std::filesystem::path& fixtures,
                                             const std::filesystem::path& profile) {
    playden::homebrew::Simulation simulation(fixtures, profile);
    simulation.scenario("default");
    simulation.action("r1");
    simulation.action("down");
    simulation.action("down");
    const auto selected = simulation.state().navigation.selected_game_id;
    const auto scroll = simulation.state().navigation.scroll_offsets.at("library-grid");
    simulation.action("cross");
    simulation.action("options");
    check(simulation.state().navigation.modals.size() == 1, "T02 More opens one modal");
    simulation.action("circle");
    check(simulation.state().navigation.focus_key == "details-more", "T02 closing More restores its opener");
    simulation.action("circle");
    check(simulation.state().navigation.selected_game_id == selected,
          "T02 returning to Library restores selected game identity");
    check(simulation.state().navigation.scroll_offsets.at("library-grid") == scroll,
          "T02 returning to Library restores exact viewport");
}

void public_contract_and_snapshot(const std::filesystem::path& fixtures,
                                  const std::filesystem::path& profile) {
    playden::homebrew::Simulation simulation(fixtures, profile);
    simulation.scenario("default");
    check(simulation.state().games.size() == 24, "curated fixture exposes all 24 games");
    check(!simulation.view().rows.empty(), "active surface exposes reusable rows");
    check(simulation.snapshot().find("\"simulation\":true") != std::string::npos,
          "snapshot marks the state as a UI simulation");
}

bool settings_page_with(playden::homebrew::Simulation& simulation, const std::string& key);

void activate(playden::homebrew::Simulation& simulation, const std::string& key) {
    settings_page_with(simulation, key);
    if (!simulation.action("focus:" + key)) std::fprintf(stderr, "missing row %s on %s\n", key.c_str(), simulation.view().surface.c_str());
    check(simulation.state().navigation.focus_key == key, "test focus key exists");
    check(simulation.action("cross"), "focused action activates");
}

void t03_circle_leaves_an_applied_search(const std::filesystem::path& fixtures,
                                         const std::filesystem::path& profile) {
    playden::homebrew::Simulation simulation(fixtures, profile);
    simulation.action("route:library");
    const auto has_legend = [&](const std::string& legend) {
        const auto& legends = simulation.view().legends;
        return std::find(legends.begin(), legends.end(), legend) != legends.end();
    };
    check(has_legend("Touchpad Search") && !has_legend("Search") && !has_legend("Circle Clear search"),
          "T03 Library names the touchpad for Search");
    simulation.action("search");
    check(has_legend("Options Done"), "T03 the keyboard names Options for Done");
    simulation.text("Night Orchard");
    simulation.action("options");
    check(!simulation.state().editor.active && simulation.state().library.query == "Night Orchard",
          "T03 Options commits the keyboard like Done");
    check(simulation.visible_games().size() == 1 && has_legend("Circle Clear search"),
          "T03 an applied search offers Circle to clear it");
    simulation.action("circle");
    check(simulation.state().library.query.empty() && simulation.visible_games().size() > 1
              && simulation.state().navigation.route == playden::homebrew::Route::Library,
          "T03 Circle clears the search and stays in the Library");
    simulation.action("search");
    simulation.text("  ");
    simulation.action("done");
    check(simulation.state().library.query.empty() && !has_legend("Circle Clear search"),
          "T03 a search of only spaces applies no search");
    simulation.action("circle");
    check(simulation.state().navigation.route == playden::homebrew::Route::Home,
          "T03 Circle without a search goes back Home");
}

void t03_search_filters_and_focus_reconciliation(const std::filesystem::path& fixtures,
                                                 const std::filesystem::path& profile) {
    playden::homebrew::Simulation simulation(fixtures, profile);
    simulation.action("route:library");
    simulation.action("search");
    simulation.text("temporary");
    check(simulation.visible_games().empty() && simulation.view().subtitle.find("0 results") != std::string::npos,
          "T03 search result count updates live before commit");
    simulation.action("circle");
    check(simulation.state().library.query.empty(), "T03 cancelling search restores the original query");
    simulation.action("search");
    simulation.text(" Night Orchard\xC2\xA0");
    check(simulation.visible_games().size() == 1, "T03 the live preview ignores spaces around the search");
    simulation.action("done");
    check(simulation.state().library.query == "Night Orchard", "T03 the committed search keeps no spaces around it");
    check(simulation.visible_games().size() == 1 && simulation.visible_games().front()->id == SteamId(900010),
          "T03 committed search updates results and count");
    check(simulation.state().navigation.selected_game_id == SteamId(900010) && simulation.state().navigation.focus_key == "game-900010",
          "T03 committing search reconciles logical selection to the visible result");
    const bool prior_favorite = simulation.state().library.favorites.contains(SteamId(900001));
    simulation.action("square");
    check(simulation.state().library.favorites.contains(SteamId(900010)) && simulation.state().library.favorites.contains(SteamId(900001)) == prior_favorite,
          "T03 Square after controller search favorites the focused result");
    simulation.action("square");
    activate(simulation, "game-900010");
    simulation.action("circle");
    simulation.action("options");
    activate(simulation, "hide");
    check(simulation.visible_games().empty() && simulation.state().navigation.focus_key == "clear-search",
          "T03 removing the focused result reconciles focus to Clear search");
    activate(simulation, "clear-search");
    check(!simulation.visible_games().empty(), "T03 Clear search recovers results");
    simulation.action("triangle");
    activate(simulation, "sort-playtime");
    simulation.action("triangle");
    activate(simulation, "filter-controller-full");
    simulation.action("triangle");
    const auto filter_row = [&simulation](const std::string& key) {
        return *std::find_if(simulation.view().rows.begin(), simulation.view().rows.end(),
                             [&key](const auto& row) { return row.key == key; });
    };
    check(filter_row("filter-controller-full").selected && filter_row("filter-controller-full").value == "On" &&
              filter_row("filter-installed").value == "Off" && filter_row("sort-playtime").checked,
          "T03 a filter shows On when it applies, and the sort in use has its tick");
    activate(simulation, "filters-reset");
    check(simulation.state().library.filters.empty() && simulation.state().library.sort == "name",
          "T03 reset clears every filter and restores name sort");
    simulation.action("select:900012");
    const auto selected = simulation.state().navigation.selected_game_id;
    const auto scroll = simulation.state().navigation.scroll_offsets.at("library-grid");
    simulation.action("inject:library-refresh");
    check(simulation.state().library_loading && simulation.view().subtitle.find("Refreshing") != std::string::npos,
          "T03 refresh has a visible loading state before completion");
    simulation.tick(1);
    check(!simulation.state().library_loading && simulation.state().navigation.selected_game_id == selected
              && simulation.state().navigation.scroll_offsets.at("library-grid") == scroll,
          "T03 refresh preserves exact library selection and viewport");
}

void t04_organization_persists_without_deleting_games(const std::filesystem::path& fixtures,
                                                       const std::filesystem::path& profile) {
    playden::homebrew::Simulation simulation(fixtures, profile);
    simulation.action("route:library");
    simulation.action("select:900012");
    simulation.action("square");
    check(simulation.state().library.favorites.contains(SteamId(900012)), "T04 favorite toggles by stable ID");
    check(simulation.action("collection:create:Night games"), "T04 collection create action is available");
    check(simulation.action("collection:add:collection-2:900012"), "T04 collection membership changes");
    check(simulation.action("collection:rename:collection-2:After dark"), "T04 collection rename works");
    check(simulation.action("collection:pin:collection-2"), "T04 collection pin works");
    check(simulation.action("rate:900012:playable"), "T04 local compatibility rating works");
    check(simulation.action("note:900012:Synthetic note"), "T04 note edit works");
    playden::homebrew::Simulation organized(fixtures, profile);
    check(organized.state().library.collections.size() == 2 && organized.state().library.collections.back().pinned
              && organized.state().library.collections.back().members.contains(SteamId(900012)),
          "T04 collection name, pin, and membership survive restart");
    check(organized.state().library.ratings.at(SteamId(900012)) == playden::homebrew::Compatibility::Playable
              && organized.state().library.notes.at(SteamId(900012)) == "Synthetic note",
          "T04 rating and note survive restart");
    check(simulation.action("collection:delete:collection-2"), "T04 collection delete works");
    check(simulation.state().games.size() == 24, "T04 deleting a collection never deletes a game");
    playden::homebrew::Simulation restored(fixtures, profile);
    check(restored.state().library.favorites.contains(SteamId(900012)), "T04 favorites survive restart");
}

void t05_install_rechecks_storage_and_submits_once(const std::filesystem::path& fixtures,
                                                   const std::filesystem::path& profile) {
    playden::homebrew::Simulation simulation(fixtures, profile);
    simulation.action("details:900012");
    activate(simulation, "details-install");
    activate(simulation, "storage-picker");
    activate(simulation, "volume-external");
    simulation.action("inject:storage-disconnect");
    activate(simulation, "install-confirm");
    check(simulation.state().jobs.size() == 3, "T05 disconnect before confirmation blocks install");
    simulation.action("inject:storage-reconnect");
    activate(simulation, "install-confirm");
    check(simulation.state().jobs.size() == 4, "T05 successful confirmation creates one job");
    check(simulation.action("install:900012:external"), "T05 duplicate install submission is accepted idempotently");
    check(simulation.state().jobs.size() == 4, "T05 duplicate confirmation cannot create a second job");
}

void t06_queue_transitions_are_single_active_and_safe(const std::filesystem::path& fixtures,
                                                      const std::filesystem::path& profile) {
    playden::homebrew::Simulation simulation(fixtures, profile);
    simulation.action("route:downloads");
    activate(simulation, "job-job-1");
    activate(simulation, "job-pause-job-1");
    simulation.tick(1);
    activate(simulation, "job-job-1");
    activate(simulation, "job-resume-job-1");
    int active = 0;
    for (const auto& job : simulation.state().jobs)
        if (job.state == playden::homebrew::JobState::Downloading || job.state == playden::homebrew::JobState::Verifying) ++active;
    check(active == 1, "T06 resume preserves the one-active-transfer invariant");
    check(simulation.action("job:move-up:job-3"), "T06 queued jobs can move up");
    check(simulation.action("job:cancel:job-2"), "T06 cancel opens safe confirmation");
    check(simulation.state().navigation.modals.back().focused_action == 0, "T06 destructive cancel defaults to decline");
    simulation.action("circle");
    check(simulation.state().jobs[1].state != playden::homebrew::JobState::Cancelled, "T06 declining cancel leaves the job intact");
    simulation.action("job:fail:job-1:download");
    check(simulation.action("job:retry:job-1"), "T06 failure retry is reachable");
    check(simulation.state().jobs.front().state == playden::homebrew::JobState::Downloading,
          "T06 retry resumes the failed stage");
    simulation.action("details:900001"); simulation.action("options"); activate(simulation, "verify");
    simulation.action("details:900001"); simulation.action("options"); activate(simulation, "verify");
    const auto verifies = std::count_if(simulation.state().jobs.begin(), simulation.state().jobs.end(),
        [](const playden::homebrew::Job& job) { return job.kind == "verify" && job.game_id == SteamId(900001); });
    check(verifies == 1, "T06 repeated Verify creates one queued operation");
    active = 0;
    for (const auto& job : simulation.state().jobs)
        if (job.state == playden::homebrew::JobState::Downloading || job.state == playden::homebrew::JobState::Verifying) ++active;
    check(active == 1, "T06 queued verification preserves one active transfer");
}

void t07_interruption_and_verification_recovery(const std::filesystem::path& fixtures,
                                                const std::filesystem::path& profile) {
    playden::homebrew::Simulation simulation(fixtures, profile);
    simulation.action("inject:storage-disconnect");
    playden::homebrew::Simulation restored(fixtures, profile);
    check(restored.state().jobs.front().state == playden::homebrew::JobState::Interrupted,
          "T07 interrupted work survives restart without invented completion");
    restored.action("inject:storage-reconnect");
    check(restored.action("job:retry:job-1"), "T07 interrupted download can recover");
    restored.action("inject:verification-failed");
    check(restored.state().jobs.front().retry_stage == playden::homebrew::JobStage::Verify,
          "T07 verification failure preserves its retry stage");
    restored.scenario("runtime-unavailable");
    check(!restored.state().installations.front().runtime_ready,
          "T07 downloaded/installed remains distinct from runtime readiness");
}

std::string read_text(const std::filesystem::path& path) {
    std::ifstream file(path);
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

// Bundled presets and the HL2 recipe, re-targeted at fixture game 900001.
void load_settings_data(playden::homebrew::Simulation& simulation, const std::filesystem::path& fixtures) {
    namespace rt = playden::runtime;
    const auto source = fixtures.parent_path().parent_path();
    std::vector<rt::SettingsPreset> presets;
    rt::GameRecipe recipe;
    std::string reason;
    check(rt::ParseSettingsPresets(read_text(source / "runtime/presets.json"), &presets, &reason), "presets load");
    check(rt::ParseGameRecipe(read_text(source / "runtime/recipes/steam-220-hl2-v1.json"), &recipe, &reason), "recipe loads");
    recipe.app_id = 900001;
    recipe.launch_entries.push_back({"hl2-lostcoast", "Lost Coast", "hl2.exe", ""});
    simulation.SetSettingsData(std::move(presets), {std::move(recipe)});
}

// Game settings has two pages: the summary, and over it the list that Change settings… opens. Tests name rows on
// either page; this goes to the page that has the row, as a player would, and stays put when neither has it.
// Rows that live in Game settings › Controller, the panel the Controls row opens.
bool controller_panel_key(const std::string& key) {
    static const std::set<std::string> keys = {"setting-controller", "setting-controller_layout", "setting-controller_preset",
                                               "setting-touchpad_hold", "setting-rumble", "setting-usb_controllers", "setting-pointer_stick",
                                               "setting-pointer_speed", "button-mapping", "heading-until-kit-update"};
    return keys.count(key) != 0;
}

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
    // The Controller panel: its rows are one Cross away from the list; anything else is back on the list.
    if (modals.back().id == "controller-panel") {
        if (controller_panel_key(key)) return restore();
        simulation.action("circle");
        if (shown()) return true;
    }
    if (controller_panel_key(key)) {
        if (simulation.state().navigation.modals.back().id == "game-settings" && simulation.action("focus:change-settings"))
            simulation.action("cross");
        if (simulation.state().navigation.modals.back().id == "game-settings-list" && simulation.action("focus:controller-panel")) {
            simulation.action("cross");
            if (shown()) return true;
            simulation.action("circle");
        }
        return restore();
    }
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

const playden::homebrew::ViewRow* find_row(playden::homebrew::Simulation& simulation, const std::string& key) {
    settings_page_with(simulation, key);
    for (const auto& row : simulation.view().rows)
        if (row.key == key) return &row;
    return nullptr;
}

void t08_nested_settings_restore_openers(const std::filesystem::path& fixtures,
                                         const std::filesystem::path& profile) {
    playden::homebrew::Simulation simulation(fixtures, profile);
    load_settings_data(simulation, fixtures);
    simulation.action("details:900001");
    activate(simulation, "details-more");
    activate(simulation, "game-settings");
    check(find_row(simulation, "setting-resolution") && find_row(simulation, "setting-resolution")->value == "1920×1080",
          "T08 sheet shows the recipe resolution");
    check(find_row(simulation, "setting-frame_limit") && !find_row(simulation, "setting-frame_limit")->enabled,
          "T08 dxvk.conf rows are listed but disabled until the kit reads dxvk.conf");
    activate(simulation, "setting-resolution");
    {
        // The 4:3 sizes come after the widescreen ones, under one heading the focus passes over.
        std::vector<std::string> keys;
        std::string heading;
        for (const auto& row : simulation.view().rows) {
            keys.push_back(row.key);
            if (row.key == "heading-choice-4") heading = row.kind == playden::homebrew::RowKind::Separator && !row.enabled ? row.title : "";
        }
        check(keys.size() >= 8 && std::vector<std::string>(keys.begin(), keys.begin() + 8) ==
                                      std::vector<std::string>{"choice-0", "choice-1", "choice-2", "choice-3",
                                                               "heading-choice-4", "choice-4", "choice-5", "choice-6"},
              "T08 Resolution lists the 4:3 sizes after the widescreen ones");
        check(heading == "4:3 \u00b7 for older games", "T08 a heading names the 4:3 sizes");
        check(!simulation.action("focus:heading-choice-4"), "T08 the heading takes no focus");
    }
    activate(simulation, "choice-2");
    check(simulation.state().navigation.focus_key == "setting-resolution", "T08 picker restores its opener");
    check(simulation.state().game_settings.at(SteamId(900001)).overrides.at("resolution") == "2560x1440", "T08 picker saves the override");
    check(find_row(simulation, "setting-resolution")->modified, "T08 changed row is marked");
    {
        // Down from 3840×2160 passes over the 4:3 heading; the saved 4:3 size is focused on reopening; Triangle resets it.
        activate(simulation, "setting-resolution");
        simulation.action("down");
        simulation.action("down");
        check(simulation.state().navigation.focus_key == "choice-4", "T08 Down passes over the 4:3 heading");
        simulation.action("cross");
        check(simulation.state().game_settings.at(SteamId(900001)).overrides.at("resolution") == "1024x768",
              "T08 a 4:3 size below the heading is saved");
        activate(simulation, "setting-resolution");
        check(simulation.state().navigation.focus_key == "choice-4", "T08 reopening focuses the saved 4:3 size");
        simulation.action("circle");
        simulation.action("focus:setting-resolution");
        simulation.action("triangle");
        check(!simulation.state().game_settings.at(SteamId(900001)).overrides.count("resolution"),
              "T08 Triangle resets a 4:3 size");
        activate(simulation, "setting-resolution");
        activate(simulation, "choice-2");
    }
    check(find_row(simulation, "preset-picker")->value == "Custom \u00b7 from Playden default", "T08 preset reads Custom after a change");
    activate(simulation, "setting-extra_arguments");
    simulation.text("--fixture");
    simulation.action("circle");
    check(!simulation.state().game_settings.at(SteamId(900001)).overrides.count("extra_arguments"), "T08 cancelling text edit discards changes");
    activate(simulation, "setting-extra_arguments");
    simulation.text("--fixture");
    simulation.action("done");
    check(simulation.state().game_settings.at(SteamId(900001)).overrides.at("extra_arguments") == "--fixture",
          "T08 committing text edit saves the override");
    activate(simulation, "setting-extra_arguments");
    simulation.text(" \"unclosed");
    simulation.action("done");
    check(simulation.state().editor.active && simulation.state().game_settings.at(SteamId(900001)).overrides.at("extra_arguments") == "--fixture",
          "T08 invalid arguments keep the editor open and the old value");
    simulation.action("circle");
    // Choosing the inherited value removes the override instead of storing a copy.
    activate(simulation, "setting-controller");
    activate(simulation, "choice-0");
    check(!simulation.state().game_settings.at(SteamId(900001)).overrides.count("controller"), "T08 inherited choice is not an override");
    // Triangle resets the focused row to the preset value.
    settings_page_with(simulation, "setting-resolution");
    check(simulation.action("focus:setting-resolution") && simulation.action("triangle"), "T08 triangle resets");
    check(!simulation.state().game_settings.at(SteamId(900001)).overrides.count("resolution"), "T08 reset removes the override");
    simulation.action("circle");  // the list returned to the summary
    simulation.action("circle");  // Game settings returned to Game actions
    simulation.action("circle");
    simulation.action("details:900002");
    activate(simulation, "details-more");
    activate(simulation, "game-settings");
    activate(simulation, "setting-extra_arguments");
    check(simulation.state().editor.value.empty(), "T08 custom arguments do not leak to another game");
    simulation.action("circle");
    simulation.action("circle");
    simulation.action("circle");
    playden::homebrew::Simulation restored(fixtures, profile);
    check(restored.state().game_settings.at(SteamId(900001)).overrides.at("extra_arguments") == "--fixture"
              && !restored.state().game_settings.count(SteamId(900002)),
          "T08 per-game overrides persist independently");
}

void t08b_settings_sheet_rules(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    namespace rt = playden::runtime;
    playden::homebrew::Simulation simulation(fixtures, profile);
    load_settings_data(simulation, fixtures);
    simulation.action("details:900001");
    activate(simulation, "details-more");
    activate(simulation, "game-settings");
    // Game settings opens on a summary, with the focus on Change settings…; nothing is changed yet.
    check(simulation.state().navigation.modals.back().action_keys ==
              std::vector<std::string>{"preset-picker", "heading-your-changes", "summary-none", "change-settings",
                                       "save-my-preset", "share-recipe", "divider", "reset-settings", "cancel"},
          "T08b Game settings opens on the summary");
    check(simulation.state().navigation.focus_key == "change-settings", "T08b the summary opens on Change settings");
    check(find_row(simulation, "summary-none") && find_row(simulation, "summary-none")->value == "Playden default" &&
              find_row(simulation, "cancel")->title == "Close",
          "T08b with no changes the summary names the preset");
    check(simulation.view().legends == std::vector<std::string>{"Cross Select", "Circle Close"}, "T08b the summary's buttons");
    simulation.action("up");
    check(simulation.state().navigation.focus_key == "preset-picker", "T08b the summary's lines never take the focus");
    activate(simulation, "change-settings");
    check(simulation.state().navigation.modals.back().id == "game-settings-list" &&
              simulation.view().legends == std::vector<std::string>{"Cross Change", "Triangle Reset", "L1/R1 Jump", "Circle Back"},
          "T08b Change settings opens the list");
    // Rows by topic: the frame-rate rows sit together in Display, and focus steps over the headings.
    const auto& keys = simulation.state().navigation.modals.back().action_keys;
    const std::vector<std::string> top(keys.begin(), keys.begin() + std::min<std::size_t>(keys.size(), 25));
    check(top == std::vector<std::string>{"heading-game", "setting-launch_option", "setting-extra_arguments",
                                          "heading-display", "setting-resolution", "setting-refresh", "setting-frame_limit",
                                          "setting-framegen", "setting-vsync", "setting-performance_overlay", "setting-overlay_detail",
                                          "setting-scaling", "setting-window_view", "heading-controls", "controller-panel", "heading-sound",
                                          "setting-volume", "setting-microphone", "section-compatibility", "section-advanced", "divider",
                                          "cancel"},
          "T08b the sheet groups rows by topic");
    check(keys.back() == "cancel" && find_row(simulation, "cancel")->title == "Back", "T08b the list ends with Back");
    check(find_row(simulation, "heading-display") && find_row(simulation, "heading-display")->title == "Display" &&
              !find_row(simulation, "heading-display")->enabled,
          "T08b topic headings only label rows");
    check(find_row(simulation, "setting-refresh") && find_row(simulation, "setting-refresh")->title == "Refresh rate",
          "T08b Refresh rate is listed without a 120 Hz kit");
    simulation.action("focus:setting-resolution");
    simulation.action("down");
    check(simulation.state().navigation.focus_key == "setting-refresh", "T08b Refresh rate follows Resolution");
    simulation.action("down");
    check(simulation.state().navigation.focus_key == "setting-frame_limit", "T08b Frame limit follows Refresh rate");
    simulation.action("focus:setting-window_view");
    simulation.action("down");
    check(simulation.state().navigation.focus_key == "controller-panel", "T08b Down steps over a heading");
    simulation.action("focus:controller-panel");
    simulation.action("up");
    check(simulation.state().navigation.focus_key == "setting-window_view", "T08b Up steps over a heading");
    // Controls is one row: the Controller panel, with the older rows while the runtime kit can't read layouts.
    simulation.action("focus:controller-panel");
    simulation.action("cross");
    {
        const auto& panel = simulation.state().navigation.modals.back();
        check(panel.id == "controller-panel" &&
                  panel.action_keys == std::vector<std::string>{"setting-controller", "setting-controller_layout",
                                                                "setting-touchpad_hold", "setting-rumble", "setting-usb_controllers",
                                                                "setting-controller_preset", "button-mapping",
                                                                "setting-pointer_stick", "setting-pointer_speed", "divider",
                                                                "cancel"},
              "T08b the Controller panel lists the controller rows, the older ones last");
        check(find_row(simulation, "setting-controller")->title == "Game sees", "T08b the mode row is Game sees in the panel");
        check(simulation.view().comparison && simulation.view().comparison->single &&
                  simulation.view().comparison->rows.size() == 21,
              "T08b the panel's card lists what each input sends");
    }
    simulation.action("circle");
    // Compatibility expands inline; graphics is locked by the recipe and scaling is
    // disabled on DXVK with its reason.
    check(!find_row(simulation, "setting-graphics"), "T08b Compatibility starts collapsed");
    activate(simulation, "section-compatibility");
    {
        // Compatibility: Graphics, then the Steam rows under their own heading, then Windows; Logging is in Advanced.
        const auto& open = simulation.state().navigation.modals.back().action_keys;
        const auto at = [&](const char* key) { return std::find(open.begin(), open.end(), key) - open.begin(); };
        const auto end = static_cast<std::ptrdiff_t>(open.size());
        check(at("setting-reported_vram") < at("heading-steam") && at("heading-steam") + 1 == at("setting-steam_features") &&
                  at("setting-steam_input") < at("heading-windows") && at("heading-windows") + 1 == at("setting-windows_version"),
              "T08b Compatibility lists a Steam heading above Windows");
        check(find_row(simulation, "heading-steam") && find_row(simulation, "heading-steam")->title == "Steam",
              "T08b the Steam heading is named");
        check(at("setting-logging") == end, "T08b Logging is not under Compatibility");
        activate(simulation, "section-advanced");
        const auto& both = simulation.state().navigation.modals.back().action_keys;
        const auto logging = std::find(both.begin(), both.end(), "setting-logging");
        const auto advanced = std::find(both.begin(), both.end(), "section-advanced");
        check(logging != both.end() && advanced < logging && *(advanced + 1) == "setting-logging",
              "T08b Logging is the first row of Advanced");
        activate(simulation, "section-advanced");
    }
    const auto* graphics = find_row(simulation, "setting-graphics");
    check(graphics && graphics->enabled && graphics->badge == "Required by this game", "T08b graphics is locked by the recipe");
    const auto* scaling = find_row(simulation, "setting-scaling");
    check(scaling && !scaling->enabled && scaling->subtitle == "DXVK games always fit the screen and keep their shape.", "T08b scaling shows its reason");
    activate(simulation, "setting-graphics");
    check(simulation.state().navigation.modals.back().title == "Change anyway?", "T08b a locked row asks before it changes");
    simulation.action("circle");
    check(simulation.state().navigation.modals.back().id == "game-settings-list", "T08b locked rows do not open a picker");
    // Change anyway, then back out without a value: the unlock is a change, and the summary lists the row.
    activate(simulation, "setting-graphics");
    activate(simulation, "unlock-setting");
    while (simulation.state().navigation.modals.back().id != "game-settings-list") simulation.action("circle");
    simulation.action("circle");
    check(simulation.state().navigation.modals.back().id == "game-settings" && find_row(simulation, "summary-graphics") &&
              !find_row(simulation, "summary-graphics")->value.empty() && find_row(simulation, "reset-settings")->enabled,
          "T08b an unlocked row is in the summary");
    activate(simulation, "change-settings");
    // Launch options come from the recipe.
    activate(simulation, "setting-launch_option");
    check(find_row(simulation, "choice-1") && find_row(simulation, "choice-1")->title == "Lost Coast", "T08b launch options list recipe entries");
    activate(simulation, "choice-1");
    // A preset clears overrides and becomes the base.
    activate(simulation, "preset-picker");
    activate(simulation, "preset-mouse-driven");
    const auto& record = simulation.state().game_settings.at(SteamId(900001));
    check(record.preset_id == "mouse-driven" && record.overrides.empty(), "T08b choosing a preset clears overrides");
    check(find_row(simulation, "preset-picker")->value == "Mouse-driven game", "T08b preset row names the preset");
    rt::EffectiveSettings settings;
    check(simulation.EffectiveSettingsFor(SteamId(900001), &settings) && settings.values.at("controller").value == "keyboard",
          "T08b preset values apply");
    // The sheet's settings produce a profile prospero-win accepts.
    rt::ProsperoProfile generated;
    std::string reason;
    check(rt::RenderProsperoProfile(simulation.RecipeFor(SteamId(900001)), settings, {"playden-steam-900001", "/data/playden/games/900001"},
                                    &generated, &reason), "T08b sheet settings render a valid prospero profile");
    // Reset all returns to the preset.
    // Pointer speed is in the Controller panel; the Controls row says the panel has a change.
    check(find_row(simulation, "controller-panel") && find_row(simulation, "controller-panel")->value == "Default",
          "T08b the Controller row starts at Default");
    activate(simulation, "setting-pointer_speed");
    activate(simulation, "choice-4");
    check(!simulation.state().game_settings.at(SteamId(900001)).overrides.empty(), "T08b override recorded");
    check(simulation.state().navigation.modals.back().id == "controller-panel", "T08b a choice returns to the Controller panel");
    simulation.action("circle");
    check(find_row(simulation, "controller-panel") && find_row(simulation, "controller-panel")->value == "Changed" &&
              find_row(simulation, "controller-panel")->modified,
          "T08b the Controller row marks its change");
    activate(simulation, "reset-settings");
    check(simulation.state().game_settings.at(SteamId(900001)).overrides.empty(), "T08b reset all clears overrides");
    simulation.action("circle");
    const auto toast = std::find_if(simulation.state().notices.begin(), simulation.state().notices.end(),
                                    [](const playden::homebrew::Notice& notice) { return notice.id == "settings-saved"; });
    check(toast != simulation.state().notices.end() && toast->message == "Settings saved \u00b7 Mouse-driven game"
              && toast->detail == "1 change applies on next launch",
          "T08b closing the sheet announces what changed");
    check(simulation.state().navigation.modals.back().id == "context", "T08b closing Game settings returns to Game actions");
    activate(simulation, "game-settings");
    // dxvk.conf rows appear when the kit reads dxvk.conf.
    rt::KitCapabilities kit;
    kit.dxvk_config = true;
    kit.usb_hid = true;
    kit.environment = true;
    simulation.SetKitCapabilities(kit);
    activate(simulation, "setting-usb_controllers");
    activate(simulation, "choice-1");
    check(simulation.state().game_settings.at(SteamId(900001)).overrides.at("usb_controllers") == "on",
          "T08b USB controllers opt in locally");
    activate(simulation, "setting-usb_controllers");
    activate(simulation, "choice-0");
    check(!simulation.state().game_settings.at(SteamId(900001)).overrides.count("usb_controllers"),
          "T08b Off restores the inherited USB default");
    simulation.action("circle");
    if (!find_row(simulation, "setting-environment")) activate(simulation, "section-advanced");
    activate(simulation, "setting-environment");
    simulation.text("DXVK_A=1;PW_USB_HID=1209:4F54");
    simulation.action("done");
    activate(simulation, "setting-usb_controllers");
    activate(simulation, "clear-usb-filter");
    check(simulation.state().game_settings.at(SteamId(900001)).overrides.at("environment") == "DXVK_A=1",
          "T08b confirming Off clears just the local filter");
    simulation.action("circle");
    check(find_row(simulation, "setting-frame_limit") && find_row(simulation, "setting-frame_limit")->enabled,
          "T08b frame limit appears once the kit supports it");
    // Button mapping: inherit shows the recipe binding; a common key and a typed key save.
    activate(simulation, "button-mapping");
    check(find_row(simulation, "setting-button.options")->value == "Escape", "T08b recipe binding shows");
    activate(simulation, "setting-button.touchpad");
    activate(simulation, "choice-17");
    check(simulation.state().game_settings.at(SteamId(900001)).overrides.at("button.touchpad") == "f5", "T08b common key saves");
    activate(simulation, "setting-button.l3");
    activate(simulation, "choice-custom");
    simulation.text("vk:0x41");
    simulation.action("done");
    check(simulation.state().game_settings.at(SteamId(900001)).overrides.at("button.l3") == "vk:0x41", "T08b typed key saves");
    activate(simulation, "setting-button.touchpad");
    activate(simulation, "choice-0");
    check(!simulation.state().game_settings.at(SteamId(900001)).overrides.count("button.touchpad"), "T08b inherit removes the binding");
    simulation.action("circle");
    check(find_row(simulation, "button-mapping")->modified, "T08b changed bindings mark the row");
    check(!find_row(simulation, "clear-shader-cache"), "T08b maintenance is not in the settings sheet");
    // Maintenance lives on the game page, each action behind a confirmation.
    simulation.action("circle");  // the list returned to the summary
    simulation.action("circle");
    activate(simulation, "game-maintenance");
    check(find_row(simulation, "maintenance-shader") && find_row(simulation, "maintenance-shader")->badge == "Game must be closed",
          "T08b maintenance lists clear shader cache");
    check(find_row(simulation, "maintenance-recreate")->badge == "Prepares bottle", "T08b recreate prepares the bottle");
    simulation.action("r1");
    check(simulation.state().navigation.modals.back().focused_action == 7 &&
              simulation.state().navigation.focus_key == "maintenance-reset",
          "T08b R1 jumps five rows in maintenance, from Repair (under Fix problems) past its heading to Reset settings");
    simulation.action("l1");
    check(simulation.view().legends.size() == 3 && simulation.view().legends[1] == "L1/R1 Jump", "T08b maintenance names the jump");
    activate(simulation, "maintenance-shader");
    check(simulation.state().navigation.modals.back().id == "confirmation", "T08b maintenance asks first");
    activate(simulation, "confirm-destructive");
    check(simulation.state().navigation.modals.back().id == "game-maintenance", "T08b confirming returns to maintenance");
    check(std::any_of(simulation.state().notices.begin(), simulation.state().notices.end(),
                      [](const playden::homebrew::Notice& notice) { return notice.id == "maintenance-900001"; }),
          "T08b clear shader cache reports");
    // Games without a recipe still get a usable sheet.
    simulation.action("circle");
    check(simulation.state().navigation.modals.back().id == "context", "T08b closing Maintenance returns to Game actions");
    simulation.action("circle");
    simulation.action("details:900003");
    activate(simulation, "details-more");
    activate(simulation, "game-settings");
    check(find_row(simulation, "setting-resolution") && find_row(simulation, "setting-resolution")->value == "1920×1080",
          "T08b games without a recipe show Playden defaults");
}

// The preset chooser compares the focused preset with the current values; the Community
// entry is listed but waits for the shared index; L1/R1 jump five rows; Advanced ends with
// the read-only effective command.
void settings_sheet_details(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    playden::homebrew::Simulation simulation(fixtures, profile);
    load_settings_data(simulation, fixtures);
    simulation.action("details:900001");
    activate(simulation, "details-more");
    activate(simulation, "game-settings");
    activate(simulation, "preset-picker");
    check(simulation.view().comparison.has_value(), "preset chooser compares the focused preset");
    check(simulation.action("focus:preset-mouse-driven"), "focus another preset");
    const auto& comparison = *simulation.view().comparison;
    check(!comparison.rows.empty() && !comparison.note.empty() && !comparison.title.empty(),
          "the comparison lists settings and closes with what applies");
    // A game without community recipes says so in a row that can't be chosen.
    const auto* community = find_row(simulation, "recipes-none");
    check(community && !community->enabled && community->title == "None yet", "the chooser says the game has no recipes");
    // Headings set the players' recipes apart from the built-in presets, and focus never stops on them.
    const auto* heading = find_row(simulation, "chooser-heading-community");
    check(heading && heading->title.find("Community recipes") == 0 && find_row(simulation, "chooser-heading-presets"),
          "the chooser has Community recipes and Built-in presets headings");
    for (int step = 0; step < 12; ++step) {
        simulation.action("down");
        check(!playden::homebrew::IsChooserHeading(simulation.state().navigation.focus_key), "focus skips the headings");
    }
    simulation.action("focus:recipes-none");
    simulation.action("cross");
    check(simulation.state().navigation.modals.back().id == "preset-picker", "the community row does nothing");
    simulation.action("circle");
    activate(simulation, "change-settings");
    simulation.action("focus:setting-launch_option");
    simulation.action("r1");
    check(simulation.state().navigation.modals.back().focused_action == 6, "R1 jumps five rows");
    simulation.action("l1");
    check(simulation.state().navigation.modals.back().focused_action == 1, "L1 jumps back");
    activate(simulation, "section-advanced");
    const auto* command = find_row(simulation, "effective-command");
    check(command && command->value == "Read only" && !command->subtitle.empty(), "Advanced ends with the effective command");
    activate(simulation, "effective-command");
    check(simulation.state().navigation.modals.back().title == "Effective command" &&
              !simulation.state().navigation.modals.back().body.empty(),
          "the effective command opens in full");
    simulation.action("circle");
    simulation.action("circle");
}

// A controller layout in effect: its row shows the built-in name, and the rows it replaces say so.
void controller_layout_replaces_rows(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    namespace rt = playden::runtime;
    playden::homebrew::Simulation simulation(fixtures, profile);
    load_settings_data(simulation, fixtures);
    const auto settings_file = profile.string() + ".layout-settings";
    rt::GameSettingsRecord record;
    record.overrides = {{"controller_layout", rt::FindControllerLayoutTemplate("wasd-mouse")->text},
                        {"controller", "keyboard"}, {"controller_preset", "mouse"}, {"touchpad_hold", "mouse"},
                        {"pointer_stick", "left_stick"}};
    std::string reason;
    check(rt::SaveGameSettingsFile(settings_file, {{SteamId(900001), record}}, &reason), "layout: settings saved");
    simulation.SetGameSettingsFile(settings_file);
    simulation.SetKitCapabilities(rt::KitCapabilitiesFromManifest({"input-map", "touchpad-switch"}, true));
    simulation.action("details:900001");
    activate(simulation, "details-more");
    activate(simulation, "game-settings");
    activate(simulation, "change-settings");
    const auto* layout = find_row(simulation, "setting-controller_layout");
    check(layout && layout->value == "WASD and mouse" && layout->enabled, "layout: the row shows the built-in layout's name");
    // The rows the layout replaces aren't in the Controller panel beside it; Touchpad hold stays and still works.
    for (const char* id : {"setting-controller_preset", "button-mapping", "setting-pointer_stick", "setting-pointer_speed"})
        check(!find_row(simulation, id), "layout: a replaced row is not in the panel");
    const auto* hold = find_row(simulation, "setting-touchpad_hold");
    check(hold && hold->enabled && hold->value == "Switch to Mouse", "layout: Touchpad hold works beside a layout");
    check(find_row(simulation, "setting-controller")->enabled, "layout: Controller stays");
    while (!simulation.state().navigation.modals.empty()) simulation.action("circle");
    // Without input-map the row is off and names the runtime kit it needs; the old rows apply.
    simulation.SetKitCapabilities(rt::KitCapabilitiesFromManifest({"touchpad-switch"}, true));
    activate(simulation, "details-more");
    activate(simulation, "game-settings");
    activate(simulation, "change-settings");
    check(!find_row(simulation, "setting-controller_layout")->enabled &&
              find_row(simulation, "setting-controller_layout")->subtitle == "Needs a newer runtime kit with controller layouts.",
          "layout: without input-map the row names the runtime kit it needs");
    check(find_row(simulation, "setting-controller_preset")->enabled, "layout: the preset applies again");
    check(find_row(simulation, "button-mapping") && find_row(simulation, "setting-pointer_stick"),
          "layout: without input-map the older rows are in the panel");
    while (!simulation.state().navigation.modals.empty()) simulation.action("circle");
    std::filesystem::remove(settings_file);
}

// Game settings › Controller: the panel the Controls row opens. On a runtime kit that reads layouts only the layout's
// rows show, the Layout row names what the preset and buttons make; while a layout waits for the runtime kit update the
// older rows play under their heading and the card says what plays today. Triangle on the row resets the whole panel.
void controller_panel(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    namespace rt = playden::runtime;
    playden::homebrew::Simulation simulation(fixtures, profile);
    load_settings_data(simulation, fixtures);
    const auto settings_file = profile.string() + ".panel-settings";
    const auto top = [&] {
        return simulation.state().navigation.modals.empty() ? std::string() : simulation.state().navigation.modals.back().id;
    };
    rt::GameSettingsRecord record;
    record.overrides = {{"controller", "keyboard"}, {"controller_preset", "mouse"}, {"button.triangle", "Escape"},
                        {"resolution", "2560x1440"}};
    std::string reason;
    check(rt::SaveGameSettingsFile(settings_file, {{SteamId(900001), record}}, &reason), "panel: settings saved");
    simulation.SetGameSettingsFile(settings_file);
    simulation.SetKitCapabilities(rt::KitCapabilitiesFromManifest({"input-map", "touchpad-switch"}, true));
    simulation.action("details:900001");
    activate(simulation, "details-more");
    activate(simulation, "game-settings");
    activate(simulation, "change-settings");
    const auto* row = find_row(simulation, "controller-panel");
    check(row && row->title == "Controller" && row->value == "Changed" && row->modified &&
              row->subtitle.find("Keyboard and mouse") == 0 && row->subtitle.find("Mouse preset") != std::string::npos,
          "panel: the Controls row names the mode and what plays");
    activate(simulation, "controller-panel");
    check(top() == "controller-panel", "panel: Cross opens the Controller panel");
    check(!find_row(simulation, "setting-controller_preset") && !find_row(simulation, "button-mapping"),
          "panel: a runtime kit that reads layouts shows no older rows");
    const auto* layout = find_row(simulation, "setting-controller_layout");
    check(layout && layout->value != "None" && !layout->value.empty(), "panel: the Layout row names what the preset makes");
    check(simulation.view().comparison && simulation.view().comparison->title == "Mouse preset" &&
              simulation.view().comparison->note.empty(),
          "panel: the card says what plays");
    while (!simulation.state().navigation.modals.empty()) simulation.action("circle");

    // No layout and the PlayStation controller, on a game whose recipe binds nothing: the Layout row says None.
    {
        rt::GameSettingsRecord plain;
        plain.overrides = {{"controller", "playstation"}};
        check(rt::SaveGameSettingsFile(settings_file, {{SteamId(900001), record}, {SteamId(900004), plain}}, &reason),
              "panel: PlayStation saved");
        simulation.SetGameSettingsFile(settings_file);
        simulation.SetKitCapabilities(rt::KitCapabilitiesFromManifest({"input-map", "touchpad-switch", "input-playstation"}, true));
        simulation.action("details:900004");
        activate(simulation, "details-more");
        activate(simulation, "game-settings");
        activate(simulation, "controller-panel");
        check(find_row(simulation, "setting-controller_layout")->value == "None",
              "panel: no layout and no preset is None, with the PlayStation controller too");
        while (!simulation.state().navigation.modals.empty()) simulation.action("circle");
        simulation.action("details:900001");
    }
    // A layout that waits for the runtime kit update: the older rows under their heading, the card says what plays.
    record.overrides["controller_layout"] = rt::FindControllerLayoutTemplate("wasd-mouse")->text;
    check(rt::SaveGameSettingsFile(settings_file, {{SteamId(900001), record}}, &reason), "panel: layout saved");
    simulation.SetGameSettingsFile(settings_file);
    rt::KitCapabilities waiting;
    waiting.input_map_needs_update = true;
    waiting.touchpad_switch = true;
    simulation.SetKitCapabilities(waiting);
    activate(simulation, "details-more");
    activate(simulation, "game-settings");
    activate(simulation, "change-settings");
    activate(simulation, "controller-panel");
    const auto& keys = simulation.state().navigation.modals.back().action_keys;
    const auto heading = std::find(keys.begin(), keys.end(), "heading-until-kit-update");
    check(heading != keys.end() && heading + 1 != keys.end() && *(heading + 1) == "setting-controller_preset",
          "panel: the older rows follow their heading");
    check(find_row(simulation, "heading-until-kit-update")->title == "Until the runtime kit update", "panel: the heading's words");
    check(find_row(simulation, "setting-controller_layout")->subtitle == rt::kAppliesAfterKitUpdate &&
              std::string(rt::kAppliesAfterKitUpdate).find("runtime kit update") != std::string::npos,
          "panel: the layout says it waits for the runtime kit update");
    simulation.action("focus:setting-controller");
    check(simulation.view().comparison && simulation.view().comparison->title == "Today: Mouse preset" &&
              simulation.view().comparison->note.find("WASD and mouse layout instead") != std::string::npos,
          "panel: the card shows today's controls and what comes after the update");
    while (!simulation.state().navigation.modals.empty()) simulation.action("circle");

    // Triangle on the Controller row: every panel setting goes back, after a question; others stay.
    activate(simulation, "details-more");
    activate(simulation, "game-settings");
    activate(simulation, "change-settings");
    simulation.action("focus:controller-panel");
    simulation.action("triangle");
    check(top() == "confirmation" && simulation.state().navigation.modals.back().title == "Reset the controller settings?" &&
              simulation.state().navigation.modals.back().body.find("4 settings") == 0,
          "panel: Reset asks first and counts the settings");
    simulation.action("focus:controller-reset-confirm");
    simulation.action("cross");
    const auto& overrides = simulation.state().game_settings.at(SteamId(900001)).overrides;
    check(top() == "game-settings-list" && overrides.size() == 1 && overrides.count("resolution"),
          "panel: Reset clears the controller settings and keeps the others");
    check(find_row(simulation, "controller-panel")->value == "Default", "panel: the row is back to Default");
    simulation.action("triangle");
    check(top() == "game-settings-list", "panel: nothing to reset asks nothing");

    // A Gamepad layout with Keyboard and mouse: the panel names it as the player's own, and the card says the
    // controller buttons reach nothing.
    simulation.SetKitCapabilities(rt::KitCapabilitiesFromManifest({"input-map", "touchpad-switch"}, true));
    record.overrides = {{"controller", "keyboard"}, {"controller_layout", rt::FindControllerLayoutTemplate("gamepad")->text}};
    check(rt::SaveGameSettingsFile(settings_file, {{SteamId(900001), record}}, &reason), "panel: Gamepad layout saved");
    simulation.SetGameSettingsFile(settings_file);
    activate(simulation, "controller-panel");
    check(find_row(simulation, "setting-controller_layout")->value == "Custom",
          "panel: a template's layout in another mode is the player's own");
    simulation.action("focus:setting-controller");
    {
        const auto& card = simulation.view().comparison;
        const auto cross = card ? std::find_if(card->rows.begin(), card->rows.end(), [](const auto& row) { return row[0] == "Cross"; })
                                : decltype(card->rows.begin()){};
        check(card && cross != card->rows.end() && (*cross)[2] == "Nothing", "panel: a controller button sends nothing without a controller");
    }
    // Back from the layout editor returns to its row, and Back from the panel to the Controller row.
    activate(simulation, "setting-controller_layout");
    check(top() == "controller-layout", "panel: the layout row opens the editor");
    simulation.action("circle");
    check(top() == "controller-panel" && simulation.state().navigation.focus_key == "setting-controller_layout",
          "panel: Back from the editor returns to the layout row");
    simulation.action("circle");
    check(top() == "game-settings-list" && simulation.state().navigation.focus_key == "controller-panel",
          "panel: Back from the panel returns to the Controller row");

    // A record at its last revision: Reset asks, then changes nothing.
    record.revision = std::numeric_limits<std::uint64_t>::max();
    check(rt::SaveGameSettingsFile(settings_file, {{SteamId(900001), record}}, &reason), "panel: exhausted record saved");
    simulation.SetGameSettingsFile(settings_file);
    simulation.action("focus:controller-panel");
    simulation.action("triangle");
    simulation.action("focus:controller-reset-confirm");
    simulation.action("cross");
    check(simulation.state().game_settings.at(SteamId(900001)).overrides == record.overrides &&
              simulation.state().game_settings.at(SteamId(900001)).revision == std::numeric_limits<std::uint64_t>::max(),
          "panel: Reset leaves an exhausted record as it was");
    while (!simulation.state().navigation.modals.empty()) simulation.action("circle");
    std::filesystem::remove(settings_file);
}

// Touchpad hold › Switch to a template…: on a runtime kit that swaps to a layout, the Touchpad hold sheet offers the
// templates with a preview against the game's controls; the choice is copied into the game, the panel names it and its
// card shows the held controls; Off clears it. Without launcher-map the row isn't offered.
void controller_touchpad_hold_template(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    namespace rt = playden::runtime;
    playden::homebrew::Simulation simulation(fixtures, profile);
    load_settings_data(simulation, fixtures);
    const auto game = SteamId(900004);
    const auto top = [&] {
        return simulation.state().navigation.modals.empty() ? std::string() : simulation.state().navigation.modals.back().id;
    };
    const auto override_of = [&](const char* id) -> std::string {
        const auto record = simulation.state().game_settings.find(game);
        if (record == simulation.state().game_settings.end()) return "<none>";
        const auto found = record->second.overrides.find(id);
        return found == record->second.overrides.end() ? std::string("<none>") : found->second;
    };
    simulation.SetKitCapabilities(rt::KitCapabilitiesFromManifest({"input-map", "touchpad-switch", "launcher-map"}, true));
    simulation.action("details:900004");
    activate(simulation, "details-more");
    activate(simulation, "game-settings");
    activate(simulation, "setting-touchpad_hold");
    check(top() == "choice-picker" && find_row(simulation, "touchpad-hold-template") &&
              find_row(simulation, "touchpad-hold-template")->title == "Switch to a template\u2026",
          "hold template: the Touchpad hold sheet offers Switch to a template");
    activate(simulation, "touchpad-hold-template");
    check(top() == "hold-templates" && simulation.state().navigation.modals.back().title == "Switch to",
          "hold template: the templates open");
    simulation.action("focus:hold-template-arrows");
    check(simulation.view().comparison && simulation.view().comparison->current == "Game layout" &&
              simulation.view().comparison->column == "While held" && simulation.view().comparison->rows.size() == 21,
          "hold template: the preview compares the game's controls with the held ones");
    activate(simulation, "hold-template-arrows");
    const auto* arrows = rt::FindControllerLayoutTemplate("arrows");
    check(top() == "controller-panel" && override_of("touchpad_hold") == "mouse" &&
              override_of("touchpad_hold_layout") == arrows->text && override_of("touchpad_hold_controller") == arrows->mode,
          "hold template: the template is copied into the game and the panel comes back");
    check(find_row(simulation, "setting-touchpad_hold")->value == "Switch to Arrow keys", "hold template: the panel names it");
    simulation.action("focus:setting-touchpad_hold");
    check(simulation.view().comparison && simulation.view().comparison->title == "While the touchpad is held" &&
              simulation.view().comparison->single,
          "hold template: the card shows the held controls");
    // The sheet marks the template, not Switch to Mouse; Off clears it.
    activate(simulation, "setting-touchpad_hold");
    check(find_row(simulation, "touchpad-hold-template")->selected && find_row(simulation, "touchpad-hold-template")->value == "Arrow keys",
          "hold template: the sheet marks the template");
    activate(simulation, "choice-0");
    // Off is the inherited value, so no override is left either.
    check(override_of("touchpad_hold") != "mouse" && override_of("touchpad_hold_layout") == "<none>" &&
              override_of("touchpad_hold_controller") == "<none>",
          "hold template: Off clears the template");
    while (!simulation.state().navigation.modals.empty()) simulation.action("circle");
    // Triangle on Touchpad hold resets the template with it.
    activate(simulation, "details-more");
    activate(simulation, "game-settings");
    activate(simulation, "setting-touchpad_hold");
    activate(simulation, "touchpad-hold-template");
    activate(simulation, "hold-template-arrows");
    simulation.action("focus:setting-touchpad_hold");
    simulation.action("triangle");
    check(override_of("touchpad_hold") == "<none>" && override_of("touchpad_hold_layout") == "<none>" &&
              override_of("touchpad_hold_controller") == "<none>",
          "hold template: Triangle resets Touchpad hold and its template");
    check(!simulation.view().comparison || simulation.view().comparison->title != "While the touchpad is held",
          "hold template: no held card without the switch");
    while (!simulation.state().navigation.modals.empty()) simulation.action("circle");
    // A template the recipe sets: Switch to Mouse turns it off with an empty value, so the recipe's doesn't come back.
    {
        playden::homebrew::Simulation recipe_game(fixtures, profile);
        std::vector<rt::SettingsPreset> presets;
        rt::GameRecipe recipe;
        std::string reason;
        const auto source = fixtures.parent_path().parent_path();
        check(rt::ParseSettingsPresets(read_text(source / "runtime/presets.json"), &presets, &reason), "hold template: presets load");
        check(rt::ParseGameRecipe(read_text(source / "runtime/recipes/steam-220-hl2-v1.json"), &recipe, &reason),
              "hold template: recipe loads");
        recipe.app_id = 900004;
        recipe.defaults["touchpad_hold"] = "mouse";
        recipe.defaults["touchpad_hold_layout"] = rt::FindControllerLayoutTemplate("arrows")->text;
        recipe_game.SetSettingsData(std::move(presets), {std::move(recipe)});
        recipe_game.SetKitCapabilities(rt::KitCapabilitiesFromManifest({"input-map", "touchpad-switch", "launcher-map"}, true));
        recipe_game.action("details:900004");
        activate(recipe_game, "details-more");
        activate(recipe_game, "game-settings");
        activate(recipe_game, "setting-touchpad_hold");
        check(find_row(recipe_game, "touchpad-hold-template")->selected, "hold template: the recipe's template is the choice");
        activate(recipe_game, "choice-1");
        const auto& overrides = recipe_game.state().game_settings.at(game).overrides;
        check(overrides.count("touchpad_hold_layout") && overrides.at("touchpad_hold_layout").empty(),
              "hold template: Switch to Mouse turns the recipe's template off");
        rt::EffectiveSettings values;
        check(recipe_game.EffectiveSettingsFor(game, &values) && rt::ChosenValue(values.values.at("touchpad_hold_layout")).empty(),
              "hold template: no template plays");
        while (!recipe_game.state().navigation.modals.empty()) recipe_game.action("circle");
    }
    // Without launcher-map: no Switch to a template….
    simulation.SetKitCapabilities(rt::KitCapabilitiesFromManifest({"input-map", "touchpad-switch"}, true));
    activate(simulation, "details-more");
    activate(simulation, "game-settings");
    activate(simulation, "setting-touchpad_hold");
    check(top() == "choice-picker" && !find_row(simulation, "touchpad-hold-template"),
          "hold template: not offered without a runtime kit that swaps to a layout");
    while (!simulation.state().navigation.modals.empty()) simulation.action("circle");
}

// Controller layout › My templates: Save as my template…, the Templates sheet with the player's own first, their menu
// (Rename…, Update from this game, Delete…), the refusals, and the 50 limit read from my-templates.json.
void controller_layout_my_templates(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    namespace rt = playden::runtime;
    playden::homebrew::Simulation simulation(fixtures, profile);
    const auto game = SteamId(900002);
    const auto top = [&] {
        return simulation.state().navigation.modals.empty() ? std::string() : simulation.state().navigation.modals.back().id;
    };
    const auto saved = [&]() -> std::string {
        const auto record = simulation.state().game_settings.find(game);
        if (record == simulation.state().game_settings.end()) return "<none>";
        const auto found = record->second.overrides.find("controller_layout");
        return found == record->second.overrides.end() ? std::string("<none>") : found->second;
    };
    const auto type_name = [&](const std::string& name) {
        simulation.action("clear");
        simulation.text(name);
        simulation.action("done");
    };
    check(simulation.scenario("controller-layout"), "my templates: the editor opens");
    // The Gamepad defaults are the built-in Gamepad template: nothing of the player's to keep.
    activate(simulation, "layout-save-template");
    check(top() == "confirmation" && simulation.state().navigation.modals.back().body.find("the Gamepad template") != std::string::npos,
          "my templates: a built-in template as it is is refused");
    simulation.action("cross");
    // Cross sends the left mouse button: a layout of the player's, saved under a name of theirs.
    activate(simulation, "layout-input-cross");
    activate(simulation, "layout-kind-mouse");
    activate(simulation, "layout-mouse-left");
    const auto layout = saved();
    activate(simulation, "layout-save-template");
    check(simulation.state().editor.active && simulation.state().editor.purpose == "Template name" &&
              !simulation.state().editor.value.empty(),
          "my templates: Save opens the keyboard with the game's name");
    type_name("Menus");
    check(top() == "confirmation" && simulation.state().navigation.modals.back().title == "Saved \u201cMenus\u201d",
          "my templates: Save says so");
    simulation.action("cross");
    check(simulation.MyTemplates().size() == 1 && simulation.MyTemplates()[0].name == "Menus" &&
              simulation.MyTemplates()[0].mode == "xinput" && simulation.MyTemplates()[0].layout == layout,
          "my templates: the layout and its mode are kept");
    check(simulation.view().subtitle.find("Menus") != std::string::npos, "my templates: the editor names the layout by its template");
    // The same name again keeps the keyboard open with the reason.
    activate(simulation, "layout-save-template");
    type_name("menus");
    check(simulation.state().editor.active && simulation.MyTemplates().size() == 1, "my templates: a name taken keeps the keyboard");
    simulation.action("circle");

    // Templates: the player's first under their heading; Triangle on one opens its menu.
    simulation.action("triangle");
    check(top() == "layout-templates", "my templates: Templates opens");
    const auto mine = "layout-template-" + simulation.MyTemplates()[0].id;
    {
        const auto& keys = simulation.state().navigation.modals.back().action_keys;
        check(keys.size() > 3 && keys[0] == "heading-templates-mine" && keys[1] == mine && keys[2] == "heading-templates-builtin",
              "my templates: the player's come first, under their heading");
        check(find_row(simulation, "heading-templates-mine")->title == "My templates \u00b7 made by you" &&
                  find_row(simulation, "heading-templates-builtin")->title == "Built-in templates \u00b7 from Playden",
              "my templates: the headings' words");
        check(simulation.state().navigation.focus_key == mine, "my templates: Templates opens on the layout's own template");
    }
    check(simulation.view().comparison && simulation.view().comparison->hint.rfind("Made by you.", 0) == 0 &&
              std::find(simulation.view().legends.begin(), simulation.view().legends.end(), "Triangle Manage") !=
                  simulation.view().legends.end(),
          "my templates: the preview and Triangle Manage");
    simulation.action("triangle");
    check(top() == "layout-mytemplate-menu" && simulation.state().navigation.modals.back().title == "Menus",
          "my templates: Triangle opens the template's menu");
    check(!find_row(simulation, "mytemplate-update")->enabled && find_row(simulation, "mytemplate-update")->subtitle == "No changes to add",
          "my templates: nothing to update from the same layout");
    activate(simulation, "mytemplate-rename");
    check(simulation.state().editor.active && simulation.state().editor.value == "Menus", "my templates: Rename has the name");
    type_name("Point and click");
    check(top() == "layout-templates" && simulation.MyTemplates()[0].name == "Point and click" &&
              simulation.state().navigation.focus_key == mine,
          "my templates: Rename comes back to the renamed row");

    // Gamepad, then Update: the built-in one can't be kept as the player's.
    activate(simulation, "layout-template-gamepad");
    activate(simulation, "layout-template-confirm");
    simulation.action("triangle");
    simulation.action("focus:" + mine);
    simulation.action("triangle");
    check(find_row(simulation, "mytemplate-update")->enabled, "my templates: another layout can update it");
    activate(simulation, "mytemplate-update");
    check(top() == "confirmation" && simulation.state().navigation.modals.back().title == "The template was not updated" &&
              simulation.MyTemplates()[0].layout == layout,
          "my templates: Update refuses a built-in layout");
    simulation.action("cross");
    // Delete: asked first; the game's layout stays.
    const auto game_layout = saved();
    simulation.action("focus:" + mine);
    simulation.action("triangle");
    activate(simulation, "mytemplate-delete");
    check(top() == "confirmation" && simulation.state().navigation.modals.back().title == "Delete \u201cPoint and click\u201d?" &&
              simulation.state().navigation.modals.back().body == "Games that used it keep their layouts.",
          "my templates: Delete asks first");
    simulation.action("focus:mytemplate-delete-confirm");
    simulation.action("cross");
    check(top() == "layout-templates" && simulation.MyTemplates().empty() && saved() == game_layout,
          "my templates: Delete removes it and no game changes");
    check(simulation.state().navigation.modals.back().action_keys.front() == "layout-template-gamepad",
          "my templates: without any, Templates lists the built-in ones alone");
    while (!simulation.state().navigation.modals.empty()) simulation.action("circle");

    // Templates are copies: a second game that used one keeps its copy when the template changes or goes.
    {
        check(simulation.scenario("controller-layout"), "my templates: the first game's editor");
        activate(simulation, "layout-input-circle");
        activate(simulation, "layout-kind-mouse");
        activate(simulation, "layout-mouse-right");
        activate(simulation, "layout-save-template");
        type_name("Shared");
        simulation.action("cross");
        const auto shared = simulation.MyTemplates().back();
        // The second game takes it from Templates.
        while (!simulation.state().navigation.modals.empty()) simulation.action("circle");
        // A game no earlier test left at its last settings revision.
        const auto other = SteamId(900004);
        simulation.action("details:900004");
        activate(simulation, "details-more");
        activate(simulation, "game-settings");
        activate(simulation, "setting-controller_layout");
        simulation.action("triangle");
        activate(simulation, "layout-template-" + shared.id);
        activate(simulation, "layout-template-confirm");
        const auto copy = [&]() -> std::pair<std::string, std::string> {
            const auto& overrides = simulation.state().game_settings.at(other).overrides;
            const auto layout_it = overrides.find("controller_layout");
            const auto mode_it = overrides.find("controller");
            return {layout_it == overrides.end() ? std::string() : layout_it->second,
                    mode_it == overrides.end() ? std::string() : mode_it->second};
        };
        const auto taken = copy();
        check(taken.first == shared.layout, "my templates: a template's layout is copied into the game");
        // The first game changes and updates the template, then deletes it: the second keeps its copy.
        while (!simulation.state().navigation.modals.empty()) simulation.action("circle");
        simulation.action("details:900002");
        activate(simulation, "details-more");
        activate(simulation, "game-settings");
        activate(simulation, "setting-controller_layout");
        activate(simulation, "layout-input-square");
        activate(simulation, "layout-kind-mouse");
        activate(simulation, "layout-mouse-middle");
        simulation.action("triangle");
        simulation.action("focus:layout-template-" + shared.id);
        simulation.action("triangle");
        activate(simulation, "mytemplate-update");
        check(rt::FindMyTemplate(simulation.MyTemplates(), shared.id)->layout != shared.layout, "my templates: Update changes the template");
        check(copy() == taken, "my templates: Update changes no game");
        simulation.action("focus:layout-template-" + shared.id);
        simulation.action("triangle");
        activate(simulation, "mytemplate-delete");
        simulation.action("focus:mytemplate-delete-confirm");
        simulation.action("cross");
        check(!rt::FindMyTemplate(simulation.MyTemplates(), shared.id) && copy() == taken, "my templates: Delete changes no game");
        while (!simulation.state().navigation.modals.empty()) simulation.action("circle");
    }

    // 50 in my-templates.json: Save says so before the keyboard.
    {
        std::vector<rt::MyTemplate> full;
        for (int n = 1; n <= static_cast<int>(rt::kMyTemplatesMax); ++n) {
            char id[32];
            std::snprintf(id, sizeof(id), "my-%016x", n);
            check(rt::AddMyTemplate(&full, id, "Layout " + std::to_string(n), "xinput", layout, n).ok(), "my templates: fill");
        }
        const auto folder = profile.parent_path() / ("my-templates-" + std::to_string(getpid()));
        std::filesystem::create_directories(folder);
        std::filesystem::permissions(folder, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
        const auto path = rt::MyTemplatesPath(folder / "game-settings.json");
        std::string reason;
        check(rt::SaveMyTemplatesFile(path.string(), full, &reason), "my templates: 50 saved");
        check(simulation.SetMyTemplatesFile(path).status == rt::MyTemplatesLoadStatus::kLoaded &&
                  simulation.MyTemplates().size() == rt::kMyTemplatesMax,
              "my templates: 50 load");
        check(simulation.scenario("controller-layout"), "my templates: the editor opens again");
        activate(simulation, "layout-input-cross");
        activate(simulation, "layout-kind-mouse");
        activate(simulation, "layout-mouse-right");
        activate(simulation, "layout-save-template");
        check(top() == "confirmation" && !simulation.state().editor.active &&
                  simulation.state().navigation.modals.back().body.find("50 templates") != std::string::npos,
              "my templates: Save refuses at 50 before the keyboard");
        while (!simulation.state().navigation.modals.empty()) simulation.action("circle");
        std::filesystem::remove_all(folder);
    }
}

// Game settings › Controller layout (#443): the list editor, its sheets, the key picker and Templates. Opening it saves
// nothing; each change saves the whole layout, seeded from what the game used, with its controller mode.
void controller_layout_editor(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    namespace rt = playden::runtime;
    playden::homebrew::Simulation simulation(fixtures, profile);
    const auto game = SteamId(900002);
    const auto saved = [&](const char* id) -> std::string {
        const auto record = simulation.state().game_settings.find(game);
        if (record == simulation.state().game_settings.end()) return "<none>";
        const auto found = record->second.overrides.find(id);
        return found == record->second.overrides.end() ? std::string("<none>") : found->second;
    };
    const auto top = [&] {
        return simulation.state().navigation.modals.empty() ? std::string() : simulation.state().navigation.modals.back().id;
    };
    const auto gamepad = rt::FindControllerLayoutTemplate("gamepad")->text;
    const auto with_line = [&](const std::string& from, const std::string& to) {
        auto text = gamepad;
        const auto at = text.find(from);
        check(at != std::string::npos, "layout editor: the Gamepad layout has the line");
        return text.replace(at, from.size(), to);
    };

    check(simulation.scenario("controller-layout"), "layout editor: the scenario opens");
    check(top() == "controller-layout" && simulation.view().surface == "controller-layout", "layout editor: the editor opens");
    check(saved("controller_layout") == "<none>", "layout editor: opening it saves nothing");
    check(find_row(simulation, "layout-input-cross")->value == "Controller \u00b7 A", "layout editor: Cross starts as the pad's A");
    check(simulation.view().input_panel && simulation.view().input_panel->title == "Cross", "layout editor: the panel shows the focused input");
    {
        const auto& actions = simulation.state().navigation.modals.back().action_keys;
        check(!actions.empty() && actions.front() == "layout-templates", "layout editor: Templates is the first row");
        check(simulation.state().navigation.focus_key == "layout-input-cross", "layout editor: it opens on Cross, not Templates");
    }
    const auto* reserved = find_row(simulation, "layout-reserved-ps");
    check(reserved && !reserved->enabled && reserved->value == "Reserved", "layout editor: PS is reserved and greyed");
    check(find_row(simulation, "layout-input-create")->subtitle.find("capture menu") != std::string::npos,
          "layout editor: Create warns about the capture menu");
    check(!find_row(simulation, "layout-remove")->enabled, "layout editor: nothing to remove before a change");
    simulation.action("circle");
    check(top() == "game-settings-list" && saved("controller_layout") == "<none>", "layout editor: Circle leaves without saving");

    // E3: a mouse button for Cross; the rest of the seed stays, with the controller mode.
    activate(simulation, "setting-controller_layout");
    activate(simulation, "layout-input-cross");
    check(top() == "layout-action" && simulation.view().input_panel, "layout editor: Cross opens the action picker with its panel");
    activate(simulation, "layout-kind-mouse");
    check(top() == "layout-mouse", "layout editor: Mouse lists the mouse buttons");
    activate(simulation, "layout-mouse-left");
    check(top() == "controller-layout", "layout editor: a pick goes back to the list");
    check(saved("controller_layout") == with_line("cross = pad:a", "cross = mouse:left"), "layout editor: the change is saved over the seed");
    check(saved("controller") == "xinput", "layout editor: the layout keeps its controller mode");
    check(find_row(simulation, "layout-remove")->enabled, "layout editor: a saved layout can be removed");

    // Square puts an input back to its default line.
    simulation.action("focus:layout-input-cross");
    simulation.action("square");
    check(saved("controller_layout") == gamepad, "layout editor: Square puts the input back to its controller button");

    // E4: the key picker, up to 4 keys, modifiers first.
    activate(simulation, "layout-input-cross");
    activate(simulation, "layout-kind-keys");
    check(simulation.state().key_picker.active && simulation.state().key_picker.max_keys == 4, "layout editor: Keyboard opens the key picker");
    // A held Left stops at the row's start; a new press goes round to its end.
    {
        const int start = simulation.state().key_picker.focus;
        for (int step = 0; step < 20; ++step) simulation.action("left", true);
        const int edge = simulation.state().key_picker.focus;
        simulation.action("left", true);
        check(simulation.state().key_picker.focus == edge && edge != start, "layout editor: a held Left stops at the row's start");
        simulation.action("left");
        check(simulation.state().key_picker.focus != edge, "layout editor: a new Left goes round the row");
        simulation.action("right");
        check(simulation.state().key_picker.focus == edge, "layout editor: Right comes back");
        for (int step = 0; step < 20 && simulation.state().key_picker.focus != start; ++step) simulation.action("right", true);
        check(simulation.state().key_picker.focus == start, "layout editor: back on A");
    }
    simulation.action("cross");  // A
    simulation.action("down");
    simulation.action("down");   // Ctrl
    simulation.action("cross");
    check((simulation.state().key_picker.keys == std::vector<std::string>{"ctrl", "a"}), "layout editor: modifiers come first");
    for (const char* move : {"up", "right", "cross", "right", "cross"}) simulation.action(move);  // Shift's row: Z, X
    check(simulation.state().key_picker.keys.size() == 4, "layout editor: four keys picked");
    simulation.action("right");
    simulation.action("cross");
    check(simulation.state().key_picker.keys.size() == 4 && !simulation.state().key_picker.refusal.empty(),
          "layout editor: a fifth key is refused");
    simulation.action("triangle");
    check(!simulation.state().key_picker.active && top() == "controller-layout", "layout editor: Triangle accepts the pick");
    check(saved("controller_layout").find("cross = key:ctrl+a+z+x") != std::string::npos, "layout editor: the combination is saved");
    // Circle leaves the pick as it was.
    activate(simulation, "layout-input-cross");
    activate(simulation, "layout-kind-keys");
    simulation.action("square");
    simulation.action("circle");
    check(!simulation.state().key_picker.active && saved("controller_layout").find("cross = key:ctrl+a+z+x") != std::string::npos,
          "layout editor: Circle cancels the picker");
    simulation.action("circle");

    // E5: the left stick as keys, with W A S D to start from and one key per direction.
    activate(simulation, "layout-input-left_stick");
    check(top() == "layout-stick", "layout editor: a stick opens the stick sheet");
    activate(simulation, "layout-stick-mode");
    activate(simulation, "layout-mode-3");
    check(top() == "layout-stick" && find_row(simulation, "layout-stick-key-0"), "layout editor: Keys adds the four directions");
    check(saved("controller_layout").find("left_stick = keys;left_stick_keys = w,s,a,d") != std::string::npos,
          "layout editor: the stick sends W A S D");
    check(!find_row(simulation, "layout-tuning-speed"), "layout editor: Keys has no speed");
    activate(simulation, "layout-stick-key-0");
    check(simulation.state().key_picker.max_keys == 1, "layout editor: a direction takes one key");
    simulation.action("down");  // from W to S
    simulation.action("cross");
    simulation.action("triangle");
    check(simulation.state().key_picker.active && !simulation.state().key_picker.refusal.empty(),
          "layout editor: a key can't come twice in a stick");
    simulation.action("square");
    simulation.action("triangle");
    check(!simulation.state().key_picker.active &&
              saved("controller_layout").find("left_stick_keys = none,s,a,d") != std::string::npos,
          "layout editor: an empty pick sends nothing for that direction");
    activate(simulation, "layout-tuning-deadzone");
    activate(simulation, "layout-value-20");
    check(saved("controller_layout").find("left_stick_deadzone = 20") != std::string::npos, "layout editor: the dead zone is saved");
    activate(simulation, "layout-stick-mode");
    activate(simulation, "layout-mode-4");
    check(find_row(simulation, "layout-tuning-speed") && !find_row(simulation, "layout-stick-key-0"),
          "layout editor: Mouse pointer swaps the rows");
    check(saved("controller_layout").find("left_stick = mouse") != std::string::npos &&
              saved("controller_layout").find("left_stick_keys") == std::string::npos,
          "layout editor: the keys go with the mode");
    simulation.action("circle");

    // E5: a trigger as a button at a threshold.
    activate(simulation, "layout-input-r2");
    activate(simulation, "layout-kind-mouse");
    activate(simulation, "layout-mouse-left");
    check(top() == "layout-action", "layout editor: a trigger stays on its sheet for the threshold");
    activate(simulation, "layout-threshold");
    activate(simulation, "layout-value-30");
    check(saved("controller_layout").find("r2 = mouse:left;r2_threshold = 30") != std::string::npos, "layout editor: the threshold is saved");
    activate(simulation, "layout-kind-analog");
    check(saved("controller_layout").find("r2 = pad:rt") != std::string::npos &&
              saved("controller_layout").find("r2_threshold") == std::string::npos,
          "layout editor: the analog trigger drops the threshold");

    // E6: a template replaces every input, after a confirmation, with its mode.
    const auto cross_now = find_row(simulation, "layout-input-cross")->value;
    simulation.action("triangle");
    check(top() == "layout-templates", "layout editor: Triangle opens Templates");
    simulation.action("focus:layout-template-wasd-mouse");
    {
        const auto& comparison = simulation.view().comparison;
        check(comparison && comparison->title == "WASD and mouse" && comparison->first == "Input" &&
                  comparison->column == "This template" && comparison->compact,
              "layout editor: a focused template shows its preview");
        check(comparison && comparison->rows.size() == 1 + static_cast<std::size_t>(rt::kLayoutInputCount) &&
                  comparison->rows.front()[0] == "Controller" && comparison->rows.front()[1] == "Xbox controller" &&
                  comparison->rows.front()[2] == "Keyboard and mouse",
              "layout editor: the preview lists the controller and every input");
        const auto cross = comparison ? std::find_if(comparison->rows.begin(), comparison->rows.end(),
                                                     [](const auto& row) { return row[0] == "Cross"; })
                                      : decltype(comparison->rows.begin()){};
        check(comparison && cross != comparison->rows.end() && (*cross)[1] == cross_now &&
                  (*cross)[2] == "Key \u00b7 Space",
              "layout editor: the preview compares an input with the template");
        check(comparison && comparison->note.rfind("The controller changes, and ", 0) == 0,
              "layout editor: the preview counts the inputs and names the controller apart");
    }
    activate(simulation, "layout-template-wasd-mouse");
    check(top() == "confirmation" && simulation.state().navigation.focus_key == "cancel",
          "layout editor: a template asks first, on Cancel");
    simulation.action("right");
    simulation.action("cross");
    check(top() == "controller-layout", "layout editor: the confirmation goes back to the list");
    check(saved("controller_layout") == rt::FindControllerLayoutTemplate("wasd-mouse")->text && saved("controller") == "keyboard",
          "layout editor: the template and its mode are saved");
    check(find_row(simulation, "layout-input-cross")->value == "Key \u00b7 Space", "layout editor: the list follows the template");

    // The preview tells a stick's tuning apart: the right stick's speed is the only difference from the template.
    activate(simulation, "layout-input-right_stick");
    activate(simulation, "layout-tuning-speed");
    activate(simulation, "layout-value-1500");
    simulation.action("circle");
    check(top() == "controller-layout", "layout editor: back on the list after the speed");
    // From Cross, Up reaches Templates over the divider; Cross opens it and Circle comes back to it.
    simulation.action("focus:layout-input-cross");
    simulation.action("up");
    check(simulation.state().navigation.focus_key == "layout-save-template", "layout editor: Up from Cross reaches Save as my template");
    simulation.action("up");
    check(simulation.state().navigation.focus_key == "layout-templates", "layout editor: then Templates");
    simulation.action("cross");
    check(top() == "layout-templates", "layout editor: Cross on Templates opens the sheet");
    simulation.action("focus:layout-template-wasd-mouse");
    {
        const auto& comparison = simulation.view().comparison;
        const auto stick = comparison ? std::find_if(comparison->rows.begin(), comparison->rows.end(),
                                                     [](const auto& row) { return row[0] == "Right stick"; })
                                      : decltype(comparison->rows.begin()){};
        check(comparison && stick != comparison->rows.end() && (*stick)[1].find("speed 1500") != std::string::npos &&
                  (*stick)[2] != (*stick)[1],
              "layout editor: a tuning-only difference shows in the preview");
        check(comparison && comparison->note == "1 input changes.", "layout editor: the tuning counts as one change");
    }
    simulation.action("focus:cancel");
    check(!simulation.view().comparison, "layout editor: Cancel shows no preview");
    simulation.action("circle");
    check(top() == "controller-layout" && simulation.state().navigation.focus_key == "layout-templates",
          "layout editor: Circle comes back to Templates");

    // Reset removes the layout; the editor shows what the game uses again.
    activate(simulation, "layout-remove");
    check(saved("controller_layout") == "<none>", "layout editor: Remove the layout removes it");
    check(saved("controller") == "keyboard", "layout editor: Remove leaves Controller as it is");
    check(!find_row(simulation, "layout-remove")->enabled, "layout editor: nothing left to remove");
    simulation.action("circle");

    // A layout the recipe sets is one to edit and to remove: the player's empty value keeps it off.
    {
        playden::homebrew::Simulation recipe_game(fixtures, profile);
        std::vector<rt::SettingsPreset> presets;
        rt::GameRecipe recipe;
        std::string reason;
        const auto source = fixtures.parent_path().parent_path();
        check(rt::ParseSettingsPresets(read_text(source / "runtime/presets.json"), &presets, &reason), "layout editor: presets load");
        check(rt::ParseGameRecipe(read_text(source / "runtime/recipes/steam-220-hl2-v1.json"), &recipe, &reason),
              "layout editor: recipe loads");
        recipe.app_id = 900001;
        recipe.defaults["controller_layout"] = rt::FindControllerLayoutTemplate("mouse")->text;
        recipe.defaults["controller"] = "keyboard";
        recipe_game.SetSettingsData(std::move(presets), {std::move(recipe)});
        recipe_game.SetKitCapabilities(rt::KitCapabilitiesFromManifest({"input-map", "touchpad-switch"}, true));
        recipe_game.action("details:900001");
        activate(recipe_game, "details-more");
        activate(recipe_game, "game-settings");
        activate(recipe_game, "change-settings");
        activate(recipe_game, "setting-controller_layout");
        check(find_row(recipe_game, "layout-input-cross")->value == "Mouse \u00b7 Left button",
              "layout editor: the recipe's layout is the one edited");
        check(find_row(recipe_game, "layout-remove")->enabled, "layout editor: the recipe's layout can be removed");
        activate(recipe_game, "layout-remove");
        const auto& overrides = recipe_game.state().game_settings.at(SteamId(900001)).overrides;
        check(overrides.count("controller_layout") && overrides.at("controller_layout").empty(),
              "layout editor: removing the recipe's layout saves an empty one");
        check(find_row(recipe_game, "layout-input-cross")->value != "Mouse \u00b7 Left button",
              "layout editor: the list shows the rows the game uses without it");
        while (!recipe_game.state().navigation.modals.empty()) recipe_game.action("circle");
    }

    // A layout with one line (an import, say): putting that input back keeps a layout, one line per input, and the
    // old rows stay off.
    {
        playden::homebrew::Simulation recipe_game(fixtures, profile);
        std::vector<rt::SettingsPreset> presets;
        rt::GameRecipe recipe;
        std::string reason;
        const auto source = fixtures.parent_path().parent_path();
        check(rt::ParseSettingsPresets(read_text(source / "runtime/presets.json"), &presets, &reason), "layout editor: presets load");
        check(rt::ParseGameRecipe(read_text(source / "runtime/recipes/steam-220-hl2-v1.json"), &recipe, &reason),
              "layout editor: recipe loads");
        recipe.app_id = 900003;
        recipe.defaults["controller_layout"] = "cross = key:space";
        recipe.defaults["controller"] = "xinput";
        recipe_game.SetSettingsData(std::move(presets), {std::move(recipe)});
        recipe_game.SetKitCapabilities(rt::KitCapabilitiesFromManifest({"input-map", "touchpad-switch"}, true));
        recipe_game.action("details:900003");
        activate(recipe_game, "details-more");
        activate(recipe_game, "game-settings");
        activate(recipe_game, "change-settings");
        activate(recipe_game, "setting-controller_layout");
        check(find_row(recipe_game, "layout-input-cross")->value == "Key \u00b7 Space", "layout editor: the one line is edited");
        recipe_game.action("focus:layout-input-cross");
        recipe_game.action("square");
        const auto& overrides = recipe_game.state().game_settings.at(SteamId(900003)).overrides;
        check(overrides.count("controller_layout") && overrides.at("controller_layout") == gamepad,
              "layout editor: putting the only line back keeps a full layout");
        while (!recipe_game.state().navigation.modals.empty()) recipe_game.action("circle");
    }

    // With Controller required by the recipe, a template keeps the game's mode and says so; no override is saved
    // that the lock would ignore.
    {
        const auto own_profile = std::filesystem::path(profile.string() + "-required");
        std::filesystem::remove(own_profile);
        playden::homebrew::Simulation recipe_game(fixtures, own_profile);
        std::vector<rt::SettingsPreset> presets;
        rt::GameRecipe recipe;
        std::string reason;
        const auto source = fixtures.parent_path().parent_path();
        check(rt::ParseSettingsPresets(read_text(source / "runtime/presets.json"), &presets, &reason), "layout editor: presets load");
        check(rt::ParseGameRecipe(read_text(source / "runtime/recipes/steam-220-hl2-v1.json"), &recipe, &reason),
              "layout editor: recipe loads");
        recipe.app_id = 900003;
        recipe.defaults["controller"] = "keyboard";
        recipe.locked.insert("controller");
        recipe_game.SetSettingsData(std::move(presets), {std::move(recipe)});
        recipe_game.SetKitCapabilities(rt::KitCapabilitiesFromManifest({"input-map", "touchpad-switch"}, true));
        recipe_game.action("details:900003");
        activate(recipe_game, "details-more");
        activate(recipe_game, "game-settings");
        activate(recipe_game, "change-settings");
        activate(recipe_game, "setting-controller_layout");
        recipe_game.action("triangle");
        activate(recipe_game, "layout-template-arrows");
        activate(recipe_game, "layout-template-confirm");
        recipe_game.action("triangle");
        recipe_game.action("focus:layout-template-gamepad");
        {
            const auto& comparison = recipe_game.view().comparison;
            check(comparison && comparison->rows.front()[2] == "Keyboard and mouse" &&
                      comparison->note.find("this game requires it") != std::string::npos,
                  "layout editor: the preview keeps the required Controller");
        }
        activate(recipe_game, "layout-template-gamepad");
        const auto& confirmation = recipe_game.state().navigation.modals.back();
        check(confirmation.id == "confirmation" && confirmation.body.find("stays Keyboard") != std::string::npos,
              "layout editor: the template says the required Controller stays");
        activate(recipe_game, "layout-template-confirm");
        const auto& overrides = recipe_game.state().game_settings.at(SteamId(900003)).overrides;
        check(overrides.at("controller_layout") == gamepad && overrides.count("controller") == 0,
              "layout editor: no Controller override that the lock ignores");
        while (!recipe_game.state().navigation.modals.empty()) recipe_game.action("circle");
        std::filesystem::remove(own_profile);
    }

    // Seeded from the Mouse preset and a button of the player's.
    check(simulation.scenario("controller-layout-mouse"), "layout editor: the Mouse scenario opens");
    check(find_row(simulation, "layout-input-triangle")->value == "Key \u00b7 Esc" &&
              find_row(simulation, "layout-input-cross")->value == "Mouse \u00b7 Left button",
          "layout editor: the seed has the preset and the player's button");

    // Without input-map the row stays shut.
    simulation.SetKitCapabilities(rt::KitCapabilitiesFromManifest({"touchpad-switch"}, true));
    while (!simulation.state().navigation.modals.empty()) simulation.action("circle");
    activate(simulation, "details-more");
    activate(simulation, "game-settings");
    activate(simulation, "change-settings");
    settings_page_with(simulation, "setting-controller_layout");
    simulation.action("focus:setting-controller_layout");
    simulation.action("cross");
    check(top() == "controller-panel", "layout editor: without input-map the editor does not open");
    while (!simulation.state().navigation.modals.empty()) simulation.action("circle");
}

void settings_revision_exhaustion_preserves_record(const std::filesystem::path& fixtures,
                                                 const std::filesystem::path& profile) {
    playden::homebrew::Simulation simulation(fixtures, profile);
    load_settings_data(simulation, fixtures);
    const auto settings_file = profile.string() + ".settings";
    playden::runtime::GameSettingsRecord record;
    record.revision = std::numeric_limits<std::uint64_t>::max();
    record.overrides["resolution"] = "1280x720";
    std::string reason;
    check(playden::runtime::SaveGameSettingsFile(settings_file, {{SteamId(900001), record}}, &reason), "seed exhausted revision");
    simulation.SetGameSettingsFile(settings_file);
    simulation.action("details:900001");
    activate(simulation, "details-more");
    activate(simulation, "game-settings");
    activate(simulation, "setting-resolution");
    activate(simulation, "choice-2");
    check(simulation.state().game_settings.at(SteamId(900001)) == record,
          "exhausted settings revision rejects change without wrapping");
    simulation.action("circle");
    playden::homebrew::Simulation restored(fixtures, profile);
    check(restored.state().game_settings.count(SteamId(900001)) && restored.state().game_settings.at(SteamId(900001)) == record,
          "fixture settings restore preserves the exact uint64 revision");
    record.revision = 9007199254740993ULL;
    check(playden::runtime::SaveGameSettingsFile(settings_file, {{SteamId(900001), record}}, &reason), "seed exact revision above double precision");
    simulation.SetGameSettingsFile(settings_file);
    simulation.action("circle");
    playden::homebrew::Simulation precise(fixtures, profile);
    check(precise.state().game_settings.count(SteamId(900001)) && precise.state().game_settings.at(SteamId(900001)) == record,
          "fixture revision cannot round through double precision");
    std::filesystem::remove(settings_file);
}

void settings_save_failure_does_not_claim_success(const std::filesystem::path& fixtures,
                                                const std::filesystem::path& profile) {
    playden::homebrew::Simulation simulation(fixtures, profile);
    load_settings_data(simulation, fixtures);
    simulation.action("details:900001");
    activate(simulation, "details-more");
    activate(simulation, "game-settings");
    std::filesystem::remove(profile);
    std::filesystem::create_directory(profile);
    activate(simulation, "setting-resolution");
    activate(simulation, "choice-2");
    simulation.action("circle");  // the list
    simulation.action("circle");  // Game settings
    check(std::none_of(simulation.state().notices.begin(), simulation.state().notices.end(),
                       [](const auto& notice) { return notice.id == "settings-saved"; }),
          "failed settings persistence cannot announce saved");
    std::filesystem::remove_all(profile);
}

void t09_uninstall_and_reset_preserve_declared_data(const std::filesystem::path& fixtures,
                                                    const std::filesystem::path& profile) {
    playden::homebrew::Simulation simulation(fixtures, profile);
    simulation.action("details:900001");
    simulation.action("options");
    activate(simulation, "uninstall");
    check(simulation.state().navigation.modals.back().focused_action == 0, "T09 uninstall defaults to Cancel");
    simulation.action("circle");
    simulation.action("circle");
    simulation.action("options");
    activate(simulation, "uninstall");
    activate(simulation, "confirm-destructive");
    simulation.action("details:900001"); simulation.action("options"); activate(simulation, "uninstall"); activate(simulation, "confirm-destructive");
    // The Library tile's Game actions offer it too, for installed games only, with the same question.
    check(simulation.action("route:library") && simulation.state().navigation.route == playden::homebrew::Route::Library &&
              simulation.action("select:900010") && simulation.action("options"),
          "T09 a Library tile opens Game actions");
    const auto& library_actions = simulation.state().navigation.modals.back().action_keys;
    check(std::find(library_actions.begin(), library_actions.end(), "uninstall") == library_actions.end(),
          "T09 a game that isn't installed has no Uninstall in the Library");
    simulation.action("circle");
    check(simulation.action("select:900001") && simulation.action("options"), "T09 an installed tile opens Game actions");
    activate(simulation, "uninstall");
    check(simulation.state().navigation.modals.back().id == "confirmation", "T09 Uninstall in the Library asks first");
    activate(simulation, "confirm-destructive");
    const auto uninstalls = std::count_if(simulation.state().jobs.begin(), simulation.state().jobs.end(),
        [](const playden::homebrew::Job& job) { return job.game_id == SteamId(900001) && job.kind == "uninstall" && job.state != playden::homebrew::JobState::Cancelled; });
    check(uninstalls == 1, "T09 repeated uninstall confirmation is idempotent");
    int active = 0;
    for (const auto& job : simulation.state().jobs)
        if (job.state == playden::homebrew::JobState::Downloading || job.state == playden::homebrew::JobState::Verifying) ++active;
    check(active == 1, "T09 queued uninstall preserves the one-active-operation invariant");
    simulation.action("job:fail:job-1:download"); simulation.action("job:fail:job-2:download"); simulation.action("job:fail:job-3:download");
    simulation.tick(3);
    const auto removed = std::find_if(simulation.state().installations.begin(), simulation.state().installations.end(),
                                      [](const playden::homebrew::Installation& value) { return value.game_id == SteamId(900001); });
    check(removed != simulation.state().installations.end() && !removed->available && removed->saves_present,
          "T09 uninstall removes only the selected fixture install and preserves saves");
    check(simulation.action("reset"), "T09 reset is available");
    const auto after_reset = std::find_if(simulation.state().installations.begin(), simulation.state().installations.end(),
                                          [](const playden::homebrew::Installation& value) { return value.game_id == SteamId(900001); });
    check(after_reset != simulation.state().installations.end() && after_reset->saves_present,
          "T09 reset preserves fixture installs and saves");
    check(simulation.action("install:900001:external"), "T09 a completed uninstall does not block reinstall");
    check(std::any_of(simulation.state().jobs.begin(), simulation.state().jobs.end(),
                      [](const playden::homebrew::Job& job) { return job.game_id == SteamId(900001) && job.kind == "install" && job.state == playden::homebrew::JobState::Queued; }),
          "T09 reinstall creates a fresh stable job");
}

void t10_session_failure_running_stop_and_crash(const std::filesystem::path& fixtures,
                                                const std::filesystem::path& profile) {
    playden::homebrew::Simulation simulation(fixtures, profile);
    simulation.scenario("launch-failure");
    activate(simulation, "session-retry");
    simulation.tick(2);
    check(simulation.state().session == playden::homebrew::SessionState::Running, "T10 launch retry reaches running");
    check(simulation.action("session:quit"), "T10 session quit is controller reachable");
    simulation.action("inject:stop-failure");
    check(simulation.state().session == playden::homebrew::SessionState::Failed, "T10 stop failure is recoverable");
    simulation.action("inject:crash");
    activate(simulation, "session-logs");
    simulation.action("circle");
    check(simulation.state().navigation.route == playden::homebrew::Route::Details
              && simulation.state().navigation.detail_id == SteamId(900001),
          "T10 crash logs return to prior game details");
}

void t11_preferences_failure_and_controller_modal_recovery(const std::filesystem::path& fixtures,
                                                            const std::filesystem::path& profile) {
    playden::homebrew::Simulation simulation(fixtures, profile);
    simulation.action("route:settings");
    activate(simulation, "settings-motion");
    playden::homebrew::Simulation restored(fixtures, profile);
    check(restored.state().reduced_motion, "T11 reduced motion persists across restart");
    restored.scenario("save-failure");
    restored.action("route:library");
    restored.action("triangle");
    const auto focus = restored.state().navigation.focus_key;
    restored.action("inject:controller-disconnect");
    restored.action("inject:controller-reconnect");
    check(restored.view().surface == "filters" && restored.state().navigation.focus_key == focus,
          "T11 controller reconnect retains modal and visible focus");
    restored.action("circle"); restored.action("route:settings");
    activate(restored, "settings-notices"); activate(restored, "retry-save"); restored.action("circle");
    activate(restored, "settings-logs");
    check(restored.state().log_state == playden::homebrew::LogState::Loading, "T11 logs expose a loading state");
    restored.tick(1);
    check(restored.state().log_state == playden::homebrew::LogState::Ready && restored.state().log_lines.size() == 32,
          "T11 logs resolve deterministically to bounded contextual records");
    for (int index = 0; index < 20; ++index) restored.action("r2");
    check(restored.state().log_offset == 24 && restored.state().log_lines.size() <= 128,
          "T11 log scrolling clamps to the eight-row viewport");
    // Up and Down scroll; Right and Left move between the buttons and leave the log where it is.
    restored.action("up");
    check(restored.state().log_offset == 23, "T11 Up scrolls the log");
    const auto focused_before = restored.state().navigation.focus_key;
    restored.action("right");
    check(restored.state().log_offset == 23 && restored.state().navigation.focus_key != focused_before,
          "T11 Right moves to the next button instead of scrolling");
    restored.action("left");
    check(restored.state().log_offset == 23 && restored.state().navigation.focus_key == focused_before, "T11 Left moves back");
    restored.action("inject:logs-failure"); activate(restored, "logs-retry"); restored.tick(1);
    check(restored.state().log_state == playden::homebrew::LogState::Ready, "T11 failed logs retry through normal actions");
    restored.action("circle"); activate(restored, "settings-account"); activate(restored, "account-switch");
    check(restored.state().navigation.modals.back().focused_action == 0, "T11 account switch defaults to Cancel");
    activate(restored, "confirm-destructive");
    check(restored.state().account().authentication == playden::homebrew::AuthState::Waiting
              && restored.state().account().id.empty() && restored.state().library.favorites.empty(),
          "T11 account switch clears identity and account-visible cache");
    restored.action("inject:qr-approved"); restored.tick(1);
    check(restored.state().account().authentication == playden::homebrew::AuthState::SignedIn
              && !restored.state().account().id.empty() && restored.state().account().last_sync > 0,
          "T11 account recovery restores a new fixture identity and last-sync state");
    restored.action("route:library"); restored.action("search"); restored.text("Night Orchard"); restored.action("done"); restored.action("square");
    const auto switched_id = restored.state().account().id;
    const auto switched_name = restored.state().account().display_name;
    const auto switched_sync = restored.state().account().last_sync;
    playden::homebrew::Simulation switched_restart(fixtures, profile);
    check(switched_restart.state().account().id == switched_id && switched_restart.state().account().display_name == switched_name
              && switched_restart.state().account().last_sync == switched_sync
              && switched_restart.state().library.query == "Night Orchard"
              && switched_restart.state().library.favorites.contains(SteamId(900010)),
          "T11 switched account identity and organization restore only from its profile");
    restored.action("route:settings"); activate(restored, "settings-about");
    check(restored.view().surface == "about" && restored.view().rows.size() == 5,
          "T11 About exposes version, build, kit, kit source, and Back rows");
    {
        const auto& rows = restored.view().rows;
        const auto kit = std::find_if(rows.begin(), rows.end(), [](const auto& row) { return row.key == "about-kit"; });
        check(kit != rows.end() && kit->title == "Runtime kit in use" && kit->value.rfind("playden-kit 0.13 \u00b7 ", 0) == 0 &&
                  kit->subtitle.empty(),
              "T11 About names the runtime kit in use, with no note when it is the one Playden expects");
    }
}

// The family-sharing fixture marks a few games shared by a Steam family member and leaves the rest owned.
void family_sharing_scenario_marks_shared_games(const std::filesystem::path& fixtures,
                                                const std::filesystem::path& profile) {
    playden::homebrew::Simulation simulation(fixtures, profile);
    const auto count = simulation.state().games.size();
    check(simulation.scenario("family-sharing"), "family-sharing scenario loads");
    const auto& games = simulation.state().games;
    const auto shared = std::count_if(games.begin(), games.end(), [](const playden::homebrew::Game& game) { return game.family_shared; });
    check(games.size() == count && shared > 0 && static_cast<std::size_t>(shared) < count,
          "family-sharing marks some fixture games shared without adding games");
    check(simulation.snapshot().find("\"route\":\"library\"") != std::string::npos, "family-sharing opens the Library");
}

// The game update scenarios: Update or DLC available after Play with its sheet, the install sheet's options, and a
// queue of updates whose first one locks Play.
void game_update_scenarios(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    playden::homebrew::Simulation simulation(fixtures, profile);
    const auto row = [&simulation](const std::string& key) -> const playden::homebrew::ViewRow* {
        for (const auto& item : simulation.view().rows) if (item.key == key) return &item;
        return nullptr;
    };
    check(simulation.scenario("update-available"), "update-available loads");
    check(row("details-update") && row("details-update")->title == "Update…" && row("details-update-note") &&
              row("details-update-note")->title == "Update available" && row("details-update-note")->value == "1.2 GB",
          "update-available offers Update with its size");
    check(simulation.action("cross") && simulation.view().surface == "update" && row("update-confirm") &&
              row("update-confirm")->enabled && row("update-confirm")->value == "1.2 GB",
          "Update opens the update sheet");
    check(simulation.action("circle"), "the sheet closes");
    check(simulation.scenario("dlc-available") && row("details-update")->title == "DLC available…",
          "dlc-available says DLC available");
    check(simulation.scenario("install-options") && simulation.view().surface == "install" && row("install-version") &&
              row("install-language") && row("install-dlc") && row("install-dlc")->value == "2 of 2 \u00b7 4.3 GB",
          "install-options shows Version, Language and DLC");
    check(simulation.action("focus:install-dlc") && simulation.action("cross") && simulation.view().surface == "install-dlc" &&
              row("install-dlc-900102") && row("install-dlc-900102")->title == "Texture Pack" &&
              row("install-dlc-900102")->value == "Free \u00b7 4.2 GB",
          "the DLC row opens the list");
    check(simulation.action("circle") && simulation.view().surface == "install", "Back returns to the sheet");
    check(simulation.scenario("updating") && simulation.state().navigation.route == playden::homebrew::Route::Downloads,
          "updating opens the queue");
    check(simulation.action("details:900001") && row("details-play") && !row("details-play")->enabled &&
              row("details-play")->value == "Finishing the update…" && !row("details-update"),
          "an update putting its files in place locks Play");
    check(simulation.scenario("update-checking") && simulation.state().jobs.front().checking_files &&
              simulation.action("details:900001") && row("details-updating") &&
              row("details-updating")->value == "Checking files \u00b7 42%" && row("details-play")->enabled,
          "an update checking the installed files says how far it is and leaves Play on");
    check(simulation.scenario("publisher-pack-download") &&
              simulation.state().navigation.route == playden::homebrew::Route::Downloads &&
              simulation.state().jobs.size() == 2 && simulation.state().jobs.front().id == "publisher-pack" &&
              row("job-publisher-pack") && row("job-publisher-pack")->title == "Rockstar Games pack",
          "publisher-pack-download opens the queue with the pack first");
    check(simulation.scenario("moving") && simulation.state().navigation.route == playden::homebrew::Route::Downloads &&
              simulation.state().jobs.size() == 3 && simulation.state().jobs.front().move &&
              simulation.state().jobs.front().stage_text.rfind("Moving to ", 0) == 0,
          "moving opens the queue with its moves");
    check(simulation.action("details:900001") && row("details-play") && !row("details-play")->enabled &&
              row("details-play")->value == "Moving…",
          "a game that is moving can't be played");
}

void t12_stress_dataset_keeps_logical_focus(const std::filesystem::path& fixtures,
                                            const std::filesystem::path& profile) {
    playden::homebrew::Simulation simulation(fixtures, profile);
    simulation.scenario("delayed-art");
    const auto delayed_id = simulation.state().navigation.selected_game_id;
    const auto delayed_index = simulation.state().navigation.selected_index;
    const auto delayed_scroll = simulation.state().navigation.scroll_offsets.at("library-grid");
    const auto bytes = simulation.state().jobs.front().completed_bytes;
    const auto delayed = std::find_if(simulation.state().games.begin(), simulation.state().games.end(),
                                      [](const playden::homebrew::Game& game) { return game.id == SteamId(900007); });
    check(delayed != simulation.state().games.end() && delayed->art_pending, "T12 delayed art exposes a stable placeholder state");
    simulation.tick(1);
    check(!delayed->art_pending && simulation.state().navigation.selected_game_id == delayed_id
              && simulation.state().navigation.selected_index == delayed_index
              && simulation.state().navigation.scroll_offsets.at("library-grid") == delayed_scroll
              && simulation.state().jobs.front().completed_bytes > bytes,
          "T12 asynchronous art and job updates preserve focus and viewport");
    simulation.scenario("stress");
    check(simulation.state().games.size() == 1000, "T12 stress scenario loads all 1,000 logical games");
    check(simulation.view().rows.size() <= 24, "T12 library materializes a bounded window");
    simulation.action("select:100500");
    const auto focused = simulation.state().navigation.selected_game_id;
    simulation.tick(3);
    check(simulation.state().navigation.selected_game_id == focused,
          "T12 asynchronous art/job updates never steal stable game focus");
    check(simulation.snapshot().find("\"materialized_row_count\":24") != std::string::npos,
          "T12 snapshot records bounded library materialization");
}

// Links into Settings focus a row by its key; the rail follows that row's section. Each one lands in the section
// the row moved to, on the row itself, never on the rail or a heading.
void t13_settings_links_land_in_their_section(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    const std::vector<std::tuple<std::string, std::string, std::string>> links{
        {"account-link", "settings-account-link", "Accounts"},
        {"leftover-titles", "settings-kept", "Games"},
        {"manage-settings", "settings-game-updates", "Games"},
        {"import-empty", "settings-import", "Games"},
        {"download-servers", "settings-download-server", "Downloads"},
        {"web-access", "settings-web-access", "Web access"},
    };
    for (const auto& [scenario, key, section] : links) {
        playden::homebrew::Simulation simulation(fixtures, profile);
        check(simulation.action("scenario:" + scenario), ("T13 scenario " + scenario + " loads").c_str());
        for (int step = 0; step < 4 && !simulation.state().navigation.modals.empty(); ++step) simulation.action("circle");
        if (simulation.state().navigation.route != playden::homebrew::Route::Settings) simulation.action("route:settings");
        const auto& view = simulation.view();
        const auto& focused = view.rows[static_cast<std::size_t>(view.focused_row)];
        check(focused.key == key && focused.section == section && !simulation.state().navigation.settings_rail_focused,
              ("T13 " + key + " lands in " + section + " (focused " + focused.key + " in " + focused.section + ")").c_str());
    }
}

void t13_settings_sections_rail(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    playden::homebrew::Simulation simulation(fixtures, profile);
    simulation.action("route:settings");
    const auto section = [&simulation] {
        const auto& view = simulation.view();
        return view.rows[static_cast<std::size_t>(view.focused_row)].section;
    };
    const auto focus = [&simulation] { return simulation.state().navigation.focus_key; };
    check(section() == "Accounts" && focus() == "settings-account",
          "T13 Settings opens on Accounts, on its first row under the Stores heading");
    simulation.action("left");
    check(simulation.state().navigation.settings_rail_focused, "T13 Left moves to the section rail");
    simulation.action("down");
    check(section() == "Games" && focus() == "settings-import",
          "T13 Down on the rail switches to the next section's first row, past its heading");
    simulation.action("cross");
    check(!simulation.state().navigation.settings_rail_focused && focus() == "settings-import" &&
              simulation.state().navigation.modals.empty(),
          "T13 Cross on the rail enters the section without activating its row");
    simulation.action("down");
    check(section() == "Games" && focus() == "settings-import", "T13 Down on a section's last row stays in the section");
    simulation.action("up");
    check(focus() == "settings-import" && simulation.state().navigation.tabs_focused,
          "T13 Up on a section's first row goes to the tab bar, not to its heading or the previous section");
    simulation.action("down");
    simulation.action("left");
    simulation.action("down");
    check(section() == "Downloads" && focus() == "settings-storage", "T13 Downloads starts with Games storage");
    simulation.action("down");
    check(section() == "Web access" && focus() == "settings-web-access", "T13 Web access keeps its own rail entry");
    simulation.action("down");
    simulation.action("right");
    // In the simulation, System has no Playden updates rows: its first group is the runtime kit.
    check(section() == "System" && focus() == "settings-runtime", "T13 System starts at its first group with a row");
    simulation.action("down");
    check(focus() == "settings-motion", "T13 Down passes over the Display heading");
    simulation.action("down");
    simulation.action("down");
    check(focus() == "settings-logs", "T13 Down passes over the Help heading");
    simulation.action("up");
    simulation.action("up");
    check(focus() == "settings-motion" && !simulation.state().navigation.tabs_focused, "T13 Up passes over headings too");
    {
        const auto& rows = simulation.view().rows;
        const auto at = [&rows](const std::string& key) {
            return static_cast<int>(std::find_if(rows.begin(), rows.end(), [&](const auto& row) { return row.key == key; }) - rows.begin());
        };
        int expected = at("settings-motion");
        for (int moved = 0; moved < 4;)
            if (rows[static_cast<std::size_t>(++expected)].kind != playden::homebrew::RowKind::Heading) ++moved;
        const std::string four_down = rows[static_cast<std::size_t>(expected)].key;
        simulation.action("r2");
        check(focus() == four_down, "T13 R2 moves four rows down, not counting the headings it passes");
        simulation.action("l2");
        check(focus() == "settings-motion", "T13 L2 moves four rows back up");
        simulation.action("l2");
        check(focus() == "settings-runtime" && section() == "System" && !simulation.state().navigation.tabs_focused,
              "T13 L2 stops on the section's first row");
        simulation.action("down");
        simulation.action("focus:settings-heading-display");
        check(focus() == "settings-motion", "T13 a heading refuses focus and the focus stays where it was");
    }
    simulation.action("left");
    simulation.action("right");
    check(!simulation.state().navigation.settings_rail_focused && focus() == "settings-motion",
          "T13 Right returns from the rail to the same row");
    for (int step = 0; step < 30; ++step) {
        simulation.action("down");
        check(simulation.view().rows[static_cast<std::size_t>(simulation.view().focused_row)].kind != playden::homebrew::RowKind::Heading,
              "T13 the focus never rests on a heading");
    }
    check(section() == "System" && focus() == "settings-remove-playden", "T13 Down stops on System's last row");

    // Quit Playden, as on macOS: the rail entry is the action, with no "Quit / Review" card.
    simulation.action("left");
    for (int step = 0; step < 12; ++step) simulation.action("down");
    check(section() == "Quit Playden" && simulation.state().navigation.focus_key == "settings-quit",
          "T13 the last rail entry is Quit Playden");
    simulation.action("right");
    check(simulation.state().navigation.settings_rail_focused, "T13 Right stays on the Quit Playden rail entry");
    simulation.action("cross");
    check(!simulation.state().navigation.modals.empty() && simulation.state().navigation.modals.back().id == "confirmation",
          "T13 Cross on Quit Playden asks to confirm quitting");
    simulation.action("circle");
    check(simulation.state().navigation.modals.empty() && simulation.state().navigation.settings_rail_focused,
          "T13 cancelling returns to the Quit Playden rail entry");
    simulation.action("up");
    simulation.action("right");
    for (int step = 0; step < 20; ++step) simulation.action("down");
    check(section() != "Quit Playden", "T13 moving down the rows never lands on the Quit Playden entry");
}

// Fixture scenarios for publisher accounts: every state of the Settings row, the sign-in screen
// and the game's sign-in prompt, and the fixture's own clock expiring and finishing a sign-in.
void publisher_sign_in_scenarios(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    using namespace playden::homebrew;
    Simulation simulation(fixtures, profile);
    const auto row = [&](const std::string& key) -> const ViewRow* {
        for (const auto& item : simulation.view().rows) if (item.key == key) return &item;
        return nullptr;
    };
    check(simulation.scenario("default") && !row("settings-publisher-rockstar"), "publisher: the default fixture has no publisher");
    check(simulation.scenario("publisher-account") && simulation.state().navigation.route == Route::Settings &&
              row("settings-publisher-rockstar") && row("settings-publisher-rockstar")->value == "Not signed in",
          "publisher: signed out");
    {
        // Accounts section order: the stores first, then a Publishers heading and the publisher accounts, then Community.
        std::vector<std::string> keys;
        for (const auto& item : simulation.view().rows)
            if (item.section == "Accounts") keys.push_back(item.key);
        const auto at = [&](const std::string& key) {
            return std::find(keys.begin(), keys.end(), key) - keys.begin();
        };
        const auto stores = at("settings-heading-stores"), publishers = at("settings-heading-publishers"),
                   rockstar = at("settings-publisher-rockstar"), community = at("settings-heading-community");
        check(stores < at("settings-account") && at("settings-account") < publishers && publishers + 1 == rockstar &&
                  rockstar < community && community < static_cast<long>(keys.size()),
              "publisher: its row is under Publishers, after the stores");
    }
    check(simulation.scenario("publisher-account-signed-in") &&
              row("settings-publisher-rockstar")->value == "Signed in as FixturePlayer" &&
              row("settings-publisher-rockstar")->subtitle.rfind("Since ", 0) == 0,
          "publisher: signed in");
    check(simulation.scenario("publisher-account-expired") && row("settings-publisher-rockstar")->value == "Sign-in expired",
          "publisher: expired");
    // A publisher without sign-in (Ubisoft Connect, offline): a status row with nothing to choose.
    check(simulation.scenario("publisher-no-sign-in") && row("settings-publisher-ubisoft") &&
              row("settings-publisher-ubisoft")->value == "No sign-in needed" &&
              row("settings-publisher-ubisoft")->kind == RowKind::Status && !row("settings-publisher-ubisoft")->enabled &&
              row("settings-publisher-ubisoft")->action.empty() &&
              row("settings-publisher-rockstar")->value == "Not signed in",
          "publisher: no sign-in needed");
    const std::pair<const char*, const char*> screens[] = {
        {"publisher-sign-in", "Waiting for the page to open"}, {"publisher-sign-in-connected", "Page opened"},
        {"publisher-sign-in-getting-pack", "Downloading the Rockstar Games pack · 40%"},
        {"publisher-sign-in-checking", "Checking your Rockstar Games account"},
        {"publisher-sign-in-signed-in", "Signed in as FixturePlayer"},
        {"publisher-sign-in-refused", "That sign-in has expired. Sign in on your phone again."},
        {"publisher-sign-in-expired", "The code expired"}, {"publisher-sign-in-no-network", "No network connection"},
        {"publisher-sign-in-failed", "The sign-in page didn't open"}};
    for (const auto& [scenario, status] : screens) {
        check(simulation.scenario(scenario) && simulation.state().navigation.route == Route::PublisherSignIn &&
                  simulation.view().title == "Sign in to Rockstar Games" && row("publisher-status") &&
                  row("publisher-status")->title == status,
              scenario);
    }
    check(simulation.scenario("publisher-sign-in-getting-pack") && !row("publisher-step-1") && !row("publisher-retry") &&
              row("publisher-status")->value.empty() && simulation.state().navigation.focus_key == "publisher-cancel" &&
              simulation.state().publishers.sign_in.address.empty(),
          "publisher: no code and no steps before the pack is ready");
    check(simulation.scenario("publisher-sign-in") && row("publisher-status")->value == "Code expires in 10:00" &&
              !simulation.state().publishers.sign_in.address.empty(),
          "publisher: the fixture code has an address and ten minutes");
    simulation.tick(600);
    check(row("publisher-status")->title == "The code expired" && simulation.state().navigation.focus_key == "publisher-retry",
          "publisher: the fixture code expires after ten minutes");
    simulation.action("cross");
    check(row("publisher-status")->title == "Waiting for the page to open", "publisher: New code starts again");
    simulation.action("circle");
    check(simulation.state().navigation.route == Route::Settings &&
              simulation.state().navigation.focus_key == "settings-publisher-rockstar",
          "publisher: Circle returns to Settings");
    check(simulation.scenario("publisher-sign-in-signed-in"), "publisher: signed-in screen");
    simulation.tick(3);
    check(simulation.state().navigation.route == Route::Settings, "publisher: a finished sign-in closes by itself");
    check(simulation.scenario("publisher-play") && simulation.state().navigation.route == Route::Details &&
              !simulation.state().navigation.modals.empty() &&
              simulation.state().navigation.modals.back().title.find("needs a Rockstar Games account") != std::string::npos,
          "publisher: Play's sign-in prompt");
    simulation.action("cross");
    check(simulation.state().navigation.route == Route::PublisherSignIn, "publisher: the prompt's Sign in opens the screen");
}

} // namespace

void t14_tab_bar_from_the_top_of_a_page(const std::filesystem::path& fixtures,
                                        const std::filesystem::path& profile) {
    playden::homebrew::Simulation simulation(fixtures, profile);
    simulation.scenario("default");
    simulation.action("r1");
    check(simulation.state().navigation.route == playden::homebrew::Route::Library, "T14 Library is open");
    for (int step = 0; step < 20 && !simulation.state().navigation.tabs_focused; ++step) simulation.action("up");
    check(simulation.state().navigation.tabs_focused && simulation.state().navigation.tab_focus == 1,
          "T14 Up from the top of a page focuses the current tab");
    simulation.action("right");
    simulation.action("right");
    check(simulation.state().navigation.tab_focus == 3 &&
              simulation.state().navigation.route == playden::homebrew::Route::Library,
          "T14 Left/Right move between tabs without opening them");
    simulation.action("right");
    simulation.action("right");
    check(simulation.state().navigation.tab_focus == 4, "T14 the last tab stays focused at the end");
    simulation.action("cross");
    check(simulation.state().navigation.route == playden::homebrew::Route::Settings &&
              !simulation.state().navigation.tabs_focused, "T14 Cross opens the focused tab and focuses its page");
    for (int step = 0; step < 20 && !simulation.state().navigation.tabs_focused; ++step) simulation.action("up");
    simulation.action("left");
    simulation.action("down");
    check(!simulation.state().navigation.tabs_focused &&
              simulation.state().navigation.route == playden::homebrew::Route::Settings,
          "T14 Down returns to the page without changing tab");
    for (int step = 0; step < 20 && !simulation.state().navigation.tabs_focused; ++step) simulation.action("up");
    simulation.action("circle");
    check(!simulation.state().navigation.tabs_focused, "T14 Circle returns to the page");
}

// Issue 52: every value a recipe sets has a row the player can change and reset.
void t52_recipe_values_in_game_settings(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    namespace rt = playden::runtime;
    playden::homebrew::Simulation simulation(fixtures, profile);
    load_settings_data(simulation, fixtures);
    std::map<playden::GameId, playden::homebrew::LiveGameSetup> setups;
    auto& setup = setups[SteamId(900001)];
    setup.scanned = true;
    setup.programs = {{"bin/win64/hl2_win64.exe", "pe64", "", false, "d3d11 graphics=dxvk"},
                      {"Launcher.exe", "pe32", "This game needs .NET, which Playden's runtime kit doesn't include yet.", true, ""},
                      {"Stub.exe", "pe32", "This game's program has Steam DRM in a form Playden can't unpack yet.", false, ""}};
    // The programs show in an open Program picker as soon as the folder's scan arrives.
    simulation.action("details:900001");
    activate(simulation, "details-more");
    activate(simulation, "game-settings");
    activate(simulation, "setting-launch_option");
    check(!find_row(simulation, "program-0"), "T52 no programs before the scan");
    simulation.SetGameSetups(setups);
    check(find_row(simulation, "program-0") && simulation.state().navigation.modals.back().setting_id == "launch_option",
          "T52 the open picker lists the scanned programs");
    simulation.action("circle");
    simulation.action("circle");
    simulation.action("circle");
    simulation.action("circle");
    const auto overrides = [&]() -> const std::map<std::string, std::string>& {
        return simulation.state().game_settings.at(SteamId(900001)).overrides;
    };
    simulation.action("details:900001");
    activate(simulation, "details-more");
    activate(simulation, "game-settings");
    activate(simulation, "section-advanced");
    check(find_row(simulation, "setting-launch_option")->title == "Program", "T52 the launch option is the Program row");

    // Program: Steam's entries are suggestions; any program in the game folder can start.
    activate(simulation, "setting-launch_option");
    check(find_row(simulation, "choice-1") && find_row(simulation, "program-0") && find_row(simulation, "value-reset"),
          "T52 the Program picker lists launch options and the folder's programs");
    check(!find_row(simulation, "program-2")->enabled && find_row(simulation, "program-1")->enabled,
          "T52 a hard refusal cannot be picked, a soft one can");
    activate(simulation, "program-0");
    check(overrides().at("program") == "bin/win64/hl2_win64.exe" && overrides().at("architecture") == "pe64",
          "T52 a picked program saves with its architecture");
    check(find_row(simulation, "setting-launch_option")->value == "hl2_win64.exe" &&
          find_row(simulation, "setting-architecture")->value == "64-bit" && !find_row(simulation, "setting-architecture")->enabled,
          "T52 the program type follows the program");
    check(find_row(simulation, "effective-command")->subtitle.rfind("bin/win64/hl2_win64.exe -game hl2", 0) == 0,
          "T52 the effective command starts the picked program");
    check(!find_row(simulation, "setting-start_check"), "T52 no known problem, no Try anyway");
    // A preset keeps the program, so a game that starts only with it keeps starting; Reset removes it.
    check(simulation.action("focus:setting-architecture") && simulation.action("triangle"), "T52 triangle on program type");
    check(overrides().count("architecture"), "T52 the program type is not reset on its own");
    activate(simulation, "setting-resolution");
    activate(simulation, "choice-0");
    activate(simulation, "preset-picker");
    activate(simulation, "preset-mouse-driven");
    check(overrides().count("program") && overrides().count("architecture") && !overrides().count("resolution"),
          "T52 choosing a preset keeps the program");
    activate(simulation, "setting-resolution");
    activate(simulation, "choice-0");
    activate(simulation, "reset-settings");
    check(!overrides().count("program") && !overrides().count("architecture") && !overrides().count("resolution"),
          "T52 Reset removes the picked program too");
    check(!find_row(simulation, "reset-settings")->enabled, "T52 nothing left to reset");
    check(find_row(simulation, "setting-launch_option")->value != "hl2_win64.exe", "T52 the Program row is back to the recipe's");
    // A program alone is a change Reset takes back.
    activate(simulation, "setting-launch_option");
    activate(simulation, "program-0");
    check(overrides().count("program") && find_row(simulation, "reset-settings")->enabled, "T52 a picked program alone can be reset");
    activate(simulation, "setting-launch_option");
    activate(simulation, "value-reset");
    check(!overrides().count("program") && !overrides().count("architecture"), "T52 reset returns to the recipe's program");
    // A soft refusal: picking it means trying anyway, and the reason stays on the row.
    activate(simulation, "setting-launch_option");
    activate(simulation, "program-1");
    check(overrides().at("start_check") == "try", "T52 a soft-refused program tries anyway");
    activate(simulation, "section-compatibility");
    const auto* problems = find_row(simulation, "setting-start_check");
    check(problems && problems->value == "Try anyway" && problems->subtitle.find(".NET") != std::string::npos,
          "T52 Known problems shows the refusal");
    check(simulation.action("focus:setting-launch_option") && simulation.action("triangle"), "T52 triangle resets the program");
    check(!overrides().count("program") && !overrides().count("architecture"), "T52 triangle drops the picked program");
    check(!overrides().count("start_check"), "T52 Try anyway goes with the program it was set for");
    activate(simulation, "setting-launch_option");
    activate(simulation, "program-1");
    activate(simulation, "setting-launch_option");
    activate(simulation, "value-reset");
    check(!overrides().count("start_check") && !overrides().count("program"), "T52 reset to the recipe drops Try anyway");
    activate(simulation, "setting-launch_option");
    activate(simulation, "program-1");
    activate(simulation, "setting-launch_option");
    activate(simulation, "program-0");
    check(!overrides().count("start_check"), "T52 another program drops Try anyway");
    activate(simulation, "setting-launch_option");
    activate(simulation, "value-reset");

    // Required arguments: start as the recipe's, can be replaced and reset.
    activate(simulation, "setting-arguments");
    check(simulation.state().navigation.modals.back().id == "setting-value", "T52 required arguments open their actions");
    check(!find_row(simulation, "value-reset")->enabled, "T52 nothing to reset yet");
    activate(simulation, "value-edit");
    check(simulation.state().editor.value.rfind("-game hl2 -steam {resolution}", 0) == 0, "T52 the editor starts from the recipe");
    simulation.action("triangle");  // clears the editor
    simulation.text("-game hl2 {resolution}");
    simulation.action("done");
    check(overrides().at("arguments") == "-game hl2 {resolution}", "T52 required arguments save");
    check(find_row(simulation, "effective-command")->subtitle == "hl2.exe -game hl2 -w 1920 -h 1080", "T52 the command follows");
    activate(simulation, "setting-arguments");
    activate(simulation, "value-reset");
    check(!overrides().count("arguments"), "T52 required arguments reset");

    // Library overrides: the whole list, each entry removable, then added to and reset.
    activate(simulation, "setting-dll_overrides");
    check(find_row(simulation, "override-remove-0")->title == "d3d9=n" && !find_row(simulation, "override-remove-1"),
          "T52 the recipe's overrides are listed");
    activate(simulation, "override-remove-0");
    check(overrides().at("dll_overrides").empty(), "T52 a recipe override can be removed");
    {
        // The summary under the picker follows at once: removing the recipe's override is a change.
        const auto& modals = simulation.state().navigation.modals;
        const auto summary = std::find_if(modals.begin(), modals.end(), [](const auto& modal) { return modal.id == "game-settings"; });
        check(summary != modals.end() && std::count(summary->action_keys.begin(), summary->action_keys.end(), "summary-dll_overrides") == 1,
              "T52 the summary lists the removed override");
    }
    activate(simulation, "override-add");
    simulation.text("dinput8=n,b");
    simulation.action("done");
    check(overrides().at("dll_overrides") == "dinput8=n,b", "T52 an override can be added");
    activate(simulation, "setting-dll_overrides");
    activate(simulation, "value-reset");
    check(!overrides().count("dll_overrides"), "T52 library overrides reset");

    // A refused value keeps the editor open with a notice: the setting first, then the whole reason, which
    // names the variables Environment variables accepts (#480). The row says which ones too.
    {
        playden::runtime::KitCapabilities kit;
        kit.environment = true;
        simulation.SetKitCapabilities(kit);
    }
    check(find_row(simulation, "setting-environment") != nullptr, "T52 Environment variables is listed");
    check(find_row(simulation, "setting-environment")->subtitle.find("DXVK_") != std::string::npos,
          "T52 Environment variables names the variables it accepts");
    activate(simulation, "setting-environment");
    check(simulation.state().editor.active, "T52 Environment variables opens the keyboard");
    simulation.text("BAD-NAME=1");
    simulation.action("done");
    {
        const auto refused = std::find_if(simulation.state().notices.begin(), simulation.state().notices.end(),
                                          [](const auto& notice) { return notice.id == "setting-validation"; });
        check(simulation.state().editor.active && refused != simulation.state().notices.end() && refused->persistent,
              "T52 a refused variable keeps the editor open with a notice");
        check(refused != simulation.state().notices.end() && refused->message == "Environment variables" &&
                  refused->detail.rfind("BAD-NAME is not an allowed variable.", 0) == 0 &&
                  refused->detail.find("DXVK_") != std::string::npos &&
                  refused->detail.find("WINE_CPU_TOPOLOGY") != std::string::npos,
              "T52 the notice gives the whole reason and the accepted names");
    }
    // Cancelled, the refusal goes with the editor and does not show in the next one.
    simulation.action("circle");
    check(!simulation.state().editor.active &&
              std::none_of(simulation.state().notices.begin(), simulation.state().notices.end(),
                           [](const auto& notice) { return notice.id == "setting-validation"; }),
          "T52 a cancelled editor takes its refusal with it");
    activate(simulation, "setting-environment");
    simulation.action("triangle");  // clears the editor
    simulation.text("WINEDEBUG=+relay");
    simulation.action("done");
    check(simulation.state().editor.active, "T52 refused again");
    simulation.action("triangle");  // clears the editor
    simulation.text("DXVK_ASYNC=1");
    simulation.action("done");
    check(overrides().at("environment") == "DXVK_ASYNC=1" &&
              std::none_of(simulation.state().notices.begin(), simulation.state().notices.end(),
                           [](const auto& notice) { return notice.id == "setting-validation"; }),
          "T52 an accepted variable saves and clears the notice");
    activate(simulation, "setting-environment");
    simulation.action("triangle");
    simulation.action("done");
    check(!overrides().count("environment") || overrides().at("environment").empty(), "T52 Environment variables clear");
    simulation.SetKitCapabilities({});

    // Locked rows: Change anyway, then reset to the recipe.
    activate(simulation, "setting-graphics");
    activate(simulation, "unlock-setting");
    check(simulation.state().navigation.modals.back().setting_id == "graphics", "T52 Change anyway opens the picker");
    activate(simulation, "choice-3");
    check(overrides().at("graphics") == "opengl" && overrides().count("unlock.graphics"), "T52 a locked row changes anyway");
    check(find_row(simulation, "setting-graphics")->badge == "Changed anyway" &&
          find_row(simulation, "setting-graphics")->subtitle.find("may not start") != std::string::npos,
          "T52 the warning stays on the row");
    activate(simulation, "setting-graphics");
    activate(simulation, "value-reset");
    check(!overrides().count("graphics") && !overrides().count("unlock.graphics"), "T52 reset locks the row again");

    // Export as recipe: a community recipe file that reads back.
    const auto directory = std::filesystem::canonical(std::filesystem::temp_directory_path()) / ("playden-t52-" + std::to_string(::getpid()));
    std::filesystem::remove_all(directory);
    simulation.SetRecipeExportTarget(directory, "13.60");
    playden::homebrew::LiveKitInfo kit_info;
    kit_info.kit_id = "hl2-fw1360-dev1";
    kit_info.version = "0.12-dev.20261022.1";
    simulation.SetKitInfo(kit_info);
    check(find_row(simulation, "export-recipe") && find_row(simulation, "export-recipe")->subtitle.find("logs") == std::string::npos,
          "T52 the export row no longer points at the logs folder");
    activate(simulation, "export-recipe");
    check(simulation.state().navigation.modals.back().title == "Recipe exported", "T52 export says where it went");
    check(simulation.state().navigation.modals.back().body.find("playden-ps5-recipes") != std::string::npos,
          "T52 export points at the recipes repository");
    rt::CommunityRecipe community;
    std::string reason;
    // Named for the game (its NameKey, cut to 48 bytes) and its install ID.
    const auto exported_text = read_text(directory / "recipe-a-very-long-journey-beyond-the-last-observatory-steam-900001.json");
    check(rt::ParseCommunityRecipe(exported_text, &community, &reason) &&
              community.tested_firmware == "13.60" && community.executable == "hl2.exe" &&
              community.recipe.dll_overrides == "d3d9=n" && community.recipe.locked.empty(),
          "T52 the exported recipe reads back");
    // The kit version it was tested on, not the kit id, and no requirement; the author names it.
    check(community.tested_kit == "0.12-dev.20261022.1" && community.min_kit.empty() &&
              exported_text.find("hl2-fw1360-dev1") == std::string::npos,
          "T52 the export says which kit version it was tested on");
    check(community.recipe.id == "community-steam-900001" && community.title.empty() && community.contributors.empty() &&
              exported_text.find("\"contributors\": []") != std::string::npos,
          "T52 the export leaves the slug, title and contributors to the author");
    // Named by the author, it reads back with its slug and title.
    auto named = community;
    named.recipe.id = rt::CommunityRecipeIdFor(playden::GameRef::Steam(900001), "dxvk-mouse");
    named.title = "DXVK with the mouse preset";
    named.contributors = {"Bo"};
    rt::CommunityRecipe reread;
    check(rt::ParseCommunityRecipe(rt::SerializeCommunityRecipe(named), &reread, &reason) &&
              reread.recipe.id == "community-steam-900001-dxvk-mouse" && reread.title == named.title &&
              reread.contributors == named.contributors,
          "T52 a named export round-trips");
    // A kit before 0.10 has no version: tested_kit stays empty.
    kit_info.version.clear();
    simulation.SetKitInfo(kit_info);
    activate(simulation, "alert-ok");
    activate(simulation, "export-recipe");
    check(rt::ParseCommunityRecipe(read_text(directory / "recipe-a-very-long-journey-beyond-the-last-observatory-steam-900001.json"), &community, &reason) &&
              community.tested_kit.empty(),
          "T52 an older kit leaves tested_kit empty");
    std::filesystem::remove_all(directory);

    // A game Playden refused starts its sheet from the draft recipe.
    rt::GameRecipe draft;
    draft.id = rt::GeneratedRecipeId(900003);
    draft.version = 2;
    draft.app_id = 900003;
    setups[SteamId(900003)].draft = draft;
    setups[SteamId(900003)].refusal_soft = true;
    setups[SteamId(900003)].refusal = "Steam lists no Windows program this console can start for this game.";
    simulation.SetGameSetups(setups);
    rt::EffectiveSettings values;
    check(simulation.RecipeFor(SteamId(900003)).id == draft.id && simulation.EffectiveSettingsFor(SteamId(900003), &values) && !values.launch,
          "T52 a refused game's sheet has no program until the player picks one");
    check(simulation.known_problem(SteamId(900003)), "T52 a refused game shows Known problems");
}

void type_into(playden::homebrew::Simulation& simulation, const std::string& key, const std::string& text) {
    activate(simulation, key);
    check(simulation.state().editor.active, "sign-in field opens the keyboard");
    simulation.action("clear");
    simulation.text(text);
    simulation.action("done");
}

void t15_password_sign_in(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    using playden::homebrew::SignInStep;
    playden::homebrew::Simulation simulation(fixtures, profile);
    simulation.scenario("signed-out");
    simulation.action("cross");
    check(simulation.state().sign_in.step == SignInStep::Qr, "T15 the QR code is the default method");
    check(find_row(simulation, "signin-password-mode") != nullptr, "T15 the QR screen offers the password form");
    activate(simulation, "signin-password-mode");
    check(simulation.state().sign_in.step == SignInStep::Password && find_row(simulation, "signin-account") &&
              find_row(simulation, "signin-password") && find_row(simulation, "signin-qr-mode"),
          "T15 the password form has its fields and the way back");
    check(!find_row(simulation, "signin-submit")->enabled, "T15 Sign in waits for both fields");
    type_into(simulation, "signin-account", "email");
    check(!find_row(simulation, "signin-submit")->enabled, "T15 Sign in still waits for the password");

    // The password shows as dots in the form, the keyboard and the snapshot; Show reveals it on the keyboard only.
    activate(simulation, "signin-password");
    check(simulation.state().editor.secret && !simulation.state().editor.revealed, "T15 the password field is secret");
    simulation.text("p\xc3\xa4ss");
    check(simulation.view().subtitle == "\u2022\u2022\u2022\u2022", "T15 the keyboard shows dots");
    check(simulation.snapshot().find("p\xc3\xa4ss") == std::string::npos &&
              simulation.snapshot().find("<redacted>") != std::string::npos,
          "T15 the snapshot redacts the password");
    for (int i = 0; i < 6; ++i) simulation.action("down");
    for (int i = 0; i < 9; ++i) simulation.action("left");
    for (int i = 0; i < 3; ++i) simulation.action("right");
    simulation.action("cross");
    check(simulation.state().editor.revealed && simulation.view().subtitle == "p\xc3\xa4ss", "T15 Show reveals the password");
    simulation.action("cross");
    check(!simulation.state().editor.revealed, "T15 Hide masks it again");
    simulation.action("right"); simulation.action("right");
    check(simulation.state().editor.focus_key == 5, "T15 a password's bottom row has six keys");
    simulation.action("done");
    check(find_row(simulation, "signin-password")->value == "\u2022\u2022\u2022\u2022", "T15 the form shows dots");
    simulation.action("r1");
    check(simulation.state().navigation.route == playden::homebrew::Route::SignIn &&
              !simulation.state().sign_in.password.empty(),
          "T15 R1 does not leave the password form");
    simulation.action("route:home");
    check(simulation.state().sign_in.password.empty(), "T15 leaving by route wipes the password");
    simulation.scenario("signed-out");
    simulation.action("cross");
    activate(simulation, "signin-password-mode");
    check(simulation.state().sign_in.account_name == "email", "T15 the account name stays");
    type_into(simulation, "signin-password", "p\xc3\xa4ss");
    check(simulation.snapshot().find("p\xc3\xa4ss") == std::string::npos, "T15 the form's password is not snapshotted");
    activate(simulation, "signin-password");
    check(!simulation.state().editor.revealed, "T15 reopening the field masks it");
    simulation.action("circle");
    check(find_row(simulation, "signin-submit")->enabled, "T15 Sign in is enabled with both fields");

    // Email code: a wrong code asks again; the right one signs in and is remembered.
    activate(simulation, "signin-submit");
    check(simulation.state().sign_in.step == SignInStep::EmailCode && simulation.state().sign_in.password.empty(),
          "T15 Steam asks for an email code and the password is gone");
    check(simulation.view().subtitle == "Enter the code sent to …@example.invalid.", "T15 the email prompt names the domain");
    type_into(simulation, "guard-code", "0 0-0000");
    check(simulation.state().sign_in.code == "00000", "T15 codes keep five letters or digits");
    activate(simulation, "guard-submit");
    check(simulation.state().sign_in.code_rejected && simulation.view().subtitle.rfind("That code was not right.", 0) == 0,
          "T15 a wrong code shows inline");
    type_into(simulation, "guard-code", "ab12c");
    activate(simulation, "guard-submit");
    check(simulation.state().account().authentication == playden::homebrew::AuthState::Syncing &&
              simulation.state().sign_in_password,
          "T15 the right code signs in and remembers the password method");

    // The next sign-in opens the form; the toggle goes back to QR.
    simulation.scenario("signed-out");
    simulation.action("focus:startup-connect"); simulation.action("cross");
    check(simulation.state().sign_in.step == SignInStep::Password, "T15 the remembered method opens");
    activate(simulation, "signin-qr-mode");
    check(simulation.state().sign_in.step == SignInStep::Qr &&
              simulation.state().account().authentication == playden::homebrew::AuthState::Waiting,
          "T15 Use QR code instead shows the QR code");
    activate(simulation, "signin-password-mode");

    // Authenticator code and approval with a code allowed.
    type_into(simulation, "signin-account", "mobile");
    type_into(simulation, "signin-password", "pw");
    activate(simulation, "signin-submit");
    check(simulation.state().sign_in.step == SignInStep::AuthenticatorCode &&
              simulation.view().subtitle == "Enter the code from the Steam Mobile app.",
          "T15 Steam asks for the app's code");
    activate(simulation, "guard-cancel");
    check(simulation.state().navigation.route == playden::homebrew::Route::Startup, "T15 Cancel leaves the sign-in");
    simulation.action("focus:startup-connect"); simulation.action("cross");
    type_into(simulation, "signin-account", "approve");
    type_into(simulation, "signin-password", "pw");
    activate(simulation, "signin-submit");
    check(simulation.state().sign_in.step == SignInStep::Approval && find_row(simulation, "guard-use-code") &&
              simulation.view().subtitle == "Approve the sign-in in the Steam Mobile app.",
          "T15 approval waits, with a code allowed");
    activate(simulation, "guard-use-code");
    check(find_row(simulation, "guard-code") && simulation.state().navigation.focus_key == "guard-code",
          "T15 Type a code instead opens the code field");

    // Cancel clears the password; a refused password returns to the form with the reason.
    simulation.action("circle");
    simulation.action("focus:startup-connect"); simulation.action("cross");
    type_into(simulation, "signin-account", "wrong");
    type_into(simulation, "signin-password", "secret");
    simulation.action("circle");
    check(simulation.state().sign_in.password.empty(), "T15 Cancel clears the password");
    simulation.action("focus:startup-connect"); simulation.action("cross");
    check(find_row(simulation, "signin-password")->value.empty() &&
              simulation.state().sign_in.account_name == "wrong",
          "T15 the form comes back with the name only");
    type_into(simulation, "signin-password", "secret");
    activate(simulation, "signin-submit");
    check(simulation.state().sign_in.step == SignInStep::Password && simulation.state().sign_in.password.empty() &&
              simulation.view().subtitle.find("did not accept") != std::string::npos,
          "T15 a refused password shows why");
}

// The PS5's system keyboard: each opened field is offered once, and its accepted text commits like Done.
void t16_system_keyboard_text(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    using playden::homebrew::SignInStep;
    playden::homebrew::Simulation simulation(fixtures, profile);
    simulation.scenario("signed-out");
    simulation.action("cross");
    activate(simulation, "signin-password-mode");
    activate(simulation, "signin-account");
    const auto first = simulation.state().editor.serial;
    simulation.SubmitEditorText("email");
    check(!simulation.state().editor.active && simulation.state().sign_in.account_name == "email" &&
              simulation.state().navigation.focus_key == "signin-password",
          "T16 accepted text commits the field");
    activate(simulation, "signin-password");
    check(simulation.state().editor.serial != first && simulation.state().editor.secret,
          "T16 each field opens with a new serial and says it is secret");
    simulation.SubmitEditorText("hunter2");
    check(simulation.state().sign_in.password == "hunter2" && simulation.state().editor.value.empty(),
          "T16 the password is taken and the editor keeps no copy");
    activate(simulation, "signin-submit");
    activate(simulation, "guard-code");
    simulation.SubmitEditorText("ab 12c9");
    check(simulation.state().sign_in.code == "AB12C", "T16 codes are normalized from the system keyboard too");
    simulation.SubmitEditorText("ignored");
    check(simulation.state().sign_in.code == "AB12C", "T16 text with no open field is ignored");
}

// T17: the Import sheet opens from Startup, Home's empty state and Settings › Games; it lists the
// drives' folders by drive with their size, says what to do when there are none, shows the scan,
// and adds a game from its program list.
static void t17_import_sheet(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    using playden::homebrew::RowKind;
    using playden::homebrew::Route;
    playden::homebrew::Simulation simulation(fixtures, profile);
    const auto row = [&](const std::string& key) -> const playden::homebrew::ViewRow* {
        for (const auto& item : simulation.view().rows) if (item.key == key) return &item;
        return nullptr;
    };
    const auto keys = [&] {
        std::vector<std::string> result;
        for (const auto& item : simulation.view().rows) result.push_back(item.key);
        return result;
    };
    const auto press = [&](const std::string& key) {
        check(simulation.action("focus:" + key) && simulation.action("cross"), "T17 row activates");
    };
    // Startup: Import games sits between Connect Steam and Skip for now, and opens the sheet.
    simulation.scenario("signed-out");
    check((keys() == std::vector<std::string>{"startup-connect", "startup-import", "startup-skip"}),
          "T17 Startup offers Import games under Connect Steam");
    press("startup-import");
    check(simulation.view().surface == "import-games" && simulation.state().navigation.route == Route::Startup &&
              simulation.state().account().authentication == playden::homebrew::AuthState::SignedOut,
          "T17 Import games opens the sheet, not the sign-in");
    simulation.action("circle");
    check(simulation.state().navigation.modals.empty() && simulation.state().navigation.focus_key == "startup-import",
          "T17 Circle returns to Startup's Import games");
    // Home's empty state.
    press("startup-skip");
    check(row("home-import") && row("home-import")->title == "Import games", "T17 Home's empty state offers Import games");
    press("home-import");
    check(simulation.view().surface == "import-games", "T17 Home opens the sheet");

    // Empty: the instructions, Look for games, and a scan that fills the list.
    check(simulation.scenario("import-empty"), "T17 import-empty scenario");
    check(simulation.view().surface == "import-games" && simulation.state().navigation.route == Route::Settings,
          "T17 the scenario opens the sheet over Settings");
    check((keys() == std::vector<std::string>{"import-look", "cancel"}) &&
              simulation.view().subtitle.find("Copy game folders into playden/import on an exFAT drive") == 0 &&
              simulation.state().navigation.focus_key == "import-look",
          "T17 the empty sheet says where to copy games");
    check(simulation.view().rows.back().title == "Close", "T17 the sheet closes with Close");
    simulation.action("cross");
    check(row("import-look")->title == "Looking for games…" && row("import-look")->kind == RowKind::Status &&
              !row("import-look")->enabled && simulation.state().import_scanning,
          "T17 Look for games shows the scan");
    simulation.tick(1);
    check(!simulation.state().import_scanning && simulation.state().import_candidates.size() == 6,
          "T17 the scan finds the fixture folders");
    check(simulation.state().navigation.focus_key == "import-look", "T17 the focus stays on Look for games");
    check(row("import-group-usb0") && row("import-group-usb0")->kind == RowKind::Heading &&
              row("import-group-usb0")->title == "USB drive" && row("import-group-m2")->title == "M.2 SSD" &&
              row("import-group-internal")->title == "Console drop folder" && !row("import-group-usb1"),
          "T17 folders are grouped by drive");
    simulation.action("down");
    check(simulation.state().navigation.focus_key == "import-candidate-usb0:playden/import/Night Sky",
          "T17 Down steps over the drive heading");
    simulation.action("down"); simulation.action("down"); simulation.action("down");
    check(simulation.state().navigation.focus_key == "import-candidate-m2:playden/import/Delores",
          "T17 Down steps over the next drive's heading too");
    simulation.action("up");
    check(simulation.state().navigation.focus_key == "import-candidate-usb0:playden/import/Café Étoile",
          "T17 Up steps back over it");
    simulation.action("circle");
    check(simulation.state().navigation.modals.empty() && simulation.state().navigation.focus_key == "settings-import" &&
              row("settings-import")->value == "6 found",
          "T17 Settings › Games counts the folders found");

    // Candidates: sizes, Added, copy only, no program.
    check(simulation.scenario("import-candidates"), "T17 import-candidates scenario");
    check(simulation.state().navigation.focus_key == "import-candidate-usb0:playden/import/Old School Rally",
          "T17 the focus starts on the first game not added");
    check(row("import-candidate-usb0:playden/import/Night Sky")->value == "Added", "T17 an added folder says Added");
    const auto* rally = row("import-candidate-usb0:playden/import/Old School Rally");
    check(rally->value == "938 MB" && rally->subtitle == "/mnt/usb0/playden/import/Old School Rally", "T17 size and path");
    check(row("import-candidate-usb0:playden/import/Café Étoile")->subtitle.find(" \u00b7 Copy only") != std::string::npos,
          "T17 a non-ASCII path can only be copied");
    const auto* tools = row("import-candidate-internal:playden-import/Tools");
    check(!tools->enabled && tools->subtitle == "No Windows program found", "T17 a folder without a program can't be added");
    check(simulation.view().subtitle.find("Games found in playden/import") == 0, "T17 the sheet's subtitle with games");

    // Copy only, with one program besides a redistributable: no program list; step 1 says which
    // program starts the game, and why it can't play from its drive.
    press("import-candidate-usb0:playden/import/Café Étoile");
    check(simulation.view().surface == "import-choice" &&
              simulation.view().subtitle == "Starts with CafeEtoile.exe, which you can change in Game settings. "
                                            "You can import it into Playden later from the game's page." &&
              !row("import-play-in-place")->enabled &&
              row("import-play-in-place")->subtitle == "This folder's name has characters the PS5 can't start a game from. "
                                                       "Copy it into Playden instead.",
          "T17 one clear program skips the list; a copy-only folder says why");
    simulation.action("circle");
    check(simulation.view().surface == "import-games", "T17 Back returns to the sheet");

    // Add: the program list, then the folder is in the library.
    press("import-candidate-usb0:playden/import/Old School Rally");
    check(simulation.view().surface == "import-programs" && simulation.view().title == "Old School Rally" &&
              row("import-program-0")->title == "OldSchoolRally.exe" && row("import-program-0")->subtitle.empty() &&
              row("import-program-1")->title == "RallyBench.exe" && row("import-program-1")->subtitle == "Benchmark" &&
              row("import-program-2")->subtitle.find("Installer or tool") != std::string::npos && simulation.view().rows.back().title == "Back" &&
              simulation.state().navigation.focus_key == "import-program-0",
          "T17 the program list puts the game first and labels helpers");
    simulation.action("cross");
    check(simulation.view().surface == "import-choice" && simulation.view().title == "Where will the game files live?" &&
              simulation.view().eyebrow == "Import games \u00b7 Old School Rally" &&
              simulation.view().subtitle == "You can import it into Playden later from the game's page." &&
              row("import-play-in-place")->title == "Play from the USB drive" &&
              row("import-play-in-place")->subtitle == "Nothing is copied. Keep the drive plugged in." &&
              row("import-copy")->title == "Copy to storage…" && row("import-copy")->value == "938 MB" &&
              row("import-copy")->subtitle == "Copies the game. You pick the storage next." &&
              simulation.state().navigation.focus_key == "import-copy",
          "T17 choosing the program asks where the game files live, Import focused");
    press("import-play-in-place");
    check(simulation.state().navigation.route == Route::Details && simulation.state().navigation.modals.empty() &&
              simulation.state().navigation.detail_id && simulation.state().navigation.detail_id->store == playden::Store::kLocal,
          "T17 playing from the drive adds the game and opens its page");
    const auto& games = simulation.state().games;
    check(std::count_if(games.begin(), games.end(), [](const playden::homebrew::Game& game) {
              return game.id.store == playden::Store::kLocal; }) == 2,
          "T17 the library has both imported games");
    // An added folder opens its game's page.
    check(simulation.scenario("import-candidates"), "T17 import-candidates scenario again");
    press("import-candidate-usb0:playden/import/Night Sky");
    check(simulation.state().navigation.route == Route::Details && simulation.state().navigation.modals.empty() &&
              simulation.state().navigation.detail_id &&
              simulation.state().navigation.detail_id->store == playden::Store::kLocal,
          "T17 an added folder opens its game");
}

// T18: an imported game's page (Store "Imported", its drive, Copy and Remove from library), the
// copy's progress, removing it from the library, and a drop-folder game moved into Playden.
static void t18_imported_game_page(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    using playden::homebrew::Route;
    playden::homebrew::Simulation simulation(fixtures, profile);
    const auto row = [&](const std::string& key) -> const playden::homebrew::ViewRow* {
        for (const auto& item : simulation.view().rows) if (item.key == key) return &item;
        return nullptr;
    };
    const auto press = [&](const std::string& key) {
        check(simulation.action("focus:" + key) && simulation.action("cross"), "T18 row activates");
    };
    check(simulation.scenario("import-details"), "T18 import-details scenario");
    check(simulation.state().navigation.route == Route::Details && row("details-play") && row("details-play")->title == "Play" &&
              row("details-copy")->title == "Copy to storage…" && row("details-remove")->title == "Remove from library…" &&
              row("details-folder")->title == "Plays from /mnt/usb0/playden/import/Night Sky" && !row("details-cloud"),
          "T18 an imported game's page plays in place and offers Import and Remove");
    // Copy to storage: the wizard's drive choice at once; Back closes it.
    press("details-copy");
    check(simulation.view().surface == "import-storage" && simulation.view().title == "Choose storage" &&
              simulation.view().subtitle == "412 MB will be copied there." &&
              simulation.view().eyebrow == "Import games \u00b7 Night Sky" &&
              row("volume-external")->subtitle == "Default \u00b7 Available" && row("volume-external")->enabled &&
              row("volume-internal")->subtitle == "Available" && row("volume-internal")->enabled &&
              !row("volume-readonly")->enabled && row("volume-readonly")->subtitle == "No write access" &&
              simulation.state().navigation.focus_key == "volume-external" &&
              simulation.view().legends.front() == "Cross Import here" && simulation.view().rows.back().title == "Back",
          "T18 Copy to storage from the page opens the drive choice, the default drive focused");
    simulation.action("circle");
    check(simulation.state().navigation.modals.empty() && simulation.state().navigation.route == Route::Details,
          "T18 Back from the page's drive choice closes it");
    press("details-copy");
    press("volume-readonly");
    check(simulation.view().surface == "import-storage" && simulation.state().jobs.back().game_id.store != playden::Store::kLocal,
          "T18 a drive that can't take the game does nothing");
    press("volume-internal");
    check(simulation.state().navigation.modals.empty() && simulation.state().jobs.back().volume_id == "internal" &&
              row("details-download") && row("details-download")->title == "Copying" && !row("details-copy"),
          "T18 the copy runs on the chosen drive and shows on the page");
    check(simulation.scenario("import-recipe"), "T18 import-recipe scenario");
    check(simulation.view().surface == "confirmation" && simulation.state().navigation.route == Route::Details &&
              simulation.state().navigation.focus_key == "folder-recipe-use" &&
              simulation.state().navigation.modals.back().title == "Use the recipe in the game's folder?",
          "T18 a playden/recipe.json in the folder is asked about over the game's page");
    press("folder-recipe-skip");
    check(simulation.state().navigation.modals.empty() && simulation.state().navigation.route == Route::Details,
          "T18 Don't use it closes the question");
    check(simulation.scenario("import-copying"), "T18 import-copying scenario");
    check(row("details-download")->progress > 0.39F && row("details-download")->progress < 0.41F, "T18 the copy is 40% done");
    // Cancel copy: asks, then the game plays in place again.
    check(row("details-cancel-copy") && row("details-remove") && !row("details-remove")->enabled, "T18 a copy offers Cancel copy");
    press("details-cancel-copy");
    check(simulation.view().surface == "confirmation", "T18 Cancel copy asks first");
    press("confirm-destructive");
    check(row("details-copy") && !row("details-download") && !row("details-cancel-copy") && row("details-remove")->enabled,
          "T18 a cancelled copy returns the game to playing in place");

    // Remove from library: the folder stays, and can be added again.
    check(simulation.scenario("import-details"), "T18 import-details again");
    press("details-remove");
    check(simulation.view().surface == "confirmation" && simulation.state().navigation.focus_key == "cancel" &&
              simulation.state().navigation.modals.back().body.find("stay where they are") != std::string::npos,
          "T18 Remove from library asks first and says the files stay");
    press("confirm-destructive");
    check(simulation.state().navigation.route == Route::Library && simulation.state().navigation.modals.empty() &&
              !simulation.state().import_candidates.front().imported.valid() &&
              std::none_of(simulation.state().games.begin(), simulation.state().games.end(),
                           [](const playden::homebrew::Game& game) { return game.title == "Night Sky"; }),
          "T18 the game leaves the library and its folder can be added again");

    // The drop folder: step 1, then console storage moves the folder at once.
    check(simulation.scenario("import-candidates"), "T18 import-candidates scenario");
    press("import-candidate-internal:playden-import/Hollow Knight");
    check(row("import-play-in-place")->title == "Play from the drop folder" &&
              row("import-play-in-place")->subtitle == "Nothing moves. The files stay in /data/playden-import." &&
              row("import-copy")->title == "Move to storage…" && row("import-copy")->value == "8.9 GB" &&
              row("import-copy")->subtitle == "Takes the game out of the drop folder. You pick the storage next." &&
              !row("import-move") && !row("storage-picker"),
          "T18 a drop-folder game plays from there or is imported");
    press("import-copy");
    check(simulation.view().surface == "import-storage" && simulation.view().subtitle == "8.9 GB. The game leaves the drop folder." &&
              row("volume-internal")->subtitle == "Instant \u00b7 moves the folder" && row("volume-internal")->enabled &&
              row("volume-external")->subtitle == "Copies, then frees the drop folder",
          "T18 the drop folder's drive choice says what each drive does");
    simulation.action("circle");
    check(simulation.view().surface == "import-choice" && simulation.state().navigation.focus_key == "import-copy",
          "T18 Back from step 2 returns to step 1");
    press("import-copy");
    press("volume-internal");
    const auto id = simulation.state().navigation.detail_id.value_or(playden::GameId{});
    check(simulation.state().navigation.route == Route::Details && id.store == playden::Store::kLocal &&
              row("details-uninstall") && !row("details-remove") && !row("details-copy"),
          "T18 a moved game is in Playden at once and uninstalls");
    // To another drive (a fresh console): a copy, playing from the drop folder until it is done.
    playden::homebrew::Simulation fresh(fixtures, profile);
    const auto press_fresh = [&](const std::string& key) {
        check(fresh.action("focus:" + key) && fresh.action("cross"), "T18 row activates");
    };
    check(fresh.scenario("import-candidates"), "T18 import-candidates scenario on a fresh console");
    press_fresh("import-candidate-internal:playden-import/Hollow Knight");
    press_fresh("import-copy");
    press_fresh("volume-external");
    const auto copied = fresh.state().navigation.detail_id.value_or(playden::GameId{});
    check(fresh.state().navigation.route == Route::Details && copied.store == playden::Store::kLocal &&
              !fresh.state().jobs.empty() && fresh.state().jobs.back().game_id == copied &&
              fresh.state().jobs.back().volume_id == "external" && !fresh.state().external_games.empty(),
          "T18 a drop-folder game imported to another drive is copied there and plays in place meanwhile");
}


void synthetic_update_track(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    using playden::homebrew::Simulation;
    Simulation simulation(fixtures, profile);
    const auto row = [&simulation](const std::string& key) -> const playden::homebrew::ViewRow* {
        for (const auto& item : simulation.view().rows) if (item.key == key) return &item;
        return nullptr;
    };
    check(!row("settings-update-track"), "the Updates row needs the scenario");
    check(simulation.scenario("update-track"), "the update-track scenario exists");
    check(row("settings-update-track") && row("settings-update-track")->value == "Nightly" &&
              simulation.state().navigation.focus_key == "settings-update-track" && !row("settings-beta-updates"),
          "the scenario shows the Updates row on Nightly, focused");
    check(simulation.action("cross") && !simulation.state().navigation.modals.empty() &&
              simulation.state().navigation.modals.back().id == "update-track" && row("update-track-nightly") &&
              row("update-track-nightly")->selected,
          "the Updates picker opens on Nightly");
    check(simulation.action("focus:update-track-beta") && simulation.action("cross") &&
              simulation.state().navigation.modals.empty() && row("settings-update-track")->value == "Beta" &&
              row("settings-nightly-wait"),
          "choosing Beta on a nightly says it waits for a newer beta");
}

void synthetic_download_servers(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    using playden::homebrew::Simulation;
    Simulation simulation(fixtures, profile);
    check(simulation.scenario("download-servers"), "the download-server scenario exists");
    const auto row = [&simulation](const std::string& key) -> const playden::homebrew::ViewRow* {
        for (const auto& item : simulation.view().rows) if (item.key == key) return &item;
        return nullptr;
    };
    const auto press = [&simulation](const std::string& key) {
        check(simulation.action("focus:" + key) && simulation.action("cross"), "synthetic server action exists");
    };
    check(row("settings-download-server") && row("settings-download-server")->value == "Steam default",
          "the synthetic scenario shows the Settings row");
    press("settings-download-server");
    check(row("download-server-6") && !row("download-server-7") && row("download-server-3")->subtitle == "HTTP" &&
              row("download-server-5")->title == "Steam (Valve) \u00b7 cache5-fra1",
          "seven servers are shown, with HTTP and the host of repeated providers marked");
    press("download-server-test");
    check(row("download-server-test")->title == "Testing Akamai (1 of 7)…", "synthetic test starts with the first provider");
    simulation.tick(1);
    check(row("download-server-test")->title == "Testing Fastly (2 of 7)…" &&
              row("download-server-0")->value == "12.4 MB/s", "synthetic progress produces rates");
    simulation.action("circle");
    check(!simulation.state().navigation.modals.empty(), "Circle cancels the synthetic test first");
    simulation.action("circle");
    check(simulation.state().navigation.modals.empty(), "the next Circle closes the picker");
    press("settings-download-server");
    press("download-server-test");
    simulation.tick(7);
    check(row("download-server-1")->value == "41.2 MB/s" && row("download-server-1")->badge == "Fastest" &&
              row("download-server-3")->value == "Failed" && simulation.state().navigation.focus_key == "download-server-1" &&
              simulation.state().download_server.empty(), "synthetic completion focuses the fastest without choosing it");
    simulation.action("cross");
    check(simulation.state().download_server == "fastly.cdn.steampipe.steamcontent.com" &&
              simulation.TakeDownloadServerRequests().empty(), "the synthetic choice is saved without service requests");
    Simulation restarted(fixtures, profile);
    restarted.scenario("download-servers");
    check(restarted.state().download_server == simulation.state().download_server,
          "the simulation profile keeps the choice across restarts");
    check(restarted.action("focus:settings-download-server") && restarted.action("cross") &&
              restarted.state().navigation.focus_key == "download-server-1" &&
              restarted.action("focus:download-server-fastest") && restarted.action("cross"),
          "the synthetic picker offers Fastest");
    check(restarted.state().download_server == "fastest" && restarted.state().navigation.modals.empty(),
          "the synthetic Fastest choice is saved");
    for (const auto& item : restarted.view().rows)
        if (item.key == "settings-download-server") check(item.value == "Fastest", "the row shows Fastest");
    // Queue: the download names its server before the rate.
    // Queue: a game Playden refused to prepare offers Uninstall beside Try again.
    check(restarted.scenario("queue-refused"), "refused preparation scenario exists");
    {
        const auto& modals = restarted.state().navigation.modals;
        check(!modals.empty() && modals.back().id == "prep-actions" &&
                  std::find(modals.back().action_keys.begin(), modals.back().action_keys.end(), "uninstall") !=
                      modals.back().action_keys.end(),
              "the refused game's actions include Uninstall");
        check(restarted.action("focus:uninstall") && restarted.action("cross") &&
                  restarted.state().navigation.modals.back().id == "confirmation",
              "Uninstall asks first");
    }
    check(restarted.scenario("queue-one-download"), "queue scenario exists");
    check(restarted.state().jobs.front().server_name == "Fastly" &&
              playden::homebrew::FormatDownloadRate(restarted.state().jobs.front().bytes_per_second,
                                                    restarted.state().jobs.front().eta_seconds,
                                                    restarted.state().jobs.front().server_name) ==
                  "Fastly \u00b7 18.2 MB/s \u00b7 ~3 min left",
          "the Queue row names the download server");
}

void leftover_titles_simulation_uses_controller_navigation(const std::filesystem::path& fixtures,
                                                          const std::filesystem::path& profile) {
    using namespace playden::homebrew;
    Simulation simulation(fixtures, profile);
    check(simulation.scenario("web-access"), "web access scenario exists");
    check(simulation.view().focused_row >= 0 &&
              simulation.view().rows[static_cast<std::size_t>(simulation.view().focused_row)].key == "settings-web-access",
          "the web access scenario opens Settings on Web access");
    {
        bool qr = false;
        for (const auto& row : simulation.view().rows) qr = qr || row.qr == "http://192.168.1.50:7031/";
        check(qr, "the simulation shows a made-up address with its QR code");
    }
    check(simulation.scenario("leftover-titles"), "leftover title scenario exists");
    check(simulation.state().leftover_titles.size() == 2 &&
              simulation.state().navigation.focus_key == "settings-kept", "the Kept game data row starts focused");
    simulation.action("cross");
    check(simulation.state().navigation.focus_key == "kept-select-all" &&
              simulation.state().navigation.modals.back().id == "kept-data",
          "Kept game data lists the leftover titles and opens on Select all");
    simulation.action("down");
    check(simulation.state().navigation.focus_key == "kept-selection-delete", "Delete selected sits under Select all");
    simulation.action("down");
    simulation.action("down");
    check(simulation.state().navigation.focus_key == "leftover-toggle-FAKE78002", "Down reaches the second title");
    simulation.action("cross");
    simulation.action("focus:kept-selection-delete");
    simulation.action("cross");
    check(simulation.state().navigation.focus_key == "cancel", "deletion starts on Cancel");
    simulation.action("circle");
    check(simulation.state().navigation.modals.back().id == "kept-data" &&
              simulation.state().leftover_deletions.empty(), "Circle returns to the manager without deleting");
    simulation.action("focus:kept-selection-delete");
    simulation.action("cross");
    simulation.action("focus:confirm-destructive");
    simulation.action("cross");
    simulation.action("l1");
    simulation.action("l1");
    check(simulation.state().navigation.route == Route::Downloads, "L1 reaches Queue");
    simulation.tick(1);
    check(simulation.state().leftover_deletions.front().step == "Removing PS5 title…", "Queue starts title removal");
    simulation.tick(5);
    check(simulation.state().leftover_titles.size() == 1 && simulation.state().leftover_titles.front().title_id == "FAKE78001" &&
              simulation.state().leftover_deletions.empty(), "only the confirmed title is removed");
}

// Community recipes (docs/community-recipes.md): the chooser's order, one base per game, the switch on
// an installed game, the Install sheet's Settings row, an updated recipe and the fallback reason.
std::string rev(char digit) { return std::string(64, digit); }

bool has_row(playden::homebrew::Simulation& simulation, const std::string& key) { return find_row(simulation, key) != nullptr; }

void community_recipes_chooser(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    namespace rt = playden::runtime;
    using playden::homebrew::CommunityRecipeOffer;
    playden::homebrew::Simulation simulation(fixtures, profile);
    load_settings_data(simulation, fixtures);
    check(simulation.scenario("recipes-three"), "recipes-three scenario loads");
    // Works before playable, then by votes (up − down): 14-1 before 3-0.
    const auto offers = simulation.CommunityOffersFor(SteamId(900002));
    check(offers.size() == 3 && offers[0].title == "120 Hz, pointer on left stick" && offers[1].title == "Gamepad layout" &&
              offers[2].title == "Windowed 1080p", "the chooser sorts by status, then votes");
    const auto& keys = simulation.state().navigation.modals.back().action_keys;
    check(keys.size() >= 8 && keys[0] == "preset-playden-default" && keys[1] == "chooser-heading-community" &&
              keys[2] == "recipe-" + rev('1') && keys[3] == "recipe-" + rev('2') && keys[4] == "recipe-" + rev('3') &&
              keys[5] == "recipes-search" && keys[6] == "chooser-heading-presets" && keys[7] == "preset-mouse-driven",
          "Playden default, the recipes in order, search by name, then the built-in presets");
    // Broken after playable, untested last; equal status and votes by title.
    playden::homebrew::CommunityCatalog catalog = simulation.state().community;
    auto make = [](std::string title, std::string status, std::uint32_t up, std::uint32_t down, char digit) {
        CommunityRecipeOffer offer;
        offer.id = "community-steam-900002-" + std::string(1, digit);
        offer.title = std::move(title);
        offer.status = std::move(status);
        offer.revision = rev(digit);
        offer.has_votes = up + down > 0;
        offer.votes_up = up;
        offer.votes_down = down;
        return offer;
    };
    catalog.games[playden::GameRef::Steam(900002)] = {make("Untested", "untested", 50, 0, 'a'), make("Broken", "broken", 9, 0, 'b'),
                                       make("Zeta", "works", 2, 1, 'c'), make("Alpha", "works", 2, 1, 'd'),
                                       make("Playable", "playable", 0, 0, 'e'), make("Liked", "works", 10, 0, 'f')};
    simulation.UpdateCommunityCatalog(catalog);
    const auto sorted = simulation.CommunityOffersFor(SteamId(900002));
    std::vector<std::string> titles;
    for (const auto& offer : sorted) titles.push_back(offer.title);
    check((titles == std::vector<std::string>{"Liked", "Alpha", "Zeta", "Playable", "Broken", "Untested"}),
          "works, playable, broken, untested; then votes; then title");

    // A recipe row: status, votes and author only; the side panel has where it was tested and what it changes.
    check(simulation.scenario("recipes-three"), "recipes-three scenario loads again");
    const auto* row = find_row(simulation, "recipe-" + rev('1'));
    check(row && row->title == "120 Hz, pointer on left stick" && row->badge == "Works \u00b7 Verified" && row->value == "👍 14  👎 1" &&
              row->subtitle == "By leolobato \u2605" && row->author == "leolobato" && row->author_style == "trusted" &&
              row->lines.empty(),
          "a recipe row shows its status, Verified, votes and author; a trusted account's name has a star");
    {
        // The player's own vote shows in the counts until the API's totals have it (summary.json is cached and the copy
        // refreshes once a day), and a changed vote moves from one thumb to the other; never counted twice.
        const auto recipe_id = simulation.CommunityOffersFor(SteamId(900002)).front().id;
        auto dated = simulation.state().community;
        dated.votes_generated_at = 1'000;
        simulation.UpdateCommunityCatalog(dated);
        playden::community::VoteState memory;
        playden::community::CastVote first{recipe_id, rev('1'), "up", ""};
        first.at = 900;  // before the totals: in them
        memory.Record(first);
        simulation.UpdateVoteMemory(memory);
        check(find_row(simulation, "recipe-" + rev('1'))->value == "👍 14  👎 1", "a vote the totals have is not counted again");
        playden::community::CastVote changed{recipe_id, rev('1'), "down", "slow"};
        changed.at = 2'000;  // after the totals
        memory.Record(changed);
        simulation.UpdateVoteMemory(memory);
        check(find_row(simulation, "recipe-" + rev('1'))->value == "👍 13  👎 2",
              "a changed vote moves to the other thumb until the totals have it");
        check(simulation.CommunityOffersFor(SteamId(900002)).front().votes_down == 2, "the chooser's offers count it too");
        playden::community::VoteState fresh;
        playden::community::CastVote later{recipe_id, rev('1'), "up", ""};
        later.at = 2'000;
        fresh.Record(later);
        simulation.UpdateVoteMemory(fresh);
        check(find_row(simulation, "recipe-" + rev('1'))->value == "👍 15  👎 1", "a new vote is added to the totals");
        dated.votes_generated_at = 3'000;
        simulation.UpdateCommunityCatalog(dated);
        check(find_row(simulation, "recipe-" + rev('1'))->value == "👍 14  👎 1", "totals made after the vote already have it");
        simulation.UpdateVoteMemory({});
        check(simulation.scenario("recipes-three"), "recipes-three scenario loads once more");
    }
    check(find_row(simulation, "recipe-" + rev('2'))->subtitle == "By rina" &&
              find_row(simulation, "recipe-" + rev('2'))->author_style.empty() &&
              find_row(simulation, "recipe-" + rev('2'))->badge == "Works",
          "a typed name has no account colour, an unverified recipe no Verified");
    check(find_row(simulation, "recipe-" + rev('3'))->subtitle == "By tomas" &&
              find_row(simulation, "recipe-" + rev('3'))->author_style == "account",
          "an account's name is drawn in the account colour, without words for it or a star");
    simulation.action("focus:recipe-" + rev('1'));
    {
        const auto& comparison = simulation.view().comparison;
        check(comparison && comparison->column == "This recipe" &&
                  comparison->hint == "Verified \u00b7 Community recipe by leolobato \u2605 \u00b7 tested on runtime kit 0.12, firmware 10.01, 2026-10-20",
              "the side panel says where the focused recipe was tested");
        check(comparison && std::any_of(comparison->rows.begin(), comparison->rows.end(),
                                        [](const std::array<std::string, 3>& line) { return line[2] == "3840×2160"; }),
              "the side panel lists what the recipe changes");
    }
    simulation.action("focus:recipe-" + rev('3'));
    check(simulation.view().comparison &&
              std::any_of(simulation.view().comparison->starts.begin(), simulation.view().comparison->starts.end(),
                          [](const std::string& line) { return line.find("d3d9=n,b") != std::string::npos; }),
          "library overrides are listed apart, under Changes how the game starts");

    // A recipe the kit can't run stays listed, disabled, with the reason.
    check(simulation.scenario("recipes-refused"), "recipes-refused scenario loads");
    const auto* refused = find_row(simulation, "recipe-" + rev('5'));
    check(refused && !refused->enabled && !refused->lines.empty() && refused->lines.back() == "⚠ The recipe needs runtime kit version 0.13 or newer.",
          "a recipe that needs a newer kit is greyed out with the reason");
    simulation.action("focus:recipe-" + rev('5'));
    {
        const auto& comparison = simulation.view().comparison;
        check(comparison && comparison->note == "⚠ The recipe needs runtime kit version 0.13 or newer." &&
                  std::any_of(comparison->rows.begin(), comparison->rows.end(),
                              [](const std::array<std::string, 3>& line) { return line[2].find("3840×2160") != std::string::npos; }),
              "a refused recipe's comparison shows its own values, the refusal apart");
    }
    simulation.action("cross");
    check(simulation.state().navigation.modals.back().id == "preset-picker" &&
              !simulation.state().game_settings.count(SteamId(900005)),
          "a refused recipe can't be chosen");

    // A game without recipes, and the offline copy.
    check(simulation.scenario("recipes-none") && has_row(simulation, "recipes-none"), "a game with no recipes says so");
    check(simulation.scenario("recipes-offline"), "recipes-offline scenario loads");
    check(simulation.view().subtitle.find("Offline: community recipes as of 2026-10-18.") != std::string::npos &&
              has_row(simulation, "recipe-" + rev('1')),
          "an offline copy is still offered, with its date");
}

// An imported game gets the recipes of its Steam app ID; without one it gets none (no matching by name), and it still
// shares and exports: under its Steam app ID (made_on imported), else under the name key of its title.
// Search by game name and linking (docs/community-recipes.md): only games with recipes, by their names' words; another
// game's recipe links that game (saved), its updates show, Unlink keeps the choice; a recipe whose program isn't in this
// copy starts Playden's own, with a note.
void community_recipes_search_and_link(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    namespace rt = playden::runtime;
    using playden::GameRef;
    const auto night_sky = playden::GameId::Local("6d1f3a52-0c55-4f3e-9b2a-5d1c7e0a9f11");
    const GameRef gog_night{"gog", "1453375253"}, imported_night{"imported", "night-sky"}, gog_creme{"gog", "1207658924"};
    const auto top = [](playden::homebrew::Simulation& simulation) -> const playden::homebrew::ModalEntry& {
        return simulation.state().navigation.modals.back();
    };
    const auto keys_of = [&](playden::homebrew::Simulation& simulation) { return top(simulation).action_keys; };
    const auto listed = [&](playden::homebrew::Simulation& simulation, const std::string& key) {
        const auto keys = keys_of(simulation);
        return std::find(keys.begin(), keys.end(), key) != keys.end();
    };
    playden::homebrew::Simulation simulation(fixtures, profile);
    load_settings_data(simulation, fixtures);
    check(simulation.scenario("recipes-imported-none"), "recipes-imported-none scenario loads");
    // No Steam app ID: none of its own, and the chooser offers the search.
    check(simulation.CommunityOffersFor(night_sky).empty() && has_row(simulation, "recipes-none") && has_row(simulation, "recipes-search") &&
              find_row(simulation, "recipes-none")->subtitle.find("Search by name") != std::string::npos,
          "an imported game without a Steam app ID has none of its own and is offered the search");
    // The rule: each query word begins a word of the name; only games with recipes; the game's own ref left out.
    auto results = simulation.SearchRecipeGames(night_sky, "night sky");
    check(results.size() == 2 && results[0].game == gog_night && results[0].recipes == 2 && results[0].name == "Night Sky" &&
              results[1].game == imported_night && results[1].recipes == 1,
          "the search finds the games named Night Sky, with their store and recipe count");
    check(simulation.SearchRecipeGames(night_sky, "NIGHT").size() == 3 && simulation.SearchRecipeGames(night_sky, "ight").empty() &&
              simulation.SearchRecipeGames(night_sky, "night sky deluxe").empty(),
          "every query word must begin a word of the name");
    const auto creme = simulation.SearchRecipeGames(SteamId(900002), "creme brulee");
    check(creme.size() == 1 && creme[0].game == gog_creme, "the searching game's own recipes are not a result");
    {
        auto catalog = simulation.state().community;
        catalog.names[GameRef{"gog", "99"}] = "Night Sky Without Recipes";
        catalog.games[GameRef{"gog", "99"}] = {};
        simulation.UpdateCommunityCatalog(catalog);
        check(simulation.SearchRecipeGames(night_sky, "night sky").size() == 2, "a game without recipes is never found");
    }
    // The keyboard opens prefilled with the game's name; Done lists the results.
    activate(simulation, "recipes-search");
    check(simulation.state().editor.active && simulation.state().editor.purpose == "Search recipes" &&
              simulation.state().editor.value == "Night Sky",
          "the search opens the keyboard with the game's name");
    simulation.SubmitEditorText("night sky");
    check(!simulation.state().editor.active && top(simulation).id == "preset-picker" &&
              listed(simulation, "search-game-gog/1453375253") && listed(simulation, "search-game-imported/night-sky") &&
              simulation.state().navigation.focus_key == "search-game-gog/1453375253" &&
              find_row(simulation, "search-game-gog/1453375253")->subtitle == "GOG \u00b7 2 recipes",
          "the results name each game, its store and its recipe count");
    check(find_row(simulation, "search-game-gog/1453375253")->tone.empty(),
          "a game in the results is no player's recipe: no Community tag");
    simulation.action("circle");
    check(top(simulation).id == "preset-picker" && listed(simulation, "recipes-none"), "Circle leaves the results for the game's own");
    activate(simulation, "recipes-search");
    simulation.SubmitEditorText("zzz");
    check(listed(simulation, "search-none") && simulation.state().navigation.focus_key == "recipes-search", "nothing found says so");
    check(find_row(simulation, "search-none")->title == "No game found", "nothing found names no game");
    check(simulation.SearchMatchesOwnGame(SteamId(900002), "creme") && !simulation.SearchMatchesOwnGame(SteamId(900002), "zzz") &&
              !simulation.SearchMatchesOwnGame(night_sky, "night sky"),
          "the search knows when the game's own recipes match, so an empty result can say they're on the first page");
    activate(simulation, "recipes-search");
    simulation.SubmitEditorText("Night Sky");
    // One result's recipes, with the program note for the one whose program isn't in this copy.
    activate(simulation, "search-game-gog/1453375253");
    check(listed(simulation, "recipe-" + rev('7')) && listed(simulation, "recipe-" + rev('8')) && !listed(simulation, "recipes-search"),
          "a result shows that game's recipes");
    check(simulation.ProgramNoteFor(night_sky, rev('7')) ==
              "Made for Night Sky \u00b7 GOG: NightSky64.exe isn't in this copy, so Playden's program is used." &&
              simulation.ProgramNoteFor(night_sky, rev('8')).empty() && simulation.ProgramNoteFor(SteamId(900002), rev('1')).empty(),
          "another game's recipe whose program isn't in this copy gets the note; one whose program is, and own ones, don't");
    check(find_row(simulation, "recipe-" + rev('7'))->lines.back() == "NightSky64.exe isn't in this copy: Playden's program is used." &&
              simulation.view().comparison && simulation.view().comparison->note.rfind("Made for Night Sky", 0) == 0,
          "the row and the side panel say so");
    {
        // The side panel lists how the game starts here: Playden's program, said to be Playden's, not the recipe's.
        const auto& starts = simulation.view().comparison->starts;
        check(find_row(simulation, "recipe-" + rev('7'))->tone == "community" && !starts.empty() &&
                  starts.front() == "program: Game.exe, Playden's (NightSky64.exe isn't in this copy)" &&
                  std::none_of(starts.begin(), starts.end(),
                               [](const std::string& line) { return line.find("program: NightSky64.exe") != std::string::npos; }),
              "the side panel's program is the one used here, named as Playden's");
    }
    simulation.action("circle");
    check(simulation.state().navigation.focus_key == "search-game-gog/1453375253", "Circle goes back to the results, on that game");
    activate(simulation, "search-game-gog/1453375253");
    // Choosing it links the game: the choice names the game it is for, saved with the settings.
    activate(simulation, "recipe-" + rev('7'));
    const auto record = [&] { return simulation.state().game_settings.at(night_sky); };
    check(record().community_recipe.id == rt::CommunityRecipeIdFor(gog_night, "night-drive-pad") &&
              record().community_recipe.game == gog_night && record().linked_game == gog_night &&
              simulation.LinkedGameFor(night_sky) == gog_night,
          "choosing another game's recipe records that game and links it");
    check(simulation.RecipeFor(night_sky).launch_entries.front().executable == "Game.exe" &&
              simulation.RecipeFor(night_sky).defaults.count("pointer_stick"),
          "it applies with Playden's program and the recipe's settings");
    const auto preset_row = find_row(simulation, "preset-picker");
    check(preset_row && !preset_row->lines.empty() && preset_row->lines.back().rfind("Made for Night Sky \u00b7 GOG: NightSky64.exe", 0) == 0,
          "the Preset row carries the note");
    {
        // Sharing it: another game's recipe is credited, never updated (the API refuses that across games): a new recipe
        // for this game, without a choice, changed or not.
        namespace cm = playden::community;
        const auto decision = simulation.ShareDecisionFor(night_sky);
        check(decision.kind == cm::ShareKind::kNewRecipe && decision.send_based_on && !decision.send_submission_id,
              "another game's recipe is shared as a new recipe for this game, crediting it");
        // The sheet offers no Suggest changes, and Send makes a new recipe for this game.
        if (!has_row(simulation, "share-recipe")) activate(simulation, "section-advanced");
        activate(simulation, "share-recipe");
        check(top(simulation).id == "share-recipe" && !has_row(simulation, "share-choice-update") &&
                  !has_row(simulation, "share-choice-new") && has_row(simulation, "share-send"),
              "the Share sheet doesn't ask to suggest changes to another game's recipe");
        activate(simulation, "share-send");
        if (has_row(simulation, "share-send-confirm")) activate(simulation, "share-send-confirm");
        check(simulation.state().game_settings.at(night_sky).shared_recipe.recipe_id.rfind("community-imported-night-sky-shared-", 0) == 0,
              "it is shared as a new recipe for this game");
        for (int i = 0; i < 4 && top(simulation).id != "game-settings"; ++i)
            if (has_row(simulation, "alert-ok")) activate(simulation, "alert-ok");
            else simulation.action("circle");
        check(top(simulation).id == "game-settings", "back to Game settings");
    }
    // The chooser lists the linked game's recipes after the game's own, with Unlink.
    activate(simulation, "preset-picker");
    check(listed(simulation, "chooser-heading-linked") && listed(simulation, "recipe-" + rev('8')) && listed(simulation, "recipes-unlink") &&
              simulation.state().navigation.focus_key == "recipe-" + rev('7'),
          "the linked game's recipes are listed, the chosen one focused");
    // A newer revision of the linked game's recipe shows as an update.
    {
        auto catalog = simulation.state().community;
        for (auto& offer : catalog.games.at(gog_night))
            if (offer.revision == rev('7')) offer.revision = rev('b');
        simulation.UpdateCommunityCatalog(catalog);
    }
    simulation.action("circle");
    check(has_row(simulation, "recipe-update"), "a newer revision of the linked game's recipe is an update");
    // Unlink: the game's own recipes only; the choice stays, and so does it in the runtime's eyes.
    activate(simulation, "preset-picker");
    activate(simulation, "recipes-unlink");
    check(!record().linked_game.valid() && record().community_recipe.game == gog_night && !listed(simulation, "chooser-heading-linked") &&
              listed(simulation, "recipe-" + rev('7')) && simulation.RecipeBaseFor(night_sky).has_value(),
          "Unlink drops the linked game's recipes, keeping the current choice");
    simulation.action("circle");
    check(!has_row(simulation, "recipe-update"), "an unlinked game's updates no longer show");
    // A choice of an unrelated game's recipe (no game recorded) is refused, as the runtime refuses it.
    check(simulation.RecipeFallbackFor(SteamId(900004)).empty(), "no choice, no fallback");
}

// A share saved before shares recorded their game counts as the Steam game's own (only Steam games could share then).
void community_old_share_is_the_steam_games(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    namespace rt = playden::runtime;
    const auto night_sky = playden::GameId::Local("6d1f3a52-0c55-4f3e-9b2a-5d1c7e0a9f11");
    playden::homebrew::Simulation simulation(fixtures, profile);
    load_settings_data(simulation, fixtures);
    check(simulation.scenario("share-imported"), "share-imported scenario loads");
    // Saved before shares recorded their game: no "game" in shared_recipe.
    rt::GameSettingsRecord steam, imported;
    steam.overrides["resolution"] = "3840x2160";
    steam.shared_recipe = {"sub-old", "community-steam-900002-old", {}};
    imported.overrides["resolution"] = "3840x2160";
    imported.shared_recipe = {"sub-old-2", "community-imported-night-sky-old", {}};
    const auto settings_file = profile.string() + ".old-share.settings";
    std::string reason;
    check(rt::SaveGameSettingsFile(settings_file, {{SteamId(900002), steam}, {night_sky, imported}}, &reason), "seed old shares");
    simulation.SetGameSettingsFile(settings_file);
    check(!simulation.state().game_settings.at(SteamId(900002)).shared_recipe.game.valid(), "the old share reads back without a game");
    const auto decision = simulation.ShareDecisionFor(SteamId(900002));
    check(decision.kind == playden::community::ShareKind::kUpdateOwn && decision.send_submission_id,
          "an old share of a Steam game is the Steam game's: its next share updates it");
    const auto other = simulation.ShareDecisionFor(night_sky);
    check(other.kind == playden::community::ShareKind::kNewRecipe && !other.send_submission_id,
          "an old share of another game stays unknown: its next share is new");
    std::filesystem::remove(settings_file);
}

// Steam library folder: a Steam game installed by this Playden shows in Steam's folder by its own default, which is no
// change of the player's: the sheet doesn't mark it, Reset and a switch of base keep it, and a share doesn't count it.
// A game already installed keeps its own folder, and another store's game has none.
void steam_library_folder_defaults(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    namespace rt = playden::runtime;
    namespace cm = playden::community;
    const std::string key = "default.steam_library_path";
    {
        std::error_code ignored;
        std::filesystem::remove(profile, ignored);
        playden::homebrew::Simulation simulation(fixtures, profile);
        load_settings_data(simulation, fixtures);
        rt::KitCapabilities kit;
        kit.steam_library_path = true;
        simulation.SetKitCapabilities(kit);
        check(simulation.scenario("recipes-one"), "recipes-one scenario loads");
        const auto game = SteamId(900012);
        const auto& records = simulation.state().game_settings;
        const auto overrides = [&]() -> const std::map<std::string, std::string>& { return records.at(game).overrides; };
        activate(simulation, "install-settings");
        activate(simulation, "recipe-" + rev('4'));
        activate(simulation, "install-confirm");
        check(records.count(game) && records.at(game).community_recipe.revision == rev('4') &&
                  overrides() == std::map<std::string, std::string>{{key, "steam"}},
              "a new install keeps the chosen recipe and shows the game in Steam's folder");
        bool others = false;
        for (const auto& [id, record] : records) others = others || (id != game && record.overrides.count(key));
        check(!others, "no other game gets the default");
        // A game already installed keeps its own folder, even when an install is asked for it again.
        const auto installed = std::find_if(simulation.state().installations.begin(), simulation.state().installations.end(),
                                            [](const auto& item) { return item.game_id.store == playden::Store::kSteam && item.installed_bytes > 0; });
        check(installed != simulation.state().installations.end(), "the scenario has an installed Steam game");
        const auto installed_id = installed->game_id;
        check(simulation.action("install:" + playden::ToKey(installed_id) + ":" + installed->volume_id),
              "an install is asked for the installed game");
        check(!records.count(installed_id) || !records.at(installed_id).overrides.count(key),
              "an installed game doesn't get the default");
        rt::EffectiveSettings values;
        check(simulation.EffectiveSettingsFor(game, &values) && values.values.at("steam_library_path").value == "steam" &&
                  values.values.at("steam_library_path").source == rt::ValueSource::kPlayden,
              "the game's default is Playden's value");
        check(simulation.ShareDecisionFor(game).kind == cm::ShareKind::kNoChangesOfferVote,
              "a share finds no change of the player's against the recipe");
        while (!simulation.state().navigation.modals.empty()) simulation.action("circle");
        check(simulation.action("details:900012"), "the game's page opens");
        activate(simulation, "details-more");
        activate(simulation, "game-settings");
        check(find_row(simulation, "summary-none") && find_row(simulation, "reset-settings") &&
                  !find_row(simulation, "reset-settings")->enabled,
              "the summary lists no change and Reset has nothing to do");
        check(find_row(simulation, "preset-picker") &&
                  find_row(simulation, "preset-picker")->subtitle == "A community recipe. The settings start from it.",
              "the recipe is not shown as changed");
        activate(simulation, "change-settings");
        activate(simulation, "section-compatibility");
        const auto* row = find_row(simulation, "setting-steam_library_path");
        check(row && row->title == "Steam library folder" && row->value == "Steam's folder" && row->enabled && !row->modified,
              "the row shows Steam's folder, unchanged");
        activate(simulation, "setting-steam_library_path");
        activate(simulation, "choice-1");
        check(overrides() == std::map<std::string, std::string>{{key, "steam"}, {"steam_library_path", "playden"}} &&
                  find_row(simulation, "setting-steam_library_path")->value == "Playden's folder" &&
                  find_row(simulation, "setting-steam_library_path")->modified,
              "Playden's folder is the player's choice");
        activate(simulation, "setting-steam_library_path");
        activate(simulation, "choice-0");
        check(overrides() == std::map<std::string, std::string>{{key, "steam"}}, "choosing the game's default again clears the choice");
        activate(simulation, "setting-steam_library_path");
        activate(simulation, "choice-1");
        simulation.action("circle");
        check(find_row(simulation, "summary-steam_library_path") && find_row(simulation, "reset-settings")->enabled,
              "the player's choice is in the summary");
        activate(simulation, "reset-settings");
        check(overrides() == std::map<std::string, std::string>{{key, "steam"}} &&
                  simulation.EffectiveSettingsFor(game, &values) && values.values.at("steam_library_path").value == "steam",
              "Reset returns the game to its own default, Steam's folder");
        // A switch of base keeps it: from the recipe to a preset, and from one preset to another.
        activate(simulation, "preset-picker");
        activate(simulation, "preset-mouse-driven");
        if (simulation.state().navigation.modals.back().id == "confirmation") activate(simulation, "recipe-switch-confirm");
        check(records.at(game).preset_id == "mouse-driven" && overrides().count(key), "a preset keeps the game's default");
        activate(simulation, "preset-picker");
        activate(simulation, "preset-playden-default");
        check(records.at(game).preset_id.empty() && overrides() == std::map<std::string, std::string>{{key, "steam"}},
              "Playden default keeps the game's default");
    }
    {
        // Another store's game has no Steam folder: the row says so and can't be chosen.
        const auto night_sky = playden::GameId::Local("6d1f3a52-0c55-4f3e-9b2a-5d1c7e0a9f11");
        std::error_code ignored;
        std::filesystem::remove(profile, ignored);
        playden::homebrew::Simulation simulation(fixtures, profile);
        load_settings_data(simulation, fixtures);
        rt::KitCapabilities kit;
        kit.steam_library_path = true;
        simulation.SetKitCapabilities(kit);
        check(simulation.scenario("share-imported"), "share-imported scenario loads");
        while (!simulation.state().navigation.modals.empty()) simulation.action("circle");
        check(simulation.action("details:" + playden::ToKey(night_sky)), "the imported game's page opens");
        activate(simulation, "details-more");
        activate(simulation, "game-settings");
        activate(simulation, "change-settings");
        activate(simulation, "section-compatibility");
        const auto* row = find_row(simulation, "setting-steam_library_path");
        check(row && !row->enabled && row->subtitle == "Only for Steam games.", "an imported game's row is only for Steam games");
        simulation.SetKitCapabilities({});
        row = find_row(simulation, "setting-steam_library_path");
        check(row && !row->enabled, "without the runtime kit the row is disabled too");
    }
    {
        // Live: the default is saved with the game's settings before the install request goes out.
        using namespace playden::homebrew;
        const auto settings_file = profile.string() + ".steam-library.settings";
        std::error_code ignored;
        std::filesystem::remove(settings_file, ignored);
        // Settings kept from before an uninstall stay, at their revision.
        rt::GameSettingsRecord kept;
        kept.overrides["resolution"] = "1280x720";
        kept.revision = 3;
        std::string saved_reason;
        check(rt::SaveGameSettingsFile(settings_file, {{SteamId(42), kept}}, &saved_reason), "seed the kept settings");
        Simulation live({}, {}, ModelMode::Live);
        live.SetWallClock(1700000000);
        live.SetGameSettingsFile(settings_file);
        live.UpdateAccount({AuthState::SignedIn, "123", "Synthetic account", {}, {}, true});
        playden::GameSummary game{SteamId(42), "Recipe game", {}, {}, {}};
        check(live.UpdateLibrary({{game}, false, {}, false, false, {}}), "library loads");
        live.UpdateAppDetails(SteamId(42), 300'000'000, 600'000'000, true);
        live.UpdateVolumes({{"internal", "Console storage", true, 825'000'000'000ull, 512'000'000'000ull}}, "internal");
        check(live.action("details:42"), "details open");
        activate(live, "details-install");
        activate(live, "install-confirm");
        const auto requests = live.TakeInstallRequests();
        check(requests.size() == 1 && requests[0].kind == InstallRequestKind::Install &&
                  live.state().game_settings.count(SteamId(42)) &&
                  live.state().game_settings.at(SteamId(42)).overrides ==
                      std::map<std::string, std::string>{{key, "steam"}, {"resolution", "1280x720"}},
              "a live install shows the game in Steam's folder by default, and keeps the settings kept for it");
        std::map<playden::GameId, rt::GameSettingsRecord> on_disk;
        std::string reason;
        check(rt::LoadGameSettingsFile(settings_file, &on_disk, &reason) && on_disk.count(SteamId(42)) &&
                  on_disk.at(SteamId(42)).overrides.count(key) && on_disk.at(SteamId(42)).revision == 3,
              "the default is saved before the download, at the same revision");
        std::filesystem::remove(settings_file, ignored);
    }
}

// Another store's account update changes only that store's account: never the screen, the focus, the sign-in form,
// Steam's account or Steam's games.
void account_update_by_store() {
    using namespace playden::homebrew;
    using playden::Store;
    const auto gog = [](AuthState state, std::string id = {}, std::string name = {}, std::string error = {}) {
        AccountUpdate update;
        update.authentication = state;
        update.id = std::move(id);
        update.display_name = std::move(name);
        update.error = std::move(error);
        update.store = Store::kGog;
        return update;
    };
    {
        Simulation live({}, {}, ModelMode::Live);
        live.SetWallClock(1700000000);
        live.UpdateAccount({AuthState::SignedIn, "123", "Synthetic account", {}, {}, true});
        playden::GameSummary game{SteamId(42), "Steam game", {}, {}, {}};
        check(live.UpdateLibrary({{game}, false, {}, false, false, {}}), "the Steam library loads");
        check(live.state().navigation.route == Route::Home, "Steam signed in opens Home");
        // Syncing keeps Steam's library_syncing on, so a GOG update that cleared it would show.
        live.UpdateAccount({AuthState::Syncing, "123", "Synthetic account"});
        check(live.state().library_syncing, "Steam is syncing");
        const auto focus = live.state().navigation.focus_key;
        const auto step = live.state().sign_in.step;
        const auto password = live.state().sign_in_password;
        const auto steam_before = live.state().account();
        live.UpdateAccount(gog(AuthState::SignedIn, "00000000000000ab", "Synthetic GOG"));
        const auto& account = live.state().account(Store::kGog);
        check(account.authentication == AuthState::SignedIn && account.id == "00000000000000ab" &&
                  account.display_name == "Synthetic GOG" && account.error.empty() && account.challenge_expiry == 0,
              "a GOG update sets GOG's account");
        const auto& steam = live.state().account();
        check(steam.authentication == steam_before.authentication && steam.id == steam_before.id &&
                  steam.display_name == steam_before.display_name && steam.error == steam_before.error,
              "a GOG update leaves Steam's account alone");
        check(live.state().navigation.route == Route::Home && live.state().navigation.focus_key == focus &&
                  live.state().sign_in.step == step && live.state().sign_in_password == password &&
                  live.state().library_syncing,
              "a GOG update leaves the screen, the focus, the sign-in form and library syncing alone");
        live.UpdateAccount({AuthState::SignedIn, "123", "Synthetic account"});
        check(live.state().navigation.route == Route::Home && !live.state().library_syncing,
              "Steam's own updates work as before");
        const auto home_focus = live.state().navigation.focus_key;

        for (const auto state : {AuthState::Failed, AuthState::Expired}) {
            live.UpdateAccount(gog(state, {}, {}, "GOG could not be reached."));
            check(live.state().account(Store::kGog).authentication == state &&
                      live.state().account(Store::kGog).error == "GOG could not be reached.",
                  "a GOG failure or expiry is on GOG's account");
            check(live.state().navigation.route == Route::Home && live.state().navigation.focus_key == home_focus,
                  "a GOG failure or expiry doesn't open the sign-in screen");
            check(live.state().account().authentication == AuthState::SignedIn && live.state().notices.empty(),
                  "a GOG failure or expiry leaves Steam signed in, with no notice");
        }

        auto cleared = gog(AuthState::SignedOut);
        cleared.clear_library = true;
        const auto generation = live.state().account_generation;
        live.UpdateAccount(std::move(cleared));
        check(live.state().account(Store::kGog).authentication == AuthState::SignedOut &&
                  live.state().account(Store::kGog).id.empty(),
              "a GOG sign-out signs GOG out");
        check(live.state().games.size() == 1 && live.state().games[0].id == SteamId(42) &&
                  live.state().account_generation == generation && live.state().navigation.route == Route::Home,
              "a GOG update with clear_library keeps Steam's games and account generation");
    }
    {
        // Steam still restoring on Startup: GOG's restore leaves Startup alone, and its sign-in doesn't wait for Steam's.
        Simulation live({}, {}, ModelMode::Live);
        live.UpdateAccount({AuthState::Restoring});
        check(live.state().navigation.route == Route::Startup, "Steam restoring shows Startup");
        const auto focus = live.state().navigation.focus_key;
        live.UpdateAccount(gog(AuthState::Restoring));
        check(live.state().navigation.route == Route::Startup && live.state().navigation.focus_key == focus &&
                  live.state().account(Store::kGog).authentication == AuthState::Restoring,
              "GOG restoring leaves Startup alone");
        live.UpdateAccount(gog(AuthState::SignedIn, "00000000000000ab", "Synthetic GOG"));
        check(live.state().navigation.route == Route::Home && live.state().account().authentication == AuthState::Restoring,
              "GOG's restore signs in on Home while Steam still restores");
    }
    {
        // Steam has no saved sign-in, GOG's restores: Startup is loading, not the welcome, until GOG answers.
        Simulation live({}, {}, ModelMode::Live);
        live.SetGogStoreEnabled(true);
        live.UpdateAccount({AuthState::SignedOut});
        live.UpdateAccount(gog(AuthState::Restoring));
        check(live.state().navigation.route == Route::Startup && live.view().title.empty() &&
                  live.view().rows.size() == 1 && live.view().rows.front().key == "startup-loading",
              "GOG restoring: Startup is loading, without the welcome");
        live.UpdateAccount(gog(AuthState::SignedOut));
        check(live.state().navigation.route == Route::Startup && live.view().title == "Welcome to Playden",
              "GOG signed out too: the welcome");
    }
}

// Game settings, a game's page and Maintenance follow what its store does, not whether it is Steam: a GOG game has the
// Steam app ID row as an imported one does, no Saves link (no cloud saves) and Move to… (it was downloaded).
void rows_follow_store_traits(const std::filesystem::path& profile) {
    using namespace playden::homebrew;
    using playden::Store;
    const auto settings_file = profile.string() + ".store-traits.settings";
    std::error_code ignored;
    std::filesystem::remove(settings_file, ignored);
    Simulation live({}, {}, ModelMode::Live);
    live.SetWallClock(1700000000);
    live.SetGameSettingsFile(settings_file);
    live.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {}}}, {});
    live.UpdateAccount({AuthState::SignedIn, "123", "Synthetic account", {}, {}, true});
    AccountUpdate gog_account;
    gog_account.authentication = AuthState::SignedIn;
    gog_account.id = "00000000000000ab";
    gog_account.display_name = "Synthetic GOG";
    gog_account.store = Store::kGog;
    live.UpdateAccount(gog_account);
    AccountUpdate epic_account = gog_account;
    epic_account.id = "0123456789abcdef0123456789abcdef";
    epic_account.display_name = "Synthetic Epic";
    epic_account.store = Store::kEpic;
    live.UpdateAccount(epic_account);
    const auto epic = playden::GameId{Store::kEpic, "025bf6c6f8f54e9ba1853e2a81dfd896"};
    const auto gog = playden::GameId::Gog(1000000001);
    const auto steam = SteamId(42);
    const auto local = playden::GameId::Local("6d1f3a52-0c55-4f3e-9b2a-5d1c7e0a9f11");
    const auto library = [&](playden::GameId id, const char* title, Store store) {
        LibraryUpdate update{{playden::GameSummary{id, title, {}, {}, {}}}, false, {}, false, false, {}};
        update.source = store;
        check(live.UpdateLibrary(update), "a store's library loads");
    };
    library(steam, "Steam game", Store::kSteam);
    library(gog, "GOG game", Store::kGog);
    library(local, "Imported game", Store::kLocal);
    library(epic, "Epic game", Store::kEpic);
    live.UpdateVolumes({{"internal", "Console storage", true, 825'000'000'000ull, 512'000'000'000ull},
                        {"usb0", "USB drive", true, 1'000'000'000'000ull, 900'000'000'000ull}}, "internal");
    live.UpdateInstalls({}, {{steam, 1024, "internal", true}, {gog, 1024, "internal", true}, {local, 1024, "internal", true},
                             {epic, 1024, "internal", true}});
    std::vector<LiveRuntimeGame> runtime_games;
    for (const auto id : {steam, gog, local, epic}) {
        LiveRuntimeGame runtime;
        runtime.game_id = id;
        runtime.status = "Ready";
        runtime.ready = runtime.prepared = runtime.has_title = true;
        runtime_games.push_back(runtime);
    }
    live.UpdateRuntime(RuntimeState::Ready, runtime_games);
    const auto close_all = [&] { while (!live.state().navigation.modals.empty()) live.action("circle"); };
    const auto keys = [&] {
        std::vector<std::string> result;
        for (const auto& row : live.view().rows) result.push_back(row.key);
        return result;
    };
    const auto has = [&](const std::string& key) {
        const auto rows = keys();
        return std::find(rows.begin(), rows.end(), key) != rows.end();
    };
    // On each game's page: More (Game actions).
    const auto open_more = [&](playden::GameId id) {
        close_all();
        check(live.action("details:" + playden::ToKey(id)), "the game's page opens");
        activate(live, "details-more");
    };
    for (const auto id : {steam, gog, local}) {
        open_more(id);
        const bool saves = has("manage-saves");
        check(has("game-settings") && has("game-maintenance"), "an installed game has Game settings and Maintenance");
        check(saves == (id == steam), "only the Steam game has a Saves link: GOG and imported games have no cloud saves");
        check(has("game-move") == (id != local), "Steam and GOG installs move to another drive; imported games don't");
        activate(live, "game-maintenance");
        check(!has("game-move") && !has("manage-dlc"), "Move to… and Manage DLC… are on Game actions, not Maintenance");
    }
    // Game settings: the store rows are together under Store, after Game: an Epic game's Epic sign-in first (#1451), then
    // a non-Steam game's Steam app ID, then Steam's rows. The Steam app ID is saved as an imported game's is.
    const bool online_before = playden::runtime::OnlineSteamEnabled();
    playden::runtime::SetOnlineSteamEnabled(true);
    for (const auto id : {steam, gog, local, epic}) {
        open_more(id);
        activate(live, "game-settings");
        if (!has("setting-launch_option")) activate(live, "change-settings");
        const auto rows = keys();
        const auto at = [&](const char* key) { return std::find(rows.begin(), rows.end(), key) - rows.begin(); };
        const auto end = static_cast<std::ptrdiff_t>(rows.size());
        check(at("setting-launch_option") < at("heading-store") && at("heading-store") < at("heading-display") &&
                  at("heading-display") != end,
              "Store sits between Game and Display");
        check(id == steam ? at("steam-app-id") == end : at("steam-app-id") == at("heading-store") + (id == epic ? 2 : 1),
              "a non-Steam game's Steam app ID row follows its own store's rows; a Steam game has none");
        check(at("setting-steam_features") > at("heading-store") && at("setting-steam_features") < at("heading-display"),
              "Steam features is under Store");
        check(id == epic ? at("setting-epic_sign_in") == at("heading-store") + 1 &&
                               at("setting-steam_sign_in") > at("setting-epic_sign_in")
                         : at("setting-epic_sign_in") == end,
              "only an Epic game has Epic sign-in, first under Store");
    }
    // A publisher's row is under Store too: the EA app first on another store's game, before its Steam app ID; Ubisoft
    // Connect after Steam's rows on a Steam game. Neither is in Compatibility any more.
    {
        playden::homebrew::LivePublishers publishers;
        publishers.ea_choice.insert(gog);
        publishers.choice.insert(steam);
        live.SetPublishers(publishers);
        for (const auto id : {gog, steam}) {
            open_more(id);
            activate(live, "game-settings");
            if (!has("setting-launch_option")) activate(live, "change-settings");
            const auto rows = keys();
            const auto at = [&](const char* key) { return std::find(rows.begin(), rows.end(), key) - rows.begin(); };
            if (id == gog)
                check(at("setting-ea_app") == at("heading-store") + 1 && at("steam-app-id") == at("setting-ea_app") + 1,
                      "an EA game's EA app row leads Store, before its Steam app ID");
            else
                check(at("setting-ubisoft_connect") > at("setting-steam_features") &&
                          at("setting-ubisoft_connect") < at("heading-display"),
                      "Ubisoft Connect is under Store, after Steam's rows");
        }
        live.SetPublishers({});
    }
    // Without online-steam, Steam's rows go under Compatibility › Steam; Store keeps the other store's rows.
    playden::runtime::SetOnlineSteamEnabled(false);
    for (const auto id : {steam, epic}) {
        open_more(id);
        activate(live, "game-settings");
        if (!has("setting-launch_option")) activate(live, "change-settings");
        const auto rows = keys();
        const auto at = [&](const char* key) { return std::find(rows.begin(), rows.end(), key) - rows.begin(); };
        const auto end = static_cast<std::ptrdiff_t>(rows.size());
        check(id == steam ? at("heading-store") == end
                          : at("heading-store") + 1 == at("setting-epic_sign_in") && at("setting-epic_sign_in") + 1 == at("steam-app-id") &&
                                at("steam-app-id") + 1 == at("heading-display"),
              "without online-steam Store holds only Epic sign-in and the Steam app ID, and a Steam game has none");
    }
    playden::runtime::SetOnlineSteamEnabled(true);
    open_more(local);
    activate(live, "game-settings");
    if (!has("setting-launch_option")) activate(live, "change-settings");
    activate(live, "steam-app-id");  // still on the imported game's sheet
    live.SubmitEditorText("620");
    check(live.state().game_settings.at(local).steam_app_id == 620, "the imported game's Steam app ID is saved");
    open_more(gog);
    activate(live, "game-settings");
    if (!has("steam-app-id")) activate(live, "change-settings");
    activate(live, "steam-app-id");
    check(live.state().editor.active && live.state().editor.purpose == "Steam app ID", "Steam app ID opens the keyboard");
    live.SubmitEditorText("440");
    check(live.state().game_settings.at(gog).steam_app_id == 440 && !live.state().editor.active,
          "the GOG game's Steam app ID is saved in its settings");
    playden::runtime::SetOnlineSteamEnabled(online_before);
    std::filesystem::remove(settings_file, ignored);
}

// Reset takes an imported game back to the program it was added with, not to none: it has no other way to start.
void reset_keeps_the_imported_program(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    namespace rt = playden::runtime;
    const auto night_sky = playden::GameId::Local("6d1f3a52-0c55-4f3e-9b2a-5d1c7e0a9f11");
    playden::homebrew::Simulation simulation(fixtures, profile);
    load_settings_data(simulation, fixtures);
    check(simulation.scenario("share-imported"), "share-imported scenario loads");
    rt::GameSettingsRecord imported;
    imported.overrides["program"] = "Tools/Editor.exe";
    imported.overrides["resolution"] = "3840x2160";
    const auto settings_file = profile.string() + ".imported-reset.settings";
    std::string reason;
    check(rt::SaveGameSettingsFile(settings_file, {{night_sky, imported}}, &reason), "seed the imported game's settings");
    simulation.SetGameSettingsFile(settings_file);
    simulation.UpdateImportedPrograms({{night_sky, "NightSky.exe"}});
    const auto overrides = [&]() -> const std::map<std::string, std::string>& {
        return simulation.state().game_settings.at(night_sky).overrides;
    };
    while (!simulation.state().navigation.modals.empty()) simulation.action("circle");
    check(simulation.action("details:" + playden::ToKey(night_sky)), "the imported game's page opens");
    activate(simulation, "details-more");
    activate(simulation, "game-settings");
    check(find_row(simulation, "reset-settings") && find_row(simulation, "reset-settings")->enabled, "Reset is offered");
    check(find_row(simulation, "summary-launch_option") && find_row(simulation, "summary-resolution"),
          "the summary lists the picked program and the resolution");
    activate(simulation, "reset-settings");
    check(overrides() == std::map<std::string, std::string>{{"program", "NightSky.exe"}},
          "Reset goes back to the program the game was added with");
    check(!find_row(simulation, "reset-settings")->enabled, "then there is nothing left to reset");
    // The summary follows Reset's rule: the program the game was added with is not a change.
    check(find_row(simulation, "summary-none") && !find_row(simulation, "summary-launch_option"),
          "the summary lists no change for the program the game was added with");
    std::filesystem::remove(settings_file);
}

// The summary on Game settings: one line per change in the list's order, Button mapping as one line; the focus passes over it, the list counts the changes, and a collapsed section names its own.
void settings_summary_lists_changes(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    namespace rt = playden::runtime;
    playden::homebrew::Simulation simulation(fixtures, profile);
    load_settings_data(simulation, fixtures);
    rt::GameSettingsRecord record;
    record.overrides = {{"windows_version", "win7"}, {"button.touchpad", "f5"}, {"button.l3", "vk:0x41"},
                        {"pointer_speed", "1800"}, {"resolution", "2560x1440"}};
    const auto settings_file = profile.string() + ".summary.settings";
    std::string reason;
    check(rt::SaveGameSettingsFile(settings_file, {{SteamId(900001), record}}, &reason), "seed the summary's settings");
    simulation.SetGameSettingsFile(settings_file);
    simulation.action("details:900001");
    activate(simulation, "details-more");
    activate(simulation, "game-settings");
    const auto& keys = simulation.state().navigation.modals.back().action_keys;
    const auto heading = std::find(keys.begin(), keys.end(), "heading-your-changes");
    check(heading != keys.end() && std::vector<std::string>(heading, heading + 6) ==
              std::vector<std::string>{"heading-your-changes", "summary-resolution", "summary-buttons", "summary-pointer_speed",
                                       "summary-windows_version", "change-settings"},
          "the summary lists the changes in the list's order");
    check(find_row(simulation, "heading-your-changes")->value == "4" &&
              find_row(simulation, "summary-resolution")->value == "2560×1440" &&
              find_row(simulation, "summary-buttons")->title == "Button mapping" &&
              find_row(simulation, "summary-buttons")->value == "2 buttons" &&
              find_row(simulation, "summary-pointer_speed")->title == "Pointer speed" &&
              !find_row(simulation, "summary-pointer_speed")->value.empty() &&
              find_row(simulation, "summary-windows_version")->value == "Windows 7",
          "each line names the setting and its value");
    check(!simulation.action("focus:summary-resolution"), "a summary line can't take the focus");
    simulation.action("up");
    check(simulation.state().navigation.focus_key == "preset-picker", "Up from Change settings passes over the summary");
    activate(simulation, "change-settings");
    check(simulation.view().subtitle.find(" \u00b7 4 changed") != std::string::npos, "the list counts the changes");
    const auto* compatibility = find_row(simulation, "section-compatibility");
    check(compatibility && compatibility->subtitle == "1 changed: Windows version" &&
              (!find_row(simulation, "section-advanced") || find_row(simulation, "section-advanced")->subtitle.empty()),
          "a collapsed section names the changes inside");
    activate(simulation, "section-compatibility");
    check(find_row(simulation, "section-compatibility")->subtitle.empty(), "an open section shows its rows instead");
    activate(simulation, "reset-settings");
    check(simulation.state().navigation.modals.back().id == "game-settings" && find_row(simulation, "summary-none") &&
              find_row(simulation, "heading-your-changes")->value.empty(),
          "after Reset the summary says nothing is changed");
    std::filesystem::remove(settings_file);
}

void community_recipes_imported(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    namespace rt = playden::runtime;
    const auto night_sky = playden::GameId::Local("6d1f3a52-0c55-4f3e-9b2a-5d1c7e0a9f11");
    const auto top = [](playden::homebrew::Simulation& simulation) -> const playden::homebrew::ModalEntry& {
        return simulation.state().navigation.modals.back();
    };
    const auto directory = std::filesystem::canonical(std::filesystem::temp_directory_path()) / ("playden-imported-recipes-" + std::to_string(::getpid()));
    std::filesystem::remove_all(directory);
    const auto exported = [&](playden::homebrew::Simulation& simulation) {
        while (!simulation.state().navigation.modals.empty() && top(simulation).id != "game-settings") simulation.action("circle");
        if (!has_row(simulation, "export-recipe")) activate(simulation, "section-advanced");
        check(find_row(simulation, "export-recipe") != nullptr, "the imported game has an export row");
        activate(simulation, "export-recipe");
        rt::CommunityRecipe community;
        std::string reason;
        const auto text = read_text(directory / ("recipe-night-sky-" + playden::ToInstallId(night_sky) + ".json"));
        check(rt::ParseCommunityRecipe(text, &community, &reason), "the imported game's export reads back");
        return community;
    };
    {
        playden::homebrew::Simulation simulation(fixtures, profile);
        load_settings_data(simulation, fixtures);
        simulation.SetRecipeExportTarget(directory, "13.60");
        check(simulation.scenario("recipes-imported"), "recipes-imported scenario loads");
        // Matched by its Steam app ID (Game settings): 900002's three recipes, in the chooser.
        const auto offers = simulation.CommunityOffersFor(night_sky);
        check(offers.size() == 3 && offers[0].id == "community-steam-900002-120hz-left-stick-pointer",
              "an imported game gets the recipes of its Steam app ID");
        check(top(simulation).id == "preset-picker" && has_row(simulation, "recipe-" + rev('1')) &&
                  !has_row(simulation, "recipes-none"),
              "the chooser offers them");
        // Its share and export are for the Steam game, made on an imported copy.
        const auto community = exported(simulation);
        check(community.game == playden::GameRef::Steam(900002) && community.made_on == "imported" &&
                  community.game_name == "Night Sky" && community.recipe.id == "community-steam-900002",
              "an imported copy with a Steam app ID exports for that Steam game, made on imported");
        while (!simulation.state().navigation.modals.empty() && top(simulation).id != "game-settings") simulation.action("circle");
        check(has_row(simulation, "share-recipe"), "it can be shared");
    }
    {
        playden::homebrew::Simulation simulation(fixtures, profile);
        load_settings_data(simulation, fixtures);
        simulation.SetRecipeExportTarget(directory, "13.60");
        check(simulation.scenario("share-imported"), "share-imported scenario loads");
        // No Steam app ID: no recipes by name.
        check(simulation.CommunityOffersFor(night_sky).empty(), "without a Steam app ID an imported game matches nothing");
        check(top(simulation).id == "share-recipe", "an imported game without a Steam app ID shares");
        activate(simulation, "share-send");
        const auto shared = simulation.state().game_settings.at(night_sky).shared_recipe;
        check(shared.recipe_id.rfind("community-imported-night-sky-shared-", 0) == 0,
              "it is shared under the name key of its title");
        activate(simulation, "alert-ok");
        const auto community = exported(simulation);
        check(community.game == (playden::GameRef{"imported", "night-sky"}) && community.made_on.empty() &&
                  community.game_name == "Night Sky" && community.recipe.id == "community-imported-night-sky",
              "it exports under its name key");
        // The chooser says why there are none.
        while (!simulation.state().navigation.modals.empty() && top(simulation).id != "game-settings") simulation.action("circle");
        activate(simulation, "preset-picker");
        check(find_row(simulation, "recipes-none") &&
                  find_row(simulation, "recipes-none")->subtitle.find("by its Steam app ID") != std::string::npos,
              "the chooser says an imported game's recipes come by its Steam app ID");
        // The share was made for imported/night-sky; a Steam app ID from Game settings changes the game's ref, so the
        // next share is a new one, not an update of that submission.
        check(shared.game == (playden::GameRef{"imported", "night-sky"}), "a saved share records the game it was made for");
        const auto set_app = [&](const char* text) {
            while (!simulation.state().navigation.modals.empty() && top(simulation).id != "game-settings") simulation.action("circle");
            activate(simulation, "steam-app-id");
            simulation.SubmitEditorText(text);
        };
        namespace cm = playden::community;
        check(simulation.ShareDecisionFor(night_sky).kind == cm::ShareKind::kUpdateOwn, "still the same game: updates its share");
        set_app("123");
        auto decision = simulation.ShareDecisionFor(night_sky);
        check(decision.kind == cm::ShareKind::kNewRecipe && !decision.send_submission_id,
              "a changed game ref: the earlier share is not updated, the next is new");
    }
    std::filesystem::remove_all(directory);
}

void community_recipes_one_base(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    namespace rt = playden::runtime;
    playden::homebrew::Simulation simulation(fixtures, profile);
    load_settings_data(simulation, fixtures);
    // Velvet Engines is not installed: choosing needs no confirmation.
    check(simulation.scenario("recipes-one"), "recipes-one scenario loads");
    simulation.action("circle");
    activate(simulation, "details-more");
    activate(simulation, "game-settings");
    activate(simulation, "preset-picker");
    activate(simulation, "preset-mouse-driven");
    check(simulation.state().game_settings.at(SteamId(900012)).preset_id == "mouse-driven", "a preset is the base");
    activate(simulation, "preset-picker");
    activate(simulation, "recipe-" + rev('4'));
    auto record = simulation.state().game_settings.at(SteamId(900012));
    check(record.preset_id.empty() && record.community_recipe.id == "community-steam-900012-mouse-on-right-stick" &&
              record.community_recipe.revision == rev('4'), "choosing a recipe clears the preset");
    check(simulation.RecipeFor(SteamId(900012)).id == "community-steam-900012-mouse-on-right-stick", "the recipe is the game's base");
    check(find_row(simulation, "preset-picker")->value == "Mouse on the right stick", "the Preset row names the recipe");
    check(simulation.RecipeBaseFor(SteamId(900012)) &&
              simulation.RecipeBaseFor(SteamId(900012))->revision == rev('4'), "Share sees the recipe the game is based on");
    activate(simulation, "preset-picker");
    activate(simulation, "preset-keyboard-on-controller");
    record = simulation.state().game_settings.at(SteamId(900012));
    check(record.preset_id == "keyboard-on-controller" && record.community_recipe.id.empty(), "choosing a preset clears the recipe");
    activate(simulation, "preset-picker");
    activate(simulation, "preset-playden-default");
    record = simulation.state().game_settings.at(SteamId(900012));
    check(record.preset_id.empty() && record.community_recipe.id.empty(), "Playden default clears both");
}

void community_recipes_switch(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    playden::homebrew::Simulation simulation(fixtures, profile);
    load_settings_data(simulation, fixtures);
    // An installed game: the changes that stay and the dropped ones are listed before the switch.
    check(simulation.scenario("recipes-switch"), "recipes-switch scenario loads");
    const auto& modal = simulation.state().navigation.modals.back();
    check(modal.id == "confirmation" && modal.title == "Switch to “120 Hz, pointer on left stick”?",
          "a switch on an installed game asks first");
    check(modal.body.find("Your changes that stay: Volume.") != std::string::npos &&
              modal.body.find("No longer apply: Program (The recipe has no launch option") != std::string::npos &&
              modal.body.find("If the switch doesn't finish, the game keeps its current recipe.") != std::string::npos,
          "the confirmation lists what stays and what is dropped");
    check(find_row(simulation, "recipe-switch-confirm")->title == "Switch and prepare again",
          "a new program prepares the game again");
    check(simulation.state().game_settings.at(SteamId(900002)).community_recipe.id.empty(), "nothing changes before the answer");
    check(simulation.CommunityChoicesInUse() && simulation.CommunityChoicesInUse()->count(rev('1')),
          "the cache keeps the recipe a switch waits to confirm");
    activate(simulation, "recipe-switch-confirm");
    const auto& record = simulation.state().game_settings.at(SteamId(900002));
    check(record.community_recipe.revision == rev('1') && record.overrides.count("volume") && !record.overrides.count("launch_option"),
          "the switch keeps the changes that still apply and drops the rest");
    check(simulation.state().navigation.modals.back().id == "game-settings", "back on Game settings after the switch");
    // Reset all goes back to the base's values: the recipe's resolution.
    activate(simulation, "reset-settings");
    playden::runtime::EffectiveSettings settings;
    check(simulation.EffectiveSettingsFor(SteamId(900002), &settings) && settings.values.at("resolution").value == "3840x2160" &&
              simulation.state().game_settings.at(SteamId(900002)).overrides.empty(),
          "Reset all returns to the recipe's values");
    // Without changes of the player's, the confirmation says so rather than "none carry over".
    activate(simulation, "preset-picker");
    activate(simulation, "preset-playden-default");
    check(simulation.state().navigation.modals.back().id == "confirmation" &&
              simulation.state().navigation.modals.back().body.find("You haven't changed any settings for this game.") != std::string::npos &&
              simulation.state().navigation.modals.back().body.find("None of your changes") == std::string::npos,
          "a switch without the player's changes says there are none");
    simulation.action("circle");
    simulation.action("circle");
    check(simulation.state().navigation.modals.back().id == "game-settings", "cancelled, back on Game settings");
    // The settings toast names the new base.
    simulation.action("circle");
    const auto toast = std::find_if(simulation.state().notices.begin(), simulation.state().notices.end(),
                                    [](const playden::homebrew::Notice& notice) { return notice.id == "settings-saved"; });
    check(toast != simulation.state().notices.end() && toast->message == "Settings saved \u00b7 Community: 120 Hz, pointer on left stick",
          "closing Game settings announces the recipe");
    // Changes of the player's that all stop applying: none carry over.
    check(simulation.scenario("recipes-switch"), "recipes-switch scenario loads again");
    simulation.action("circle");
    simulation.action("circle");
    check(simulation.state().navigation.modals.back().id == "game-settings", "back on Game settings");
    activate(simulation, "reset-settings");
    activate(simulation, "setting-launch_option");
    activate(simulation, "choice-1");
    check(simulation.state().game_settings.at(SteamId(900002)).overrides.size() == 1 &&
              simulation.state().game_settings.at(SteamId(900002)).overrides.at("launch_option") == "editor",
          "only the level editor is chosen");
    activate(simulation, "preset-picker");
    activate(simulation, "recipe-" + rev('1'));
    check(simulation.state().navigation.modals.back().id == "confirmation" &&
              simulation.state().navigation.modals.back().body.find("None of your changes carry over.") != std::string::npos &&
              simulation.state().navigation.modals.back().body.find("No longer apply: Program") != std::string::npos,
          "when every change is dropped, none carry over");
}

void community_recipes_install(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    using namespace playden::homebrew;
    {
        // Fixtures: untouched, Install creates the job and saves no settings of the player's; the game's own default
        // (Steam library folder = Steam's folder, for a Steam game installed by this Playden) is not one.
        Simulation simulation(fixtures, profile);
        load_settings_data(simulation, fixtures);
        check(simulation.scenario("recipes-one"), "recipes-one scenario loads");
        const auto* settings = find_row(simulation, "install-settings");
        check(settings && settings->value == "Playden default ›" && settings->subtitle == "★ 1 community recipe available",
              "the Install sheet offers the community recipes");
        check(simulation.state().navigation.focus_key == "install-confirm", "Install stays focused");
        activate(simulation, "install-confirm");
        const auto& saved = simulation.state().game_settings;
        check(simulation.state().navigation.route == Route::Downloads && saved.count(SteamId(900012)) &&
                  saved.at(SteamId(900012)).overrides ==
                      std::map<std::string, std::string>{{"default.steam_library_path", "steam"}} &&
                  saved.at(SteamId(900012)).preset_id.empty() && saved.at(SteamId(900012)).community_recipe.id.empty() &&
                  saved.at(SteamId(900012)).revision == 0,
              "Install without touching Settings installs as before");
    }
    {
        // Fixtures: a recipe chosen on the sheet is saved before the download.
        std::error_code ignored;
        std::filesystem::remove(profile, ignored);  // the job the block above queued
        Simulation simulation(fixtures, profile);
        load_settings_data(simulation, fixtures);
        check(simulation.scenario("recipes-one"), "recipes-one scenario loads");
        activate(simulation, "install-settings");
        check(simulation.state().navigation.modals.back().id == "preset-picker" &&
                  find_row(simulation, "preset-playden-default")->selected, "Playden's choice is selected in the chooser");
        activate(simulation, "recipe-" + rev('4'));
        check(simulation.state().navigation.modals.back().id == "install" &&
                  find_row(simulation, "install-settings")->value == "Community: Mouse on the right stick ›" &&
                  !simulation.state().game_settings.count(SteamId(900012)),
              "the choice waits on the sheet");
        activate(simulation, "install-confirm");
        check(simulation.state().game_settings.at(SteamId(900012)).community_recipe.revision == rev('4'),
              "Install saves the chosen recipe");
    }
    {
        // Live: every install opens the sheet; only a game with recipes gets its Settings row, whose choice is saved
        // before the request goes out.
        Simulation live({}, {}, ModelMode::Live);
        live.SetWallClock(1700000000);
        live.UpdateAccount({AuthState::SignedIn, "123", "Synthetic account", {}, {}, true});
        playden::GameSummary game{SteamId(42), "Recipe game", {}, {}, {}};
        check(live.UpdateLibrary({{game}, false, {}, false, false, {}}), "library loads");
        live.UpdateAppDetails(SteamId(42), 300'000'000, 600'000'000, true);
        live.UpdateVolumes({{"internal", "Console storage", true, 825'000'000'000ull, 512'000'000'000ull}}, "internal");
        check(live.action("details:42"), "details open");
        activate(live, "details-install");
        auto requests = live.TakeInstallRequests();
        check(requests.empty() && !live.state().navigation.modals.empty() && live.state().navigation.modals.back().id == "install" &&
                  find_row(live, "install-settings") == nullptr && live.TakeCommunityRefreshRequest(),
              "without recipes the Install sheet has no Settings row, and asks for a refresh");
        activate(live, "cancel");
        playden::runtime::CommunityRecipe object;
        object.recipe.id = "community-steam-42-pad";
        object.game = playden::GameRef::Steam(42);
        object.recipe.version = 1;
        object.recipe.app_id = 42;
        object.recipe.name = "Recipe game";
        object.recipe.launch_entries = {{"game", "Recipe game", "Game.exe", ""}};
        object.title = "Pad";
        object.status = "works";
        live.SetCommunityRecipeLoader([object](const std::string& revision) -> std::optional<playden::runtime::CommunityRecipe> {
            if (revision != rev('7')) return std::nullopt;
            return object;
        });
        playden::runtime::VerifiedKitView kit;
        kit.runtime.artifact_revision = "f729534-kit-0.12";
        live.SetKitView(kit);
        CommunityCatalog catalog;
        catalog.release_tag = "r1";
        CommunityRecipeOffer offer;
        offer.id = "community-steam-42-pad";
        offer.title = "Pad";
        offer.status = "works";
        offer.revision = rev('7');
        catalog.games[playden::GameRef::Steam(42)] = {offer};
        live.UpdateCommunityCatalog(catalog);
        activate(live, "details-install");
        check(live.TakeInstallRequests().empty() && live.state().navigation.modals.back().id == "install",
              "a game with recipes shows the Install sheet");
        activate(live, "install-confirm");
        requests = live.TakeInstallRequests();
        check(requests.size() == 1 && requests[0].kind == InstallRequestKind::Install && !live.state().game_settings.count(SteamId(42)),
              "untouched, Install sends the same request and saves nothing");
        activate(live, "details-install");
        activate(live, "install-settings");
        activate(live, "recipe-" + rev('7'));
        check(live.CommunityChoicesInUse() == std::set<std::string>{rev('7')} && !live.state().game_settings.count(SteamId(42)),
              "the cache keeps the recipe the open Install sheet chose, before anything is saved");
        live.action("circle");
        check(live.state().navigation.modals.empty() && live.CommunityChoicesInUse() == std::set<std::string>{},
              "a cancelled Install sheet keeps nothing");
        activate(live, "details-install");
        activate(live, "install-settings");
        activate(live, "recipe-" + rev('7'));
        activate(live, "install-confirm");
        requests = live.TakeInstallRequests();
        check(requests.size() == 1 && live.state().game_settings.at(SteamId(42)).community_recipe.id == "community-steam-42-pad",
              "the recipe chosen at Install is saved with the request");
        check(live.CommunityChoicesInUse() == std::set<std::string>{rev('7')}, "the cache keeps the saved choice");
        // Installed again later (uninstalling keeps a game's settings): the sheet shows the saved recipe, which the install
        // uses, and Playden default chosen there replaces it.
        live.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {}}}, {});
        activate(live, "details-install");
        check(find_row(live, "install-settings") && find_row(live, "install-settings")->value == "Community: Pad ›",
              "the Install sheet shows the settings saved for the game");
        {
            const auto before = live.state().game_settings.at(SteamId(42)).revision;
            activate(live, "install-confirm");
            (void)live.TakeInstallRequests();
            check(live.state().game_settings.at(SteamId(42)).revision == before &&
                      live.state().game_settings.at(SteamId(42)).community_recipe.id == "community-steam-42-pad",
                  "installed with them untouched, the settings don't change");
            activate(live, "details-install");
        }
        activate(live, "install-settings");
        check(find_row(live, "recipe-" + rev('7')) && find_row(live, "recipe-" + rev('7'))->selected &&
                  find_row(live, "preset-playden-default") && !find_row(live, "preset-playden-default")->selected,
              "the chooser has the saved recipe selected");
        activate(live, "preset-playden-default");
        check(find_row(live, "install-settings") && find_row(live, "install-settings")->value == "Playden default ›",
              "Playden default is chosen on the sheet");
        activate(live, "install-confirm");
        (void)live.TakeInstallRequests();
        check(live.state().game_settings.count(SteamId(42)) && live.state().game_settings.at(SteamId(42)).community_recipe.id.empty(),
              "and saved at Install, replacing the recipe");
    }
    {
        // Game settings that can't be read: what is in use is unknown, so the cache keeps everything.
        const auto unreadable = profile.parent_path() / "unreadable-game-settings.json";
        std::ofstream(unreadable) << "{ not json";
        Simulation live({}, {}, ModelMode::Live);
        live.SetGameSettingsFile(unreadable);
        check(!live.CommunityChoicesInUse(), "unreadable game settings keep every recipe");
        std::error_code ignored;
        std::filesystem::remove(unreadable, ignored);
    }
}

void community_recipes_updates_and_fallback(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    playden::homebrew::Simulation simulation(fixtures, profile);
    load_settings_data(simulation, fixtures);
    // A newer revision of the chosen recipe is offered, never applied silently.
    check(simulation.scenario("recipes-settings"), "recipes-settings scenario loads");
    const auto* update = find_row(simulation, "recipe-update");
    check(update && update->title == "Updated recipe available" && update->value == "Use it", "an updated recipe is offered");
    // The chooser lists the recipe once, at its newer revision: what that changes, marked Updated, not Current.
    activate(simulation, "preset-picker");
    check(!has_row(simulation, "recipe-" + rev('0')), "the older revision in use isn't listed beside the newer one");
    const auto* newer = find_row(simulation, "recipe-" + rev('1'));
    check(newer && !newer->selected && newer->badge.find("Updated") != std::string::npos &&
              newer->badge.find("Current") == std::string::npos && simulation.state().navigation.focus_key == "recipe-" + rev('1'),
          "the newer revision is marked Updated and focused");
    check(simulation.view().comparison &&
              std::any_of(simulation.view().comparison->rows.begin(), simulation.view().comparison->rows.end(),
                          [](const std::array<std::string, 3>& line) { return line[0] == "Button mapping"; }),
          "its comparison shows what the newer revision changes from the one in use");
    simulation.action("circle");
    check(simulation.RecipeFor(SteamId(900002)).revision == rev('0'), "the game keeps the revision it chose");
    activate(simulation, "recipe-update");
    check(simulation.state().navigation.modals.back().id == "confirmation", "using it on an installed game asks first");
    activate(simulation, "recipe-switch-confirm");
    check(simulation.state().game_settings.at(SteamId(900002)).community_recipe.revision == rev('1') &&
              simulation.state().game_settings.at(SteamId(900002)).overrides.count("volume") && !has_row(simulation, "recipe-update"),
          "Use it chooses the new revision and keeps the player's changes");
    // Export remembers the recipe it is based on, and the kit the title runs.
    const auto directory = std::filesystem::canonical(std::filesystem::temp_directory_path()) / ("playden-recipe-export-" + std::to_string(getpid()));
    std::filesystem::remove_all(directory);
    simulation.SetRecipeExportTarget(directory, "10.01");
    simulation.export_recipe(SteamId(900002));
    const auto exported = read_text(directory / "recipe-creme-brulee-clockwork-deja-vu-steam-900002.json");
    check(exported.find("\"tested_kit\": \"0.12\"") != std::string::npos || exported.find("\"tested_kit\":\"0.12\"") != std::string::npos,
          "the export names the kit the title runs");
    check(simulation.ExportedRecipeBase(SteamId(900002)) && simulation.ExportedRecipeBase(SteamId(900002))->revision == rev('1'),
          "the export remembers the community recipe it is based on");
    std::filesystem::remove_all(directory);
    // A chosen recipe the kit can't run: Playden's own recipe is used and the sheet says why.
    check(simulation.scenario("recipes-fallback"), "recipes-fallback scenario loads");
    const auto* status = find_row(simulation, "recipe-status");
    check(status && status->title == "Playden's own recipe is used" && status->subtitle == "The recipe needs runtime kit version 0.13 or newer.",
          "the fallback reason is shown");
    check(simulation.RecipeFor(SteamId(900005)).id.rfind("community-", 0) != 0, "the game falls back to Playden's recipe");
    check(find_row(simulation, "preset-picker")->value == "OpenGL through Zink", "the Preset row keeps the choice");
}

// Sharing and votes in fixtures: the decision table on the Share sheet, a second share with a saved
// submission, the first share's notice, and the vote prompt once per revision (Not now counts).
void community_sharing(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    namespace cm = playden::community;
    const auto game = SteamId(900002);
    playden::homebrew::Simulation simulation(fixtures, profile);
    load_settings_data(simulation, fixtures);
    const auto top = [&simulation]() -> const playden::homebrew::ModalEntry& { return simulation.state().navigation.modals.back(); };

    // No community recipe in use, nothing shared before: a new recipe, no question.
    check(simulation.scenario("share-new"), "share-new scenario loads");
    check(simulation.ShareDecisionFor(game).kind == cm::ShareKind::kNewRecipe && top().id == "share-recipe" && top().title == "Share recipe",
          "Share: a new recipe");
    check(!has_row(simulation, "share-choice-update") && !has_row(simulation, "share-update") &&
              find_row(simulation, "share-title")->value == "Optional",
          "a new recipe asks nothing, and its title is optional");
    check(find_row(simulation, "share-as")->value == "TodorPenchev" && find_row(simulation, "share-rating")->value == "Works",
          "the name and the Compatibility rating are shown");
    check(find_row(simulation, "share-what")->subtitle.find("Resolution 3840×2160") != std::string::npos,
          "what is sent lists the changes from Playden's default");
    check(top().focused_action >= 0 && top().action_keys[static_cast<std::size_t>(top().focused_action)] == "share-title",
          "the sheet opens on its top row, Title, not on Send");
    simulation.action("focus:share-title");
    simulation.action("cross");
    check(simulation.state().editor.active && simulation.state().editor.purpose == "Recipe title", "the title opens the keyboard");
    simulation.SubmitEditorText(std::string(61, 'x'));
    check(simulation.state().editor.active, "a title over 60 characters is refused");
    simulation.SubmitEditorText("4K at 120 Hz");
    check(!simulation.state().editor.active && find_row(simulation, "share-title")->value == "4K at 120 Hz", "the title is set");
    activate(simulation, "share-send");
    check(top().title == "Recipe sent for review" && top().link.find("/pull/") != std::string::npos &&
              top().link_caption == "Scan to follow the pull request",
          "sent: the pull request as a QR code");
    const auto first = simulation.state().game_settings.at(game).shared_recipe;
    check(!first.submission_id.empty() && !first.recipe_id.empty(), "the share is saved in the game's settings");
    // A second share of the game updates the saved submission (its pull request is in review).
    activate(simulation, "alert-ok");
    check(top().id == "game-settings", "OK goes back to Game settings");
    check(simulation.ShareDecisionFor(game).kind == cm::ShareKind::kUpdateOwn &&
              simulation.ShareDecisionFor(game).send_submission_id,
          "a saved submission: the next share updates it");
    activate(simulation, "section-advanced");
    activate(simulation, "share-recipe");
    check(find_row(simulation, "share-send") && find_row(simulation, "share-send")->title == "Update the pull request",
          "an update to a share in review says it updates the pull request");
    activate(simulation, "share-send");
    check(simulation.state().game_settings.at(game).shared_recipe == first, "the same submission is revised");

    // Its pull request is closed unmerged and the recipe was never published: the next share is a new recipe again
    // (still sending the submission id, so the API keeps its name), worded as one.
    {
        playden::homebrew::SharingResult closed;
        closed.kind = playden::homebrew::SharingRequestKind::Status;
        closed.status.ok = true;
        closed.status.id = first.submission_id;
        closed.status.state = "closed";
        simulation.ApplySharingResult(closed);
        const auto decision = simulation.ShareDecisionFor(game);
        check(decision.kind == cm::ShareKind::kNewRecipe && decision.send_submission_id,
              "a closed, never-published share: the next one is a new recipe that names the old submission");
        while (top().id != "game-settings") simulation.action("circle");
        activate(simulation, "share-recipe");
        check(find_row(simulation, "share-send") && find_row(simulation, "share-send")->title == "Send" &&
                  simulation.view().subtitle.find("An update") == std::string::npos,
              "the Share sheet offers a new recipe, not an update");
        simulation.action("circle");
    }

    // The first share explains what is sent before sending.
    check(simulation.scenario("share-privacy"), "share-privacy scenario loads");
    check(top().title == "Before you share" && top().body.find("No Steam ID or account name") != std::string::npos,
          "the first share says what is sent and what isn't");
    check(simulation.state().game_settings.at(game).shared_recipe.submission_id.empty(), "nothing is sent before Send");

    // Someone else's recipe with changes that keep program and graphics: ask, Suggest changes first.
    check(simulation.scenario("share-ask"), "share-ask scenario loads");
    auto decision = simulation.ShareDecisionFor(game);
    check(decision.kind == cm::ShareKind::kAskPlayer && decision.preselect == cm::ShareChoice::kUpdate,
          "based on someone else's recipe, changed: ask, Suggest changes pre-selected");
    check(find_row(simulation, "share-choice-update")->selected && !find_row(simulation, "share-choice-new")->selected &&
              find_row(simulation, "share-title")->value == "120 Hz, pointer on left stick",
          "Suggest changes is chosen and keeps the recipe's title");
    check(find_row(simulation, "share-what")->lines.front() == "Your changes: Resolution 1920×1080",
          "the sheet lists the player's changes against the recipe");
    {  // The performance overlay is the player's own: not a change a share sends.
        simulation.action("circle");
        for (const char* section : {"section-compatibility", "section-advanced"})
            if (!has_row(simulation, "setting-performance_overlay")) activate(simulation, section);
        activate(simulation, "setting-performance_overlay");
        activate(simulation, "choice-1");  // On
        while (top().id != "game-settings") simulation.action("circle");
        playden::runtime::EffectiveSettings overlay;
        check(simulation.EffectiveSettingsFor(game, &overlay) &&
                  playden::runtime::ChosenValue(overlay.values.at("performance_overlay")) == "on",
              "the overlay is on");
        activate(simulation, "share-recipe");
        check(find_row(simulation, "share-what")->lines.front() == "Your changes: Resolution 1920×1080",
              "the overlay is not listed among the changes");
    }
    activate(simulation, "share-choice-new");
    check(find_row(simulation, "share-choice-new")->selected && find_row(simulation, "share-title")->value == "Optional",
          "a new recipe's title is optional");
    // A different graphics choice pre-selects a new recipe.
    simulation.action("circle");
    check(top().id == "game-settings", "back to Game settings");
    for (const char* section : {"section-compatibility", "section-advanced"})
        if (!has_row(simulation, "setting-graphics")) activate(simulation, section);
    activate(simulation, "setting-graphics");
    // Not Automatic: that is the game's own value (#1525), no change to share.
    for (const auto& row : simulation.view().rows)
        if (row.key.rfind("choice-", 0) == 0 && !row.selected && row.enabled && row.title != "Automatic") {
            activate(simulation, row.key);
            break;
        }
    decision = simulation.ShareDecisionFor(game);
    check(decision.kind == cm::ShareKind::kAskPlayer && decision.preselect == cm::ShareChoice::kNew,
          "another graphics choice pre-selects Share as a new recipe");
    {  // Graphics = Automatic names the game's value and goes back to it: no saved auto for the profile (#1525).
        check(simulation.state().game_settings.at(game).overrides.count("graphics") == 1, "the other graphics is saved");
        activate(simulation, "setting-graphics");
        const playden::homebrew::ViewRow* automatic = nullptr;
        for (const auto& row : simulation.view().rows)
            if (row.key.rfind("choice-", 0) == 0 && row.title == "Automatic") automatic = &row;
        check(automatic && automatic->subtitle.rfind("Uses ", 0) == 0 &&
                  automatic->subtitle.find(", the game's choice.") != std::string::npos,
              "Automatic says which graphics the game uses");
        const auto key = automatic ? automatic->key : std::string();
        activate(simulation, key);
        check(!simulation.state().game_settings.at(game).overrides.count("graphics"),
              "Automatic leaves no graphics override");
        playden::runtime::EffectiveSettings automatic_values;
        check(simulation.EffectiveSettingsFor(game, &automatic_values) && automatic_values.graphics != "auto" &&
                  automatic_values.values.at("graphics").source == playden::runtime::ValueSource::kRecipe,
              "Automatic plays with the game's graphics");
    }

    // This console's own recipe, its pull request in review: an update, no question.
    check(simulation.scenario("share-own"), "share-own scenario loads");
    decision = simulation.ShareDecisionFor(game);
    check(decision.kind == cm::ShareKind::kUpdateOwn && decision.send_based_on && decision.send_submission_id,
          "based on this console's recipe: an update");
    check(find_row(simulation, "share-send")->title == "Update the pull request" &&
              simulation.view().subtitle.find("still in review") != std::string::npos,
          "it says the update replaces what is in review");

    // Someone else's recipe without changes: nothing to share, a thumbs up instead.
    check(simulation.scenario("share-nothing"), "share-nothing scenario loads");
    check(simulation.ShareDecisionFor(game).kind == cm::ShareKind::kNoChangesOfferVote && top().title == "Nothing new to share" &&
              has_row(simulation, "share-vote") && find_row(simulation, "cancel")->title == "Not now",
          "nothing new: Vote for it instead or Not now");
    activate(simulation, "share-vote");
    check(top().id == "vote-recipe" && find_row(simulation, "vote-up")->selected, "votes not asked yet: the vote sheet explains first");

    // Votes off: the offer explains how to turn them on; Playden still asks how the game ran.
    check(simulation.scenario("votes-off"), "votes-off scenario loads");
    check(find_row(simulation, "share-vote")->subtitle.find("Recipe votes are off") != std::string::npos, "the offer says votes are off");
    activate(simulation, "share-vote");
    check(top().title == "Recipe votes are off", "voting off: no vote, how to turn it on");
    while (!simulation.state().navigation.modals.empty()) simulation.action("circle");
    simulation.NotifySessionEnded(game, 3600);
    check(top().id == "feedback", "with votes off Playden still asks how the game ran");
    // Don't ask again stops the question only: votes stay as they were.
    check(simulation.scenario("feedback-prompt"), "feedback-prompt scenario loads for Don't ask again");
    const auto votes_before = simulation.state().recipe_votes;
    activate(simulation, "feedback-never");
    check(!simulation.state().ask_after_games && !simulation.ExportPreferences().ask_after_games &&
              simulation.state().recipe_votes == votes_before,
          "Don't ask again turns asking off and leaves votes alone");
    simulation.NotifySessionEnded(game, 3600);
    check(simulation.state().navigation.modals.empty(), "then nothing asks after play");

    // After a game: how it ran (any game), with the recipe in use; Not now counts, twice at most.
    check(simulation.scenario("feedback-prompt"), "feedback-prompt scenario loads");
    check(top().id == "feedback" && top().title.find("How did") == 0 &&
              simulation.view().subtitle.find("120 Hz, pointer on left stick") != std::string::npos &&
              has_row(simulation, "feedback-good") && has_row(simulation, "feedback-problems") && has_row(simulation, "feedback-never"),
          "after play: how did it run, and the answer rates the recipe in use");
    check(!simulation.state().vote_memory.feedback.empty() && simulation.state().vote_memory.feedback.back().prompts == 1,
          "the prompt is noted");
    simulation.action("circle");
    check(simulation.state().navigation.modals.empty(), "Not now closes it");
    simulation.NotifySessionEnded(game, 900);
    check(top().id == "feedback", "a second session asks once more");
    simulation.action("circle");
    simulation.NotifySessionEnded(game, 900);
    check(simulation.state().navigation.modals.empty(), "then Playden stops asking about these settings");
    check(simulation.scenario("feedback-start"), "feedback-start scenario loads");
    check(top().id == "feedback" && top().title.find("Did ") == 0 && has_row(simulation, "feedback-started") &&
              has_row(simulation, "feedback-no-start"),
          "a short session asks whether the game started");
    activate(simulation, "feedback-no-start");
    check(!has_row(simulation, "feedback-reason-slow") && !has_row(simulation, "feedback-result-partial") &&
              find_row(simulation, "feedback-logs")->value == "Included" &&
              has_row(simulation, "feedback-change-settings"),
          "it didn't start: logs are required, Change settings is offered");
    activate(simulation, "feedback-change-settings");
    // It promises settings: the list opens over the summary, and Circle comes back to the summary.
    check(top().id == "game-settings-list" &&
              simulation.state().navigation.modals[simulation.state().navigation.modals.size() - 2].id == "game-settings",
          "Change settings opens the settings list over Game settings");
    // It ran well with the player's own changes: a report, and the offer to share them as a recipe.
    check(simulation.scenario("feedback-good"), "feedback-good scenario loads");
    check(has_row(simulation, "feedback-recipe") && find_row(simulation, "feedback-logs")->selected &&
              find_row(simulation, "feedback-logs")->value == "On" &&
              find_row(simulation, "feedback-logs")->subtitle.find("without account names") != std::string::npos,
          "changes beyond display settings offer a recipe; logs are on by default and optional");
    activate(simulation, "feedback-recipe");
    activate(simulation, "feedback-send");
    check(top().id == "share-recipe", "the Share sheet follows the report");
    // "Yes, it started" attaches logs by default too; the player can turn them off.
    check(simulation.scenario("feedback-start"), "feedback-start scenario loads for Yes, it started");
    activate(simulation, "feedback-started");
    check(find_row(simulation, "feedback-logs") && find_row(simulation, "feedback-logs")->selected &&
              find_row(simulation, "feedback-logs")->value == "On",
          "a Started report includes the logs by default");
    activate(simulation, "feedback-logs");
    check(!find_row(simulation, "feedback-logs")->selected && find_row(simulation, "feedback-logs")->value == "Off",
          "and the player can leave them out");
    simulation.action("circle");
    activate(simulation, "feedback-started");
    check(find_row(simulation, "feedback-logs")->value == "Off", "going back to the question keeps the logs left out");

    // A game the list has as Fix shipped asks "Did the fix work?" after play, once per game and Playden version, even
    // with asking off; never for a fix in a newer release than this one (the fixture runs 0.12.1).
    {
        const auto retest_game = playden::GameId::Steam(900003), newer_fix = playden::GameId::Steam(900006);
        check(simulation.scenario("feedback-retest"), "feedback-retest scenario loads");
        check(top().id == "feedback" && top().title == "Did the fix work?" &&
                  simulation.state().vote_memory.WasRetestAsked("steam-900002", "0.12.1"),
              "the retest prompt shows and is remembered at once");
        activate(simulation, "feedback-retest-broken");
        check(find_row(simulation, "feedback-result-broken") && find_row(simulation, "feedback-result-broken")->checked &&
                  find_row(simulation, "feedback-logs")->value == "Included" && has_row(simulation, "feedback-reason-crash"),
              "Still broken: a problem report as Broken, with the logs");
        simulation.action("circle");
        check(top().id == "feedback" && has_row(simulation, "feedback-retest-works") &&
                  simulation.state().navigation.focus_key == "feedback-retest-broken",
              "Circle goes back to the question, on Still broken");
        activate(simulation, "feedback-retest-works");
        check(find_row(simulation, "feedback-logs")->value == "On" && has_row(simulation, "feedback-send"),
              "It works now: a works report, logs on");
        while (!simulation.state().navigation.modals.empty()) simulation.action("circle");
        simulation.NotifySessionEnded(game, 900);
        check(top().id == "feedback" && top().title.find("How did") == 0, "the fix is asked about once; then the usual question");
        while (!simulation.state().navigation.modals.empty()) simulation.action("circle");
        // Asking off: the retest still asks, once. A scenario starts with an empty feedback memory.
        check(simulation.scenario("feedback-prompt"), "feedback-prompt scenario loads");
        activate(simulation, "feedback-never");
        check(!simulation.state().ask_after_games, "asking after games is off");
        check(!simulation.state().vote_memory.WasRetestAsked("steam-900003", "0.12.1"), "the fix hasn't been asked about here");
        simulation.NotifySessionEnded(retest_game, 30);
        check(top().id == "feedback" && top().title == "Did the fix work?", "with asking off, the fix still asks");
        simulation.action("circle");
        check(simulation.state().navigation.modals.empty(), "Not now closes it");
        simulation.NotifySessionEnded(retest_game, 900);
        check(simulation.state().navigation.modals.empty(), "Not now is remembered: no second retest prompt");
        simulation.NotifySessionEnded(newer_fix, 900);
        check(simulation.state().navigation.modals.empty(), "a fix in a newer release doesn't ask");
    }

    check(simulation.scenario("feedback-problems"), "feedback-problems scenario loads");
    {
        // Result first, as two ticked choices, then what went wrong, then the report.
        const auto& keys = top().action_keys;
        const auto at = [&](const char* key) { return std::find(keys.begin(), keys.end(), key) - keys.begin(); };
        check(at("heading-result") < at("feedback-result-partial") && at("feedback-result-partial") < at("feedback-result-broken") &&
                  at("feedback-result-broken") < at("heading-reason") && at("heading-reason") < at("feedback-reason-crash") &&
                  at("feedback-reason-other") < at("heading-report"),
              "problems: Result, then What went wrong, then Report");
    }
    check(find_row(simulation, "feedback-reason-slow")->selected && find_row(simulation, "feedback-result-partial")->checked &&
              !find_row(simulation, "feedback-result-broken")->checked &&
              find_row(simulation, "feedback-send")->enabled,
          "problems: the reason chosen, Partial by default, Send ready");
    activate(simulation, "feedback-result-broken");
    check(find_row(simulation, "feedback-result-broken")->checked && !find_row(simulation, "feedback-result-partial")->checked,
          "choosing Broken ticks it instead of Partial");
    activate(simulation, "feedback-send");
    check(top().title == "Test report sent" && !top().link.empty(), "the report is sent, its issue as a QR code");
    const auto* down = simulation.state().vote_memory.Find(playden::runtime::CommunityRecipeIdFor(playden::GameRef::Steam(900002), "120hz-left-stick-pointer"), rev('1'));
    check(down && down->vote == "down" && down->reason == "slow", "the recipe's thumbs down goes with it");
    // Other: chosen at once, then the keyboard asks what it was; the text shows under it, cancelling keeps Other.
    check(simulation.scenario("feedback-problems"), "feedback-problems scenario loads for Other");
    activate(simulation, "feedback-reason-other");
    check(simulation.state().editor.active, "Other opens the keyboard");
    simulation.SubmitEditorText("Music stutters");
    check(!simulation.state().editor.active && find_row(simulation, "feedback-reason-other")->selected &&
              !find_row(simulation, "feedback-reason-slow")->selected &&
              find_row(simulation, "feedback-reason-other")->subtitle == "Music stutters",
          "Other is chosen and shows what was typed");
    activate(simulation, "feedback-reason-other");
    check(simulation.state().editor.active && simulation.state().editor.value == "Music stutters", "choosing Other again edits it");
    simulation.action("circle");
    check(!simulation.state().editor.active && find_row(simulation, "feedback-reason-other")->selected &&
              find_row(simulation, "feedback-reason-other")->subtitle == "Music stutters",
          "cancelling the keyboard keeps Other and its text");
    // A trusted account is never told so: no Verified pitch, and the row says whether shares credit the account.
    check(simulation.scenario("account-linked"), "account-linked scenario loads");
    {
        const auto* account = find_row(simulation, "settings-account-link");
        check(account && account->value == "Rina" && account->subtitle.find("Verified") == std::string::npos &&
                  account->subtitle.find("Share as") != std::string::npos,
              "a linked trusted account: no Verified, and Share as decides the credit");
        activate(simulation, "settings-share-as");
        check(find_row(simulation, "share-as-account") &&
                  find_row(simulation, "share-as-account")->subtitle.find("Verified") == std::string::npos,
              "the Share as picker doesn't mention Verified");
        // An account made by email has no name until it gets one: the picker says what shares show meanwhile.
        playden::homebrew::SharingResult nameless;
        nameless.kind = playden::homebrew::SharingRequestKind::AccountCheck;
        nameless.account.state = "linked";
        simulation.ApplySharingResult(nameless);
        const auto* option = find_row(simulation, "share-as-account");
        check(option && option->subtitle.find("Shown as .") == std::string::npos &&
                  option->subtitle.find("no name yet") != std::string::npos &&
                  option->subtitle.find("from the community") != std::string::npos,
              "a linked account without a name: no empty name, it says shares credit nobody until it has one");
    }
    check(simulation.scenario("feedback-privacy"), "feedback-privacy scenario loads");
    check(top().title == "Before you send", "the first report says what it sends");
    // A send that got no answer: the sheet stays with the reason, and Send retries the same share or report.
    check(simulation.scenario("share-error"), "share-error scenario loads");
    check(top().id == "share-recipe" && find_row(simulation, "share-send")->title == "Try again" &&
              find_row(simulation, "share-send")->tone == "problem" &&
              find_row(simulation, "share-send")->subtitle.find("couldn't reach") != std::string::npos,
          "a failed share says why and offers Try again");
    check(simulation.scenario("feedback-error"), "feedback-error scenario loads");
    check(top().id == "feedback" && find_row(simulation, "feedback-send")->title == "Try again" &&
              find_row(simulation, "feedback-send")->subtitle.find("couldn't reach") != std::string::npos &&
              find_row(simulation, "feedback-send")->subtitle.find("second report") != std::string::npos &&
              find_row(simulation, "feedback-send")->subtitle.find("vote") == std::string::npos,
          "a failed report says why in a report's words and offers Try again");
    // On the summary, Share recipe follows Change settings… and the preset rows, before the divider above Reset.
    check(simulation.scenario("share-new"), "share-new scenario loads for Game settings");
    simulation.action("circle");
    {
        const auto& keys = top().action_keys;
        const auto share = std::find(keys.begin(), keys.end(), "share-recipe");
        const auto change = std::find(keys.begin(), keys.end(), "change-settings");
        check(top().id == "game-settings" && share != keys.end() && change < share && share + 2 < keys.end() &&
                  *(share + 1) == "divider" && *(share + 2) == "reset-settings" &&
                  !simulation.state().navigation.focus_key.empty(),
              "Share recipe is on the summary, above the divider before Reset all to preset");
        check(std::count(keys.begin(), keys.end(), "share-recipe") == 1, "and listed once");
    }
    // What is sent lists only what the recipe carries: a row the game's title can't use yet (it waits for its runtime
    // kit update) is left out of the recipe, so it isn't listed either.
    {
        simulation.SetKitCapabilities(playden::runtime::KitCapabilitiesFromManifest({"launcher-mode"}, true));
        check(top().id == "game-settings", "Game settings is open under the Share sheet");
        activate(simulation, "setting-start_through_launcher");
        activate(simulation, "choice-1");
        if (top().id == "confirmation") activate(simulation, "launcher-help-on");
        check(simulation.state().game_settings.at(game).overrides.at("start_through_launcher") == "on", "Start through a launcher is on");
        const auto what_is_sent = [&] {
            while (top().id != "game-settings") simulation.action("circle");
            activate(simulation, "share-recipe");
            const auto* row = find_row(simulation, "share-what");
            return row ? row->subtitle : std::string("(no row)");
        };
        check(what_is_sent().find("Start through a launcher") != std::string::npos, "with launcher mode, What is sent lists it");
        playden::runtime::KitCapabilities waiting;
        waiting.launcher_mode_needs_update = true;
        simulation.SetKitCapabilities(waiting);
        const auto sent = what_is_sent();
        check(top().id == "share-recipe" && sent.find("Start through a launcher") == std::string::npos,
              (std::string("waiting for the runtime kit update, What is sent leaves it out: ") + sent).c_str());
        while (!simulation.state().navigation.modals.empty()) simulation.action("circle");
    }
    // The prompt can come up away from the game's page: Change settings still opens that game's settings.
    check(simulation.scenario("share-new"), "share-new scenario loads to leave the game's page");
    while (!simulation.state().navigation.modals.empty()) simulation.action("circle");
    simulation.action("circle");
    check(simulation.state().navigation.route != playden::homebrew::Route::Details, "away from the game's page");
    simulation.NotifySessionEnded(game, 600);
    check(top().id == "feedback", "the prompt comes up there");
    activate(simulation, "feedback-problems");
    check(simulation.state().navigation.focus_key.rfind("heading-", 0) != 0 && simulation.state().navigation.focus_key != "divider",
          "after It had problems the focus is on a row it can take, not a heading");
    check(simulation.state().navigation.focus_key == "feedback-result-partial", "and that row is Partial, the first choice");
    // Circle on the second step goes back to the question, on the answer chosen; Circle there closes the sheet.
    check(simulation.view().legends.size() == 2 && simulation.view().legends[1] == "Circle Back", "the second step's footer says Back");
    simulation.action("circle");
    check(top().id == "feedback" && simulation.state().navigation.focus_key == "feedback-problems" && has_row(simulation, "feedback-good"),
          "Circle after It had problems goes back to the question");
    activate(simulation, "feedback-good");
    simulation.action("circle");
    check(top().id == "feedback" && simulation.state().navigation.focus_key == "feedback-good", "and after It ran well too");
    activate(simulation, "feedback-problems");
    activate(simulation, "feedback-change-settings");
    {
        const auto& modals = simulation.state().navigation.modals;
        check(top().id == "game-settings-list" && modals.size() >= 2 && modals[modals.size() - 2].id == "game-settings" &&
                  simulation.state().navigation.selected_game_id == game,
              "Change settings opens the game's settings list, over its summary, from anywhere");
    }
    // Share feedback… in the game's actions opens the same sheet any time.
    check(simulation.scenario("share-new"), "share-new scenario loads for the game actions");
    while (!simulation.state().navigation.modals.empty()) simulation.action("circle");
    activate(simulation, "details-more");
    check(has_row(simulation, "share-feedback"), "Game actions offer Share feedback…");
    activate(simulation, "share-feedback");
    check(top().id == "feedback" && !has_row(simulation, "feedback-never"), "Share feedback… asks how it ran, without Don't ask again");

    // A thumbs down with a reason; votes are on.
    check(simulation.scenario("vote-reason"), "vote-reason scenario loads");
    check(top().id == "vote-recipe" && has_row(simulation, "vote-reason-no-start") &&
              find_row(simulation, "vote-reason-slow")->selected && !has_row(simulation, "vote-never"),
          "Your vote: a thumbs down, the reasons, Slow chosen; votes on asks nothing more");
    activate(simulation, "vote-send");
    const auto* cast = simulation.state().vote_memory.Find(playden::runtime::CommunityRecipeIdFor(playden::GameRef::Steam(900002), "120hz-left-stick-pointer"), rev('1'));
    check(cast && cast->vote == "down" && cast->reason == "slow", "the vote and its reason are remembered");
    check(simulation.snapshot().find("sharing-id") == std::string::npos, "the snapshot holds no sharing ID");
}


// My presets in Choose settings: their section between the community recipes and the built-in presets (only when
// there is one), each row's name, summary and other games, choosing one, and the Triangle menu (Rename…, Update from
// this game, Delete… with its question).
const std::string kMine1 = "mypreset-my-0000000000000001";
const std::string kMine2 = "mypreset-my-0000000000000002";
const std::string kMine3 = "mypreset-my-0000000000000003";

const playden::homebrew::ModalEntry& top_modal(const playden::homebrew::Simulation& simulation) {
    check(!simulation.state().navigation.modals.empty(), "a sheet or dialog is open");
    return simulation.state().navigation.modals.back();
}

bool has_legend(const playden::homebrew::Simulation& simulation, const std::string& legend) {
    const auto& legends = simulation.view().legends;
    return std::find(legends.begin(), legends.end(), legend) != legends.end();
}

std::string validation(const playden::homebrew::Simulation& simulation) {
    for (const auto& notice : simulation.state().notices)
        if (notice.id == "setting-validation") return notice.detail;
    return {};
}

void my_presets_chooser(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    namespace rt = playden::runtime;
    playden::homebrew::Simulation simulation(fixtures, profile);
    load_settings_data(simulation, fixtures);
    check(simulation.scenario("recipes-three"), "recipes-three scenario loads");
    const auto& none = top_modal(simulation).action_keys;
    check(std::find(none.begin(), none.end(), "chooser-heading-mine") == none.end(),
          "my presets: no section in Choose settings without one");

    check(simulation.scenario("my-presets"), "my-presets scenario loads");
    check(simulation.MyPresets().size() == 3, "my presets: three made");
    const auto keys = top_modal(simulation).action_keys;
    const auto at = [&keys](const std::string& key) { return std::find(keys.begin(), keys.end(), key) - keys.begin(); };
    check(top_modal(simulation).id == "preset-picker" && at("recipes-search") + 1 == at("chooser-heading-mine") &&
              at("chooser-heading-mine") + 1 == at(kMine1) && at(kMine1) + 1 == at(kMine2) && at(kMine2) + 1 == at(kMine3) &&
              at(kMine3) + 1 == at("chooser-heading-presets") && at("preset-playden-default") == 0 &&
              at("chooser-heading-community") < at("recipes-search"),
          "my presets: Playden default, community recipes and search, my presets, then the built-in presets");
    check(find_row(simulation, "chooser-heading-mine") && find_row(simulation, "chooser-heading-mine")->title == "My presets \u00b7 made by you",
          "my presets: the section's heading");
    const auto* row = find_row(simulation, kMine1);
    check(row && row->title == "Point and click" &&
              row->subtitle == rt::MyPresetSummary(simulation.MyPresets().front().preset.settings) && !row->subtitle.empty() &&
              row->value == "2 games" && row->selected && row->badge == "Current \u00b7 changed",
          "my presets: the game's preset is current, with what it sets and the two other games using it");
    check(simulation.state().navigation.focus_key == kMine1, "my presets: Choose settings opens on the game's preset");
    row = find_row(simulation, kMine2);
    check(row && row->title == "Keyboard only" && row->value.empty() && !row->selected && row->badge.empty(),
          "my presets: an unused preset says no games");
    // Focused: the comparison beside the sheet, and Triangle for its menu.
    check(simulation.action("focus:" + kMine3), "focus a preset of mine");
    check(simulation.view().comparison && simulation.view().comparison->title == "Couch at 60 Hz" &&
              !simulation.view().comparison->rows.empty(),
          "my presets: the comparison shows what the preset changes");
    check(has_legend(simulation, "Triangle Manage"), "my presets: the footer offers Triangle on a preset of mine");
    check(simulation.action("focus:preset-mouse-driven") && !has_legend(simulation, "Triangle Manage"),
          "my presets: no Triangle on a built-in preset");
    check(simulation.action("triangle") && top_modal(simulation).id == "preset-picker", "Triangle on a built-in preset does nothing");

    // Triangle menu on another preset: no Update from this game.
    check(simulation.action("focus:" + kMine2) && simulation.action("triangle"), "Triangle on another preset");
    check(top_modal(simulation).id == "mypreset-menu" && top_modal(simulation).title == "Keyboard only" &&
              (top_modal(simulation).action_keys == std::vector<std::string>{"my-preset-rename", "my-preset-delete", "cancel"}),
          "my presets: a preset the game doesn't use offers Rename and Delete");
    check(simulation.action("circle") && top_modal(simulation).id == "preset-picker" &&
              simulation.state().navigation.focus_key == kMine2, "Circle goes back to the row");

    // On the game's preset: Update from this game, with the game's own change.
    check(simulation.action("focus:" + kMine1) && simulation.action("triangle"), "Triangle on the game's preset");
    check((top_modal(simulation).action_keys ==
           std::vector<std::string>{"my-preset-rename", "my-preset-update", "my-preset-delete", "cancel"}) &&
              find_row(simulation, "my-preset-update")->enabled && find_row(simulation, "my-preset-delete")->dangerous,
          "my presets: the game's preset can take its changes");

    // Rename…: the keyboard with the name; names that can't be used keep it open with the reason.
    check(simulation.action("focus:my-preset-rename") && simulation.action("cross"), "Rename…");
    check(simulation.state().editor.active && simulation.state().editor.purpose == "Preset name" &&
              simulation.state().editor.value == "Point and click",
          "my presets: Rename opens the keyboard with the name");
    simulation.SubmitEditorText("keyboard ONLY");
    check(simulation.state().editor.active && validation(simulation) == "You already have a preset with this name.",
          "my presets: a name another preset has is refused");
    simulation.SubmitEditorText(std::string(41, 'a'));
    check(simulation.state().editor.active && validation(simulation) == "Up to 40 characters.", "my presets: a long name is refused");
    simulation.SubmitEditorText("Point\u200band click");
    check(simulation.state().editor.active && validation(simulation) == "Letters, numbers and punctuation on one line.",
          "my presets: a name with an invisible character is refused");
    simulation.SubmitEditorText("   ");
    check(simulation.state().editor.active && validation(simulation) == "Type a name for the preset.", "my presets: an empty name is refused");
    simulation.SubmitEditorText("Adventures");
    check(!simulation.state().editor.active && validation(simulation).empty() && top_modal(simulation).id == "preset-picker" &&
              simulation.state().navigation.focus_key == kMine1 && find_row(simulation, kMine1)->title == "Adventures",
          "my presets: renamed, back on its row");

    // Update from this game: the game's change goes into the preset and off the game; the other games get a revision.
    const auto game = SteamId(900009);
    const auto other_revision = simulation.state().game_settings.at(SteamId(900010)).revision;
    check(simulation.action("triangle") && simulation.action("focus:my-preset-update") && simulation.action("cross"), "Update from this game");
    check(top_modal(simulation).id == "confirmation" && top_modal(simulation).title == "Updated “Adventures”",
          "my presets: the update says so");
    check(simulation.MyPresets().front().preset.settings.at("performance_overlay") == "on" &&
              simulation.state().game_settings.at(game).overrides.empty() &&
              simulation.state().game_settings.at(game).preset_id == simulation.MyPresets().front().preset.id &&
              simulation.state().game_settings.at(SteamId(900010)).revision == other_revision + 1,
          "my presets: the update moved the game's change into the preset");
    check(simulation.action("cross") && top_modal(simulation).id == "preset-picker", "OK goes back to Choose settings");
    check(simulation.action("focus:" + kMine1) && simulation.action("triangle") && !find_row(simulation, "my-preset-update")->enabled &&
              find_row(simulation, "my-preset-update")->subtitle == "No changes to add",
          "my presets: with no changes of its own, Update from this game says why it can't");

    // Delete…: asks first; Cancel keeps it.
    check(simulation.action("focus:my-preset-delete") && simulation.action("cross"), "Delete…");
    check(top_modal(simulation).id == "confirmation" && top_modal(simulation).title == "Delete “Adventures”?" &&
              top_modal(simulation).body == "Games using it go back to Playden default and keep their own changes." &&
              simulation.state().navigation.focus_key == "cancel",
          "my presets: Delete asks first, on Cancel");
    check(simulation.action("cross") && simulation.MyPresets().size() == 3 && top_modal(simulation).id == "mypreset-menu",
          "my presets: Cancel keeps the preset");
    auto with_change = simulation.state().game_settings.at(SteamId(900011));
    check(simulation.action("focus:my-preset-delete") && simulation.action("cross") && simulation.action("focus:my-preset-delete-confirm") &&
              simulation.action("cross"),
          "Delete confirmed");
    check(simulation.MyPresets().size() == 2 && top_modal(simulation).id == "preset-picker" && !find_row(simulation, kMine1) &&
              simulation.state().game_settings.at(game).preset_id.empty() &&
              simulation.state().game_settings.at(SteamId(900011)).preset_id.empty() &&
              simulation.state().game_settings.at(SteamId(900011)).overrides == with_change.overrides &&
              simulation.state().navigation.focus_key == "preset-playden-default" && find_row(simulation, "preset-playden-default")->selected,
          "my presets: deleted; its games are on Playden default, which is focused");

    // Choosing one of mine: like a built-in preset, it clears the game's changes and closes.
    check(simulation.scenario("my-presets"), "my-presets scenario loads again");
    check(simulation.action("focus:" + kMine3) && simulation.action("cross"), "choose a preset of mine");
    check(top_modal(simulation).id == "game-settings" &&
              simulation.state().game_settings.at(game).preset_id == "my-0000000000000003" &&
              simulation.state().game_settings.at(game).overrides.empty() &&
              find_row(simulation, "preset-picker")->value == "Couch at 60 Hz",
          "my presets: chosen like a built-in preset");
    check(simulation.action("focus:preset-picker") && simulation.action("cross") &&
              simulation.state().navigation.focus_key == kMine3 && find_row(simulation, kMine3)->badge == "Current",
          "my presets: the chosen preset is current");

    // The Install sheet's chooser lists them too, and keeps the choice for the install; no Update in its menu.
    check(simulation.scenario("recipes-one") && simulation.action("focus:install-settings") && simulation.action("cross"),
          "the Install sheet's chooser");
    check(top_modal(simulation).id == "preset-picker" && find_row(simulation, kMine1) && !find_row(simulation, kMine1)->selected &&
              find_row(simulation, kMine1)->badge.empty(),
          "my presets: the Install sheet's chooser lists them");
    check(simulation.action("focus:" + kMine1) && simulation.action("triangle") &&
              (top_modal(simulation).action_keys == std::vector<std::string>{"my-preset-rename", "my-preset-delete", "cancel"}) &&
              simulation.action("circle"),
          "my presets: no Update from this game for an install");
    check(simulation.action("cross") && top_modal(simulation).id == "install", "choose one for the install");
    check(simulation.action("focus:install-settings") && simulation.action("cross") && find_row(simulation, kMine1)->selected &&
              find_row(simulation, kMine1)->badge == "Selected",
          "my presets: the install keeps the chosen preset");

    // Deleting the pending install choice must also forget its id before Install saves it.
    const auto install_game = simulation.state().navigation.selected_game_id;
    check(simulation.action("triangle") && simulation.action("focus:my-preset-delete") && simulation.action("cross") &&
              simulation.action("focus:my-preset-delete-confirm") && simulation.action("cross"), "delete the install choice");
    check(simulation.state().navigation.focus_key == "preset-playden-default" &&
              find_row(simulation, "preset-playden-default")->selected, "deleted install choice selects default");
    check(simulation.action("circle") && simulation.action("focus:install-confirm") && simulation.action("cross"),
          "install after deleting its selected preset");
    check(simulation.state().navigation.route == playden::homebrew::Route::Downloads, "installation was queued");
    const auto installed_settings = simulation.state().game_settings.find(install_game);
    check(installed_settings == simulation.state().game_settings.end() || installed_settings->second.preset_id.empty(),
          "install does not write the deleted preset id back into game settings");
}

// Game settings: Save as my preset… and Update “<name>”, what they say after, and why they can't.
void my_presets_game_settings(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    playden::homebrew::Simulation simulation(fixtures, profile);
    load_settings_data(simulation, fixtures);
    // Update “<name>” on a game with a change of its own on one of the player's presets.
    check(simulation.scenario("my-presets") && simulation.action("circle"), "back to Game settings");
    const auto keys = top_modal(simulation).action_keys;
    check(top_modal(simulation).id == "game-settings" && keys.size() > 2 && keys[0] == "preset-picker" &&
              std::find(keys.begin(), keys.end(), "update-my-preset") != keys.end() &&
              std::find(keys.begin(), keys.end(), "save-my-preset") == keys.end(),
          "my presets: Game settings offers Update, not Save, on a preset of mine with own changes");
    const auto* row = find_row(simulation, "update-my-preset");
    check(row && row->title == "Update “Point and click”" && row->subtitle == "Every game using it changes too.",
          "my presets: the Update row names the preset");
    check(simulation.action("focus:update-my-preset") && simulation.action("cross"), "Update");
    check(top_modal(simulation).title == "Updated “Point and click”" && simulation.action("cross") &&
              !find_row(simulation, "update-my-preset") && !find_row(simulation, "save-my-preset"),
          "my presets: updated; the game has no changes left, so neither row");
    {
        // The row that opened the result is gone: focus lands on a row that exists, the sheet's focused one.
        const auto& sheet = top_modal(simulation);
        const auto& focus = simulation.state().navigation.focus_key;
        check(sheet.id == "game-settings" && std::find(sheet.action_keys.begin(), sheet.action_keys.end(), focus) != sheet.action_keys.end() &&
                  focus == sheet.action_keys[static_cast<std::size_t>(sheet.focused_action)],
              "my presets: after Update, focus is on a row of Game settings");
    }

    // Save as my preset…: the keyboard with the game's name; the game then uses the preset.
    check(simulation.scenario("my-presets-save"), "my-presets-save scenario loads");
    const auto game = SteamId(900012);
    row = find_row(simulation, "save-my-preset");
    check(row && row->title == "Save as my preset…" && simulation.state().navigation.focus_key == "save-my-preset" &&
              !find_row(simulation, "update-my-preset"),
          "my presets: Game settings offers Save on Playden default");
    check(simulation.action("cross") && simulation.state().editor.active && simulation.state().editor.purpose == "Preset name",
          "Save opens the keyboard");
    std::string title;
    for (const auto& known : simulation.state().games)
        if (known.id == game) title = known.title;
    check(simulation.state().editor.value == title, "my presets: the keyboard is prefilled with the game's name");
    simulation.SubmitEditorText("Point and click");
    check(simulation.state().editor.active && validation(simulation) == "You already have a preset with this name.",
          "my presets: Save refuses a name in use");
    simulation.SubmitEditorText("Overlay and 720p");
    check(!simulation.state().editor.active && top_modal(simulation).id == "confirmation" &&
              top_modal(simulation).title == "Saved “Overlay and 720p”" && top_modal(simulation).body.rfind("This game uses it now.", 0) == 0,
          "my presets: saved, and the game uses it");
    check(simulation.MyPresets().size() == 4 && simulation.state().game_settings.at(game).preset_id == simulation.MyPresets().back().preset.id &&
              simulation.state().game_settings.at(game).overrides.empty(),
          "my presets: the game moved onto the new preset");
    check(simulation.action("cross") && top_modal(simulation).id == "game-settings" && !find_row(simulation, "save-my-preset") &&
              find_row(simulation, "preset-picker")->value == "Overlay and 720p",
          "my presets: Game settings shows the new preset");

    // A game on a community recipe keeps it.
    check(simulation.scenario("recipes-settings"), "recipes-settings scenario loads");
    check(simulation.action("focus:save-my-preset") && simulation.action("cross"), "Save on a community recipe");
    simulation.SubmitEditorText("From a recipe");
    check(top_modal(simulation).title == "Saved “From a recipe”" &&
              top_modal(simulation).body.rfind("This game keeps its community recipe.", 0) == 0 &&
              !simulation.state().game_settings.at(SteamId(900002)).community_recipe.id.empty(),
          "my presets: a game on a community recipe keeps it");

    // Nothing to keep: said before the keyboard.
    check(simulation.scenario("recipes-none") && simulation.action("circle"), "a game on Playden default without changes");
    check(simulation.action("focus:save-my-preset") && simulation.action("cross"), "Save with nothing to keep");
    check(!simulation.state().editor.active && top_modal(simulation).title == "Nothing to save" &&
              top_modal(simulation).body == "This game uses only its own settings: change something first.",
          "my presets: nothing to keep says so, without the keyboard");

    // 50 presets: said before the keyboard.
    check(simulation.scenario("my-presets-full") && simulation.MyPresets().size() == 50, "my-presets-full scenario loads");
    check(simulation.action("cross"), "Save with 50 presets");
    check(!simulation.state().editor.active && top_modal(simulation).title == "The preset was not saved" &&
              top_modal(simulation).body == "You have 50 presets. Delete one to save another." && simulation.MyPresets().size() == 50,
          "my presets: the 50th is the last");
}

namespace {

constexpr std::uint64_t kMara = 76561198000000001ULL;   // Amber Valley (Online), in a lobby
constexpr std::uint64_t kLena = 76561198000000004ULL;   // Paper Satellites (Offline emulation), in a lobby
constexpr std::uint64_t kPia = 76561198000000005ULL;    // Łódź Nights (not installed), in a lobby
constexpr std::uint64_t kJun = 76561198000000006ULL;    // a game not in the library
constexpr std::uint64_t kKofi = 76561198000000008ULL;   // away

}  // namespace

// Without online-steam there is no Friends tab, scenario, page row or button.
void friends_hidden_without_online_steam(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    using playden::homebrew::Route;
    playden::runtime::SetOnlineSteamEnabled(false);
    playden::homebrew::Simulation simulation(fixtures, profile);
    simulation.scenario("default");
    check(playden::homebrew::TabRoutes().size() == 5, "FR without online-steam the tab bar has five tabs");
    check(!simulation.scenario("friends"), "FR the friends scenario needs online-steam");
    check(!simulation.action("route:friends"), "FR there is no Friends route without online-steam");
    for (int step = 0; step < 5; ++step) {
        simulation.action("r1");
        check(simulation.state().navigation.route != Route::Friends, "FR R1 never reaches Friends");
    }
    check(simulation.state().navigation.route == Route::Home, "FR five R1 presses go round to Home");
    simulation.action("details:900009");
    check(!has_row(simulation, "details-invite") && !has_row(simulation, "friends-playing"),
          "FR a game page has no Invite friends or Friends playing");
}

// Online play has its own section, open, right after Game. Without online-steam, Steam features stays under
// Compatibility › Steam.
void online_section_in_game_settings(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    namespace rt = playden::runtime;
    rt::GameSettingsRecord record;
    record.overrides = {{"steam_features", "emulate"}, {"resolution", "2560x1440"}, {"windows_version", "win7"}};
    const auto settings_file = profile.string() + ".online.settings";
    std::string reason;
    check(rt::SaveGameSettingsFile(settings_file, {{SteamId(900001), record}}, &reason), "OS seed the settings");
    const auto open = [&](playden::homebrew::Simulation& simulation) {
        load_settings_data(simulation, fixtures);
        simulation.SetGameSettingsFile(settings_file);
        simulation.action("details:900001");
        activate(simulation, "details-more");
        activate(simulation, "game-settings");
    };
    const auto summary = [](playden::homebrew::Simulation& simulation) {
        std::vector<std::string> lines;
        for (const auto& key : simulation.state().navigation.modals.back().action_keys)
            if (key.rfind("summary-", 0) == 0) lines.push_back(key);
        return lines;
    };
    {
        rt::SetOnlineSteamEnabled(true);
        playden::homebrew::Simulation simulation(fixtures, profile);
        open(simulation);
        check(summary(simulation) == std::vector<std::string>{"summary-steam_features", "summary-resolution",
                                                              "summary-windows_version"},
              "OS the summary lists Steam features after Game, as the list does");
        activate(simulation, "change-settings");
        const auto& keys = simulation.state().navigation.modals.back().action_keys;
        const auto at = [&](const char* key) { return std::find(keys.begin(), keys.end(), key) - keys.begin(); };
        check(at("setting-extra_arguments") + 1 == at("heading-store") &&
                  at("heading-store") + 1 == at("setting-steam_features") &&
                  at("setting-steam_features") + 1 == at("setting-steam_sign_in") &&
                  at("setting-steam_sign_in") + 1 == at("heading-display"),
              "OS Store sits between Game and Display, open");
        check(find_row(simulation, "heading-store") && find_row(simulation, "heading-store")->title == "Store",
              "OS the Store heading is named");
        check(find_row(simulation, "section-compatibility")->subtitle == "1 changed: Windows version",
              "OS collapsed Compatibility no longer counts Steam features");
        activate(simulation, "section-compatibility");
        const auto& expanded = simulation.state().navigation.modals.back().action_keys;
        const auto steam = std::find(expanded.begin(), expanded.end(), "heading-steam");
        check(steam != expanded.end() && *(steam + 1) == "setting-steam_library_path" &&
                  *(steam + 2) == "setting-steam_network" &&
                  std::count(expanded.begin(), expanded.end(), "setting-steam_features") == 1,
              "OS Compatibility › Steam keeps Steam library folder, Steam network and Steam Input");
    }
    {
        rt::SetOnlineSteamEnabled(false);
        playden::homebrew::Simulation simulation(fixtures, profile);
        open(simulation);
        check(summary(simulation) == std::vector<std::string>{"summary-resolution", "summary-steam_features",
                                                              "summary-windows_version"},
              "OS without online-steam the summary lists Steam features under Compatibility");
        activate(simulation, "change-settings");
        check(!find_row(simulation, "heading-store"), "OS without online-steam a Steam game has no Store section");
        check(find_row(simulation, "section-compatibility")->subtitle == "2 changed: Steam features, Windows version",
              "OS without online-steam collapsed Compatibility counts Steam features");
        activate(simulation, "section-compatibility");
        const auto& keys = simulation.state().navigation.modals.back().action_keys;
        const auto steam = std::find(keys.begin(), keys.end(), "heading-steam");
        check(steam != keys.end() && *(steam + 1) == "setting-steam_features",
              "OS without online-steam Steam features leads Compatibility › Steam");
    }
    std::filesystem::remove(settings_file);
}

void friends_tab_join_and_invite(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    using playden::homebrew::Route;
    playden::runtime::SetOnlineSteamEnabled(true);
    playden::homebrew::Simulation simulation(fixtures, profile);
    check(simulation.scenario("friends"), "FR the friends scenario loads");
    check(playden::homebrew::TabRoutes().size() == 6 && playden::homebrew::TabIndex(Route::Friends) == 4 &&
              playden::homebrew::TabIndex(Route::Settings) == 5,
          "FR Friends is a tab between Saves and Settings");
    check(simulation.state().navigation.route == Route::Friends, "FR the Friends tab is open");
    check(has_row(simulation, "friends-filter-0") && has_row(simulation, "friends-filter-1") && has_row(simulation, "friends-filter-2"),
          "FR the rail has Online, In my games and All");
    check(has_row(simulation, "friend-" + std::to_string(kMara)) && has_row(simulation, "friend-" + std::to_string(kKofi)) &&
              !has_row(simulation, "friend-76561198000000009"),
          "FR Online lists the online and away friends, not the offline ones");
    check(simulation.state().navigation.focus_key.rfind("friend-", 0) == 0, "FR the tab opens on a friend");
    const auto status = [&](std::uint64_t id) {
        for (const auto& row : simulation.view().rows)
            if (row.key == "friend-" + std::to_string(id)) return row.subtitle;
        return std::string();
    };
    check(status(kMara) == "Playing Amber Valley \u00b7 in a lobby", "FR a friend in a lobby says the game and the lobby");
    check(status(kJun) == "Playing Harbor Kings", "FR a game outside the library is named by the friend's status");
    check(status(kKofi) == "Away", "FR an away friend says Away");

    // Triangle: Appear invisible and back; the subtitle says which, and the choice is a saved preference.
    const auto legend = [&](const std::string& text) {
        const auto& legends = simulation.view().legends;
        return std::find(legends.begin(), legends.end(), text) != legends.end();
    };
    const auto subtitle = simulation.view().subtitle;
    check(!simulation.state().steam_invisible && subtitle.rfind("You appear online \u00b7 ", 0) == 0 &&
              subtitle.find(" online \u00b7 ") != std::string::npos && subtitle.find(" friends") != std::string::npos,
          "FR the subtitle says the account appears online, then the friends' counts");
    check(legend("Triangle Appear invisible") && !legend("Triangle Appear online"), "FR Triangle offers Appear invisible");
    const auto focus = simulation.state().navigation.focus_key;
    simulation.action("triangle");
    check(simulation.state().steam_invisible && simulation.ExportPreferences().steam_invisible,
          "FR Triangle makes the account appear invisible, as a preference");
    check(simulation.view().subtitle.rfind("You appear invisible \u00b7 ", 0) == 0 && legend("Triangle Appear online") &&
              !legend("Triangle Appear invisible"),
          "FR the subtitle says invisible, and Triangle offers Appear online");
    check(simulation.state().navigation.focus_key == focus && simulation.state().navigation.route == Route::Friends,
          "FR Triangle leaves the focus where it was");
    simulation.action("triangle");
    check(!simulation.state().steam_invisible && !simulation.ExportPreferences().steam_invisible &&
              simulation.view().subtitle.rfind("You appear online \u00b7 ", 0) == 0 && legend("Triangle Appear invisible"),
          "FR Triangle again appears online");

    // Sections: In my games keeps only friends in library games; All adds the offline ones.
    check(simulation.action("focus:friends-filter-0") && simulation.action("down"), "FR Down on the rail moves to In my games");
    check(simulation.state().navigation.friends_filter == 1 && !has_row(simulation, "friend-" + std::to_string(kJun)) &&
              has_row(simulation, "friend-" + std::to_string(kLena)),
          "FR In my games lists friends playing library games");
    simulation.action("down");
    check(simulation.state().navigation.friends_filter == 2 && has_row(simulation, "friend-76561198000000009"),
          "FR All lists offline friends too");
    simulation.action("right");
    check(simulation.state().navigation.focus_key.rfind("friend-", 0) == 0, "FR Right enters the friends");
    simulation.action("left");
    check(simulation.state().navigation.focus_key == "friends-filter-2", "FR Left from the first column returns to the rail");
    simulation.action("right");
    for (int step = 0; step < 10 && !simulation.state().navigation.tabs_focused; ++step) simulation.action("up");
    check(simulation.state().navigation.tabs_focused && simulation.state().navigation.tab_focus == 4 &&
              simulation.state().navigation.focus_key.rfind("friend-", 0) == 0,
          "FR Up from the top friends reaches the Friends tab in the tab bar");
    simulation.action("right");
    simulation.action("right");
    check(simulation.state().navigation.tab_focus == 5, "FR Settings is the last of six tabs");
    simulation.action("cross");
    check(simulation.state().navigation.route == Route::Settings, "FR Cross opens Settings");
    simulation.action("l1");
    check(simulation.state().navigation.route == Route::Friends, "FR L1 from Settings returns to Friends");
    const auto pia = [&]() -> const playden::homebrew::ViewRow* {
        for (const auto& row : simulation.view().rows) if (row.key == "friend-" + std::to_string(kPia)) return &row;
        return nullptr;
    }();
    check(pia && pia->value.empty() && pia->action == "friend-join", "FR no Join on a lobby of a game that isn't installed");

    // Join a lobby of a game set to Online: Play with the lobby to connect to.
    simulation.action("focus:friend-" + std::to_string(kMara));
    simulation.action("cross");
    check(!simulation.state().navigation.modals.empty() && simulation.state().navigation.modals.back().id == "join-lobby" &&
              simulation.view().title == "Join Mara's lobby" && has_row(simulation, "join-start") &&
              !has_row(simulation, "join-use-online"),
          "FR Cross on a friend in a lobby opens the Join sheet with Start game and join");
    simulation.action("focus:join-start");
    simulation.action("cross");
    auto launches = simulation.TakeRuntimeOnlineLaunches();
    check(launches.size() == 1 && launches.count(playden::GameId::Steam(900009)) &&
              launches[playden::GameId::Steam(900009)].connect_lobby == 109775241000000001ULL &&
              launches[playden::GameId::Steam(900009)].invites.empty(),
          "FR Start game and join plays Amber Valley into Mara's lobby");
    check(simulation.state().navigation.modals.empty() && simulation.state().session_game_id == playden::GameId::Steam(900009),
          "FR the game starts");

    // Join a lobby of a game on Offline emulation: Use Online for this game saves it, then joins.
    check(simulation.scenario("friends"), "FR the friends scenario loads again");
    simulation.action("focus:friend-" + std::to_string(kLena));
    simulation.action("cross");
    check(has_row(simulation, "join-use-online") && !has_row(simulation, "join-start"),
          "FR a game not set to Online offers Use Online for this game");
    simulation.action("focus:join-use-online");
    simulation.action("cross");
    const auto record = simulation.state().game_settings.find(playden::GameId::Steam(900011));
    check(record != simulation.state().game_settings.end() && record->second.overrides.count("steam_features") &&
              record->second.overrides.at("steam_features") == "online",
          "FR Use Online for this game saves Steam features = Online");
    launches = simulation.TakeRuntimeOnlineLaunches();
    check(launches.count(playden::GameId::Steam(900011)) && launches[playden::GameId::Steam(900011)].connect_lobby == 109775241000000004ULL,
          "FR and then joins Lena's lobby");

    // A game that isn't installed: the sheet says so and offers no Join.
    check(simulation.scenario("friends"), "FR the friends scenario loads a third time");
    simulation.action("focus:friend-" + std::to_string(kPia));
    simulation.action("cross");
    check(!has_row(simulation, "join-start") && !has_row(simulation, "join-use-online") &&
              simulation.view().subtitle.find("Install") == 0,
          "FR a game not installed explains and offers no Join");
    simulation.action("circle");

    // The game page: Friends playing, Join on the one in a lobby, Invite friends beside Play.
    simulation.action("details:900009");
    check(has_row(simulation, "friends-playing") && has_row(simulation, "friend-" + std::to_string(kMara)) &&
              !has_row(simulation, "friend-" + std::to_string(kLena)),
          "FR a game page lists only the friends playing it");
    const auto& rows = simulation.view().rows;
    const auto play = std::find_if(rows.begin(), rows.end(), [](const auto& row) { return row.key == "details-play"; });
    check(play != rows.end() && std::next(play) != rows.end() && std::next(play)->key == "details-invite",
          "FR Invite friends sits beside Play on a game set to Online");
    simulation.action("focus:details-play");
    simulation.action("down");
    check(simulation.state().navigation.focus_key == "friend-" + std::to_string(kMara), "FR Down from the buttons reaches the friends");
    simulation.action("up");
    check(simulation.state().navigation.focus_key == "details-play", "FR Up returns to Play");
    simulation.action("details:900011");
    check(!has_row(simulation, "details-invite"), "FR a game not set to Online has no Invite friends");

    // Invite: pick two friends, Play and invite them.
    simulation.action("details:900009");
    simulation.action("focus:details-invite");
    simulation.action("cross");
    check(!simulation.state().navigation.modals.empty() && simulation.state().navigation.modals.back().id == "invite-friends",
          "FR Invite friends opens its sheet");
    const auto* play_row = [&]() -> const playden::homebrew::ViewRow* {
        for (const auto& row : simulation.view().rows) if (row.key == "invite-play") return &row;
        return nullptr;
    }();
    check(play_row && !play_row->enabled, "FR Play and invite waits for a friend");
    simulation.action("focus:invite-friend-" + std::to_string(kKofi));
    simulation.action("cross");
    simulation.action("focus:invite-friend-" + std::to_string(kJun));
    simulation.action("cross");
    simulation.action("focus:invite-play");
    check(simulation.view().rows[static_cast<std::size_t>(simulation.view().focused_row)].title == "Play and invite 2",
          "FR the button counts the friends picked");
    simulation.action("cross");
    launches = simulation.TakeRuntimeOnlineLaunches();
    check(launches.count(playden::GameId::Steam(900009)) && launches[playden::GameId::Steam(900009)].connect_lobby == 0 &&
              launches[playden::GameId::Steam(900009)].invites.size() == 2 &&
              std::count(launches[playden::GameId::Steam(900009)].invites.begin(), launches[playden::GameId::Steam(900009)].invites.end(), kKofi) &&
              std::count(launches[playden::GameId::Steam(900009)].invites.begin(), launches[playden::GameId::Steam(900009)].invites.end(), kJun),
          "FR Play and invite passes the two friends");
    playden::runtime::SetOnlineSteamEnabled(false);
}

// GOG (gog-store) in the model: Settings › Accounts › Stores, the sign-in dialog, a GOG-only start, sign-out and expiry, the
// GOG scope, the game page, and the Steam-only places a GOG-only player sees.
namespace gog_view {
using namespace playden::homebrew;
using playden::GameId;
using playden::Store;

constexpr const char* kToken = "0123456789abcdef0123456789abcdef";
constexpr const char* kChallenge = "http://192.168.0.2:7031/gog#0123456789abcdef0123456789abcdef";

AccountUpdate gog(AuthState state, std::string name = {}, std::string error = {}, bool from_sign_in = false) {
    AccountUpdate update;
    update.authentication = state;
    if (state == AuthState::SignedIn || state == AuthState::Offline) update.id = "00000000000000ab";
    update.display_name = std::move(name);
    update.error = std::move(error);
    update.store = Store::kGog;
    update.from_sign_in = from_sign_in;
    return update;
}

LibraryUpdate gog_library(std::vector<std::pair<std::uint64_t, const char*>> games, std::int64_t retrieved_at = 1700000000) {
    LibraryUpdate update;
    for (const auto& [id, title] : games) update.games.push_back(playden::GameSummary{GameId::Gog(id), title, {}, {}, {}});
    update.source = Store::kGog;
    update.retrieved_at = retrieved_at;
    return update;
}

std::string line(const ViewRow& row) {
    return row.key + "|" + row.title + "|" + row.section + "|" + row.subtitle + "|" + row.value + "|" + row.action + "|" +
           (row.enabled ? "1" : "0") + "\n";
}

std::string rows(const Simulation& simulation, const std::string& section = "*") {
    std::string out;
    for (const auto& row : simulation.view().rows)
        if (section == "*" || row.section == section) out += line(row);
    return out;
}

std::string keys(const Simulation& simulation) {
    std::string out;
    for (const auto& row : simulation.view().rows) out += row.key + " ";
    return out;
}

const ViewRow* row(const Simulation& simulation, const std::string& key) {
    for (const auto& item : simulation.view().rows)
        if (item.key == key) return &item;
    return nullptr;
}

void to_route(Simulation& simulation, Route route) {
    for (int step = 0; step < 8 && simulation.state().navigation.route != route; ++step) simulation.action("r1");
    check(simulation.state().navigation.route == route, "the tab opens");
}

void choose(Simulation& simulation, const std::string& key) {
    if (!simulation.action("focus:" + key) || simulation.state().navigation.focus_key != key)
        std::cerr << "missing row " << key << " on " << simulation.view().surface << '\n';
    check(simulation.state().navigation.focus_key == key, "the row to choose is there");
    check(simulation.action("cross"), "the row's action runs");
}

bool queued(std::vector<ServiceRequest> actions, ServiceAction action, Store store) {
    return std::any_of(actions.begin(), actions.end(),
                       [&](const ServiceRequest& request) { return request.action == action && request.store == store; });
}

const ModalEntry* dialog(const Simulation& simulation) {
    const auto& modals = simulation.state().navigation.modals;
    return !modals.empty() && modals.back().id == "gog-sign-in" ? &modals.back() : nullptr;
}

bool shows_game(const Simulation& simulation, GameId id) {
    const auto visible = simulation.visible_games();
    return std::any_of(visible.begin(), visible.end(), [id](const Game* game) { return game->id == id; });
}

bool listed(const Simulation& simulation, GameId id) {
    const auto& games = simulation.state().games;
    return std::any_of(games.begin(), games.end(), [id](const Game& game) { return game.id == id; });
}

// The rows as they were before GOG: with the line off nothing changes, even with a GOG account and games.
constexpr const char* kStartupSignedOut =
    "startup-connect|Connect Steam||||connect|1\n"
    "startup-import|Import games||||import-manage|1\n"
    "startup-skip|Skip for now||||skip|1\n";
constexpr const char* kStartupRestoring = "startup-loading|Loading your library…|||||0\n";
constexpr const char* kAccountSignedIn =
    "settings-heading-stores|Stores|Accounts||||0\n"
    "settings-account|Account|Accounts|Steam connected|Synthetic account|account|1\n"
    "settings-signout|Sign out…|Accounts|||signout-confirm|1\n"
    "settings-title-store|Store name in PS5 titles|Accounts|Name game titles like \"Half-Life 2 (Steam)\". Prepared games change with their next Update.||toggle-title-store|1\n";
constexpr const char* kAccountOffline =
    "settings-heading-stores|Stores|Accounts||||0\n"
    "settings-account|Account|Accounts|Cached library \u00b7 Offline|Synthetic account|account|1\n"
    "settings-signout|Sign out…|Accounts|||signout-confirm|1\n"
    "settings-title-store|Store name in PS5 titles|Accounts|Name game titles like \"Half-Life 2 (Steam)\". Prepared games change with their next Update.||toggle-title-store|1\n";
constexpr const char* kAccountSignedOut =
    "settings-heading-stores|Stores|Accounts||||0\n"
    "settings-account|Account|Accounts|Connect Steam||account|1\n"
    "settings-title-store|Store name in PS5 titles|Accounts|Name game titles like \"Half-Life 2 (Steam)\". Prepared games change with their next Update.||toggle-title-store|1\n";
// Settings after Steam and its Sign out, live: Store name in PS5 titles, Accounts › Community, Games, Downloads, Web access, System, then Quit Playden.
// A group's heading comes before its first row; a group with no row shown (PS5 titles without leftovers or clean-up, the runtime kit's
// download) has no heading of its own.
constexpr const char* kSettingsKeys =
    "settings-title-store settings-heading-community settings-account-link settings-share-as settings-ask-after-games settings-recipe-votes "
    "settings-sharing-reset "
    "settings-heading-installed-games settings-installed settings-game-updates settings-import "
    "settings-heading-saves-and-data settings-cloud-saves settings-kept "
    "settings-storage settings-content-language settings-download-server settings-downloads-slow "
    "settings-web-access settings-web-browsers "
    "settings-heading-playden-updates settings-update settings-beta-updates settings-heading-runtime-kit settings-runtime "
    "settings-kit-reinstall settings-heading-display settings-motion settings-heading-help settings-logs settings-about "
    "settings-heading-reset settings-reset settings-remove-playden settings-quit ";

// Settings › Accounts › Stores: the Accounts rows before the Community heading.
std::string stores(const Simulation& simulation) {
    const auto all = rows(simulation, "Accounts");
    return all.substr(0, all.find("settings-heading-community|"));
}

// Settings' headings name rows: none is the last row of its section or sits right on another heading, live or in
// the simulation, with GOG on or off, with the clean-up rows shown or not.
void settings_headings_name_rows(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    const auto check_headings = [](const Simulation& simulation, const std::string& where) {
        const auto& rows = simulation.view().rows;
        bool seen = false;
        for (std::size_t index = 0; index < rows.size(); ++index) {
            if (rows[index].kind != RowKind::Heading) continue;
            seen = true;
            const bool named = index + 1 < rows.size() && rows[index + 1].section == rows[index].section &&
                               rows[index + 1].kind != RowKind::Heading;
            check(named, (where + ": heading " + rows[index].key + " names a row of its section").c_str());
        }
        check(seen, (where + ": Settings has headings").c_str());
    };
    Simulation simulation(fixtures, profile);
    simulation.action("route:settings");
    check_headings(simulation, "simulation");
    for (const bool with_gog : {false, true})
        for (const bool clean_up : {false, true}) {
            Simulation live({}, {}, ModelMode::Live);
            live.SetWallClock(1700000000);
            live.SetGogStoreEnabled(with_gog);
            live.UpdateAccount({AuthState::SignedIn, "123", "Synthetic account", {}, {}, true});
            if (clean_up) {
                live.UpdateLeftoverTitles({{"FAKE78001", "A Short Hike", 12'000'000}});
                live.SetRuntimeLeftovers(1);
            }
            to_route(live, Route::Settings);
            check_headings(live, std::string("live") + (with_gog ? ", GOG" : "") + (clean_up ? ", clean-up rows" : ""));
        }
}

void line_off_views_unchanged() {
    for (const bool with_gog : {false, true}) {
        Simulation live({}, {}, ModelMode::Live);
        live.SetWallClock(1700000000);
        live.SetGogStoreEnabled(false);
        if (with_gog) {
            // A GOG account and games without the line (they can't be there, but nothing may show them as a store).
            live.UpdateAccount(gog(AuthState::SignedIn, "Synthetic GOG"));
        }
        live.UpdateAccount({AuthState::SignedOut});
        if (!with_gog) check(rows(live) == kStartupSignedOut, "line off: Startup's rows are as before");
        live.UpdateAccount({AuthState::Restoring});
        if (!with_gog) check(rows(live) == kStartupRestoring, "line off: Startup restoring is as before");
        live.UpdateAccount({AuthState::SignedIn, "123", "Synthetic account", {}, {}, true});
        to_route(live, Route::Settings);
        check(stores(live) == kAccountSignedIn, "line off: Accounts › Stores, signed in");
        check(keys(live) == std::string("settings-heading-stores settings-account settings-signout ") + kSettingsKeys,
              "line off: Settings keys, signed in");
        live.UpdateAccount({AuthState::Offline, "123", "Synthetic account"});
        check(stores(live) == kAccountOffline, "line off: Accounts › Stores, offline");
        live.UpdateAccount({AuthState::SignedOut, {}, {}, {}, {}, true});
        to_route(live, Route::Settings);
        check(stores(live) == kAccountSignedOut, "line off: Accounts › Stores, signed out");
        check(keys(live) == std::string("settings-heading-stores settings-account ") + kSettingsKeys,
              "line off: Settings keys, signed out");
    }
}

// Settings › Accounts › Stores: Steam's row as before under its own name, GOG's row with each state, and its sheet.
void stores_section() {
    Simulation live({}, {}, ModelMode::Live);
    live.SetWallClock(1700000000);
    live.SetGogStoreEnabled(true);
    live.UpdateAccount({AuthState::SignedOut});
    check(rows(live) == "startup-connect|Connect Steam||||connect|1\n"
                        "startup-gog|Sign in to GOG||||gog-sign-in|1\n"
                        "startup-import|Import games||||import-manage|1\n"
                        "startup-skip|Skip for now||||skip|1\n",
          "line on: Startup offers Sign in to GOG after Connect Steam");
    live.UpdateAccount({AuthState::SignedIn, "123", "Synthetic account", {}, {}, true});
    to_route(live, Route::Settings);
    check(stores(live) == "settings-heading-stores|Stores|Accounts||||0\n"
                          "settings-account|Steam|Accounts|Steam connected|Synthetic account|account|1\n"
                          "settings-store-gog|GOG|Accounts|Sign in||gog-account|1\n"
                          "settings-title-store|Store name in PS5 titles|Accounts|Name game titles like \"Half-Life 2 (Steam)\". "
                          "Prepared games change with their next Update.||toggle-title-store|1\n",
          "line on: Stores lists Steam and GOG, with no Sign out row between them, then the store name setting");
    check(keys(live) == std::string("settings-heading-stores settings-account settings-store-gog ") + kSettingsKeys,
          "line on: the rest of Settings is as before");
    {
        choose(live, "settings-account");
        const auto& steam_sheet = live.state().navigation.modals.back();
        check(steam_sheet.id == "account" &&
                  std::find(steam_sheet.action_keys.begin(), steam_sheet.action_keys.end(), "signout-confirm") !=
                      steam_sheet.action_keys.end(),
              "line on: Steam's Sign out is in the Steam row's sheet");
        live.action("circle");
    }
    const auto subtitle = [&] { return row(live, "settings-store-gog")->subtitle; };
    const auto sheet = [&] {
        choose(live, "settings-store-gog");
        check(!live.state().navigation.modals.empty() && live.state().navigation.modals.back().id == "gog-account",
              "the GOG row opens its sheet");
        const auto actions = live.state().navigation.modals.back().action_keys;
        live.action("circle");
        return actions;
    };
    check(sheet() == std::vector<std::string>{"gog-sign-in", "cancel"}, "signed out, the sheet offers Sign in");
    live.UpdateAccount(gog(AuthState::Restoring));
    check(subtitle() == "Restoring your sign-in…", "restoring");
    live.UpdateAccount(gog(AuthState::SignedIn, "Synthetic GOG"));
    check(subtitle() == "Signed in" && row(live, "settings-store-gog")->value == "Synthetic GOG", "signed in, its name");
    check(live.UpdateLibrary(gog_library({{1000000001, "GOG one"}})), "GOG's library loads");
    check(subtitle() == "Signed in \u00b7 Synced", "signed in after a library loaded: synced");
    check(sheet() == std::vector<std::string>{"gog-refresh", "gog-signout-confirm", "cancel"},
          "signed in, the sheet offers Refresh library and Sign out");
    live.UpdateAccount(gog(AuthState::Offline, "Synthetic GOG"));
    check(subtitle() == "Offline \u00b7 Cached library", "offline");
    check(sheet() == std::vector<std::string>{"gog-refresh", "gog-signout-confirm", "cancel"}, "offline, the same actions");
    live.UpdateAccount(gog(AuthState::SignedIn, "Synthetic GOG"));
    (void)live.TakeServiceActions();
    choose(live, "settings-store-gog");
    choose(live, "gog-refresh");
    check(queued(live.TakeServiceActions(), ServiceAction::RefreshLibrary, Store::kGog), "Refresh library refreshes GOG's");
    choose(live, "settings-store-gog");
    choose(live, "gog-signout-confirm");
    check(live.state().navigation.modals.back().id == "confirmation" && live.state().navigation.modals.back().destructive &&
              live.state().navigation.modals.back().title == "Sign out of GOG?",
          "Sign out asks first");
    live.action("circle");
    check(live.state().navigation.modals.back().id == "gog-account", "cancelled: back to the GOG sheet");
    live.action("circle");
    check(live.TakeServiceActions().empty() && live.state().account(Store::kGog).authentication == AuthState::SignedIn,
          "cancelled: nothing happens");
    choose(live, "settings-store-gog");
    choose(live, "gog-signout-confirm");
    choose(live, "confirm-destructive");
    check(queued(live.TakeServiceActions(), ServiceAction::SignOut, Store::kGog) && subtitle() == "Signing out…",
          "confirmed: GOG signs out");
    check(live.state().account().authentication == AuthState::SignedIn, "Steam stays signed in");
    live.UpdateAccount(gog(AuthState::Expired, {}, "Your GOG sign-in expired. Sign in again."));
    check(subtitle() == "Your GOG sign-in expired. Sign in again.", "expired: the error");
    live.UpdateAccount(gog(AuthState::Failed, {}, "GOG could not be reached."));
    check(subtitle() == "GOG could not be reached.", "failed: the error");
    check(sheet() == std::vector<std::string>{"gog-sign-in", "cancel"}, "failed, the sheet offers Sign in");
}

// The sign-in dialog: web access off, no address yet, the QR code (the token only in the code), an error, Stay signed
// in, Back, and the sign-in closing it.
void sign_in_dialog() {
    Simulation live({}, {}, ModelMode::Live);
    live.SetWallClock(1700000000);
    live.SetGogStoreEnabled(true);
    live.UpdateAccount({AuthState::SignedIn, "123", "Synthetic account", {}, {}, true});
    to_route(live, Route::Settings);
    choose(live, "settings-web-access");
    check(!live.state().web_access, "web access is off");
    (void)live.TakeServiceActions();
    choose(live, "settings-store-gog");
    choose(live, "gog-sign-in");
    check(dialog(live) && live.state().navigation.modals.size() == 1, "Sign in opens the dialog in place of the sheet");
    check(queued(live.TakeServiceActions(), ServiceAction::BeginQr, Store::kGog), "opening it starts GOG's sign-in");
    const auto body_starts = [&](const std::string& text) { return dialog(live)->body.rfind(text, 0) == 0; };
    check(body_starts("GOG sign-in uses your phone through web access, which is off.") && dialog(live)->link.empty() &&
              dialog(live)->action_keys == std::vector<std::string>{"gog-web-on", "gog-stay", "gog-back"},
          "(a) web access off: the dialog offers to turn it on");
    choose(live, "gog-web-on");
    check(live.state().web_access && live.ExportPreferences().web_access, "Turn on web access turns the setting on");
    check(body_starts("Playden can't find its network address. Trying again…") && dialog(live)->link.empty() &&
              dialog(live)->action_keys == std::vector<std::string>{"gog-stay", "gog-back"},
          "(b) starting: no address yet");
    live.ApplyLiveWebAccess({"on", "", 7031, {}});
    check(body_starts("Playden can't find its network address. Trying again…"), "(b) on without an address");
    auto waiting = gog(AuthState::Waiting);
    waiting.challenge_url = kChallenge;
    live.UpdateAccount(waiting);
    const auto* shown = dialog(live);
    check(live.state().navigation.focus_key == "gog-back", "(c) the QR code: focus on Back, not on Stay signed in");
    check(shown->link == kChallenge && shown->link_caption == "http://192.168.0.2:7031/gog",
          "(c) the QR code is the address with its token; the caption is the address without it");
    check(shown->body.find("Scan with your phone") != std::string::npos && shown->body.find("Sign in to GOG") != std::string::npos &&
              shown->body.find("Paste the address you land on") != std::string::npos,
          "(c) the three steps");
    std::string visible = shown->title + shown->body + shown->link_caption + live.view().title + live.view().subtitle;
    for (const auto& item : live.view().rows) visible += item.title + item.subtitle + item.value;
    check(visible.find(kToken) == std::string::npos, "(c) the token is in no text on screen");
    // Stay signed in: one setting for both stores.
    const bool stay = live.state().stay_signed_in;
    const auto* toggle = row(live, "gog-stay");
    check(toggle && toggle->kind == RowKind::Toggle && toggle->selected == stay && toggle->subtitle == "Keep your sign-ins on this PS5.",
          "Stay signed in shows the shared setting, naming neither store");
    check(shown->body.find("Stay signed in keeps your sign-ins on this PS5.") != std::string::npos &&
              shown->body.find("Steam") == std::string::npos,
          "the dialog's text says what Stay signed in does, naming neither store");
    choose(live, "gog-stay");
    check(live.state().stay_signed_in == !stay && live.ExportPreferences().steam_stay_signed_in == !stay &&
              queued(live.TakeServiceActions(), ServiceAction::StaySignedIn, Store::kSteam),
          "Stay signed in changes the shared preference and applies it");
    check(dialog(live) && row(live, "gog-stay")->selected == !stay, "the dialog stays, with the new value");
    // An error from the account shows in the dialog.
    live.UpdateAccount(gog(AuthState::Failed, {}, "GOG sign-in is unavailable."));
    check(body_starts("GOG sign-in is unavailable.") && dialog(live)->link.empty() &&
              dialog(live)->action_keys.front() == "gog-retry",
          "a failure shows in the body, with Try again");
    check(live.state().navigation.focus_key == "gog-retry", "a failure: focus on Try again");
    check(live.view().focused_row >= 0 && static_cast<std::size_t>(live.view().focused_row) < live.view().rows.size() &&
              live.view().rows[static_cast<std::size_t>(live.view().focused_row)].key == "gog-retry",
          "a failure: the dialog shows Try again focused");
    choose(live, "gog-retry");
    check(queued(live.TakeServiceActions(), ServiceAction::BeginQr, Store::kGog), "Try again starts a new sign-in");
    // Back, by Circle or the button, ends the sign-in.
    live.action("circle");
    check(!dialog(live) && queued(live.TakeServiceActions(), ServiceAction::CancelQr, Store::kGog), "Circle ends the sign-in");
    live.UpdateAccount(gog(AuthState::SignedOut));
    choose(live, "settings-store-gog");
    choose(live, "gog-sign-in");
    (void)live.TakeServiceActions();
    choose(live, "gog-back");
    check(!dialog(live) && queued(live.TakeServiceActions(), ServiceAction::CancelQr, Store::kGog), "Back ends the sign-in");
    // Signed in from the dialog: it closes, says so, and nothing is cancelled.
    choose(live, "settings-store-gog");
    choose(live, "gog-sign-in");
    live.UpdateAccount(waiting);
    (void)live.TakeServiceActions();
    live.UpdateAccount(gog(AuthState::SignedIn, "Synthetic GOG", {}, true));
    check(!dialog(live) && live.state().navigation.modals.empty() && live.state().navigation.route == Route::Settings,
          "signed in: the dialog closes and Settings stays");
    check(std::any_of(live.state().notices.begin(), live.state().notices.end(),
                      [](const Notice& notice) { return notice.message == "Signed in to GOG as Synthetic GOG"; }),
          "a notice names the account");
    live.action("down");
    check(live.TakeServiceActions().empty(), "a sign-in that answered is not cancelled");
    // A dialog that leaves some other way (every dialog cleared) still ends its sign-in.
    live.UpdateAccount(gog(AuthState::SignedOut));
    choose(live, "settings-store-gog");
    choose(live, "gog-sign-in");
    (void)live.TakeServiceActions();
    live.UpdateAccount({AuthState::SignedIn, "456", "Another account", {}, {}, true});
    check(!dialog(live) && queued(live.TakeServiceActions(), ServiceAction::CancelQr, Store::kGog),
          "a cleared dialog ends its sign-in");
}

// A new player with GOG only: Startup's sign-in lands on the Library; restores in either order end on Home or the
// Library; Steam's late answer doesn't move a player; a restart with only GOG; then Steam too.
void gog_only_start() {
    const auto steam_game = playden::GameSummary{GameId::Steam(42), "Steam game", {}, {}, {}};
    {
        Simulation live({}, {}, ModelMode::Live);
        live.SetWallClock(1700000000);
        live.SetGogStoreEnabled(true);
        live.UpdateAccount({AuthState::Restoring});
        live.UpdateAccount(gog(AuthState::Restoring));
        live.UpdateAccount({AuthState::SignedOut, {}, {}, {}, {}, true});
        live.UpdateAccount(gog(AuthState::SignedOut));
        check(live.state().navigation.route == Route::Startup && row(live, "startup-gog"), "nothing saved: Startup");
        choose(live, "startup-gog");
        check(dialog(live) && queued(live.TakeServiceActions(), ServiceAction::BeginQr, Store::kGog), "Sign in to GOG opens the dialog");
        auto waiting = gog(AuthState::Waiting);
        waiting.challenge_url = kChallenge;
        live.UpdateAccount(waiting);
        live.UpdateAccount(gog(AuthState::SignedIn, "Synthetic GOG", {}, true));
        check(live.state().navigation.route == Route::Library && !dialog(live), "signed in from Startup: the Library");
        LibraryUpdate loading;
        loading.loading = true;
        loading.source = Store::kGog;
        check(live.UpdateLibrary(loading), "GOG's library starts loading");
        check(!row(live, "library-empty") && row(live, "library-loading") && !row(live, "library-loading")->enabled &&
                  live.view().focused_row == 0,
              "while GOG's games load, the Library offers nothing to press (not Connect a store)");
        check(live.UpdateLibrary(gog_library({{1000000001, "GOG one"}, {1000000002, "GOG two"}})), "GOG's games load");
        check(live.state().navigation.route == Route::Library && shows_game(live, GameId::Gog(1000000001)) &&
                  shows_game(live, GameId::Gog(1000000002)),
              "the Library shows the GOG games");
        check(live.state().account().authentication == AuthState::SignedOut, "Steam stays signed out");
        to_route(live, Route::Settings);
        check(row(live, "settings-account")->subtitle == "Connect Steam", "Steam's row offers Connect Steam");
    }
    for (const bool steam_first : {true, false}) {
        // Order A: Steam's restore answers first; order B: GOG's.
        Simulation live({}, {}, ModelMode::Live);
        live.SetWallClock(1700000000);
        live.SetGogStoreEnabled(true);
        live.UpdateAccount({AuthState::Restoring});
        live.UpdateAccount(gog(AuthState::Restoring));
        if (steam_first) {
            live.UpdateAccount({AuthState::SignedOut, {}, {}, {}, {}, true});
            check(live.state().navigation.route == Route::Startup, "A: Steam signed out first, GOG still restoring");
            check(rows(live) == kStartupRestoring && live.view().focused_row == 0,
                  "A: Startup waits for GOG's restore before offering any sign-in");
        }
        live.UpdateAccount(gog(AuthState::SignedIn, "Synthetic GOG"));
        check(live.state().navigation.route == Route::Home, "GOG's restore lands on Home");
        check(rows(live, "*").find("home-library|Open Library") != std::string::npos && live.view().subtitle == "Your library",
              "Home while GOG's games load: Open Library, about the player's library");
        std::vector<std::pair<std::uint64_t, const char*>> twelve;
        static const char* const kTitles[] = {"GOG 01", "GOG 02", "GOG 03", "GOG 04", "GOG 05", "GOG 06",
                                              "GOG 07", "GOG 08", "GOG 09", "GOG 10", "GOG 11", "GOG 12"};
        for (std::uint64_t index = 0; index < 12; ++index) twelve.push_back({1000000001 + index, kTitles[index]});
        check(live.UpdateLibrary(gog_library(twelve)), "GOG's games load");
        to_route(live, Route::Library);
        // The d-pad onto the ninth game, on the second row.
        live.action("down");
        live.action("right");
        live.action("right");
        const auto index = live.state().navigation.selected_index;
        check(index == 8 && live.state().navigation.focus_key == "game-" + playden::ToKey(GameId::Gog(1000000009)),
              "the ninth game is selected");
        if (!steam_first) {
            live.UpdateAccount({AuthState::SignedOut, {}, {}, {}, {}, true});
            check(live.state().navigation.route == Route::Library, "B: Steam's late sign-out leaves the Library open");
            check(live.state().navigation.selected_index == index &&
                      live.state().navigation.focus_key == "game-" + playden::ToKey(GameId::Gog(1000000009)),
                  "B: the cursor stays on its game");
            live.action("right");
            check(live.state().navigation.focus_key == "game-" + playden::ToKey(GameId::Gog(1000000010)),
                  "B: the next press moves on from that game");
            live.action("left");
            auto failed = AccountUpdate{AuthState::Failed, {}, {}, {}, "Steam could not be reached.", false};
            failed.restoring = true;
            live.UpdateAccount(failed);
            check(live.state().navigation.route == Route::Library, "B: Steam's failed restore leaves it open too");
        }
        live.UpdateAccount({AuthState::Cancelled});
        check(live.state().navigation.route == Route::Library && shows_game(live, GameId::Gog(1000000001)),
              "Steam's late answer doesn't move a player who opened the Library");
    }
    {
        // Restart with only GOG saved.
        Simulation live({}, {}, ModelMode::Live);
        live.SetWallClock(1700000000);
        live.SetGogStoreEnabled(true);
        live.UpdateAccount({AuthState::Restoring});
        live.UpdateAccount(gog(AuthState::Restoring));
        live.UpdateAccount(gog(AuthState::SignedIn, "Synthetic GOG"));
        check(live.UpdateLibrary(gog_library({{1000000001, "GOG one"}})), "GOG's games load");
        live.UpdateAccount({AuthState::SignedOut, {}, {}, {}, {}, true});
        check(live.state().navigation.route == Route::Home && live.state().account().authentication == AuthState::SignedOut &&
                  listed(live, GameId::Gog(1000000001)),
              "restart with only GOG: Home with its games, Steam signed out");
        // Then Steam too: GOG's games stay.
        live.UpdateAccount({AuthState::SignedIn, "123", "Synthetic account", {}, {}, true});
        check(live.UpdateLibrary({{steam_game}, false, {}, false, false, {}}), "Steam's games load");
        check(listed(live, GameId::Steam(42)) && listed(live, GameId::Gog(1000000001)) &&
                  live.state().account(Store::kGog).authentication == AuthState::SignedIn,
              "signing in to Steam keeps the GOG games");
    }
    {
        // Steam's saved sign-in was revoked and its QR sign-in waits on screen; then GOG's restore signs in: the
        // player leaves the Steam screen and its sign-in ends, so its next code doesn't bring the screen back.
        Simulation live({}, {}, ModelMode::Live);
        live.SetWallClock(1700000000);
        live.SetGogStoreEnabled(true);
        live.UpdateAccount({AuthState::Restoring});
        live.UpdateAccount(gog(AuthState::Restoring));
        live.UpdateAccount({AuthState::Waiting, {}, {}, "https://s.team/q/1/2"});
        check(live.state().navigation.route == Route::SignIn, "Steam's QR sign-in is on screen");
        (void)live.TakeServiceActions();
        live.UpdateAccount(gog(AuthState::SignedIn, "Synthetic GOG"));
        check(live.state().navigation.route == Route::Home && queued(live.TakeServiceActions(), ServiceAction::CancelQr, Store::kSteam) &&
                  live.state().account().authentication == AuthState::Cancelled,
              "GOG's sign-in ends Steam's waiting sign-in and opens Home");
        live.UpdateAccount({AuthState::Cancelled, {}, {}, {}, {}, true});
        check(live.state().navigation.route == Route::Home, "Steam's cancel answer leaves Home");
    }
}

// A GOG sign-out takes its games that are neither installed nor downloading; Steam's games, installed GOG games, GOG
// jobs and organization stay. An expiry keeps everything.
void sign_out_and_expiry() {
    const auto installed = GameId::Gog(1000000001), queued_game = GameId::Gog(1000000002), owned = GameId::Gog(1000000003);
    const auto setup = [&](Simulation& live) {
        live.SetWallClock(1700000000);
        live.SetGogStoreEnabled(true);
        live.UpdateAccount({AuthState::SignedIn, "123", "Synthetic account", {}, {}, true});
        check(live.UpdateLibrary({{playden::GameSummary{GameId::Steam(42), "Steam game", {}, {}, {}}}, false, {}, false, false, {}}),
              "Steam's games load");
        live.UpdateAccount(gog(AuthState::SignedIn, "Synthetic GOG"));
        check(live.UpdateLibrary(gog_library({{1000000001, "GOG installed"}, {1000000002, "GOG queued"}, {1000000003, "GOG owned"}})),
              "GOG's games load");
        live.UpdateVolumes({{"internal", "Console storage", true, 825'000'000'000ull, 512'000'000'000ull}}, "internal");
        LiveInstallJob job;
        job.game_id = queued_game;
        job.state = JobState::Paused;
        job.volume_id = "internal";
        live.UpdateInstalls({job}, {{installed, 1024, "internal", true}});
        playden::OrganizationSnapshot organization;
        organization.favorites = {owned, installed};
        organization.hidden = {queued_game};
        organization.collections = {{"collection-1", "Weekend", false, {owned}}};
        organization.ratings[owned] = playden::CompatibilityRating::kWorks;
        organization.notes[owned] = "GOG note";
        check(live.ApplyOrganization(1, live.BeginOrganizationLoad(1), organization), "organization naming GOG games applies");
    };
    {
        Simulation live({}, {}, ModelMode::Live);
        setup(live);
        live.UpdateAccount(gog(AuthState::SigningOut, "Synthetic GOG"));
        live.UpdateAccount(gog(AuthState::SignedOut));
        check(listed(live, GameId::Steam(42)) && listed(live, installed) && listed(live, queued_game) && !listed(live, owned),
              "sign-out: Steam's games, the installed GOG game and the queued one stay; the owned one leaves");
        check(std::any_of(live.state().jobs.begin(), live.state().jobs.end(), [&](const Job& job) { return job.game_id == queued_game; }),
              "the GOG job stays");
        const auto& library = live.state().library;
        check(library.favorites.count(owned) && library.favorites.count(installed) && library.hidden.count(queued_game) &&
                  library.collections.size() == 1 && library.collections[0].members.count(owned) &&
                  library.ratings.count(owned) && library.notes.count(owned),
              "organization naming GOG games is kept");
        check(live.state().account().authentication == AuthState::SignedIn, "Steam stays signed in");
        to_route(live, Route::Settings);
        check(row(live, "settings-store-gog")->subtitle == "Sign in", "GOG's row offers Sign in");
    }
    {
        Simulation live({}, {}, ModelMode::Live);
        setup(live);
        // A restore that finds nothing saved (not a sign-out) leaves the games too.
        live.UpdateAccount(gog(AuthState::Expired, {}, "Your GOG sign-in expired. Sign in again."));
        check(listed(live, installed) && listed(live, queued_game) && listed(live, owned) && listed(live, GameId::Steam(42)),
              "expiry: every game stays");
        to_route(live, Route::Settings);
        check(row(live, "settings-store-gog")->subtitle == "Your GOG sign-in expired. Sign in again.", "expiry: the error on the row");
    }
}

// The GOG scope: only with GOG games, after Imported; it shows only GOG games, and it is saved and restored.
void gog_scope() {
    Simulation live({}, {}, ModelMode::Live);
    live.SetWallClock(1700000000);
    live.SetGogStoreEnabled(true);
    live.UpdateAccount({AuthState::SignedIn, "123", "Synthetic account", {}, {}, true});
    check(live.UpdateLibrary({{playden::GameSummary{GameId::Steam(42), "Steam game", {}, {}, {}}}, false, {}, false, false, {}}),
          "Steam's games load");
    const auto scopes = [&] { return library_rail_scopes(live.state()); };
    const auto without = scopes();
    check(std::find(without.begin(), without.end(), "gog") == without.end(), "no GOG games: no GOG scope");
    live.UpdateAccount(gog(AuthState::SignedIn, "Synthetic GOG"));
    check(live.UpdateLibrary(gog_library({{1000000001, "GOG one"}})), "GOG's games load");
    LibraryUpdate local{{playden::GameSummary{GameId::Local("6d1f3a52-0c55-4f3e-9b2a-5d1c7e0a9f11"), "Imported", {}, {}, {}}},
                        false, {}, false, false, {}};
    local.source = Store::kLocal;
    check(live.UpdateLibrary(local), "an imported game loads");
    const auto with_gog = scopes();
    check(std::vector<std::string>(with_gog.begin() + 4, with_gog.begin() + 7) ==
              std::vector<std::string>{"steam", "gog", "imported"},
          "GOG comes between Steam and Imported");
    to_route(live, Route::Library);
    live.action("left");
    for (int step = 0; step < 10 && live.state().navigation.focus_key != "rail-gog"; ++step) live.action("down");
    check(live.state().navigation.focus_key == "rail-gog" && live.action("cross"), "the rail reaches GOG");
    check(live.state().library.scope == "gog", "the GOG scope is chosen");
    const auto visible = live.visible_games();
    check(visible.size() == 1 && visible.front()->id == GameId::Gog(1000000001), "it shows only GOG's games");
    const auto saved = live.ExportOrganization();
    check(saved.scope == "gog", "the scope is saved");
    Simulation restored({}, {}, ModelMode::Live);
    check(restored.ApplyOrganization(1, restored.BeginOrganizationLoad(1), saved) && restored.state().library.scope == "gog",
          "and restored");
    // The Steam scope, one step up, shows only Steam's games and is saved too.
    live.action("left");
    check(live.state().navigation.focus_key == "rail-gog" && live.action("up") &&
              live.state().navigation.focus_key == "rail-steam" && live.action("cross"),
          "the rail reaches Steam above GOG");
    const auto steam = live.visible_games();
    check(live.state().library.scope == "steam" && steam.size() == 1 && steam.front()->id == GameId::Steam(42),
          "the Steam scope shows only Steam's games");
    check(live.ExportOrganization().scope == "steam" && playden::OrganizationSnapshotIsValid(live.ExportOrganization()),
          "the Steam scope is saved");
}

// A GOG game's page: no Steam to check, Install disabled with the reason, never "Checking Steam…".
void gog_game_page(const std::filesystem::path& fixtures) {
    Simulation live({}, {}, ModelMode::Live);
    live.SetWallClock(1700000000);
    live.SetGogStoreEnabled(true);
    live.UpdateAccount(gog(AuthState::SignedIn, "Synthetic GOG"));
    check(live.UpdateLibrary(gog_library({{1000000001, "GOG one"}})), "GOG's games load");
    check(live.action("details:" + playden::ToKey(GameId::Gog(1000000001))), "the GOG game's page opens");
    const auto* install = row(live, "details-install");
    const auto* reason = row(live, "details-unavailable");
    check(install && !install->enabled && install->title == "Install" && install->action.empty(), "Install is there, disabled");
    check(reason && reason->title == "Installing GOG games comes in a later build of Playden.", "the reason says why");
    check(!row(live, "details-checking") && !row(live, "details-cloud"), "no Checking Steam…, no Cloud saves");
    for (const auto& item : live.view().rows) check(item.title.find("Checking Steam") == std::string::npos, "never Checking Steam…");
    check(live.TakeInstallRequests().empty(), "nothing is installed");
    // The fixture shows the same.
    Simulation simulation(fixtures, {});
    check(simulation.scenario("gog-library"), "the gog-library scenario loads");
    check(simulation.action("details:" + playden::ToKey(GameId::Gog(1000000001))), "a fixture GOG game's page opens");
    check(row(simulation, "details-unavailable") && !row(simulation, "details-install")->enabled,
          "the fixture's GOG game can't be installed either");
}

// With GOG installs on: "Checking GOG…" until the details answer, then "Install…" with the size, or the reason a game
// can't be installed here (no Windows build) with no way to install it.
void gog_game_installs() {
    Simulation live({}, {}, ModelMode::Live);
    live.SetWallClock(1700000000);
    live.SetGogStoreEnabled(true);
    live.SetStoreInstalls(Store::kGog, true);
    live.UpdateVolumes({{"internal", "Console storage", true, 825'000'000'000ull, 512'000'000'000ull}}, "internal");
    live.UpdateAccount(gog(AuthState::SignedIn, "Synthetic GOG"));
    check(live.UpdateLibrary(gog_library({{1000000001, "GOG one"}, {1000000002, "GOG other"}})), "GOG's games load");
    check(live.action("details:" + playden::ToKey(GameId::Gog(1000000001))), "the GOG game's page opens");
    const auto* checking = row(live, "details-checking");
    check(checking && checking->title == "Checking GOG…", "Checking GOG… while its details are asked for");
    check(row(live, "details-install") && !row(live, "details-install")->enabled, "Install waits, disabled");
    for (const auto& item : live.view().rows) check(item.title.find("Steam") == std::string::npos, "nothing names Steam");
    live.UpdateAppDetails(GameId::Gog(1000000001), 700'000'000ull, 1'200'000'000ull, true);
    const auto* install = row(live, "details-install");
    check(install && install->enabled && install->title == "Install…" && install->action == "live-install",
          "Install… once the details answer");
    check(install->value == "1.2 GB", "with the install size");
    check(!row(live, "details-checking") && !row(live, "details-unavailable"), "no status row then");
    // GOG measures no exact size: the controller answers the page's size check as one that failed, and GOG's figure
    // stands, on the page and in the install sheet, which installs.
    const auto checks = live.TakeSizeChecks();
    check(!checks.empty(), "the page asks for the exact size");
    for (const auto& size_check : checks) live.UpdateMeasuredSize(size_check, false, true, {});
    check(row(live, "details-install") && row(live, "details-install")->value == "1.2 GB", "GOG's size stays");
    activate(live, "details-install");
    check(!live.state().navigation.modals.empty() && live.state().navigation.modals.back().id == "install",
          "the install sheet opens");
    for (const auto& item : live.view().rows) check(item.title.find("Steam") == std::string::npos &&
                                                    item.value.find("Steam") == std::string::npos &&
                                                    item.subtitle.find("Steam") == std::string::npos,
                                                    "the sheet names no Steam");
    activate(live, "install-confirm");
    const auto requests = live.TakeInstallRequests();
    check(requests.size() == 1 && requests[0].kind == InstallRequestKind::Install &&
              requests[0].game_id == GameId::Gog(1000000001),
          "Install queues the GOG game");
    // A game GOG can't install here: the reason, and Install is not offered.
    live.action("circle");
    check(live.action("details:" + playden::ToKey(GameId::Gog(1000000002))), "the other GOG game's page opens");
    live.UpdateAppDetails(GameId::Gog(1000000002), std::nullopt, std::nullopt, false, {}, {}, {}, {}, true,
                          "GOG has no Windows version of this game to install.");
    const auto* reason = row(live, "details-unavailable");
    check(reason && !reason->enabled && reason->title == "GOG has no Windows version of this game to install.",
          "the page says why");
    const auto* none = row(live, "details-install");
    check(!none || (!none->enabled && none->action.empty()), "Install is absent or disabled");
    check(!row(live, "details-checking"), "no longer checking");
    check(live.TakeInstallRequests().empty(), "nothing is installed");
    // A later answer that it installs clears the reason.
    live.UpdateAppDetails(GameId::Gog(1000000002), 10'000'000ull, 20'000'000ull, true);
    check(!row(live, "details-unavailable") && row(live, "details-install") && row(live, "details-install")->enabled,
          "an installable answer shows Install again");
    // A Steam game without a reason keeps its own text.
    live.UpdateAccount({AuthState::SignedIn, "123", "Synthetic account", {}, {}, true});
    check(live.UpdateLibrary({{playden::GameSummary{GameId::Steam(42), "Steam game", {}, {}, {}}}, false, {}, false, false, {}}),
          "Steam's games load");
    live.action("circle");
    check(live.action("details:" + playden::ToKey(GameId::Steam(42))), "the Steam game's page opens");
    check(row(live, "details-checking") && row(live, "details-checking")->title == "Checking Steam…", "Checking Steam…");
    live.UpdateAppDetails(GameId::Steam(42), std::nullopt, std::nullopt, false);
    check(row(live, "details-unavailable") && row(live, "details-unavailable")->title == "No Windows version to install",
          "Steam's own text");
}

// A GOG-only player's updates: GOG's saved check lists its installed game in Manage Updates, and the game's page
// offers Update… once GOG's details answer with one.
// A newer build whose files are all the same (only its version or manifest changed): the Update sheet says nothing
// downloads, not "Downloads , only the files that changed."
void update_sheet_zero_bytes() {
    const auto game = GameId::Gog(1000000001);
    constexpr std::uint64_t kAccount = 0x8000000000000abcull;
    Simulation live({}, {}, ModelMode::Live);
    live.SetWallClock(1700000000);
    live.SetGogStoreEnabled(true);
    live.SetStoreInstalls(Store::kGog, true);
    live.UpdateVolumes({{"internal", "Console storage", true, 825'000'000'000ull, 512'000'000'000ull}}, "internal");
    live.UpdateAccount(gog(AuthState::SignedIn, "Synthetic GOG"));
    check(live.UpdateLibrary(gog_library({{1000000001, "GOG one"}})), "GOG's game loads");
    live.UpdateInstalls({}, {{game, 1'000'000'000ull, "internal", true}});
    live.BeginUpdateCheckLoad(Store::kGog, kAccount);
    playden::SavedUpdateCheck saved;
    saved.checked_at = 1700000000 - 3600;
    saved.games[game] = {true, false, 0, 0, 7, true};
    live.ApplyUpdateCheck(Store::kGog, kAccount, saved);
    check(live.action("details:" + playden::ToKey(game)), "the page opens");
    live.UpdateAppDetails(game, 700'000'000ull, 1'200'000'000ull, true, {}, {}, {}, GameUpdate{true, false, 0, 0, 7, false});
    choose(live, "details-update");
    const auto& subtitle = live.view().subtitle;
    check(subtitle.find("Nothing to download.") != std::string::npos &&
              subtitle.find("Downloads ,") == std::string::npos,
          "a zero-byte update says nothing downloads");
}

void gog_updates() {
    const auto game = GameId::Gog(1000000001);
    constexpr std::uint64_t kAccount = 0x8000000000000abcull;
    Simulation live({}, {}, ModelMode::Live);
    live.SetWallClock(1700000000);
    live.SetGogStoreEnabled(true);
    live.SetStoreInstalls(Store::kGog, true);
    live.UpdateVolumes({{"internal", "Console storage", true, 825'000'000'000ull, 512'000'000'000ull}}, "internal");
    live.UpdateAccount(gog(AuthState::SignedIn, "Synthetic GOG"));
    check(live.UpdateLibrary(gog_library({{1000000001, "GOG one"}, {1000000002, "GOG other"}})), "GOG's games load");
    live.UpdateInstalls({}, {{game, 1'000'000'000ull, "internal", true}});
    live.BeginUpdateCheckLoad(Store::kGog, kAccount);
    playden::SavedUpdateCheck saved;
    saved.checked_at = 1700000000 - 3600;
    saved.games[game] = {true, false, 400'000'000ull, 400'000'000ull, 7, true};
    live.ApplyUpdateCheck(Store::kGog, kAccount, saved);
    check(live.state().update_check.loaded && live.state().update_check.games.count(game), "GOG's saved update is the model's");
    // Its page: GOG's details answer with the update the saved check knows.
    check(live.action("details:" + playden::ToKey(game)), "the GOG game's page opens");
    live.UpdateAppDetails(game, 700'000'000ull, 1'200'000'000ull, true, {}, {}, {},
                          GameUpdate{true, false, 0, 0, 7, false});
    const auto* update = row(live, "details-update");
    check(update && update->title == "Update…" && update->enabled, "the page offers Update…");
    const auto* note = row(live, "details-update-note");
    check(note && note->value == "400 MB", "with the size the saved check measured");
    // Manage Updates lists it; GOG was checked an hour ago, so opening asks nothing.
    live.action("circle");
    to_route(live, Route::Settings);
    choose(live, "settings-game-updates");
    check(live.state().navigation.route == Route::ManageGames && live.state().navigation.manage_tab == ManageTab::Updates,
          "Manage opens on Updates");
    check(row(live, "manage-toggle-" + playden::ToKey(game)) && !row(live, "manage-toggle-gog-1000000002"),
          "the installed GOG game with an update is listed");
    check(!live.TakeUpdateCheckRequest(Store::kGog) && !live.TakeUpdateCheckRequest(), "nothing is due");
    for (const auto& item : live.view().rows) check(item.subtitle.find("Steam") == std::string::npos, "nothing names Steam");
    check(live.view().subtitle.find("Steam") == std::string::npos, "the list's subtitle names no Steam");

    // Steam signs in beside it: Check for updates asks both, and the copy names both, then the one that failed.
    live.UpdateAccount({AuthState::SignedIn, "123", "Synthetic", {}, {}, false});
    live.BeginUpdateCheckLoad(123);
    live.ApplyUpdateCheck(123, std::nullopt);
    choose(live, "manage-check");
    check(live.TakeUpdateCheckRequest() && live.TakeUpdateCheckRequest(Store::kGog), "both stores are asked");
    check(live.view().subtitle == "Checking Steam and GOG…", "the list says it checks Steam and GOG");
    live.FinishUpdateCheck(false);
    live.FinishUpdateCheck(Store::kGog, true);
    check(live.view().subtitle.rfind("Couldn't check GOG", 0) == 0, "the list names GOG, which failed");
    check(row(live, "manage-toggle-" + playden::ToKey(game)), "GOG's saved update stays listed");

    // The GOG game's Update sheet: on its drive, the measured download, and its files go in place once it is closed.
    live.action("circle");
    check(live.action("details:" + playden::ToKey(game)), "the GOG game's page opens again");
    choose(live, "details-update");
    const auto& modals = live.state().navigation.modals;
    check(!modals.empty() && modals.back().id == "update", "Update… opens the update sheet");
    const auto& subtitle = live.view().subtitle;
    check(subtitle.find("A newer version of the game downloads. On Console storage.") == 0, "the sheet says what downloads, and where");
    check(subtitle.find("Downloads 400 MB, only the files that changed.") != std::string::npos, "with the measured size");
    check(subtitle.find("You can play until the update puts its files in place.") != std::string::npos, "and that it can be played");
    check(subtitle.find("Steam") == std::string::npos, "the sheet names no Steam");
    const auto* confirm = row(live, "update-confirm");
    check(confirm && confirm->enabled && confirm->value == "400 MB", "Download and install, with the size");
    // A newer build whose files are all the same (only its version changed): nothing to download, said so, not a blank.
    choose(live, "update-confirm");
    const auto requests = live.TakeInstallRequests();
    check(requests.size() == 1 && requests.front().kind == InstallRequestKind::Update && requests.front().game_id == game,
          "the GOG game's update is queued");
}

// An installed Epic game whose build carries languages (#1484): Game actions offers Language…, with the installed one
// ticked and each language's size; another language queues one language change; the installed one asks for nothing; a
// game of one language, or a Steam game, has no row.
void epic_change_language() {
    const auto game = playden::GameId{Store::kEpic, "025bf6c6f8f54e9ba1853e2a81dfd896"};
    const auto single = playden::GameId{Store::kEpic, "125bf6c6f8f54e9ba1853e2a81dfd896"};
    Simulation live({}, {}, ModelMode::Live);
    live.SetWallClock(1700000000);
    live.SetEpicStoreEnabled(true);
    live.SetStoreInstalls(Store::kEpic, true);
    live.UpdateVolumes({{"internal", "Console storage", true, 825'000'000'000ull, 512'000'000'000ull}}, "internal");
    AccountUpdate epic_account;
    epic_account.authentication = AuthState::SignedIn;
    epic_account.id = "0123456789abcdef0123456789abcdef";
    epic_account.display_name = "Synthetic Epic";
    epic_account.store = Store::kEpic;
    live.UpdateAccount(epic_account);
    LibraryUpdate update{{playden::GameSummary{game, "Kerbal", {}, {}, {}}, playden::GameSummary{single, "Solo", {}, {}, {}}},
                         false, {}, false, false, {}};
    update.source = Store::kEpic;
    check(live.UpdateLibrary(update), "Epic's games load");
    LiveInstalledGame installed{game, 5'000'000'000ull, "internal", true, 0};
    installed.language = "german";
    LiveInstalledGame solo{single, 1'000'000'000ull, "internal", true, 0};
    live.UpdateInstalls({}, {installed, solo});
    GameVersion version{"public", "", 0, 0, 5'000'000'000ull, 5'000'000'000ull, {}};
    version.languages = {{"english", 4'900'000'000ull, 4'900'000'000ull}, {"german", 5'000'000'000ull, 5'000'000'000ull},
                         {"japanese", 5'100'000'000ull, 5'100'000'000ull}};
    live.UpdateAppDetails(game, 5'000'000'000ull, 5'000'000'000ull, true, {"english", "german", "japanese"}, {}, {version});
    live.UpdateAppDetails(single, 1'000'000'000ull, 1'000'000'000ull, true, {});
    const auto open_game_actions = [&](playden::GameId id) {
        while (!live.state().navigation.modals.empty()) live.action("circle");
        if (live.state().navigation.route == Route::Details) live.action("circle");
        check(live.action("details:" + playden::ToKey(id)), "the Epic game's page opens");
        choose(live, "details-more");
    };

    open_game_actions(single);
    check(!row(live, "change-language"), "a build of one language has no Language row");

    open_game_actions(game);
    const auto* language = row(live, "change-language");
    check(language && language->enabled && language->value == "German", "Game actions offers Language… with German");
    choose(live, "change-language");
    check(live.view().surface == "change-language" && live.view().title == "Language", "the row opens the sheet");
    const auto* german = row(live, "change-language-german");
    const auto* english = row(live, "change-language-english");
    check(german && german->kind == RowKind::Choice && german->selected, "the installed language is ticked");
    check(english && !english->selected && english->value == "4.9 GB", "another language shows its size");
    check(live.view().subtitle.find("deletes the other languages' files") != std::string::npos, "the sheet says what happens");

    choose(live, "change-language-german");
    check(live.TakeInstallRequests().empty(), "the installed language asks for nothing");

    open_game_actions(game);
    choose(live, "change-language");
    choose(live, "change-language-english");
    const auto requests = live.TakeInstallRequests();
    check(requests.size() == 1 && requests[0].kind == InstallRequestKind::ChangeLanguage && requests[0].game_id == game &&
              requests[0].language == "english",
          "another language queues the change");
    check(live.state().navigation.modals.empty() && live.state().navigation.route == Route::Details, "back on the game's page");
}

// An installed EA game whose build carries languages: Game actions offers Language… as for Epic, and another language
// queues one language change.
void ea_change_language() {
    const auto game = GameId::Ea("1039093");
    Simulation live({}, {}, ModelMode::Live);
    live.SetWallClock(1700000000);
    live.SetEaStoreEnabled(true);
    live.SetStoreInstalls(Store::kEa, true);
    live.UpdateVolumes({{"internal", "Console storage", true, 825'000'000'000ull, 512'000'000'000ull}}, "internal");
    AccountUpdate account;
    account.store = Store::kEa;
    account.authentication = AuthState::SignedIn;
    account.id = "00000000000000aa";
    account.display_name = "Synthetic Pilot";
    live.UpdateAccount(account);
    LibraryUpdate update;
    update.source = Store::kEa;
    update.games = {{game, "Titanfall 2"}};
    update.cache_available = true;
    check(live.UpdateLibrary(std::move(update)), "EA's games load");
    LiveInstalledGame installed{game, 70'000'000'000ull, "internal", true, 0};
    installed.language = "french";
    live.UpdateInstalls({}, {installed});
    GameVersion version{"public", "", 0, 0, 56'000'000'000ull, 70'000'000'000ull, {}};
    version.languages = {{"english", 56'000'000'000ull, 70'000'000'000ull}, {"french", 56'000'000'000ull, 70'100'000'000ull}};
    live.UpdateAppDetails(game, 56'000'000'000ull, 70'100'000'000ull, true, {"english", "french"}, {}, {version});
    check(live.action("details:" + playden::ToKey(game)), "the EA game's page opens");
    choose(live, "details-more");
    const auto* language = row(live, "change-language");
    check(language && language->enabled && language->value == "French", "Game actions offers Language… with French");
    choose(live, "change-language");
    choose(live, "change-language-english");
    const auto requests = live.TakeInstallRequests();
    check(requests.size() == 1 && requests[0].kind == InstallRequestKind::ChangeLanguage && requests[0].game_id == game &&
              requests[0].language == "english",
          "another language queues the change");
}

// Manage DLC of an installed GOG game: its owned DLC from the details, as its install record holds them; a toggle says
// what changes without naming Steam, and Apply queues one DLC change with every GOG DLC to leave out. Offline, the change
// still queues; signed out of GOG, the row waits for the sign-in; a GOG game whose record isn't read has no row.
void gog_manage_dlc() {
    const auto game = GameId::Gog(1000000001), unread = GameId::Gog(1000000002);
    const auto a = GameId::Gog(1000000011), b = GameId::Gog(1000000012), c = GameId::Gog(1000000013);
    Simulation live({}, {}, ModelMode::Live);
    live.SetWallClock(1700000000);
    live.SetGogStoreEnabled(true);
    live.SetStoreInstalls(Store::kGog, true);
    live.UpdateVolumes({{"internal", "Console storage", true, 825'000'000'000ull, 512'000'000'000ull}}, "internal");
    live.UpdateAccount(gog(AuthState::SignedIn, "Synthetic GOG"));
    check(live.UpdateLibrary(gog_library({{1000000001, "GOG one"}, {1000000002, "GOG unread"}})), "GOG's games load");
    // A is installed, C was turned off at install, B was bought since.
    LiveInstalledGame installed{game, 1'000'000'000ull, "internal", true, 0};
    installed.dlc_known = true;
    installed.installed_dlc = {a};
    installed.excluded_dlc = {c};
    LiveInstalledGame not_read{unread, 1'000'000'000ull, "internal", true, 0};
    live.UpdateInstalls({}, {installed, not_read});
    const std::vector<GameDlc> dlc{{a, "Art Book", 40'000'000, 50'000'000, false},
                                   {b, "Campaign", 200'000'000, 300'000'000, false},
                                   {c, "Texture Pack", 100'000'000, 120'000'000, false}};
    live.UpdateAppDetails(game, 700'000'000ull, 1'200'000'000ull, true, {}, dlc);
    live.UpdateAppDetails(unread, 700'000'000ull, 1'200'000'000ull, true, {}, dlc);
    const auto open_game_actions = [&](GameId id) {
        while (!live.state().navigation.modals.empty()) live.action("circle");
        if (live.state().navigation.route == Route::Details) live.action("circle");
        check(live.action("details:" + playden::ToKey(id)), "the GOG game's page opens");
        choose(live, "details-more");
    };
    const auto no_steam = [&](const char* what) {
        for (const auto& item : live.view().rows)
            check(item.title.find("Steam") == std::string::npos && item.subtitle.find("Steam") == std::string::npos &&
                      item.value.find("Steam") == std::string::npos,
                  what);
    };

    open_game_actions(unread);
    check(!row(live, "manage-dlc"), "a GOG game whose record isn't read has no Manage DLC");

    open_game_actions(game);
    const auto* manage = row(live, "manage-dlc");
    check(manage && manage->enabled && manage->value == "1 of 3", "Game actions offers Manage DLC with what is installed");
    choose(live, "manage-dlc");
    check(live.view().surface == "manage-dlc" && live.view().title == "Manage DLC", "the row opens the sheet");
    check(row(live, "heading-manage-dlc-installed") && row(live, "heading-manage-dlc-other"), "Installed, then Not installed");
    check(row(live, "heading-manage-dlc-installed")->title == "Installed" &&
              row(live, "heading-manage-dlc-other")->title == "Not installed",
          "the headings say so");
    const auto* on = row(live, "manage-dlc-gog-1000000011");
    const auto* off = row(live, "manage-dlc-gog-1000000012");
    check(on && on->kind == RowKind::Toggle && on->selected && on->title == "Art Book", "the installed DLC starts on");
    check(off && off->kind == RowKind::Toggle && !off->selected && off->value == "300 MB", "a DLC bought since starts off");
    check(row(live, "manage-dlc-gog-1000000013") && !row(live, "manage-dlc-gog-1000000013")->selected,
          "the DLC turned off at install stays off");
    no_steam("the sheet names no Steam");

    choose(live, "manage-dlc-gog-1000000011");
    choose(live, "manage-dlc-gog-1000000012");
    check(live.view().surface == "manage-dlc", "a toggle keeps the sheet open");
    check(row(live, "manage-dlc-gog-1000000011")->subtitle == "Its files are deleted", "turning one off says what happens");
    check(row(live, "manage-dlc-gog-1000000012")->subtitle == "Downloads", "turning one on says what happens");
    const auto* apply = row(live, "manage-dlc-apply");
    check(apply && apply->enabled && apply->subtitle == "Runs in Queue", "Apply is ready");
    no_steam("the changed sheet names no Steam");
    check(live.TakeInstallRequests().empty(), "toggling asks for nothing");
    choose(live, "manage-dlc-apply");
    const auto requests = live.TakeInstallRequests();
    check(requests.size() == 1 && requests[0].kind == InstallRequestKind::ChangeDlc && requests[0].game_id == game &&
              (requests[0].excluded_dlc == std::vector<GameId>{a, c}) &&
              requests[0].install_bytes == std::optional<std::uint64_t>(300'000'000),
          "Apply asks for the whole choice with GOG IDs and reserves what turns on");
    check(live.state().navigation.modals.empty() && live.state().navigation.route == Route::Details, "back on the game's page");

    // Its change in Queue, and its end, name no store.
    LiveInstallJob change;
    change.game_id = game;
    change.state = JobState::Downloading;
    change.update = true;
    change.dlc_change = true;
    live.UpdateInstalls({change}, {installed, not_read});
    const auto job = std::find_if(live.state().jobs.begin(), live.state().jobs.end(), [&](const Job& value) { return value.game_id == game; });
    check(job != live.state().jobs.end() && job->stage_text == "Changing DLC", "Queue names the DLC change");
    installed.installed_dlc = {b};
    installed.excluded_dlc = {a, c};
    live.UpdateInstalls({}, {installed, not_read});
    check(std::any_of(live.state().notices.begin(), live.state().notices.end(),
                      [](const auto& notice) { return notice.message == "DLC changed"; }),
          "its end says the DLC changed");

    // With a pending update the change comes with it.
    live.UpdateAppDetails(game, 700'000'000ull, 1'200'000'000ull, true, {}, dlc, {}, GameUpdate{true, false, 0, 0, 7, false});
    open_game_actions(game);
    choose(live, "manage-dlc");
    choose(live, "manage-dlc-gog-1000000011");
    check(row(live, "manage-dlc-apply")->subtitle == "With the game's update", "Apply says the update comes with it");

    // Offline keeps the GOG session: Manage DLC stays, and the change waits in Queue.
    live.UpdateAccount(gog(AuthState::Offline, "Synthetic GOG"));
    open_game_actions(game);
    manage = row(live, "manage-dlc");
    check(manage && manage->enabled, "Manage DLC stays while GOG is offline");
    choose(live, "manage-dlc");
    check(live.view().surface == "manage-dlc", "and opens");
    choose(live, "manage-dlc-gog-1000000011");
    choose(live, "manage-dlc-apply");
    const auto offline = live.TakeInstallRequests();
    check(offline.size() == 1 && offline[0].kind == InstallRequestKind::ChangeDlc && offline[0].game_id == game,
          "Apply queues the change while GOG is offline");

    // Signed out of GOG: the game stays, and the change waits for the sign-in.
    live.UpdateAccount(gog(AuthState::SigningOut, "Synthetic GOG"));
    live.UpdateAccount(gog(AuthState::SignedOut));
    check(listed(live, game), "the installed GOG game stays listed");
    open_game_actions(game);
    manage = row(live, "manage-dlc");
    check(manage && !manage->enabled && manage->subtitle == "Sign in to GOG.", "Manage DLC waits for the GOG sign-in");
    check(live.action("focus:manage-dlc") && (live.action("cross"), live.view().surface != "manage-dlc"),
          "and doesn't open");
}

// The Steam-only places, for a player with only GOG: Friends asks for Steam, Online rows stay hidden, GOG games have
// no Cloud saves row, and the download servers ask for Steam to test.
void steam_only_places() {
    namespace rt = playden::runtime;
    rt::SetOnlineSteamEnabled(true);
    {
        Simulation live({}, {}, ModelMode::Live);
        live.SetWallClock(1700000000);
        live.SetGogStoreEnabled(true);
        live.UpdateAccount({AuthState::SignedOut, {}, {}, {}, {}, true});
        live.UpdateAccount(gog(AuthState::SignedIn, "Synthetic GOG"));
        check(live.UpdateLibrary(gog_library({{1000000001, "GOG one"}})), "GOG's games load");
        live.UpdateFriends({}, false, true);
        to_route(live, Route::Friends);
        const auto* empty = row(live, "friends-empty");
        check(empty && empty->title == "Sign in to Steam to see your friends.", "Friends asks for Steam");
        live.UpdateVolumes({{"internal", "Console storage", true, 825'000'000'000ull, 512'000'000'000ull}}, "internal");
        live.UpdateInstalls({}, {{GameId::Gog(1000000001), 1024, "internal", true}});
        LiveRuntimeGame runtime;
        runtime.game_id = GameId::Gog(1000000001);
        runtime.status = "Ready";
        runtime.ready = runtime.prepared = runtime.has_title = runtime.can_play = true;
        live.UpdateRuntime(RuntimeState::Ready, {runtime});
        check(live.action("details:" + playden::ToKey(GameId::Gog(1000000001))), "the installed GOG game's page opens");
        check(row(live, "details-play") && !row(live, "details-cloud"), "an installed GOG game has no Cloud saves row");
        for (const auto& item : live.view().rows)
            check(item.key.rfind("friends-", 0) != 0 && item.key != "details-invite", "no Steam friends rows on a GOG game");
        to_route(live, Route::Settings);
        choose(live, "settings-download-server");
        const auto* test = row(live, "download-server-test");
        check(test && test->subtitle == "Sign in to Steam to test servers.", "the download servers ask for Steam");
    }
    rt::SetOnlineSteamEnabled(false);
    {
        Simulation live({}, {}, ModelMode::Live);
        live.SetGogStoreEnabled(true);
        live.UpdateAccount({AuthState::SignedOut, {}, {}, {}, {}, true});
        live.UpdateAccount(gog(AuthState::SignedIn, "Synthetic GOG"));
        to_route(live, Route::Settings);
        check(!row(live, "settings-steam-online-notice"), "without online-steam, no Online rows");
    }
}

// Each GOG scenario loads with the GOG view, and the scenario picker lists them.
void gog_scenarios(const std::filesystem::path& fixtures) {
    Simulation simulation(fixtures, {});
    check(simulation.scenario("gog-signed-out") && simulation.GogStoreEnabled() &&
              simulation.state().navigation.route == Route::Startup && row(simulation, "startup-gog"),
          "gog-signed-out: Startup with Sign in to GOG");
    check(simulation.scenario("gog-sign-in") && dialog(simulation), "gog-sign-in: the dialog");
    check(dialog(simulation)->link == "http://192.168.0.2:7031/gog#00000000000000000000000000000000" &&
              dialog(simulation)->link_caption == "http://192.168.0.2:7031/gog" && row(simulation, "gog-stay"),
          "gog-sign-in: the QR code, its caption without the token");
    check(simulation.scenario("gog-library") && simulation.state().navigation.route == Route::Library &&
              simulation.state().library.scope == "gog" && simulation.state().account().authentication == AuthState::SignedIn &&
              simulation.state().account(Store::kGog).authentication == AuthState::SignedIn,
          "gog-library: both stores signed in, the GOG scope");
    const auto visible = simulation.visible_games();
    check(!visible.empty() && std::all_of(visible.begin(), visible.end(), [](const Game* game) {
              return game->id.store == Store::kGog && !game->cover_key.empty();
          }), "gog-library: GOG games with fixture art");
    check(simulation.state().games.size() > visible.size(), "gog-library: Steam's games too");
    const auto scopes = library_rail_scopes(simulation.state());
    check(std::find(scopes.begin(), scopes.end(), "gog") != scopes.end(), "gog-library: the GOG scope is in the rail");
    check(simulation.scenario("library-stores") && simulation.state().library.scope == "all" &&
              library_store_scopes(simulation.state()) == std::vector<std::string>{"steam", "gog", "imported"},
          "library-stores: All, with Steam, GOG and Imported in the rail");
    simulation.action("route:settings");
    check(simulation.action("focus:settings-scenarios") && simulation.action("cross"), "the scenario picker opens");
    const auto& picker = simulation.state().navigation.modals.back().action_keys;
    for (const char* name : {"scenario-gog-signed-out", "scenario-gog-sign-in", "scenario-gog-library", "scenario-library-stores"})
        check(std::find(picker.begin(), picker.end(), name) != picker.end(), "the picker lists the GOG scenarios");
}

// The EA store (ea-store line): a row under Stores that opens the EA publisher account's sheet, since its sign-in is
// that account's; its games in the Library with their own rail and Store filter; signed out, they leave; installed
// ones never join a Manage list (EA installs nothing yet).
void ea_store_section() {
    Simulation live({}, {}, ModelMode::Live);
    live.SetWallClock(1700000000);
    live.SetEaStoreEnabled(true);
    check(live.EaStoreEnabled() && !live.StoreInstalls(Store::kEa), "EA on, without installs");
    live.UpdateAccount({AuthState::SignedIn, "123", "Synthetic account", {}, {}, true});
    to_route(live, Route::Settings);
    check(stores(live) == "settings-heading-stores|Stores|Accounts||||0\n"
                          "settings-account|Steam|Accounts|Steam connected|Synthetic account|account|1\n"
                          "settings-store-ea|EA|Accounts|Sign in under Publishers||publisher-account:ea|1\n"
                          "settings-title-store|Store name in PS5 titles|Accounts|Name game titles like \"Half-Life 2 (Steam)\". "
                          "Prepared games change with their next Update.||toggle-title-store|1\n",
          "EA's row names where to sign in, and opens the publisher account");
    AccountUpdate restoring;
    restoring.store = Store::kEa;
    restoring.authentication = AuthState::Restoring;
    live.UpdateAccount(restoring);
    check(row(live, "settings-store-ea")->subtitle == "Restoring your sign-in…", "EA restoring");
    AccountUpdate signed_in;
    signed_in.store = Store::kEa;
    signed_in.authentication = AuthState::SignedIn;
    signed_in.id = "00000000000000aa";
    signed_in.display_name = "Synthetic Pilot";
    live.UpdateAccount(signed_in);
    check(row(live, "settings-store-ea")->subtitle == "Signed in" && row(live, "settings-store-ea")->value == "Synthetic Pilot",
          "EA signed in, by its account's name");

    // Its games join the Library, with their own rail beside Steam's and their own Store filter choice.
    LibraryUpdate steam;
    steam.games = {{GameId::Steam(220), "Half-Life 2"}};
    steam.cache_available = true;
    live.UpdateLibrary(std::move(steam));
    LibraryUpdate ea;
    ea.source = Store::kEa;
    ea.games = {{GameId::Ea("1039093"), "Titanfall 2"}, {GameId::Ea("196216"), "Battlefield V"}};
    ea.cache_available = true;
    live.UpdateLibrary(std::move(ea));
    check(live.state().games.size() == 3, "EA's games listed beside Steam's");
    check((library_store_scopes(live.state()) == std::vector<std::string>{"steam", "ea"}), "an EA rail after Steam's");
    check((library_filter_stores(live.state()) == std::vector<std::string>{"steam", "ea"}), "EA in the Store filter");

    // Signed out (under Publishers: the controller signs the store out): its games leave, Steam's stay.
    AccountUpdate signing_out = signed_in;
    signing_out.authentication = AuthState::SigningOut;
    live.UpdateAccount(signing_out);
    AccountUpdate signed_out;
    signed_out.store = Store::kEa;
    signed_out.authentication = AuthState::SignedOut;
    live.UpdateAccount(signed_out);
    check(live.state().games.size() == 1 && live.state().games[0].id == GameId::Steam(220), "EA's games leave at sign-out");
    check(row(live, "settings-store-ea")->subtitle == "Sign in under Publishers", "EA signed out");
    // An expiry keeps them.
    live.UpdateAccount(signed_in);
    LibraryUpdate again;
    again.source = Store::kEa;
    again.games = {{GameId::Ea("1039093"), "Titanfall 2"}};
    again.cache_available = true;
    live.UpdateLibrary(std::move(again));
    AccountUpdate expired;
    expired.store = Store::kEa;
    expired.authentication = AuthState::Expired;
    expired.error = "EA sign-in expired. Sign in again under Settings › Accounts › Publishers.";
    live.UpdateAccount(expired);
    check(live.state().games.size() == 2, "an expiry keeps EA's games");
    check(row(live, "settings-store-ea")->subtitle == expired.error, "the expiry says where to sign in again");

    // Off (no ea-store line): no row.
    Simulation off({}, {}, ModelMode::Live);
    off.UpdateAccount({AuthState::SignedIn, "123", "Synthetic account", {}, {}, true});
    to_route(off, Route::Settings);
    check(row(off, "settings-store-ea") == nullptr, "line off: no EA row");
}

}  // namespace gog_view

// #536: Steam collections and GOG tags in the Library rail, read-only. Cross opens a store, Left closes it, Right
// still goes to the grid; the chosen collection is saved with the profile; the collection sheets never list them.
void store_collections_rail(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    using namespace playden::homebrew;
    std::string chosen;
    {
        Simulation simulation(fixtures, profile);
        check(simulation.scenario("library-stores") && !simulation.state().store_collections.empty(),
              "library-stores: Steam collections and GOG tags");
        const auto focus = [&] { return simulation.state().navigation.focus_key; };
        const auto legend = [&](const std::string& value) {
            const auto& legends = simulation.view().legends;
            return std::find(legends.begin(), legends.end(), value) != legends.end();
        };
        simulation.action("left");
        while (focus() != "rail-all") simulation.action("left");
        for (int step = 0; step < 3; ++step) simulation.action("down");
        check(focus() == "rail-store-steam" && legend("Cross Open") && !legend("Left Close Steam"),
              "Down from Hidden: the closed Steam store, Cross opens it");
        check(simulation.action("right") && !simulation.state().navigation.library_rail_focused,
              "Right on a closed store goes to the grid, as today");
        simulation.action("left");
        while (!simulation.state().navigation.library_rail_focused) simulation.action("left");
        while (focus() != "rail-store-steam") simulation.action(focus() == "rail-all" || focus() == "rail-installed" ||
                                                                       focus() == "rail-favorites" || focus() == "rail-hidden"
                                                                   ? "down" : "up");
        simulation.action("cross");
        check(focus() == "rail-steam" && library_rail_open_store(simulation.state()) == "steam" &&
                  simulation.state().library.scope == "all" && legend("Cross Show") && legend("Left Close Steam"),
              "Cross opens Steam and focuses All Steam games, the scope unchanged");
        simulation.action("cross");
        check(simulation.state().library.scope == "steam" && !simulation.state().navigation.library_rail_focused,
              "Cross on All Steam games shows Steam's games");
        simulation.action("left");
        while (!simulation.state().navigation.library_rail_focused) simulation.action("left");
        check(focus() == "rail-steam", "Left from the grid returns to All Steam games, Steam open");
        simulation.action("left");
        check(focus() == "rail-store-steam" && library_rail_open_store(simulation.state()).empty(),
              "Left closes Steam and focuses it");
        simulation.action("cross");
        simulation.action("up");
        check(focus() == "rail-store-steam" && legend("Cross Close"), "Up from All Steam games: the open store");
        simulation.action("cross");
        check(focus() == "rail-store-steam" && library_rail_open_store(simulation.state()).empty() &&
                  legend("Cross Open"),
              "Cross on the open store closes it");
        simulation.action("cross");
        simulation.action("down");
        check(focus().rfind("rail-steam-collection:", 0) == 0, "Down from All Steam games: the first collection");
        chosen = focus().substr(5);
        simulation.action("cross");
        check(simulation.state().library.scope == chosen && !simulation.state().navigation.library_rail_focused &&
                  !simulation.visible_games().empty(),
              "Cross shows the collection");
        // GOG opens and Steam closes: one store at a time.
        simulation.action("left");
        while (!simulation.state().navigation.library_rail_focused) simulation.action("left");
        simulation.action("left");
        simulation.action("down");
        check(focus() == "rail-store-gog", "GOG follows the closed Steam store");
        simulation.action("cross");
        check(library_rail_open_store(simulation.state()) == "gog" && focus() == "rail-gog",
              "Cross opens GOG at All GOG games");
        const auto keys = library_rail_scopes(simulation.state());
        check(std::find(keys.begin(), keys.end(), "steam") == keys.end() &&
                  std::find(keys.begin(), keys.end(), "store-steam") != keys.end(),
              "Steam is closed while GOG is open");
        // Read-only: the collection sheets (a game's Options › Collections, then Manage) list Playden's collections only.
        simulation.action("right");
        check(!simulation.state().navigation.library_rail_focused && simulation.action("options") &&
                  simulation.action("focus:collection") && simulation.action("cross") &&
                  !simulation.state().navigation.modals.empty() &&
                  simulation.state().navigation.modals.back().id == "collections",
              "a game's Collections sheet opens");
        const auto only_playden = [&] {
            const auto& actions = simulation.state().navigation.modals.back().action_keys;
            return std::none_of(actions.begin(), actions.end(), [](const std::string& key) {
                return key.find("steam-collection:") != std::string::npos || key.find("gog-tag:") != std::string::npos ||
                       key.find("uc-fixture") != std::string::npos;
            });
        };
        check(only_playden(), "the Collections sheet never lists a store collection");
        check(simulation.action("focus:collection-manage") && simulation.action("cross") &&
                  simulation.state().navigation.modals.back().id == "collections-manage" && only_playden(),
              "nor the Manage sheet (no Rename, Pin or Delete)");
    }
    {
        Simulation simulation(fixtures, profile);
        check(simulation.state().library.scope == chosen, "the chosen Steam collection survives a profile save and load");
        check(library_rail_open_store(simulation.state()) == "steam", "and its store opens with the Library");
    }
}

// #536: a store collection's row leaves the rail with its last library game; a focused one hands the focus to its
// store, with the matching index.
void store_collection_row_follows_the_library() {
    using namespace playden::homebrew;
    using namespace gog_view;
    Simulation live({}, {}, ModelMode::Live);
    live.SetWallClock(1700000000);
    live.SetGogStoreEnabled(true);
    live.UpdateAccount({AuthState::SignedIn, "123", "Synthetic account", {}, {}, true});
    const auto steam = [](std::vector<std::uint32_t> apps) {
        LibraryUpdate update{{}, false, {}, false, false, {}};
        for (std::uint32_t app : apps)
            update.games.push_back(playden::GameSummary{GameId::Steam(app), "Steam " + std::to_string(app), {}, {}, {}});
        return update;
    };
    check(live.UpdateLibrary(steam({42, 43})), "Steam's games load");
    live.UpdateAccount(gog(AuthState::SignedIn, "Synthetic GOG"));
    check(live.UpdateLibrary(gog_library({{1000000001, "GOG one"}})), "GOG's games load");
    live.UpdateStoreCollections(Store::kSteam, {{"uc-a", "Alpha", {GameId::Steam(42)}},
                                                {"uc-b", "Beta", {GameId::Steam(43)}},
                                                {"srm-c", "Shortcuts", {GameId::Steam(4242)}}});
    const auto keys = [&] { return library_rail_scopes(live.state()); };
    const auto has = [&](const std::string& key) {
        const auto list = keys();
        return std::find(list.begin(), list.end(), key) != list.end();
    };
    to_route(live, Route::Library);
    const auto focus = [&] { return live.state().navigation.focus_key; };
    live.action("left");
    while (!live.state().navigation.library_rail_focused) live.action("left");
    while (focus() != "rail-store-steam") live.action("down");
    live.action("cross");
    live.action("down");
    check(focus() == "rail-steam-collection:uc-a" && !has("steam-collection:srm-c"),
          "Steam open: Alpha under All Steam games, the shortcuts-only collection left out");
    check(live.UpdateLibrary(steam({43})), "Alpha's only game leaves the library");
    const auto list = keys();
    const auto store = std::find(list.begin(), list.end(), "store-steam");
    check(!has("steam-collection:uc-a") && focus() == "rail-store-steam" && live.state().navigation.library_rail_focused &&
              store != list.end() && live.state().navigation.selected_index == static_cast<int>(store - list.begin()),
          "its row leaves the rail and the focus moves to Steam, with Steam's index");
    check(live.UpdateLibrary(steam({42, 43})) && has("steam-collection:uc-a") && focus() == "rail-store-steam",
          "the game comes back: so does the row, and the focus stays");
}

int main(int argc, char** argv) {
    check(argc == 2, "fixture directory argument is required");
    const std::filesystem::path fixtures(argv[1]);
    const auto profile = temp_profile();
    auto clean = [&] { std::error_code error; std::filesystem::remove(profile, error); };
    clean();
    synthetic_download_servers(fixtures, profile);
    synthetic_update_track(fixtures, profile);
    clean();
    leftover_titles_simulation_uses_controller_navigation(fixtures, profile);
    fixture_game_menus(fixtures, profile);
    clean();
    t01_authentication_ignores_late_approval(fixtures, profile);
    account_update_by_store();
    rows_follow_store_traits(profile);
    gog_view::line_off_views_unchanged();
    gog_view::stores_section();
    gog_view::ea_store_section();
    gog_view::settings_headings_name_rows(fixtures, profile);
    gog_view::sign_in_dialog();
    gog_view::gog_only_start();
    gog_view::sign_out_and_expiry();
    gog_view::gog_scope();
    gog_view::gog_game_page(fixtures);
    gog_view::gog_game_installs();
    gog_view::steam_only_places();
    gog_view::gog_updates();
    gog_view::update_sheet_zero_bytes();
    gog_view::gog_manage_dlc();
    gog_view::epic_change_language();
    gog_view::ea_change_language();
    clean();
    gog_view::gog_scenarios(fixtures);
    clean();
    publisher_sign_in_scenarios(fixtures, profile);
    clean();
    t02_focus_and_nested_modal_restoration(fixtures, profile);
    clean();
    t03_search_filters_and_focus_reconciliation(fixtures, profile);
    clean();
    t03_circle_leaves_an_applied_search(fixtures, profile);
    clean();
    t04_organization_persists_without_deleting_games(fixtures, profile);
    clean();
    t05_install_rechecks_storage_and_submits_once(fixtures, profile);
    clean();
    t06_queue_transitions_are_single_active_and_safe(fixtures, profile);
    clean();
    t07_interruption_and_verification_recovery(fixtures, profile);
    clean();
    t08_nested_settings_restore_openers(fixtures, profile);
    clean();
    t08b_settings_sheet_rules(fixtures, profile);
    settings_revision_exhaustion_preserves_record(fixtures, profile);
    controller_layout_replaces_rows(fixtures, profile);
    controller_panel(fixtures, profile);
    controller_layout_my_templates(fixtures, profile);
    controller_touchpad_hold_template(fixtures, profile);
    clean();
    controller_layout_editor(fixtures, profile);
    settings_sheet_details(fixtures, profile);
    settings_save_failure_does_not_claim_success(fixtures, profile);
    clean();
    community_recipes_chooser(fixtures, profile);
    clean();
    community_recipes_imported(fixtures, profile);
    community_recipes_search_and_link(fixtures, profile);
    community_old_share_is_the_steam_games(fixtures, profile);
    reset_keeps_the_imported_program(fixtures, profile);
    settings_summary_lists_changes(fixtures, profile);
    clean();
    community_recipes_one_base(fixtures, profile);
    clean();
    community_recipes_switch(fixtures, profile);
    clean();
    community_recipes_install(fixtures, profile);
    steam_library_folder_defaults(fixtures, profile);
    clean();
    community_recipes_updates_and_fallback(fixtures, profile);
    clean();
    community_sharing(fixtures, profile);
    clean();
    my_presets_chooser(fixtures, profile);
    clean();
    my_presets_game_settings(fixtures, profile);
    clean();
    t52_recipe_values_in_game_settings(fixtures, profile);
    clean();
    t09_uninstall_and_reset_preserve_declared_data(fixtures, profile);
    clean();
    t10_session_failure_running_stop_and_crash(fixtures, profile);
    clean();
    t11_preferences_failure_and_controller_modal_recovery(fixtures, profile);
    clean();
    t12_stress_dataset_keeps_logical_focus(fixtures, profile);
    clean();
    family_sharing_scenario_marks_shared_games(fixtures, profile);
    clean();
    game_update_scenarios(fixtures, profile);
    clean();
    t13_settings_sections_rail(fixtures, profile);
    t13_settings_links_land_in_their_section(fixtures, profile);
    clean();
    t14_tab_bar_from_the_top_of_a_page(fixtures, profile);
    clean();
    friends_hidden_without_online_steam(fixtures, profile);
    clean();
    friends_tab_join_and_invite(fixtures, profile);
    clean();
    online_section_in_game_settings(fixtures, profile);
    clean();
    t15_password_sign_in(fixtures, profile);
    clean();
    t16_system_keyboard_text(fixtures, profile);
    clean();
    t17_import_sheet(fixtures, profile);
    clean();
    t18_imported_game_page(fixtures, profile);
    clean();
    public_contract_and_snapshot(fixtures, profile);
    clean();
    store_collections_rail(fixtures, profile);
    store_collection_row_follows_the_library();
    std::error_code error;
    std::filesystem::remove_all(profile.parent_path(), error);
    std::cout << "homebrew_simulation_test passed\n";
}
