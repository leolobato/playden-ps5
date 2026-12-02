// homebrew_drm_notices_test.cpp - DRM, anti-tamper and anti-cheat notices on a game's page (#1418).
// Copyright (c) 2026 Playden contributors
// SPDX-License-Identifier: MIT
#include "homebrew/simulation.hpp"
#include "library/store.h"
#include "runtime/game_settings.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <unistd.h>
#include "steam_id.h"

using namespace playden::homebrew;

namespace {

void check(bool okay, const char* message) {
    if (!okay) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}

const ViewRow* find_row(const Simulation& model, const std::string& key) {
    const auto& rows = model.view().rows;
    const auto found = std::find_if(rows.begin(), rows.end(), [&](const ViewRow& row) { return row.key == key; });
    return found == rows.end() ? nullptr : &*found;
}

bool context_has(const Simulation& model, const std::string& key) {
    if (model.state().navigation.modals.empty() || model.state().navigation.modals.back().id != "context") return false;
    const auto& keys = model.state().navigation.modals.back().action_keys;
    return std::find(keys.begin(), keys.end(), key) != keys.end();
}

std::vector<std::string> context_keys(const Simulation& model) {
    return model.state().navigation.modals.empty() ? std::vector<std::string>{}
                                                   : model.state().navigation.modals.back().action_keys;
}

void open_more(Simulation& model) {
    check(model.action("focus:details-more") && model.action("cross"), "More opens");
    check(model.view().surface == "context", "More is Game actions");
}

void open_sheet(Simulation& model) {
    check(model.action("focus:drm-notices") && model.action("cross"), "the DRM and anti-cheat row opens its sheet");
    check(model.view().surface == "drm-notices", "the sheet is open");
}

Simulation fixture(const std::filesystem::path& fixtures, const std::filesystem::path& profile, const char* scenario) {
    std::filesystem::remove(profile);
    Simulation model(fixtures, profile);
    if (scenario) check(model.scenario(scenario), scenario);
    return model;
}

void fixture_cases(const std::filesystem::path& fixtures, const std::filesystem::path& profile) {
    {  // None: no row on the page, none in More.
        auto model = fixture(fixtures, profile, nullptr);
        check(model.action("details:900001"), "open a game without notices");
        check(!find_row(model, "details-drm"), "no notice, no row: there is no \"None\" row");
        open_more(model);
        check(!context_has(model, "drm-notices"), "More has no DRM and anti-cheat row without a notice");
        check(!model.action("drm-notices") || model.view().surface == "context", "the sheet doesn't open with nothing in it");
    }
    {  // One notice, before install: Steam's text on the page, as it is.
        auto model = fixture(fixtures, profile, "drm-notices-denuvo");
        const auto* row = find_row(model, "details-drm");
        check(row && row->title == "Steam: 3rd-party DRM" && row->value == "Denuvo Anti-Tampering",
              "one notice shows as itself: its label and Steam's words");
        check(row && row->kind == RowKind::Status && !row->enabled, "the page's notice is a fact, not a button");
        open_more(model);
        const auto keys = context_keys(model);
        const auto drm = std::find(keys.begin(), keys.end(), "drm-notices");
        check(drm != keys.end(), "More has the row with one notice too");
        // After the game's own rows (Open logs in the fixture), before Start and the Library heading.
        const auto start = std::find(keys.begin(), keys.end(), "heading-start");
        const auto library = std::find(keys.begin(), keys.end(), "heading-library");
        const auto logs = std::find(keys.begin(), keys.end(), "logs");
        check(logs != keys.end() && logs < drm && drm < library && (start == keys.end() || drm < start),
              "the row is after Open logs and before Start");
        const auto* more = find_row(model, "drm-notices");
        check(more && more->title == "DRM and anti-cheat\xE2\x80\xA6" && more->value == "1 notice",
              "the More row counts the notices on its right");
        open_sheet(model);
        check(model.view().title == "DRM and anti-cheat", "the sheet's title");
        check(model.view().subtitle ==
                  "What Steam lists for this game, in Steam's words, and what Playden found in its files.",
              "the sheet's subtitle");
        check(model.view().stacked_facts && model.view().facts.size() == 1 &&
                  model.view().facts[0].label == "Steam: 3rd-party DRM" &&
                  model.view().facts[0].value == "Denuvo Anti-Tampering" && !model.view().facts[0].warn,
              "the sheet lists the notice, label over value, without a warning colour");
        check(model.view().rows.size() == 1 && model.view().rows[0].key == "drm-notices-close" &&
                  model.view().rows[0].title == "Close",
              "Close is the only row");
        check(model.view().legends == std::vector<std::string>({"Cross Close", "Circle Back"}), "the sheet's legends");
        check(model.action("circle") && model.view().surface == "context" &&
                  model.state().navigation.focus_key == "drm-notices",
              "Circle goes back to More, on the row");
        open_sheet(model);
        check(model.action("cross") && model.state().navigation.modals.empty() && model.view().surface == "details",
              "Cross on Close closes the sheet and More");
    }
    {  // Titanfall 2: Steam's long DRM text and an account, so the page counts them.
        auto model = fixture(fixtures, profile, "drm-notices-titanfall");
        const auto* row = find_row(model, "details-drm");
        check(row && row->title == "DRM and anti-cheat" && row->value == "2 notices \xC2\xB7 see More",
              "several notices: the page says how many and where to see them");
        open_more(model);
        check(find_row(model, "drm-notices") && find_row(model, "drm-notices")->value == "2 notices", "More counts 2");
        open_sheet(model);
        const auto& facts = model.view().facts;
        check(facts.size() == 2 && facts[0].label == "Steam: 3rd-party DRM" &&
                  facts[0].value ==
                      "EA on-line activation and Origin client software installation and background use required" &&
                  facts[1].label == "Steam: 3rd-party account" &&
                  facts[1].value == "EA Account (Supports Linking to Steam Account)",
              "the sheet has Steam's whole text, DRM before account");
    }
    {  // Steam CEG found in an installed game's files, nothing from Steam.
        auto model = fixture(fixtures, profile, "drm-notices-ceg");
        const auto* row = find_row(model, "details-drm");
        check(row && row->title == "Found in the game files" && row->value == "Steam CEG", "the probe's finding, named");
        open_more(model);
        check(find_row(model, "drm-notices") && find_row(model, "drm-notices")->value == "1 notice", "More counts 1");
    }
    {  // Several: every kind, in the issue's order.
        auto model = fixture(fixtures, profile, "drm-notices-several");
        const auto* row = find_row(model, "details-drm");
        check(row && row->title == "DRM and anti-cheat" && row->value == "4 notices \xC2\xB7 see More", "4 notices");
        open_more(model);
        check(find_row(model, "drm-notices") && find_row(model, "drm-notices")->value == "4 notices", "More counts 4");
        open_sheet(model);
        const auto& facts = model.view().facts;
        check(facts.size() == 4, "four notices");
        check(facts[0].label == "Steam: 3rd-party DRM" && facts[0].value == "Denuvo Anti-Tampering", "DRM first");
        check(facts[1].label == "Steam: 3rd-party account" &&
                  facts[1].value == "EA Account (Supports Linking to Steam Account)",
              "account second");
        check(facts[2].label == "Steam: anti-cheat" && facts[2].value == "Valve Anti-Cheat enabled", "VAC third");
        check(facts[3].label == "Found in the game files" && facts[3].value == "Easy Anti-Cheat", "found in files last");
        check(std::none_of(facts.begin(), facts.end(), [](const ViewFact& fact) { return fact.warn; }),
              "no warning colours");
    }
}

void live_cases(const std::filesystem::path& base) {
    std::filesystem::create_directories(base);
    Simulation model(base / "fixtures-that-do-not-exist", base / "missing" / "profile.json", ModelMode::Live);
    model.SetGameSettingsFile(base / "drm-settings.json");
    model.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {}}}, {});
    model.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    playden::GameSummary installed, other;
    installed.id = SteamId(1237970);
    installed.title = "Titanfall 2";
    other.id = SteamId(990080);
    other.title = "Hogwarts Legacy";
    check(model.UpdateLibrary({{installed, other}, false, {}, false, true, 100}), "library delivered");
    model.UpdateInstalls({}, {{SteamId(1237970), 1024, "internal", true}});
    check(model.action("details:1237970"), "open the installed game's page");
    check(!find_row(model, "details-drm"), "nothing known yet: no row");
    // More is open when the store's answer arrives: the row joins it.
    open_more(model);
    check(!context_has(model, "drm-notices"), "no row before the store answers");
    const auto focused = model.state().navigation.focus_key;
    model.UpdateStoreDetails(SteamId(1237970), "A game.", {"Action"}, "full", false,
                             "EA on-line activation and Origin client software installation and background use required",
                             "EA Account (Supports Linking to Steam Account)");
    check(context_has(model, "drm-notices"), "an open More gains the row when the store's notices arrive");
    check(model.state().navigation.focus_key == focused, "the focus stays on its row");
    check(find_row(model, "drm-notices") && find_row(model, "drm-notices")->value == "2 notices", "More counts them");
    // Playden's own probe of the install: its generated recipe names Easy Anti-Cheat and BattlEye.
    playden::runtime::GameRecipe own;
    own.id = playden::GeneratedRecipeId(SteamId(1237970));
    own.version = 1;
    own.app_id = 1237970;
    own.name = "Titanfall 2";
    own.launch_entries = {{"game", "Titanfall 2", "Titanfall2.exe", ""}};
    own.graphics = "dxvk";
    own.detected = "d3d11,easy-anti-cheat,battleye graphics=dxvk";
    model.SetGeneratedRecipes({own});
    check(find_row(model, "drm-notices") && find_row(model, "drm-notices")->value == "3 notices",
          "the probe's finding adds a notice while More is open");
    open_sheet(model);
    check(model.view().facts.size() == 3 && model.view().facts[2].label == "Found in the game files" &&
              model.view().facts[2].value == "Easy Anti-Cheat \xC2\xB7 BattlEye",
          "both anti-cheats are named, joined with a middle dot");
    while (!model.state().navigation.modals.empty()) model.action("circle");
    // The store's details survive a library refresh.
    check(model.UpdateLibrary({{installed, other}, false, {}, false, true, 101}), "library refreshed");
    check(find_row(model, "details-drm") && find_row(model, "details-drm")->value == "3 notices \xC2\xB7 see More",
          "the notices stay after a library refresh");
    // An older Playden's summary names only "anticheat".
    own.detected = "d3d11,anticheat graphics=dxvk";
    model.SetGeneratedRecipes({own});
    open_more(model);
    open_sheet(model);
    check(model.view().facts.size() == 3 && model.view().facts[2].value == "Easy Anti-Cheat or BattlEye",
          "an old summary's anti-cheat is either of the two");
    while (!model.state().navigation.modals.empty()) model.action("circle");

    // A game not installed: Steam's notices only, even with a recipe that names what some files had.
    playden::runtime::GameRecipe stale = own;
    stale.id = playden::GeneratedRecipeId(SteamId(990080));
    stale.app_id = 990080;
    stale.name = "Hogwarts Legacy";
    stale.detected = "d3d12,steam-ceg graphics=dxvk";
    model.SetGeneratedRecipes({own, stale});
    check(model.action("details:990080"), "open the game that isn't installed");
    check(!find_row(model, "details-drm"), "not installed, no store answer: nothing");
    model.UpdateStoreDetails(SteamId(990080), "A game.", {"Action"}, "full", true, "Denuvo Anti-Tampering", "");
    const auto* row = find_row(model, "details-drm");
    check(row && row->title == "DRM and anti-cheat" && row->value == "2 notices \xC2\xB7 see More",
          "Steam's DRM notice and VAC, not the files of a game that isn't there");
    // A shipped recipe describes the game, not this console's files: it is never "found in the game files".
    model.SetGeneratedRecipes({});
    playden::runtime::GameRecipe shipped = own;
    shipped.id = "titanfall-2";
    model.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {}}}, {shipped});
    check(model.action("details:1237970"), "back to the installed game");
    row = find_row(model, "details-drm");
    check(row && row->value == "2 notices \xC2\xB7 see More", "a shipped recipe's facts are not found in the files");

    // A notice of several lines (Steam's <br>, Watch Dogs 2's): one run on the page, its lines in the sheet.
    check(model.action("details:990080"), "the game that isn't installed again");
    model.UpdateStoreDetails(SteamId(990080), "A game.", {"Action"}, "full", false,
                             "Denuvo Anti-tamper\n5 different PC within a day machine activation limit", "");
    row = find_row(model, "details-drm");
    check(row && row->title == "Steam: 3rd-party DRM" &&
              row->value == "Denuvo Anti-tamper \xC2\xB7 5 different PC within a day machine activation limit",
          "the page's two lines hold the whole notice, its lines joined with a middle dot");
    open_more(model);
    open_sheet(model);
    check(model.view().facts.size() == 1 &&
              model.view().facts[0].value == "Denuvo Anti-tamper\n5 different PC within a day machine activation limit",
          "the sheet keeps Steam's lines");
    while (!model.state().navigation.modals.empty()) model.action("circle");
}

void live_probe_only(const std::filesystem::path& base) {
    std::filesystem::create_directories(base);
    Simulation model(base / "fixtures-that-do-not-exist", base / "missing" / "profile.json", ModelMode::Live);
    model.SetGameSettingsFile(base / "drm-settings.json");
    model.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {}}}, {});
    model.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    playden::GameSummary game;
    game.id = SteamId(4000);
    game.title = "Wrapped";
    check(model.UpdateLibrary({{game}, false, {}, false, true, 100}), "library delivered");
    // A finished install whose size isn't known (its drive was absent when Playden started) is still installed.
    model.UpdateInstalls({}, {{SteamId(4000), 0, "internal", true}});
    check(model.action("details:4000"), "open the game");
    open_more(model);
    check(!context_has(model, "drm-notices"), "nothing yet");
    // A hard refusal (a SteamStub form Playden can't unpack) makes no recipe: the draft is empty, the programs were
    // probed. The row joins the open More.
    LiveGameSetup setup;
    playden::runtime::GameRecipe draft;
    draft.id = playden::GeneratedRecipeId(SteamId(4000));
    draft.app_id = 4000;
    setup.draft = draft;
    setup.refusal = "This game's program has Steam DRM in a form Playden can't unpack yet.";
    setup.scanned = true;
    playden::runtime::GameProgram wrapped, helper;
    wrapped.path = "Game.exe";
    wrapped.architecture = "pe32";
    wrapped.detected = "unity,d3d9,steam-stub graphics=dxvk";
    helper.path = "Tools/Helper.exe";
    helper.architecture = "pe32";
    helper.detected = "unknown graphics=dxvk";
    setup.programs = {wrapped, helper};
    model.SetGameSetups({{SteamId(4000), setup}});
    check(context_has(model, "drm-notices"), "a refused game's probed programs bring the row into an open More");
    check(find_row(model, "drm-notices") && find_row(model, "drm-notices")->value == "1 notice", "one notice");
    // The focused row goes when the game is uninstalled: the focus moves to a row that can be pressed.
    check(model.action("focus:drm-notices") && model.state().navigation.focus_key == "drm-notices", "focus the row");
    model.UpdateInstalls({}, {});
    check(!context_has(model, "drm-notices"), "not installed: its files' notice goes, and the row with it");
    const auto& focus = model.state().navigation.focus_key;
    check(focus != "drm-notices" && focus.rfind("heading-", 0) != 0 && focus != "divider",
          "the focus lands on a row, not a heading");
    // Back on the drive: the row comes back, with the sheet over it.
    model.UpdateInstalls({}, {{SteamId(4000), 0, "internal", true}});
    check(context_has(model, "drm-notices"), "installed again: the row is back");
    open_sheet(model);
    check(model.view().facts.size() == 1 && model.view().facts[0].value == "SteamStub", "the sheet names SteamStub");
    // Gone while the sheet is open: the sheet says so, and Circle goes back to a row that is there.
    model.UpdateInstalls({}, {});
    check(model.view().surface == "drm-notices" && model.view().facts.empty() &&
              model.view().subtitle == "Steam lists nothing for this game now, and Playden found nothing in its files.",
          "the open sheet says there is nothing now");
    check(model.action("circle") && model.view().surface == "context" && !context_has(model, "drm-notices") &&
              model.state().navigation.focus_key != "drm-notices",
          "Circle goes back to More, on a row that is there");
}

}  // namespace

// Steam CEG (DeathSpank): Steam's DRM completes a game's program once and won't redo it, so a completed program that
// stopped passing quits the game a few seconds after it gets going. Maintenance downloads the program again for Steam
// to complete; a CEG game that quits that soon offers it once instead of asking how it ran.
void live_ceg_restore(const std::filesystem::path& base) {
    using playden::homebrew::InstallRequestKind;
    std::filesystem::create_directories(base);
    Simulation model(base / "fixtures-that-do-not-exist", base / "missing" / "profile.json", ModelMode::Live);
    model.SetGameSettingsFile(base / "ceg-settings.json");
    model.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {}}}, {});
    model.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    playden::GameSummary ceg, plain;
    ceg.id = SteamId(18040);
    ceg.title = "DeathSpank";
    plain.id = SteamId(220);
    plain.title = "Half-Life 2";
    check(model.UpdateLibrary({{ceg, plain}, false, {}, false, true, 100}), "library delivered");
    model.UpdateInstalls({}, {{SteamId(18040), 1024, "internal", true}, {SteamId(220), 1024, "internal", true}});
    std::vector<playden::homebrew::LiveRuntimeGame> runtimes;
    for (const auto id : {SteamId(18040), SteamId(220)}) {
        playden::homebrew::LiveRuntimeGame runtime;
        runtime.game_id = id;
        runtime.prepared = runtime.has_title = true;
        runtime.launch_entry_id = "game";
        runtime.activity = playden::homebrew::TitleActivity::Stopped;
        runtimes.push_back(runtime);
    }
    model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, runtimes);
    playden::runtime::GameRecipe own;
    own.id = playden::GeneratedRecipeId(SteamId(18040));
    own.version = 1;
    own.app_id = 18040;
    own.name = "DeathSpank";
    own.launch_entries = {{"game", "DeathSpank", "DeathSpank.exe", ""}};
    own.graphics = "dxvk";
    own.detected = "d3d9,steam-ceg graphics=dxvk";
    model.SetGeneratedRecipes({own});
    // "Did it start?" can be asked: the votes and the compatibility list are known.
    model.UpdateVoteMemory({});
    {
        auto listed = model.state().community;
        listed.compat = std::map<playden::GameRef, playden::homebrew::CommunityListing>{};
        model.UpdateCommunityCatalog(listed);
    }
    const auto top_modal = [&]() -> std::string {
        return model.state().navigation.modals.empty() ? std::string() : model.state().navigation.modals.back().title;
    };
    const auto open_maintenance = [&](const char* game) {
        while (!model.state().navigation.modals.empty()) model.action("circle");
        check(model.action(std::string("details:") + game), "open the game's page");
        check(model.action("focus:details-more") && model.action("cross"), "More opens");
        check(model.action("focus:game-maintenance") && model.action("cross"), "Maintenance opens");
        // The sheet asks whether the title runs; the runtime answers that it doesn't.
        (void)model.TakeActivityRequests();
        model.UpdateRuntime(playden::homebrew::RuntimeState::Ready, runtimes);
    };

    // Maintenance offers it for the CEG game only, after the repairs.
    open_maintenance("220");
    check(!find_row(model, "maintenance-drm"), "a game without CEG has no program to download again");
    open_maintenance("18040");
    const auto* row = find_row(model, "maintenance-drm");
    check(row && row->title == "Download program again\xE2\x80\xA6" && row->enabled, "Maintenance offers the program");
    const auto& actions = model.state().navigation.modals.back().action_keys;
    check(std::find(actions.begin(), actions.end(), "maintenance-drm") <
              std::find(actions.begin(), actions.end(), "maintenance-update"),
          "the row is with the repairs, before Update runtime kit");
    check(model.action("focus:maintenance-drm") && model.action("cross") &&
              model.state().navigation.modals.back().title == "Download the program again?",
          "it asks first");
    check(model.TakeInstallRequests().empty(), "nothing queued before the answer");
    check(model.action("focus:confirm-destructive") && model.action("cross"), "confirm");
    auto requests = model.TakeInstallRequests();
    check(requests.size() == 1 && requests[0].kind == InstallRequestKind::RestoreDrmPrograms &&
              requests[0].game_id == SteamId(18040),
          "the download goes to the Queue");
    while (!model.state().navigation.modals.empty()) model.action("circle");

    // A job for the game in the Queue: the row waits for it.
    playden::homebrew::LiveInstallJob job;
    job.game_id = SteamId(18040);
    job.update = job.program_restore = true;
    job.state = playden::homebrew::JobState::Downloading;
    model.UpdateInstalls({job}, {{SteamId(18040), 1024, "internal", true}, {SteamId(220), 1024, "internal", true}});
    open_maintenance("18040");
    row = find_row(model, "maintenance-drm");
    check(row && !row->enabled, "not while the game is in the Queue");
    const auto queued = std::find_if(model.state().jobs.begin(), model.state().jobs.end(),
                                     [](const auto& entry) { return entry.game_id == SteamId(18040); });
    check(queued != model.state().jobs.end() && queued->stage_text == "Downloading program",
          "the Queue calls it a program download, not an update");
    // Finished: the Completed entry left in the Queue doesn't hold the row.
    job.state = playden::homebrew::JobState::Downloaded;
    model.UpdateInstalls({job}, {{SteamId(18040), 1024, "internal", true}, {SteamId(220), 1024, "internal", true}});
    open_maintenance("18040");
    row = find_row(model, "maintenance-drm");
    check(row && row->enabled, "a finished download doesn't hold the row");
    model.UpdateInstalls({}, {{SteamId(18040), 1024, "internal", true}, {SteamId(220), 1024, "internal", true}});
    while (!model.state().navigation.modals.empty()) model.action("circle");

    // A CEG game that ran longer, or a game without CEG that quit at once: "Did it start?" as usual, no offer.
    model.NotifySessionEnded(SteamId(18040), 600, 300.0);
    check(!top_modal().empty() && top_modal().find("quit right after") == std::string::npos,
          "a CEG game that ran for a while is asked how it ran");
    while (!model.state().navigation.modals.empty()) model.action("circle");
    model.NotifySessionEnded(SteamId(220), 30, 7.7);
    check(!top_modal().empty() && top_modal().find("quit right after") == std::string::npos,
          "a game without CEG that quit at once is asked how it ran");
    while (!model.state().navigation.modals.empty()) model.action("circle");
    // Exactly the limit is no quick exit.
    model.NotifySessionEnded(SteamId(18040), 30, playden::homebrew::kDrmQuickExitSeconds);
    check(top_modal().find("quit right after") == std::string::npos, "the limit itself is not quitting at once");
    while (!model.state().navigation.modals.empty()) model.action("circle");
    // A player who opens the menu and quits from it (DeathSpank, 28.3 s on the console) is not offered the program.
    model.NotifySessionEnded(SteamId(18040), 30, 28.3);
    check(top_modal().find("quit right after") == std::string::npos, "quitting from the menu is not quitting at once");
    while (!model.state().navigation.modals.empty()) model.action("circle");
    // Without the run's time (a report without it): nothing to go on.
    model.NotifySessionEnded(SteamId(18040), 30, std::nullopt);
    for (const auto& modal : model.state().navigation.modals)
        check(modal.title.find("quit right after") == std::string::npos, "no offer without the run's time");
    while (!model.state().navigation.modals.empty()) model.action("circle");

    // It quit 8 seconds in: the offer, with Download again focused. Not now leaves it.
    model.NotifySessionEnded(SteamId(18040), 264, 7.7);
    check(!model.state().navigation.modals.empty() &&
              model.state().navigation.modals.back().title == "DeathSpank quit right after it started" &&
              (model.state().navigation.modals.back().action_keys == std::vector<std::string>{"drm-restore-later", "drm-restore-run"}),
          "a CEG game that quit at once is offered its program again");
    check(find_row(model, "drm-restore-run") && find_row(model, "drm-restore-run")->title == "Download again", "the button");
    // A library refresh under it leaves it open.
    check(model.UpdateLibrary({{ceg, plain}, false, {}, false, true, 101}), "library refreshed");
    check(top_modal() == "DeathSpank quit right after it started", "the offer stays through a library refresh");
    check(model.action("focus:drm-restore-run") && model.action("cross"), "Download again");
    requests = model.TakeInstallRequests();
    check(model.state().navigation.modals.empty() && requests.size() == 1 &&
              requests[0].kind == InstallRequestKind::RestoreDrmPrograms && requests[0].game_id == SteamId(18040),
          "Download again queues it, as Maintenance does");
    // Once while Playden runs: a start that quits again afterwards doesn't ask again.
    model.NotifySessionEnded(SteamId(18040), 30, 7.7);
    check(model.state().navigation.modals.empty(), "asked once; and not how it ran either");

    // Playden starts and learns of the exit before it knows the game's files: it asks once they are known.
    Simulation cold(base / "fixtures-that-do-not-exist", base / "missing" / "profile2.json", ModelMode::Live);
    cold.SetGameSettingsFile(base / "ceg-settings.json");
    cold.SetSettingsData({{"playden-default", "Playden default", "Most games", "", {}}}, {});
    cold.UpdateAccount({AuthState::SignedIn, "account", "Owner", {}, {}, false});
    cold.UpdateVoteMemory({});
    check(cold.UpdateLibrary({{ceg, plain}, false, {}, false, true, 100}), "cold: library delivered");
    cold.UpdateRuntime(playden::homebrew::RuntimeState::Ready, runtimes);
    cold.NotifySessionEnded(SteamId(18040), 264, 7.7);
    check(cold.state().navigation.modals.empty(), "cold: nothing before the game's files are known");
    cold.UpdateInstalls({}, {{SteamId(18040), 1024, "internal", true}, {SteamId(220), 1024, "internal", true}});
    check(cold.state().navigation.modals.empty(), "cold: still waiting for the recipes");
    cold.SetGeneratedRecipes({own});
    // (The test's settings file doesn't exist yet: that alert comes first.)
    while (!cold.state().navigation.modals.empty() &&
           cold.state().navigation.modals.back().title != "DeathSpank quit right after it started")
        cold.action("cross");
    check(!cold.state().navigation.modals.empty(), "cold: the offer once the game's files are known");
}

int main(int argc, char** argv) {
    const std::filesystem::path fixtures = argc > 1 ? argv[1] : "fixtures/ui-comparison";
    const auto base = std::filesystem::temp_directory_path() / ("playden-drm-notices-" + std::to_string(::getpid()));
    std::filesystem::remove_all(base);
    std::filesystem::create_directories(base);
    fixture_cases(fixtures, base / "profile.json");
    live_cases(base / "live");
    live_probe_only(base / "probe-only");
    live_ceg_restore(base / "ceg-restore");
    std::filesystem::remove_all(base);
    std::puts("drm notices tests passed");
    return 0;
}
