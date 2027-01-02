// ps5.cpp - Direct Hui comparison lifecycle and controller adapter.
// Copyright (c) 2026 Playden contributors
// SPDX-License-Identifier: MIT
#include "homebrew/render.hpp"
#include "homebrew/artwork_backend.hpp"
#include "homebrew/simulation.hpp"
#include "homebrew/store_art.hpp"
#include "homebrew/controller.hpp"
#include "homebrew/gog_wiring.hpp"
#include "homebrew/epic_wiring.hpp"
#include "runtime/private_directories.h"
#include "steam/install_volumes.h"
#include "installs/game_move.h"
#include "stores/local/copy_runner.h"
#include "stores/local/library_source.h"
#include "app/diagnostic_log.h"
#include "platform/ps5/title_registry.h"
#include "platform/ps5/title_remover.h"
#include "platform/ps5/title_runtime.h"
#include "platform/ps5/native_startup.h"
#include "runtime/game_probe.h"
#include "runtime/game_settings.h"
#include "runtime/settings_storage.h"
#include "runtime/writable_folders.h"
#include "homebrew/ea_wiring.hpp"
#include "homebrew/runtime_host.hpp"
#include "homebrew/program_icon.hpp"
#include "homebrew/sharing_service.hpp"
#include "homebrew/folder_art.hpp"
#include "homebrew/publisher_accounts.hpp"
#include "steam/secret.h"
#include "homebrew/title_icon.hpp"
#include "platform/ps5/title_allow_list.h"
#include "runtime/playden_removal.h"
#include "platform/ps5/console_address.h"
#include "platform/ps5/console_services.h"
#include "platform/ps5/system_notification.h"
#include "platform/ps5/system_keyboard.h"
#include "runtime/artifact_hash.h"
#include "runtime/kit_admission.h"
#include "runtime/kit_trust.h"
#include "runtime/publisher_pack.h"
#include "runtime/publisher_pack_install.h"
#include "runtime/steamworks.h"
#include "update/update_service.h"
#include "web/address.h"
#include "web/server.h"
#include "web/service.h"
#include "community/endpoints.h"
#include "community/recipe_service.h"
#include "community/recipe_store.h"
#include "app/experimental_features.h"
#include "diagnostics/redaction.h"
#include "homebrew/input_adapter.hpp"
#include "homebrew/usb_keyboard.hpp"
#include "core/input.hpp"
#include "steam/backend/auth_client.h"
#include "steam/backend/cm_app_details.h"
#include "steam/backend/cm_friends_source.h"
#include "steam/backend/download_server_source.h"
#include "steam/backend/shared_redist.h"
#include "steam/backend/steam_input_config.h"
#include "steam/backend/collections_client.h"
#include "steam/backend/entitled_library.h"
#include "steam/backend/steam_install_runner.h"
#include "steam/backend/workshop_listing_service.h"
#include "steam/backend/steam_cloud_runner.h"
#include "steam/backend/library_client.h"
#include "steam/local_session_repository.h"
#include "steam/secret.h"
#include "library/cache.h"
#include "library/recipe_exports.h"
#include "platform/ps5/display_egl.hpp"
#include "platform/ps5/pad.hpp"
#include "platform/ps5/system.hpp"

#include <array>
#include <atomic>
#include <mutex>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <string>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <map>
#include <mutex>
#include "homebrew/publisher_refresh_fetch.hpp"
#include "homebrew/store_fetch.hpp"
#include <memory>
#include <optional>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

extern "C" void playden_release_splash(void);
// The native signer requires every referenced export to resolve, including
// the kit's optional weak splash callback. Use the launcher's held splash.
extern "C" void hui_release_splash(void) { playden_release_splash(); }

namespace {
void dispatch(playden::homebrew::Simulation& simulation, const hui::InputFrame& input) {
    switch (input.nav) {
        case hui::Direction::up: simulation.action("up", input.nav_repeat); break;
        case hui::Direction::down: simulation.action("down", input.nav_repeat); break;
        case hui::Direction::left: simulation.action("left", input.nav_repeat); break;
        case hui::Direction::right: simulation.action("right", input.nav_repeat); break;
        default: break;
    }
    const std::array<std::pair<hui::Action, const char*>, 10> actions{{
        {hui::Action::confirm, "cross"}, {hui::Action::back, "circle"},
        {hui::Action::page_prev, "l1"}, {hui::Action::page_next, "r1"},
        {hui::Action::jump_prev, "l2"}, {hui::Action::jump_next, "r2"},
        {hui::Action::menu, "options"}, {hui::Action::north, "triangle"},
        {hui::Action::west, "square"}, {hui::Action::touch, "search"}
    }};
    // Dispatch one activation edge per frame so opening a modal cannot also
    // activate its default control through another buffered physical edge.
    for (const auto& [action, name] : actions) {
        if (input.is_pressed(action)) { simulation.action(name); break; }
    }
}
}

// Title-to-title launch, as Itemzflow does: the target receives argv as its arguments.
extern "C" {
int sceLncUtilInitialize(void);
uint32_t sceLncUtilLaunchApp(const char* title_id, const char* argv[], playden::ps5::LaunchParameters* param);
uint32_t sceSystemServiceLaunchApp(const char* title_id, const char* argv[], void* param);
int sceSysmoduleLoadModuleInternal(uint32_t id);
int sceSysmoduleLoadModule(uint16_t id);
int sceSysmoduleGetModuleHandleInternal(uint32_t id, int32_t* handle);
int sceKernelDlsym(int32_t handle, const char* name, void** address);
int sceUserServiceGetForegroundUser(uint32_t* user_id);
int sceUserServiceGetInitialUser(int* user_id);
int sceUserServiceInitialize(const void* parameters);
}

namespace {
// A USB keyboard through the system's libSceKeyboard, as prospero-win reads it for games: the
// system loads the module (a title may not load it by path), then its functions are looked up.
constexpr uint16_t kKeyboardModule = 0x0106;

struct UsbKeyboard {
    int user;
    std::string log_root;
    int (*open_port)(int32_t, int32_t, int32_t, void*) = nullptr;
    int (*read_state)(int32_t, void*) = nullptr;
    bool failed = false, readied = false;  // logged once each
    bool opened = false;
    playden::homebrew::KeyboardPorts ports{{
        [this](int port) { return open(port); },
        [this](int handle, uint8_t* state) { return read_state(handle, state); },
        [this](const std::string& line) { playden::app::AppendLogLine(log_root, "launch.log", line); }}};

    UsbKeyboard(int user_id, std::string logs) : user(user_id), log_root(std::move(logs)) {}
    UsbKeyboard(const UsbKeyboard&) = delete;
    UsbKeyboard& operator=(const UsbKeyboard&) = delete;

    // Finds the functions and readies the library once; logs the first failure and the success.
    bool ready() {
        if (open_port != nullptr) return true;
        int32_t module = -1;
        if (sceSysmoduleGetModuleHandleInternal(kKeyboardModule, &module) != 0 || module < 0) {
            module = -1;
            if (sceSysmoduleGetModuleHandleInternal(0x80000000u | kKeyboardModule, &module) != 0) module = -1;
        }
        int (*init)(void) = nullptr;
        int (*open_function)(int32_t, int32_t, int32_t, void*) = nullptr;
        int init_rc = -1;
        if (module >= 0 && sceKernelDlsym(module, "sceKeyboardInit", reinterpret_cast<void**>(&init)) == 0 &&
            sceKernelDlsym(module, "sceKeyboardOpen", reinterpret_cast<void**>(&open_function)) == 0 &&
            sceKernelDlsym(module, "sceKeyboardReadState", reinterpret_cast<void**>(&read_state)) == 0) {
            init_rc = init();
            open_port = open_function;
        }
        if (open_port != nullptr ? !readied : !failed) {
            char line[128];
            std::snprintf(line, sizeof(line), "keyboard module=%d init=0x%08x user=%d", int(module), unsigned(init_rc), user);
            playden::app::AppendLogLine(log_root, "launch.log", line);
        }
        failed = open_port == nullptr;
        readied |= !failed;
        return !failed;
    }

    int open(int port) {
        if (!ready()) return -1;
        uint8_t param[8] = {};
        const int handle = open_port(user, 0, port, param);
        opened |= handle >= 0;
        if (!opened) open_port = nullptr;  // no port ever opened: ready the library again
        return handle;
    }
};

std::string title_root = "/app0";
std::string log_root = "/app0/logs";
// Settings › Downloads for slow networks, read by the install worker when a download starts.
std::atomic<bool> downloads_slow_network{false};
// The main loop updates this selection; the install worker copies it at download start.
std::mutex download_server_mutex;
std::string download_server;
// Settings › Game language, read by the install worker when a download starts and by the
// details worker when it estimates sizes. A string needs a lock; the UI writes it once a frame.
std::mutex content_language_lock;
std::string content_language{playden::steam::kDefaultContentLanguage};
std::string selected_content_language() {
    const std::lock_guard<std::mutex> guard(content_language_lock);
    return content_language;
}
// Development requests are processed in file order on the first frame.
std::vector<playden::steam::InstallRequest> take_install_requests(bool runtime_ready) {
    const std::string request_path = title_root + "/dev/install-request.txt";
    FILE* request = std::fopen(request_path.c_str(), "r");
    if (!request) return {};
    std::string text;
    char line[512] = {};
    while (text.size() < 16384 && std::fgets(line, sizeof(line), request)) {
        // Reject an overlong line rather than executing its truncated prefix.
        if (!std::strchr(line, '\n') && !std::feof(request)) {
            int value;
            while ((value = std::fgetc(request)) != '\n' && value != EOF) {}
            continue;
        }
        text += line;
    }
    std::fclose(request);
    const auto requests = playden::steam::ParseInstallRequests(text);
    if (!runtime_ready) {
        playden::app::AppendLogLine(log_root, "install.log", "install-request kept: the game runtime is not available (" +
                                                                 std::to_string(requests.size()) + " commands)");
        return {};
    }
    std::remove(request_path.c_str());
    return requests;
}

// Without the root grant Playden can't reach /data, so no service starts: this screen shows
// until the player quits to Home. A new grant needs a single-threaded title, so it can't be
// retried once the display is open: opening Playden again is the retry.
void show_root_access_missing(hui::ps5::Display& display, const playden::ps5::NativeAccessResult& access) {
    // granted: the grant ran but its data (/data/playden) failed; the screen says so.
    const char* what = access.granted ? "runtime data unusable after the grant" : "root access missing";
    hui::sys::log("Playden %s: %s", what, access.error.c_str());
    playden::app::AppendLogLine("/app0/logs", "launch.log", std::string(what) + ": " + access.error);
    // The pad belongs to a user; the bootstrap may have stopped before UserService started.
    sceUserServiceInitialize(nullptr);
    playden::homebrew::Simulation simulation({}, {}, playden::homebrew::ModelMode::Live);
    simulation.ShowRootAccessMissing(access.error, access.granted);
    playden::homebrew::Render renderer(access.launcher_ready ? access.paths.assets_root : std::string("/app0/assets"));
    hui::ps5::Pad pad;
    pad.open();
    hui::InputTracker tracker;
    std::array<hui::PadSample, 64> samples{};
    bool presented = false;
    while (!simulation.state().quit_requested) {
        const auto count = pad.read(samples);
        dispatch(simulation, tracker.update(std::span<const hui::PadSample>(samples.data(), count),
                                            hui::sys::monotonic_us()));
        renderer.draw(simulation, display.width(), display.height(), 1.0F / 60.0F);
        if (!display.swap()) break;
        if (!presented) {
            hui::sys::hide_splash_screen();
            presented = true;
        }
        pad.tick(1.0F / 60.0F);
    }
}
// Startup finished an Uninstall Playden that had stopped (NativeAccessResult::playden_removed): only its screen shows.
void show_playden_removed(hui::ps5::Display& display, const playden::ps5::NativeAccessResult& access) {
    hui::sys::log("Playden removal finished at startup complete=%d", access.playden_removal_complete ? 1 : 0);
    sceUserServiceInitialize(nullptr);
    playden::homebrew::Simulation simulation({}, {}, playden::homebrew::ModelMode::Live);
    simulation.ShowPlaydenRemoved(access.playden_removal_complete, access.playden_removal_notes);
    playden::homebrew::Render renderer(access.launcher_ready ? access.paths.assets_root : std::string("/app0/assets"));
    hui::ps5::Pad pad;
    pad.open();
    hui::InputTracker tracker;
    std::array<hui::PadSample, 64> samples{};
    bool presented = false;
    while (!simulation.state().quit_requested) {
        const auto count = pad.read(samples);
        dispatch(simulation, tracker.update(std::span<const hui::PadSample>(samples.data(), count),
                                            hui::sys::monotonic_us()));
        renderer.draw(simulation, display.width(), display.height(), 1.0F / 60.0F);
        if (!display.swap()) break;
        if (!presented) {
            hui::sys::hide_splash_screen();
            presented = true;
        }
        pad.tick(1.0F / 60.0F);
    }
}
}  // namespace

int main() {
    // Before the title's /data grant: a title whose credentials changed may fail to load system modules.
    const int keyboard_module = sceSysmoduleLoadModule(kKeyboardModule);
    const int system_keyboard_module = playden::ps5::SystemKeyboard::Preload();
    auto native_access = playden::ps5::PrepareNativeStartup(PLAYDEN_PS5_TITLE_ID);
    hui::ps5::Display display;
    if (display.width() <= 0 && !display.open(3840, 2160)) {
        hui::sys::log("Playden Hui display failed"); hui::sys::park();
    }
#if PLAYDEN_UI_SIMULATION
    // Fixtures need only the package.
    const bool root_access_missing = !native_access.launcher_ready;
#else
    const bool root_access_missing = !native_access.runtime_ready;
#endif
    if (native_access.playden_removed) {
        show_playden_removed(display, native_access);
        display.close();
        hui::sys::quit();
        return 0;
    }
    if (root_access_missing) {
        show_root_access_missing(display, native_access);
        display.close();
        hui::sys::quit();
        return 0;
    }
    const auto& paths = native_access.paths;
    title_root = paths.title_root;
    // After the grant, user data, logs and games live outside the app folder (0.6 layout).
    log_root = playden::ps5::EffectiveLogRoot(paths);
    const std::string user_root = playden::ps5::EffectiveUserRoot(paths);
    // Experimental features: one name per line in /data/playden/features.txt (open to FTP and the file manager;
    // user/ is not), read once before any game settings are evaluated. Nightlies and local dev builds
    // (PLAYDEN_DEV_BUILD) have nightly updates and the Epic store on.
    playden::app::ExperimentalFeatures features =
        playden::app::DefaultExperimentalFeatures(playden::update::CurrentVersion().nightly() || PLAYDEN_DEV_BUILD);
#if !PLAYDEN_UI_SIMULATION
    {
        std::vector<std::string> unknown;
        const auto& features_root = paths.runtime_data_root.empty() ? user_root : paths.runtime_data_root;
        features = playden::app::ReadExperimentalFeatures(
            features_root + "/" + playden::app::kExperimentalFeaturesFileName, features, &unknown);
        if (features.online_steam) playden::app::AppendLogLine(log_root, "launch.log", "experimental feature online-steam on");
        if (features.gog_store) playden::app::AppendLogLine(log_root, "launch.log", "experimental feature gog-store on");
        if (features.publisher_pack_download)
            playden::app::AppendLogLine(log_root, "launch.log", "experimental feature publisher-pack-download on");
        if (features.nightly_updates) playden::app::AppendLogLine(log_root, "launch.log", "experimental feature nightly-updates on");
        if (features.epic_store) playden::app::AppendLogLine(log_root, "launch.log", "experimental feature epic-store on");
        if (features.ea_store) playden::app::AppendLogLine(log_root, "launch.log", "experimental feature ea-store on");
        for (const auto& name : unknown)
            playden::app::AppendLogLine(log_root, "launch.log", "experimental feature unknown: " + name.substr(0, 64));
    }
    playden::runtime::SetOnlineSteamEnabled(features.online_steam);
#endif
    const std::string art_cache_dir = paths.runtime_data_root.empty() ? std::string{} : (paths.runtime_data_root + "/art");
    // Startup checkpoints: a launch that never shows its first frame can be told
    // apart from one that never opened the display.
    playden::app::AppendLogLine(log_root, "launch.log", "display open width=" + std::to_string(display.width()) +
                                                        " height=" + std::to_string(display.height()));
    if (!native_access.runtime_ready)
        hui::sys::log("Playden native runtime unavailable: %s", native_access.error.c_str());
    {
#if PLAYDEN_UI_SIMULATION
        mkdir((paths.title_root + "/playden-hui-comparison").c_str(), 0777);
        playden::homebrew::Simulation simulation(
            paths.title_root + "/fixtures/ui-comparison", paths.title_root + "/playden-hui-comparison/profile.json",
            playden::homebrew::ModelMode::Simulation);
#else
        playden::homebrew::Simulation simulation({}, {}, playden::homebrew::ModelMode::Live);
#endif
        {
            std::vector<playden::runtime::SettingsPreset> presets;
            std::vector<playden::runtime::GameRecipe> recipes;
            std::string reason;
#if PLAYDEN_UI_SIMULATION
            // The kit's DXVK reads dxvk.conf from the game folder (results/20261005-dxvk-conf-probe).
            playden::runtime::KitCapabilities kit;
            kit.dxvk_config = true;
            simulation.SetKitCapabilities(kit);
#endif
            // Live: the controller passes on the verified kit's capabilities once the runtime starts.
            if (playden::runtime::LoadSettingsData(paths.title_root + "/runtime", &presets, &recipes, &reason))
                simulation.SetSettingsData(std::move(presets), std::move(recipes));
            else
                playden::app::AppendLogLine(log_root, "launch.log", "game settings data unavailable: " + reason);
        }
#if !PLAYDEN_UI_SIMULATION
        std::string settings_reason;
        const auto settings_file = playden::runtime::PrepareGameSettingsStorage(user_root, &settings_reason);
        if (!settings_file)
            playden::app::AppendLogLine(log_root, "launch.log",
                "private game settings unavailable: " + settings_reason);
        else playden::app::AppendLogLine(log_root, "launch.log", "game settings storage initialized");
        if (settings_file && !playden::runtime::OnlineSteamEnabled()) {
            std::size_t dropped = 0;
            if (!playden::runtime::DropOnlineSteamSettingsFile(settings_file->string(), &dropped, &settings_reason))
                playden::app::AppendLogLine(log_root, "launch.log", "online Steam settings not reset: " + settings_reason);
            else if (dropped)
                playden::app::AppendLogLine(log_root, "launch.log", "online Steam settings reset for " +
                                                                    std::to_string(dropped) + " games: online-steam is off");
        }
        if (settings_file) {
            std::size_t upgraded = 0;
            if (!playden::runtime::SaveUpgradedGameSettingsFile(settings_file->string(), &upgraded, &settings_reason))
                playden::app::AppendLogLine(log_root, "launch.log", "game settings not upgraded: " + settings_reason);
            else if (upgraded)
                playden::app::AppendLogLine(log_root, "launch.log", "game settings upgraded for " + std::to_string(upgraded) +
                                                                    " games: Graphics = Automatic uses the game's graphics");
        }
        // The layout move held something back this start: say so where the logs are read.
        if (!native_access.notice.empty()) {
            playden::app::AppendLogLine(log_root, "runtime.log", "layout notice: " + native_access.notice);
            simulation.ShowLayoutNotice(native_access.notice);
        }
        // An empty path disables live writes and surfaces a settings load error.
        simulation.SetGameSettingsFile(settings_file.value_or(std::filesystem::path{}), settings_file ? std::string() : settings_reason);
        // The player's own presets live beside the settings file; without that folder there are none to load.
        if (settings_file) {
            const auto my_presets = simulation.SetMyPresetsFile(playden::runtime::MyPresetsPath(*settings_file));
            for (const auto& line : playden::runtime::MyPresetsLoadLog(my_presets))
                playden::app::AppendLogLine(log_root, "launch.log", line);
            const auto my_templates = simulation.SetMyTemplatesFile(playden::runtime::MyTemplatesPath(*settings_file));
            for (const auto& line : playden::runtime::MyTemplatesLoadLog(my_templates))
                playden::app::AppendLogLine(log_root, "launch.log", line);
        }
        playden::Storage auth_storage(user_root);
        // One line per Steam CM logon or refusal, with Steam's result code (#51).
        playden::steam::SetCmLog([](const std::string& line) {
            playden::app::AppendLogLine(log_root, "steam-cm.log", line);
        });
        // One logged-on Steam connection for the whole run, shared by every CM client below (#51).
        // With online-steam the shared session also keeps the friends list; off, it never asks Steam for friends.
        playden::steam::CmSessionOptions steam_cm_options;
        steam_cm_options.friends = playden::runtime::OnlineSteamEnabled();
        const auto steam_cm = playden::steam::MakeCmSharedSession(steam_cm_options);
        playden::steam::CmClient auth_cm(paths.trust_store, auth_storage);
        auth_cm.SetOwner("auth");
        auth_cm.SetSharedSession(steam_cm);
        playden::steam::AuthClient auth(paths.trust_store);
        // A sign-in names the machine the CM logons come from, in case Steam ties the token to it (saved sign-ins
        // died about a day later without it).
        auth.SetMachineId([&auth_storage] {
            return playden::steam::MakeDeviceIdentity(playden::steam::LoadOrCreateDeviceSeed(auth_storage)).machine_id;
        });
        // Whether Steam kept the new session (its "per" claim) and how long the token says it lasts.
        auth.SetSignInReport([](long long persistence, std::uint64_t lifetime_seconds) {
            playden::app::AppendLogLine(log_root, "auth.log", "signed_in persistence=" + std::to_string(persistence) +
                " lifetime_days=" + std::to_string(lifetime_seconds / 86400));
        });
        auth.SetCmRenewal([&auth_cm](const playden::StoredSession& stored, const std::atomic<bool>& cancel) {
            return playden::steam::RenewThroughCm(auth_cm, stored, cancel);
        });
        // Sanitized: method, HTTP status and X-EResult number; never tokens or account identity.
        auth.SetFailureReport([](const char* method, long http_status, int eresult) {
            char line[160];
            std::snprintf(line, sizeof(line), "auth_failure method=%s http=%ld eresult=%d", method, http_status, eresult);
            playden::app::AppendLogLine(log_root, "auth.log", line);
        });
        auth.SetRestoreReport([](const char* path, const std::string& before, const std::string& after) {
            playden::app::AppendLogLine(log_root, "auth.log", std::string("restored path=") + path + " before " + before +
                " after " + after);
        });
        // "Stay signed in" is known before the controller restores the session. Off, the session lives
        // only in this vault, which all repositories below share.
        const bool stay_signed_in = playden::PreferencesStore(auth_storage).Load().preferences.steam_stay_signed_in;
        playden::SessionVault session_vault(stay_signed_in);
        playden::LocalSessionRepository sessions(user_root, [](const std::string& diagnostic) {
            playden::app::AppendLogLine(log_root, "storage.log", diagnostic);
        }, &session_vault);
        // Off: a session.v1 left from before is deleted unread.
        if (!stay_signed_in) (void)sessions.Clear();
        playden::steam::LibraryClient owned_library(paths.trust_store);
        playden::LocalSessionRepository library_sessions(user_root, {}, &session_vault);
        playden::Storage library_storage(user_root);
        playden::steam::CmClient cm_client(paths.trust_store, library_storage);
        cm_client.SetOwner("library");
        cm_client.SetSharedSession(steam_cm);
        playden::steam::EntitledLibraryBackend library_backend(owned_library, cm_client);
        playden::steam::LicensedDepots licensed_depots;
        library_backend.SetLicensedDepots(&licensed_depots);
        library_backend.SetAppNameStorage(&library_storage);
        // Family sharing diagnostics, with the CM license lines.
        library_backend.SetFamilyDiagnostics(paths.trust_store, [](const std::string& line) {
            playden::app::AppendLogLine(log_root, "steam-cm.log", line);
        });
        // Steam collections (#536), read with each library load; one log line per read, without names.
        library_backend.SetCollectionsSource([&cm_client](const playden::StoredSession& session,
                                                          const std::atomic<bool>& cancel) {
            return playden::steam::FetchLibraryCollections(cm_client, session, cancel, [](const std::string& line) {
                playden::app::AppendLogLine(log_root, "steam-cm.log", line);
            });
        });
        playden::LibraryCache library_cache(library_storage);
        playden::CollectionsCache collections_cache(library_storage);
        playden::LibraryService library_service(library_backend,library_sessions,&library_cache,
                                                std::function<std::uint64_t()>{},&collections_cache);
        playden::PreferencesStore preferences(library_storage);
        bool saved_steam_invisible = false;
        bool saved_steam_online_notice = true;
        {
            // A download resumed at startup starts before the UI has loaded the settings: it reads the saved ones.
            const auto saved = preferences.Load().preferences;
            // So does the Steam session's first logon, and a kept handoff written at sign-in (Appear invisible).
            saved_steam_invisible = saved.steam_invisible;
            saved_steam_online_notice = saved.steam_online_notice;
            if (steam_cm_options.friends && saved.steam_invisible)
                playden::steam::SetCmPersonaState(*steam_cm, playden::steam::cm::kPersonaStateInvisible);
            downloads_slow_network.store(saved.downloads_slow_network);
            {
                std::lock_guard lock(download_server_mutex);
                download_server = saved.download_server;
            }
            const std::lock_guard<std::mutex> guard(content_language_lock);
            content_language = saved.content_language;
        }
        playden::OrganizationStore organization(library_storage);
        // Each store account's last update check, next to its library cache: Steam's by account number, GOG's by
        // its account key (read and written only once GOG signs in).
        playden::UpdateCheckStore update_checks(library_storage);
        playden::UpdateCheckStore gog_update_checks(library_storage,"updates-gog-");
        playden::UpdateCheckStore epic_update_checks(library_storage,"updates-epic-");
        playden::app::PersistenceService persistence(preferences,organization,&update_checks);
        persistence.SetUpdateChecks(playden::Store::kGog,&gog_update_checks);
        persistence.SetUpdateChecks(playden::Store::kEpic,&epic_update_checks);
        playden::steam::CmClient details_cm(paths.trust_store, library_storage);
        details_cm.SetOwner("details");
        details_cm.SetSharedSession(steam_cm);
        // The install sheet's exact sizes: manifests through the details connection, never written anywhere.
        playden::steam::CmClient sizes_cm(paths.trust_store, library_storage);
        sizes_cm.SetOwner("sizes");
        sizes_cm.SetSharedSession(steam_cm);
        playden::steam::CdnClient details_cdn(paths.trust_store);
        playden::steam::DepotInstaller details_measurer(sizes_cm, details_cdn);
        // The free DLC Steam refused: the install runner's and the game page's.
        playden::steam::FreeDlcMemory free_dlc_memory(library_storage);
        playden::steam::CmAppDetailsSource details_source(details_cm);
        details_source.SetMeasurer(&details_measurer, &sizes_cm);
        details_source.SetLog([](std::uint32_t app, const char* step, const char* result, const std::string& detail) {
            playden::app::AppendLogLine(log_root, "install.log", "app=" + std::to_string(app) + " step=" + step + " result=" + result + " detail=" + detail);
        });
        details_source.SetLicensedDepots(&licensed_depots);
        details_source.SetFreeDlcMemory(&free_dlc_memory);
        details_source.SetContentLanguage([] { return selected_content_language(); });
        playden::LocalSessionRepository details_sessions(user_root, {}, &session_vault);
        playden::steam::AppDetailsService app_details(details_source, details_sessions);
        playden::steam::CmClient install_cm(paths.trust_store, library_storage);
        install_cm.SetOwner("install");
        install_cm.SetSharedSession(steam_cm);
        playden::steam::CdnClient install_cdn(paths.trust_store);
        playden::LocalSessionRepository install_sessions(user_root, {}, &session_vault);
        playden::steam::SteamInstallRunner install_runner(install_sessions, install_cm, install_cdn);
        install_runner.SetTuning([root = paths.title_root] {
            // A developer's tuning file wins over the setting.
            const auto file = root + "/dev/download-tuning.txt";
            if (::access(file.c_str(), F_OK) == 0) return playden::steam::ReadDownloadTuning(file);
            playden::steam::DownloadTuning tuning;
            if (downloads_slow_network.load()) tuning.slots = 8;
            {
                std::lock_guard lock(download_server_mutex);
                tuning.fastest = download_server == playden::steam::kFastestDownloadServer;
                if (!tuning.fastest) tuning.preferred_server = download_server;
            }
            return tuning;
        });
        install_runner.SetContentLanguage([] { return selected_content_language(); });
        install_runner.SetLicensedDepots(&licensed_depots);
        install_runner.SetFreeDlcMemory(&free_dlc_memory);
        install_runner.SetLog([](std::uint32_t app, const char* step, const char* category, const char* detail) {
            char line[640];
            if (std::string(step) == "install-removal")
                std::snprintf(line, sizeof(line), "install-removal done app=%u %s", app, detail);
            else
                std::snprintf(line, sizeof(line), "app=%u step=%s result=%s detail=%s", app, step, category, detail);
            playden::app::AppendLogLine(log_root, "install.log", line);
        });
        playden::steam::CmClient cloud_cm(paths.trust_store, library_storage);
        cloud_cm.SetOwner("cloud");
        cloud_cm.SetSharedSession(steam_cm);
        playden::steam::HttpClient cloud_http(paths.trust_store);
        playden::steam::SteamCloudRunner cloud_runner(cloud_cm, cloud_http);
        cloud_runner.SetLog([](std::uint32_t app, const char* event, const std::string& message) {
            playden::app::AppendLogLine(log_root, "cloud.log", "app=" + std::to_string(app) + " event=" + event + " " + message);
        });
        playden::LocalSessionRepository cloud_sessions(user_root, {}, &session_vault);
        playden::steam::CloudService cloud(cloud_runner, cloud_sessions);
        simulation.SetLogDirectory(log_root);
        // Playden's own update: it looks for a newer release on GitHub at startup, stages it on
        // request, and swaps the app (and kit) when Playden quits for it. Start() runs before the
        // runtime admits the kit: an update that did not take puts the previous kit back.
        playden::steam::HttpClient update_http(paths.trust_store);
        playden::update::UpdateConfig update_config;
        update_config.latest_release_url = "https://api.github.com/repos/leolobato/playden-ps5/releases/latest";
        update_config.releases_page = "https://github.com/leolobato/playden-ps5/releases";
        update_config.nightly_page = "https://builds.playden.club/";
        update_config.title_id = PLAYDEN_PS5_TITLE_ID;
        update_config.installed_root = std::string("/data/homebrew/") + PLAYDEN_PS5_TITLE_ID;
        update_config.work_root = "/data/playden/self-update";
        update_config.kits_root = "/data/playden/kits";
        // The kit this build was made for: downloaded at the first start (or over a kit it can't use).
        update_config.kit_id = playden::runtime::kDevelopmentKitId;
        update_config.kit_manifest_sha256 = playden::runtime::kExpectedKitManifestSha256;
        for (const auto& renamed : playden::runtime::kKitIdRenames)
            if (std::string(renamed.to) == playden::runtime::kDevelopmentKitId) update_config.renamed_kit_ids.push_back(renamed.from);
        update_config.appmeta_root = std::string("/user/appmeta/") + PLAYDEN_PS5_TITLE_ID;
        update_config.registered_app_root = std::string("/user/app/") + PLAYDEN_PS5_TITLE_ID;
        update_config.layout_journal = "/data/playden/runtime-state/layout-0.6.json";
        update_config.current = playden::update::CurrentVersion();
        update_config.nightly_base = playden::update::NightlyBase();
        // The saved track. Nightly needs nightly-updates; without it a saved Nightly is Beta (and stays saved).
        const auto saved_track = preferences.Load().preferences;
        update_config.track = !saved_track.beta_updates ? playden::update::UpdateTrack::kStable
                              : saved_track.nightly_updates && features.nightly_updates ? playden::update::UpdateTrack::kNightly
                                                                                         : playden::update::UpdateTrack::kBeta;
        // nightly-updates: the Updates picker in Settings, and the nightly builds site (the Nightly track's builds,
        // and a running nightly's own runtime kit on any track).
        simulation.SetNightlyUpdatesEnabled(features.nightly_updates);
        if (features.nightly_updates) update_config.nightly_site = "https://builds.playden.club/";
        update_config.fetch = [&update_http](const playden::steam::HttpRequest& request, const std::atomic<bool>& cancel) {
            return update_http.Perform(request, cancel);
        };
        update_config.hash_file = [](const std::string& path) { return playden::runtime::HashArtifactFile(path); };
        // Which kit a folder holds. A newer kit may use a schema or contract this build can't judge;
        // its bytes are vouched for by the zip's SHA-256 (GitHub's digest, or the nightly builds list) and the
        // per-file checks, and the new Playden admits it at startup against the pin it carries. Only a kit whose files don't match its own manifest is refused.
        update_config.verify_kit = [](const std::string& root) -> std::optional<std::string> {
            namespace rt = playden::runtime;
            const auto result = rt::VerifyInstalledKit(root, rt::DevelopmentKitAdmission());
            if (result.manifest_sha256.empty() || result.status == rt::KitManifestStatus::kIntegrityFailure)
                return std::nullopt;
            if (result.status != rt::KitManifestStatus::kVerified)
                playden::app::AppendLogLine(log_root, "update.log", "self-update: kit " + root + " status=" +
                    std::to_string(static_cast<int>(result.status)) + " (" + result.reason + ") accepted by digest");
            return result.manifest_sha256;
        };
        // The title's folders under /data and /user are root-owned: renames there need root briefly.
        update_config.as_root = [](const std::function<bool()>& work) { return playden::ps5::WithRoot(work); };
        update_config.free_bytes = [](const std::string& path) -> std::optional<std::uint64_t> {
            const auto space = playden::steam::QueryVolumeSpace(path, playden::steam::kConsoleSystemReserve);
            if (!space) return std::nullopt;
            return space->free_bytes;
        };
        update_config.log = [](const std::string& line) { playden::app::AppendLogLine(log_root, "update.log", line); };
        update_config.local_release_dir = paths.title_root + "/dev/update-local";
        // The publisher packs (publisher-pack-download): each pinned archive from builds.playden.club, put in place
        // without asking whenever it isn't there. They share the version's folder: each install keeps the others.
        if (features.publisher_pack_download) {
            namespace rt = playden::runtime;
            for (const auto& release : rt::PinnedPublisherReleases()) {
                playden::update::UpdateConfig::PublisherPack pack;
                pack.name = std::string(release.publisher == rt::Publisher::kUbisoft
                                            ? "Ubisoft Connect"
                                            : (release.publisher == rt::Publisher::kEA ? "EA" : "Rockstar Games")) +
                            " pack";
                pack.url = rt::PublisherArchiveUrl(rt::kPublisherPackVersion, release);
                pack.allowed_url_prefix = rt::kPublisherPackBaseUrl;
                pack.archive = release.archive;
                pack.size = release.size;
                pack.sha256 = release.sha256;
                // Hashing opens files through ManagedDirectory, which refuses a changed effective user: root isn't
                // raised by another thread meanwhile.
                pack.ready = [publisher = release.publisher] {
                    const auto hold = playden::ps5::HoldEffectiveUid();
                    const auto status = rt::CheckPublisherPack(rt::kPublisherPackRoot);
                    return rt::PublisherSupported(status, publisher);
                };
                pack.hash_file = [](const std::string& path) {
                    const auto hold = playden::ps5::HoldEffectiveUid();
                    return rt::HashArtifactFile(path);
                };
                pack.install = [release](const std::string& archive, std::string* reason) {
                    const auto hold = playden::ps5::HoldEffectiveUid();
                    rt::PublisherPackInstall install;
                    install.pack_root = rt::kPublisherPackRoot;
                    install.version = rt::kPublisherPackVersion;
                    install.release = release;
                    for (const auto& other : rt::PinnedPublisherReleases())
                        if (other.archive != release.archive) install.siblings.push_back(other);
                    install.cache_root = rt::kPublisherCacheRoot;
                    // The pack folder may be root's (an FTP upload): the steps there run as root, briefly.
                    install.as_root = [](const std::function<bool()>& work) { return playden::ps5::WithRoot(work); };
                    install.log = [](const std::string& line) { playden::app::AppendLogLine(log_root, "update.log", line); };
                    return rt::InstallPublisherPack(install, archive, reason);
                };
                update_config.packs.push_back(std::move(pack));
            }
        }
        playden::update::UpdateService self_update(std::move(update_config));
        playden::app::AppendLogLine(log_root, "update.log",
                                    "self-update: Playden " + playden::update::CurrentVersion().ToString() + " started");
        self_update.Start();
        self_update.Check(false);
        // "Export as file" writes into its own folder beside the logs (/data/playden/exported-recipes), readable over
        // FTP but never in a log report. Older versions wrote into the logs folder: those move once.
        const auto exported_recipes = std::filesystem::path(log_root).parent_path() / playden::kExportedRecipesFolder;
        for (const auto& line : playden::MoveLogsFolderRecipes(log_root, exported_recipes))
            playden::app::AppendLogLine(log_root, "launch.log", line);
        simulation.SetRecipeExportTarget(exported_recipes, playden::ps5::ConsoleFirmwareVersion().value_or(""));
        // Community recipes, kept by content in the user data (community/recipe_store.h). The runtime
        // reads the objects games use through a second store on the same folder; the service that
        // fetches them starts once the runtime is up (after the root grant and the settings storage).
        const std::string community_root = user_root + "/community-recipes";
        auto community_objects = std::make_shared<playden::community::RecipeStore>(community_root);
        auto community_keep = std::make_shared<playden::homebrew::CommunityKeepSet>();
        // The runtime worker's own view of the session, for games set to Steam features = Online.
        playden::LocalSessionRepository online_sessions(user_root, {}, &session_vault);
        playden::Storage online_storage(user_root);
        // Steam's shared redistributables (app 228980) a game's MFC comes from, kept once per console: their own CM
        // client on the shared session.
        playden::steam::CmClient redist_cm(paths.trust_store, library_storage);
        redist_cm.SetOwner("redist");
        redist_cm.SetSharedSession(steam_cm);
        playden::steam::CdnClient redist_cdn(paths.trust_store);
        playden::steam::DepotInstaller redist_installer(redist_cm, redist_cdn);
        playden::steam::SharedRedistCache redist_cache(
            [&redist_cm](const playden::StoredSession& session, const std::vector<std::uint32_t>& apps,
                         const std::atomic<bool>& cancel) { return redist_cm.FetchAppInfo(session, apps, cancel); },
            redist_installer);
        // A game's Steam Input configuration from Steam (#1500): its own CM client on the shared session, used on the
        // runtime worker only.
        playden::steam::CmClient steam_input_cm(paths.trust_store, library_storage);
        steam_input_cm.SetOwner("steam-input");
        steam_input_cm.SetSharedSession(steam_cm);
        // Per-game runtime: private bottles and PS5 titles from the admitted kit.
        // Its worker owns OWNER records, native inventory and publication.
        std::unique_ptr<playden::homebrew::RuntimeHost> runtime_host;
        if (native_access.runtime_ready && !paths.runtime_data_root.empty()) {
            namespace rt = playden::runtime;
            playden::homebrew::RuntimeHostConfig config;
            config.boundary = "/data";
            config.state_root = std::filesystem::path(paths.runtime_data_root) / "runtime-state";
            config.homebrew_root = "/data/homebrew";
            config.layout_paths = rt::LayoutPaths{paths.title_root, "/data/playden/user", "/data/playden/logs",
                                                   "/data/playden-games", "/data/playden/runtime-state", "/data"};
            config.cloud_saves_root = "/data/playden-games/.playden-saves";
            config.play_history_root = user_root;  // play-history.v1 beside the library files (#446)
            config.as_root = [](const std::function<bool()>& work) { return playden::ps5::WithRoot(work); };
            config.writable_folders = {"/data/homebrew", "/data/playden", "/data/playden-games", "/data/playden/user",
                                       "/data/playden/logs"};
            config.registry_transport = playden::ps5::ShadowMountPost;
            // A publisher pack's sign-in refresh (stage manifest "refresh"), over HTTPS with the store's trust anchors.
            config.publisher_refresh = playden::homebrew::PublisherRefreshFetch(paths.trust_store);
            config.admit_kit = [](std::string* reason) -> std::optional<playden::homebrew::RuntimeKit> {
                const auto firmware = playden::ps5::ConsoleFirmwareVersion();
                playden::app::AppendLogLine(log_root, "runtime.log", "console_firmware=" + firmware.value_or("unknown") + " " +
                    playden::ps5::ConsoleFirmwareDiagnostics() + " " +
                    playden::ps5::TitleRegistry(playden::ps5::ShadowMountPost).DescribeVersion());
                const auto admission = rt::DevelopmentKitAdmission();
                auto admitted = rt::VerifyInstalledKit(rt::kDevelopmentKitRoot, admission);
                std::string ignored;
                for (const auto& name : admitted.ignored_capabilities) ignored += (ignored.empty() ? "" : ",") + name;
                const auto wrapper = admitted.sources.find("wrapper");
                const auto revision = wrapper != admitted.sources.end() && wrapper->second.count("revision")
                    ? wrapper->second.at("revision") : std::string{};
                playden::app::AppendLogLine(log_root, "runtime.log", std::string("kit_admission root=") +
                    rt::kDevelopmentKitRoot + " status=" + std::to_string(static_cast<int>(admitted.status)) + " reason=" + admitted.reason +
                    " manifest=" + admitted.manifest_sha256 + " expected=" + admission.expected_manifest_sha256 +
                    " prospero_win=" + revision + (admitted.source_dirty ? "-dirty" : "") +
                    " ignored_capabilities=" + (ignored.empty() ? "-" : ignored));
                if (admitted.status != rt::KitManifestStatus::kVerified || !admitted.view) {
                    *reason = "The runtime kit is missing or incomplete.";
                    return std::nullopt;
                }
                return playden::homebrew::RuntimeKit{*admitted.view, admitted.capabilities, admitted.manifest_sha256,
                                                     admission.expected_manifest_sha256, revision, admitted.source_dirty};
            };
            config.package_operations.hash_file = rt::HashArtifactFile;
            config.package_operations.hash_bytes = rt::HashArtifactBytes;
            config.package_operations.free_bytes = [](const std::filesystem::path& path) -> std::optional<std::uint64_t> {
                const auto space = playden::steam::QueryVolumeSpace(path.string(), playden::steam::kConsoleSystemReserve);
                return space ? std::optional<std::uint64_t>{space->free_bytes} : std::nullopt;
            };
            config.package_operations.free_space_unverifiable = !playden::steam::VolumeSpaceSupported();
            config.package_operations.validate_bottle = [](const std::filesystem::path& bottle) {
                std::error_code error;
                for (const char* name : {"system.reg", "user.reg", "userdef.reg"})
                    if (!std::filesystem::is_regular_file(bottle / name, error)) return false;
                return true;
            };
            config.runtime_dir = paths.title_root + "/runtime";
            // Publisher accounts sit beside the Steam session, in the user data root.
            config.publisher_account_root = user_root;
            config.publisher_pack_download = features.publisher_pack_download;
            // A game set to Steam features = Online signs in with the account's refresh token and Playden's device
            // fields, under a login ID of its own so neither session replaces the other.
            config.online_session = [&online_sessions, &online_storage,
                                     test_file = (paths.runtime_data_root.empty() ? user_root : paths.runtime_data_root) +
                                                 "/steam-host-test-session.txt"]() -> std::optional<rt::OnlineSession> {
#if PLAYDEN_DEV_BUILD
                // Development builds only: a test account's session in <data>/steam-host-test-session.txt
                // (account_name=, steam_id=, refresh_token= lines) goes to the game instead of the signed-in
                // account's, so a console run can sign Steam's client in without the console's own account.
                if (std::FILE* file = std::fopen(test_file.c_str(), "rb")) {
                    char text[4096];
                    const std::size_t size = std::fread(text, 1, sizeof text - 1, file);
                    std::fclose(file);
                    text[size] = 0;
                    rt::OnlineSession test;
                    char* rest = nullptr;
                    for (char* line = strtok_r(text, "\r\n", &rest); line; line = strtok_r(nullptr, "\r\n", &rest)) {
                        const std::string entry(line);
                        const auto equals = entry.find('=');
                        if (equals == std::string::npos) continue;
                        const auto key = entry.substr(0, equals), value = entry.substr(equals + 1);
                        if (key == "account_name") test.account_name = value;
                        else if (key == "steam_id") test.steam_id = std::strtoull(value.c_str(), nullptr, 10);
                        else if (key == "refresh_token") test.refresh_token = value;
                    }
                    std::memset(text, 0, sizeof text);
                    if (!test.account_name.empty() && test.steam_id && !test.refresh_token.empty()) {
                        playden::app::AppendLogLine(log_root, "runtime.log", "online session from the test file (dev build)");
                        const auto device =
                            playden::steam::MakeDeviceIdentity(playden::steam::LoadOrCreateDeviceSeed(online_storage));
                        test.machine_name = device.machine_name;
                        test.machine_id = device.machine_id;
                        test.login_id = rt::BridgeLoginId(device.login_id);
                        return test;
                    }
                }
#endif
                auto loaded = online_sessions.Load();
                if (!loaded.ok() || !loaded.value()) return std::nullopt;
                auto& stored = *loaded.value();
                // The loaded copy holds both tokens: wiped on every way out.
                struct Wipe {
                    playden::StoredSession& session;
                    ~Wipe() {
                        playden::steam::ZeroizeSecret(session.refresh_token);
                        playden::steam::ZeroizeSecret(session.access_token);
                    }
                } wipe{stored};
                if (stored.refresh_token.empty()) return std::nullopt;
                const auto device =
                    playden::steam::MakeDeviceIdentity(playden::steam::LoadOrCreateDeviceSeed(online_storage));
                rt::OnlineSession session;
                session.steam_id = stored.steam_id;
                session.account_name = stored.account_name;
                session.refresh_token = stored.refresh_token;
                session.machine_name = device.machine_name;
                session.machine_id = device.machine_id;
                session.login_id = rt::BridgeLoginId(device.login_id);
                session.cell_id = stored.cell_id.value_or(0);
                return session;
            };
            config.settings_record = [file = settings_file](const playden::GameId& game) -> std::optional<rt::GameSettingsRecord> {
                std::map<playden::GameId, rt::GameSettingsRecord> records; std::string reason;
                if (!file || !rt::LoadGameSettingsFile(file->string(), &records, &reason)) return std::nullopt;
                const auto found = records.find(game);
                return found == records.end() ? std::nullopt : std::optional<rt::GameSettingsRecord>(found->second);
            };
            // Read again for each record resolved, as the settings above: the UI saves them while Playden runs.
            config.my_presets = [file = settings_file]() -> std::vector<rt::MyPreset> {
                std::vector<rt::MyPreset> presets; std::string reason;
                if (!file || !rt::ReadMyPresetsFile(rt::MyPresetsPath(*file).string(), &presets, &reason)) return {};
                return presets;
            };
            config.my_templates = [file = settings_file]() -> std::vector<rt::MyTemplate> {
                std::vector<rt::MyTemplate> templates; std::string reason;
                if (!file || !rt::ReadMyTemplatesFile(rt::MyTemplatesPath(*file).string(), &templates, &reason)) return {};
                return templates;
            };
            config.log = [](const std::string& line) { playden::app::AppendLogLine(log_root, "runtime.log", line); };
            config.processor = []() -> std::optional<rt::ProcessorDescription> {
                static const auto console = playden::ps5::ConsoleProcessorInfo();
                if (!console) return std::nullopt;
                return rt::ProcessorDescription{console->tsc_mhz, console->count, console->vendor,
                                                console->identifier, console->name};
            };
            config.community_recipe_bytes = playden::homebrew::CommunityRecipeBytes(community_objects);
            config.system_notification = [](const std::string& text) {
                if (!playden::ps5::PostSystemNotification(text))
                    playden::app::AppendLogLine(log_root, "runtime.log", "system notification not shown");
            };
            config.title_log = [](const std::string& title, const std::string& text) {
                // Copied after the first frame (RuntimeHost::CopyTitleLogs), while a report may read the folder: written
                // beside its name and moved over it, so a reader sees the old copy or the new one. The partial file's
                // name is no title's log or extra (logs_source.cpp, collect_logs.py). The folder is open on the LAN, so
                // the copy loses Epic's launch code, the Epic and Rockstar accounts and any token
                // (diagnostics::TitleLogCopy).
                const auto path = log_root + "/title-" + title + ".log";
                const auto partial = log_root + "/title-copy-" + title + ".log";
                const auto copy = playden::diagnostics::TitleLogCopy(text);
                if (FILE* file = std::fopen(partial.c_str(), "wb")) {
                    const bool written = std::fwrite(copy.data(), 1, copy.size(), file) == copy.size();
                    if (std::fclose(file) == 0 && written) std::rename(partial.c_str(), path.c_str());
                    else std::remove(partial.c_str());
                }
            };
            // The game's PS5 title icon, from its Steam cover; without one, the game's own icon
            // file (a GOG copy's .ico), its program's own icon, then the packaged generic icon.
            // Only a missing generic icon leaves the kit's.
            std::optional<std::string> generic_icon;
            if (FILE* file = std::fopen((paths.assets_root + "/generic-title-icon.png").c_str(), "rb")) {
                std::string bytes;
                char chunk[4096];
                for (std::size_t count; (count = std::fread(chunk, 1, sizeof(chunk), file)) > 0;)
                    bytes.append(chunk, count);
                std::fclose(file);
                if (!bytes.empty()) generic_icon = std::move(bytes);
            }
            // Owned DLC: the game's looked-up DLC that the last license read of this account grants.
            config.owned_dlc = [&library_backend, &licensed_depots](std::uint64_t steam_id, std::uint32_t app_id) {
                std::vector<std::uint32_t> owned;
                const auto grant = licensed_depots.Get(steam_id);
                if (!grant) return owned;
                for (const auto dlc : library_backend.DlcOf(app_id))
                    if (grant->apps.count(dlc)) owned.push_back(dlc);
                return owned;
            };
            // The Source SDK Base apps the last license read of this account grants.
            config.owned_sdk_apps = [&licensed_depots](std::uint64_t steam_id) -> std::optional<std::vector<std::uint32_t>> {
                const auto grant = licensed_depots.Get(steam_id);
                if (!grant) return std::nullopt;
                std::vector<std::uint32_t> owned;
                for (const auto app : playden::runtime::kSourceSdkBaseApps)
                    if (grant->apps.count(app)) owned.push_back(app);
                return owned;
            };
            config.title_icon = [trust = paths.trust_store, art_cache_dir, generic_icon](
                                    const playden::GameId& game, const std::filesystem::path& program,
                                    const std::filesystem::path& icon_file) -> std::optional<std::string> {
                // A store with no cover for the game (an imported one) gets the generic icon.
                const auto source = playden::homebrew::CoverUrl(game);
                std::optional<playden::homebrew::ArtworkImage> cover;
                if (!source.empty()) {
                    playden::homebrew::HttpArtworkBackend backend(trust, art_cache_dir);
                    const std::atomic<bool> cancel{false};
                    cover = backend.Load({1, game, source}, cancel);
                }
                if (auto icon = cover ? playden::homebrew::MakeTitleIcon(*cover) : std::nullopt) return icon;
                // A GOG copy's own icon file, as the library's poster shows it.
                const auto file = icon_file.empty() ? std::nullopt : playden::homebrew::ReadIconFile(icon_file.string());
                if (auto icon = file ? playden::homebrew::MakeProgramTitleIcon(*file) : std::nullopt) {
                    playden::app::AppendLogLine(log_root, "runtime.log", "title icon app=" + playden::ToKey(game) +
                                                " uses the game's icon file: no cover file=" + icon_file.filename().string() +
                                                " size=" + std::to_string(file->width) + "x" + std::to_string(file->height));
                    return icon;
                }
                if (!icon_file.empty())
                    playden::app::AppendLogLine(log_root, "runtime.log", "title icon app=" + playden::ToKey(game) +
                                                " can't read the game's icon file file=" + icon_file.filename().string());
                // An imported game, or a Steam game without a cover: the icon inside its program.
                const auto own = program.empty() ? std::nullopt : playden::homebrew::ReadProgramIcon(program.string());
                if (auto icon = own ? playden::homebrew::MakeProgramTitleIcon(*own) : std::nullopt) {
                    playden::app::AppendLogLine(log_root, "runtime.log", "title icon app=" + playden::ToKey(game) +
                                                " uses the program's icon: no cover program=" + program.filename().string() +
                                                " size=" + std::to_string(own->width) + "x" + std::to_string(own->height));
                    return icon;
                }
                playden::app::AppendLogLine(log_root, "runtime.log", "title icon app=" + playden::ToKey(game) +
                                            (generic_icon ? " uses the generic icon: no cover or program icon"
                                                          : " has no cover, program icon or generic icon"));
                return generic_icon;
            };
            // An imported game's own pictures for its first title (#444): icon0.png, and pic0.dds and pic1.dds.
            config.folder_title_art = [](const playden::GameId& game, const std::filesystem::path& root)
                -> std::optional<playden::runtime::TitleArtSeed> {
                auto art = playden::homebrew::MakeFolderArt(root);
                for (const auto& problem : art.problems)
                    playden::app::AppendLogLine(log_root, "runtime.log", "folder art app=" + playden::ToKey(game) +
                                                " not used: " + problem);
                if (!art.icon_png && !art.background_dds && !art.snd0_at9) return std::nullopt;
                playden::runtime::TitleArtSeed seed;
                seed.icon_png = std::move(art.icon_png);
                if (art.background_dds) {
                    seed.sce_sys_files.emplace_back("pic0.dds", *art.background_dds);
                    seed.sce_sys_files.emplace_back("pic1.dds", std::move(*art.background_dds));
                }
                if (art.snd0_at9) seed.sce_sys_files.emplace_back("snd0.at9", *art.snd0_at9);
                playden::app::AppendLogLine(log_root, "runtime.log", "folder art app=" + playden::ToKey(game) +
                                            " icon=" + (seed.icon_png ? "1" : "0") +
                                            " background=" + (seed.sce_sys_files.empty() ? "0" : "1"));
                return seed;
            };
            // A store game's hero picture for its first title: pic0.dds and pic1.dds.
            config.store_title_art = [trust = paths.trust_store, art_cache_dir](
                const playden::GameId& game, const std::string& hero_url)
                -> std::optional<playden::runtime::TitleArtSeed> {
                const auto source = hero_url.empty() ? playden::homebrew::HeroUrl(game) : hero_url;
                if (source.empty()) return std::nullopt;
                playden::homebrew::HttpArtworkBackend backend(trust, art_cache_dir);
                const std::atomic<bool> cancel{false};
                const auto hero = backend.Load({1, game, source}, cancel);
                auto background = hero ? playden::homebrew::MakeTitleBackground(
                                             *hero, playden::homebrew::BackgroundFit::kWhole) : std::nullopt;
                if (!background) {
                    playden::app::AppendLogLine(log_root, "runtime.log", "store art app=" + playden::ToKey(game) +
                                                " background=0");
                    return std::nullopt;
                }
                playden::runtime::TitleArtSeed seed;
                seed.sce_sys_files.emplace_back("pic0.dds", *background);
                seed.sce_sys_files.emplace_back("pic1.dds", std::move(*background));
                playden::app::AppendLogLine(log_root, "runtime.log", "store art app=" + playden::ToKey(game) +
                                            " background=1");
                return seed;
            };
            // What Playden downloads for a game's bottle (Microsoft's Visual C++ redistributable, for games that need
            // MFC): ranged HTTPS GETs on the worker, with its own client made on first use. Redirects are followed by
            // hand to other HTTPS addresses; the bytes are checked against their pinned SHA-256 afterwards.
            // Where a Steam game keeps its Steam Input manifest, or for a game that ships none the configuration its
            // developer published (#1500): appinfo, and for the second the Workshop file's details and its download,
            // with the session the worker read.
            config.steam_input_config = [&steam_input_cm, client = std::make_shared<std::unique_ptr<playden::steam::HttpClient>>(),
                                         trust = paths.trust_store](
                                            std::uint32_t app, const rt::OnlineSession& online,
                                            const std::atomic<bool>& cancel,
                                            std::string* detail) -> std::optional<rt::SteamInputConfigCache> {
                if (!*client) *client = std::make_unique<playden::steam::HttpClient>(trust);
                playden::StoredSession session;
                session.steam_id = online.steam_id;
                session.account_name = online.account_name;
                session.refresh_token = online.refresh_token;
                if (online.cell_id) session.cell_id = online.cell_id;
                const auto got = playden::steam::FetchSteamInputConfig(steam_input_cm, session, **client, app, cancel);
                playden::steam::ZeroizeSecret(session.refresh_token);
                *detail = got.detail;
                if (got.outcome == playden::steam::SteamInputConfigOutcome::kFailed) return std::nullopt;
                rt::SteamInputConfigCache cache;
                cache.manifest_path = got.manifest_path;
                if (got.outcome == playden::steam::SteamInputConfigOutcome::kFound) {
                    cache.published_file_id = got.choice.published_file_id;
                    cache.controller_type = got.choice.controller_type;
                    cache.text = got.text;
                }
                return cache;
            };
            config.shared_redist = [&redist_cache](std::uint32_t depot, const std::string& file_name,
                                                   const rt::OnlineSession* online, const std::atomic<bool>& cancel) {
                using Depot = playden::homebrew::RuntimeHostConfig::SharedDepot;
                using Status = playden::steam::SharedDepotResult::Status;
                // The account the worker read before its hold (RuntimeHostConfig::shared_redist): never read here.
                std::optional<playden::StoredSession> session;
                if (online) {
                    session.emplace();
                    session->steam_id = online->steam_id;
                    session->account_name = online->account_name;
                    session->refresh_token = online->refresh_token;
                    if (online->cell_id) session->cell_id = online->cell_id;
                }
                const auto got = redist_cache.Get(session ? &*session : nullptr, depot, "/data/playden/redist/steam",
                                                  online != nullptr, cancel, file_name);
                if (session) playden::steam::ZeroizeSecret(session->refresh_token);
                Depot out;
                out.status = got.status == Status::kReady       ? Depot::Status::kReady
                             : got.status == Status::kNotCached ? Depot::Status::kNotCached
                             : got.status == Status::kRefused   ? Depot::Status::kRefused
                             : got.status == Status::kUnavailable || got.status == Status::kCanceled
                                 ? Depot::Status::kUnavailable
                                 : Depot::Status::kFailed;
                out.file = got.file;
                out.downloaded = got.downloaded;
                out.detail = got.detail;
                return out;
            };
            static constexpr const char* kPinnedDepots = "/data/playden/redist/steam-pinned";
            config.pinned_depot_file = [&redist_cache](std::uint32_t owner_app, std::uint32_t depot,
                                                       std::uint64_t manifest_id, const std::string& file_path,
                                                       const rt::OnlineSession* online, const std::atomic<bool>& cancel,
                                                       const std::function<void(std::uint64_t, std::uint64_t)>& progress) {
                using Depot = playden::homebrew::RuntimeHostConfig::SharedDepot;
                using Status = playden::steam::SharedDepotResult::Status;
                std::optional<playden::StoredSession> session;
                if (online) {
                    session.emplace();
                    session->steam_id = online->steam_id;
                    session->account_name = online->account_name;
                    session->refresh_token = online->refresh_token;
                    if (online->cell_id) session->cell_id = online->cell_id;
                }
                // The account the worker read before its hold, as for shared_redist: never read here.
                const auto got = redist_cache.GetPinned(
                    session ? &*session : nullptr, owner_app, depot, manifest_id, kPinnedDepots, file_path, cancel,
                    [&progress](const playden::steam::InstallProgress& at) {
                        if (progress) progress(at.download_done, at.download_total);
                    });
                if (session) playden::steam::ZeroizeSecret(session->refresh_token);
                Depot out;
                out.status = got.status == Status::kReady       ? Depot::Status::kReady
                             : got.status == Status::kNotCached ? Depot::Status::kNotCached
                             : got.status == Status::kRefused   ? Depot::Status::kRefused
                             : got.status == Status::kUnavailable || got.status == Status::kCanceled
                                 ? Depot::Status::kUnavailable
                                 : Depot::Status::kFailed;
                out.file = got.file;
                out.downloaded = got.downloaded;
                out.detail = got.detail;
                return out;
            };
            config.drop_pinned_depot = [](std::uint32_t depot, std::uint64_t manifest_id, std::string* why) {
                return playden::steam::SharedRedistCache::DropPinned(kPinnedDepots, depot, manifest_id, why);
            };
            config.fetch_range = [client = std::make_shared<std::unique_ptr<playden::steam::HttpClient>>(),
                                  trust = paths.trust_store](const std::string& url, std::uint64_t offset,
                                                             std::uint64_t length, const std::atomic<bool>& cancel,
                                                             std::string* error) -> std::optional<std::string> {
                if (!*client) *client = std::make_unique<playden::steam::HttpClient>(trust);
                std::string target = url;
                for (int hop = 0; hop <= 5; ++hop) {
                    playden::steam::HttpRequest request;
                    request.url = target;
                    request.headers = {{"User-Agent", "Playden"},
                                       {"Range", "bytes=" + std::to_string(offset) + "-" + std::to_string(offset + length - 1)}};
                    request.timeout_ms = playden::steam::kMaxHttpTimeoutMs;
                    request.max_response_bytes = static_cast<std::size_t>(length) + 1;
                    const auto response = (*client)->Perform(request, cancel);
                    const long status = response.status_code;
                    if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
                        target.clear();
                        for (const auto& [name, value] : response.headers)
                            if (strcasecmp(name.c_str(), "location") == 0) target = value;
                        if (target.rfind("https://", 0) != 0) {
                            *error = "redirected to an address Playden doesn't follow";
                            return std::nullopt;
                        }
                        continue;
                    }
                    if (!response.ok() || (status != 206 && !(status == 200 && offset == 0)) ||
                        response.body.size() != length) {
                        *error = "status " + std::to_string(status) + " error " +
                                 std::to_string(static_cast<int>(response.error)) + " bytes " +
                                 std::to_string(response.body.size());
                        return std::nullopt;
                    }
                    return std::string(response.body.begin(), response.body.end());
                }
                *error = "too many redirects";
                return std::nullopt;
            };
            // The length of a publisher's installer (Ubisoft Connect's): one byte asked for, the total read from
            // Content-Range. Redirects only to other HTTPS addresses; the files taken from it are checked by hash.
            config.fetch_size = [client = std::make_shared<std::unique_ptr<playden::steam::HttpClient>>(),
                                 trust = paths.trust_store](const std::string& url, const std::atomic<bool>& cancel,
                                                            std::string* error) -> std::optional<std::uint64_t> {
                if (!*client) *client = std::make_unique<playden::steam::HttpClient>(trust);
                std::string target = url;
                for (int hop = 0; hop <= 5; ++hop) {
                    if (target.rfind("https://", 0) != 0) {
                        *error = "redirected to an address Playden doesn't follow";
                        return std::nullopt;
                    }
                    playden::steam::HttpRequest request;
                    request.url = target;
                    request.headers = {{"User-Agent", "Playden"}, {"Range", "bytes=0-0"}};
                    request.timeout_ms = playden::steam::kMaxHttpTimeoutMs;
                    // Room for a redirect's small HTML body (a response over the limit loses its status and
                    // headers); a server that ignores Range and sends the whole installer still goes over it.
                    request.max_response_bytes = 64 * 1024;
                    const auto response = (*client)->Perform(request, cancel);
                    const long status = response.status_code;
                    std::string location, range;
                    for (const auto& [name, value] : response.headers) {
                        if (strcasecmp(name.c_str(), "location") == 0) location = value;
                        if (strcasecmp(name.c_str(), "content-range") == 0) range = value;
                    }
                    if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
                        target = location;
                        continue;
                    }
                    // "bytes 0-0/<total>"
                    const auto slash = range.rfind('/');
                    if (!response.ok() || status != 206 || range.rfind("bytes 0-0/", 0) != 0 || slash == std::string::npos ||
                        slash + 1 >= range.size() || range.size() - slash - 1 > 15 ||
                        range.find_first_not_of("0123456789", slash + 1) != std::string::npos) {
                        *error = "status " + std::to_string(status) + " error " +
                                 std::to_string(static_cast<int>(response.error));
                        return std::nullopt;
                    }
                    return static_cast<std::uint64_t>(std::strtoull(range.c_str() + slash + 1, nullptr, 10));
                }
                *error = "too many redirects";
                return std::nullopt;
            };
            // Valve's Steam client manifest (a few KB, its length unknown): one HTTPS GET on the worker, redirects only to
            // other HTTPS addresses; Playden reads the version and the package's SHA-256 from it.
            config.fetch_text = [client = std::make_shared<std::unique_ptr<playden::steam::HttpClient>>(),
                                 trust = paths.trust_store](const std::string& url, std::size_t max_bytes,
                                                            const std::atomic<bool>& cancel,
                                                            std::string* error) -> std::optional<std::string> {
                if (!*client) *client = std::make_unique<playden::steam::HttpClient>(trust);
                std::string target = url;
                for (int hop = 0; hop <= 5; ++hop) {
                    if (target.rfind("https://", 0) != 0) {
                        *error = "not an HTTPS address";
                        return std::nullopt;
                    }
                    playden::steam::HttpRequest request;
                    request.url = target;
                    request.headers = {{"User-Agent", "Playden"}};
                    request.timeout_ms = playden::steam::kMaxHttpTimeoutMs;
                    request.max_response_bytes = max_bytes;
                    const auto response = (*client)->Perform(request, cancel);
                    const long status = response.status_code;
                    if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
                        target.clear();
                        for (const auto& [name, value] : response.headers)
                            if (strcasecmp(name.c_str(), "location") == 0) target = value;
                        continue;
                    }
                    if (!response.ok() || status != 200) {
                        *error = "status " + std::to_string(status) + " error " +
                                 std::to_string(static_cast<int>(response.error)) + " bytes " +
                                 std::to_string(response.body.size());
                        return std::nullopt;
                    }
                    return std::string(response.body.begin(), response.body.end());
                }
                *error = "too many redirects";
                return std::nullopt;
            };
            // An any-title kit's helper serves the game titles listed here (root-owned).
            config.write_title_allow_list = playden::ps5::WriteTitleAllowList;
            config.hold_effective_uid = playden::ps5::HoldEffectiveUid;
            config.try_hold_effective_uid = [](bool* busy) {
                auto held = playden::ps5::TryHoldEffectiveUid();
                *busy = !held;
                return held;
            };
            // Play: start a prepared title with its session argument. LncUtil is
            // resolved through the system service module (its static imports are null).
            config.launch_title = [](const std::string& title, const std::vector<std::string>& arguments) {
                static auto api = [] {
                    auto resolved = playden::ps5::ResolveTitleApi(
                        {sceSysmoduleLoadModuleInternal, sceSysmoduleGetModuleHandleInternal, sceKernelDlsym},
                        sceUserServiceGetForegroundUser);
                    if (!resolved.launch && !resolved.public_launch) {
                        resolved.public_launch = sceSystemServiceLaunchApp;
                        resolved.foreground_user = sceUserServiceGetForegroundUser;
                    }
                    return resolved;
                }();
                static playden::ps5::TitleBackend backend(api);
                const auto result = backend.Launch(title, arguments);
                char line[160];
                std::snprintf(line, sizeof(line), "launch_title title=%s stage=%s accepted=%d result=0x%08x",
                              title.c_str(), result.stage.c_str(), result.ok, unsigned(result.code));
                playden::app::AppendLogLine(log_root, "runtime.log", line);
                return result;
            };
            // Uninstall removes the game's PS5 title through Playden's one-shot title
            // remover payload, which the payload loader runs outside this title.
            config.unregister_title = [title_root = paths.title_root](const std::string& title, const std::string& nonce) {
                playden::ps5::TitleRemoverConfig remover;
                remover.payload = title_root + "/title-remover.elf";
                remover.send = playden::ps5::SendToPayloadLoader;
                const auto outcome = playden::ps5::RunTitleRemover(remover, title, nonce);
                return playden::homebrew::TitleRemoverResult{outcome.sent, outcome.code, outcome.detail};
            };
            runtime_host = std::make_unique<playden::homebrew::RuntimeHost>(std::move(config));
            runtime_host->SetSteamInvisible(saved_steam_invisible);
            runtime_host->SetSteamOnlineNotice(saved_steam_online_notice);
            if (!runtime_host->Start())
                playden::app::AppendLogLine(log_root, "runtime.log", "runtime worker could not start");
        }
        if (runtime_host && !runtime_host->WaitForStartup()) {
            native_access.runtime_ready = false;
            native_access.error = runtime_host->Snapshot().reason;
            show_root_access_missing(display, native_access);
            display.close();
            hui::sys::quit();
            return 0;
        }
        // Community recipes and sharing. Each HTTP client is declared first: its service uses it until it stops.
        std::optional<playden::steam::HttpClient> community_http;
        std::unique_ptr<playden::community::CommunityRecipeService> community;
        std::optional<playden::steam::HttpClient> sharing_http;
        std::unique_ptr<playden::homebrew::SharingService> sharing;
        {
            community_http.emplace(paths.trust_store);
            playden::community::RecipeServiceConfig community_config;
            community_config.store_root = community_root;
            {
                std::string endpoints_line;
                community_config.endpoints = playden::community::LoadEndpoints(
                    user_root + "/" + playden::community::kDevEndpointsFileName, &endpoints_line);
                if (!endpoints_line.empty())
                    playden::app::AppendLogLine(log_root, "community.log", playden::diagnostics::RedactSecrets(endpoints_line));
            }
            community_config.fetch = [client = &*community_http](const playden::steam::HttpRequest& request, const std::atomic<bool>& cancel) {
                return client->Perform(request, cancel);
            };
            // The sharing ID (Phase 5) never reaches a log: every line goes through the redaction.
            community_config.log = [](const std::string& line) {
                playden::app::AppendLogLine(log_root, "community.log", playden::diagnostics::RedactSecrets(line));
            };
            community_config.feature_enabled = [online_steam = features.online_steam](const std::string& feature) {
                return feature == "online-steam" && online_steam;
            };
            // Garbage collection after a refresh keeps what games use, once the runtime knows its installs.
            community_config.referenced = playden::homebrew::CommunityKeepCallback(community_keep);
            const auto community_endpoints = community_config.endpoints;
            community = std::make_unique<playden::community::CommunityRecipeService>(std::move(community_config));
            community->Start();
            // Sharing recipes and votes: its own worker and HTTP client, the sharing ID and the vote memory in the
            // same folder. Only that worker reads the sharing ID.
            sharing_http.emplace(paths.trust_store);
            playden::homebrew::SharingServiceConfig sharing_config;
            sharing_config.store_root = community_root;
            sharing_config.endpoints = community_endpoints;
            sharing_config.fetch = [client = &*sharing_http](const playden::steam::HttpRequest& request, const std::atomic<bool>& cancel) {
                return client->Perform(request, cancel);
            };
            sharing_config.log = [](const std::string& line) {
                playden::app::AppendLogLine(log_root, "community.log", playden::diagnostics::RedactSecrets(line));
            };
            // A test report's logs: what web access serves, read and redacted the same way.
            sharing_config.logs = playden::web::LogsPaths{log_root, "/data/homebrew",
                                                          paths.runtime_data_root.empty() ? std::string() : paths.runtime_data_root + "/kits",
                                                          "/data/homebrew/" PLAYDEN_PS5_TITLE_ID};
            sharing = std::make_unique<playden::homebrew::SharingService>(std::move(sharing_config));
            sharing->Start();
        }
        simulation.SetSharingContext(playden::ps5::ConsoleFirmwareVersion().value_or(""),
                                     playden::update::BuildVersionText());
        auto games_root = playden::ps5::EffectiveGamesRoot(paths);
        if (const auto journal = playden::runtime::LoadLayoutJournal("/data/playden/runtime-state");
            journal && (journal->step == "games-moved" || journal->step == "done"))
            games_root = "/data/playden-games";
        // A console-formatted M.2's root belongs to root: Playden's folder there is made as root.
        auto install_volumes = playden::steam::DiscoverInstallVolumes(
            playden::steam::ConsoleVolumeCandidates(paths.title_root, games_root),
            [](const std::function<bool()>& work) { return playden::ps5::WithRoot(work); });
        for (const auto& volume : install_volumes)
            playden::app::AppendLogLine(log_root, "install.log", "volume id=" + volume.id + " root=" + volume.games_root +
                                        " writable=" + (volume.available ? "1" : "0"));
        // imports.json, declared before the install service and the registry: the copy runner and the
        // Local store read it until they stop.
        std::unique_ptr<playden::Storage> import_storage;
        std::unique_ptr<playden::stores::local::ImportStore> imports;
        std::unique_ptr<playden::stores::local::LocalCopyRunner> copy_runner;
        if (!paths.runtime_data_root.empty()) {
            import_storage = std::make_unique<playden::Storage>(
                playden::Storage((std::filesystem::path(paths.runtime_data_root) / "runtime-state").string()).OpenTree());
            imports = std::make_unique<playden::stores::local::ImportStore>(*import_storage);
            // "Copy into Playden": imported games become managed installs.
            playden::stores::local::LocalCopyOptions copy_options;
            copy_options.log = [](const std::string& line) { playden::app::AppendLogLine(log_root, "install.log", line); };
            // A game set up to play from its folder keeps its PS5 title: the title follows the copy,
            // or the move's rename runs under the title's lease (RuntimeHost::Relocate).
            copy_options.relocate = [host = runtime_host.get(), volumes = install_volumes](
                                        const playden::stores::local::LocalRelocation& relocation) {
                using Local = playden::stores::local::LocalRelocationResult;
                using Runtime = playden::homebrew::RuntimeRelocationResult;
                Local answer;
                if (!host) {
                    answer.outcome = Local::Outcome::kBusy;
                    answer.message = "The runtime services are unavailable.";
                    return answer;
                }
                playden::homebrew::RuntimeRelocation request;
                request.runtime_number = relocation.runtime_number;
                request.to = relocation.root;
                request.volume_id = relocation.volume_id;
                if (request.volume_id.empty())
                    for (const auto& volume : volumes)
                        if (relocation.root.rfind(volume.games_root + "/", 0) == 0) request.volume_id = volume.id;
                request.move_files = relocation.move_files;
                const auto result = host->Relocate(std::move(request), std::chrono::minutes(2));
                answer.outcome = result.outcome == Runtime::Outcome::kDone   ? Local::Outcome::kDone
                                 : result.outcome == Runtime::Outcome::kBusy ? Local::Outcome::kBusy
                                                                             : Local::Outcome::kFailed;
                answer.message = result.message;
                return answer;
            };
            copy_options.as_root = [](const std::function<bool()>& work) { return playden::ps5::WithRoot(work); };
            copy_runner = std::make_unique<playden::stores::local::LocalCopyRunner>(*imports, std::move(copy_options));
        }
        // Moving installed games between drives: the game's PS5 title follows the copy under its publication
        // lease (RuntimeHost::Relocate), as for an imported game's copy.
        playden::installs::GameMoveOptions move_options;
        move_options.log = [](const std::string& line) { playden::app::AppendLogLine(log_root, "install.log", line); };
        move_options.hold_effective_uid = playden::ps5::HoldEffectiveUid;
        move_options.relocate = [host = runtime_host.get()](const playden::installs::GameRelocation& relocation) {
            using Move = playden::installs::GameRelocationResult;
            using Runtime = playden::homebrew::RuntimeRelocationResult;
            Move answer;
            if (!host) {
                answer.outcome = Move::Outcome::kBusy;
                answer.message = "The runtime services are unavailable.";
                return answer;
            }
            // Without its number the game's title can't be found: nothing moves yet.
            const auto number = host->RuntimeNumberFor(relocation.game);
            if (!number) {
                answer.outcome = Move::Outcome::kBusy;
                answer.message = "Playden is busy with this game. Try again in a moment.";
                return answer;
            }
            playden::homebrew::RuntimeRelocation request;
            request.runtime_number = *number;
            request.to = relocation.to;
            request.volume_id = relocation.volume_id;
            request.move_files = relocation.move_files;
            const auto result = host->Relocate(std::move(request), std::chrono::minutes(2));
            answer.outcome = result.outcome == Runtime::Outcome::kDone   ? Move::Outcome::kDone
                             : result.outcome == Runtime::Outcome::kBusy ? Move::Outcome::kBusy
                                                                         : Move::Outcome::kFailed;
            answer.message = result.message;
            return answer;
        };
        playden::installs::GameMover game_mover(std::move(move_options));
        // GOG, with the gog-store line (after the /data grant, as Steam's session): declared before the install
        // service, which runs its install runner, and before the registry, which owns its account and library
        // source. Off, nothing is made; a GOG session left from an earlier run still goes when "Stay signed in" is
        // off.
        playden::homebrew::GogWiringConfig gog_config;
        gog_config.enabled = features.gog_store;
        gog_config.stay_signed_in = stay_signed_in;
        gog_config.user_root = user_root;
        gog_config.ca_bundle = paths.trust_store;
        gog_config.log_directory = log_root;
        gog_config.install_log_directory = log_root;
        gog_config.library_storage = &library_storage;
        gog_config.content_language = [] { return selected_content_language(); };
        // Installed GOG games' records and folders, for their updates, as Steam's details source has them. The
        // install service is made below (it runs GOG's install runner), so they reach it through this pointer, set
        // once it is made; the controller's Shutdown joins the details worker before the install service stops.
        playden::steam::InstallService* gog_installs = nullptr;
        gog_config.installed_record = [&gog_installs](const playden::GameId& id) -> std::optional<playden::installs::InstalledRecord> {
            if (!gog_installs) return std::nullopt;
            const auto snapshot = gog_installs->Snapshot();
            for (const auto& game : snapshot.installed)
                if (game.id == id && game.available) return game.record;
            return std::nullopt;
        };
        gog_config.install_root = [&gog_installs](const playden::GameId& id) -> std::optional<std::string> {
            if (!gog_installs) return std::nullopt;
            const auto snapshot = gog_installs->Snapshot();
            for (const auto& game : snapshot.installed)
                if (game.id == id && game.available) return game.root;
            return std::nullopt;
        };
        const auto gog = playden::homebrew::MakeGogServices(std::move(gog_config));
        // Without the GOG store there are no GOG tags: a saved GOG tag view falls back at once instead of waiting.
        if (!gog) simulation.UpdateStoreCollections(playden::Store::kGog, {});
        playden::homebrew::EpicWiringConfig epic_config;
        epic_config.enabled = features.epic_store;
        epic_config.stay_signed_in = stay_signed_in;
        epic_config.user_root = user_root;
        epic_config.ca_bundle = paths.trust_store;
        epic_config.log_directory = log_root;
        epic_config.launcher_exe_path = paths.title_root + "/runtime/epic-launch/epic-launch.exe";
        epic_config.library_storage = &library_storage;
        epic_config.content_language = [] { return selected_content_language(); };
        epic_config.installed_bindings = [&gog_installs]() {
            std::map<std::string, playden::epic::InstalledAssetBinding> out;
            if (!gog_installs) return out;
            const auto snapshot = gog_installs->Snapshot();
            for (const auto& game : snapshot.installed) {
                if (game.id.store == playden::Store::kEpic && game.available && game.record && game.record->epic) {
                    out[game.id.value] = {game.record->epic->namespace_id, game.record->epic->app_name};
                }
            }
            return out;
        };
        // Installed Epic games' records and folders, for their updates, through the same pointer as GOG's.
        epic_config.installed_record = [&gog_installs](const playden::GameId& id) -> std::optional<playden::installs::InstalledRecord> {
            if (!gog_installs) return std::nullopt;
            const auto snapshot = gog_installs->Snapshot();
            for (const auto& game : snapshot.installed)
                if (game.id == id && game.available) return game.record;
            return std::nullopt;
        };
        epic_config.install_root = [&gog_installs](const playden::GameId& id) -> std::optional<std::string> {
            if (!gog_installs) return std::nullopt;
            const auto snapshot = gog_installs->Snapshot();
            for (const auto& game : snapshot.installed)
                if (game.id == id && game.available) return game.root;
            return std::nullopt;
        };
        const auto epic = playden::homebrew::MakeEpicServices(std::move(epic_config));
        // The EA store (ea-store line): its account is the EA publisher account the runtime host keeps.
        playden::homebrew::EaWiringConfig ea_config;
        ea_config.enabled = features.ea_store;
        ea_config.ca_bundle = paths.trust_store;
        ea_config.log_directory = log_root;
        ea_config.library_storage = &library_storage;
        ea_config.runtime = runtime_host.get();
        ea_config.content_language = [] { return selected_content_language(); };
        ea_config.installed_record = [&gog_installs](const playden::GameId& id) -> std::optional<playden::installs::InstalledRecord> {
            if (!gog_installs) return std::nullopt;
            const auto snapshot = gog_installs->Snapshot();
            for (const auto& game : snapshot.installed)
                if (game.id == id && game.available) return game.record;
            return std::nullopt;
        };
        const auto ea = playden::homebrew::MakeEaServices(std::move(ea_config));
        if (features.ea_store && !ea)
            playden::app::AppendLogLine(log_root, "launch.log", "ea-store off: the runtime services are unavailable");
        // Workshop items (#856) go into the game's bottle; none until the runtime host knows the game's installs.
        const auto workshop_bottle = [host = runtime_host.get()](std::uint32_t app) -> std::optional<std::string> {
            if (!host) return std::nullopt;
            const auto snapshot = host->Snapshot();
            if (!snapshot.installs_known) return std::nullopt;
            for (const auto& install : snapshot.installs)
                if (install.game == playden::GameId::Steam(app) && !install.prefix_root.empty())
                    return host->HostFilePath(install.prefix_root);
            return std::nullopt;
        };
        install_runner.SetWorkshopBottle(workshop_bottle);
        playden::installs::InstallService::Runners install_runners{{playden::Store::kSteam, &install_runner}};
        if (copy_runner) install_runners[playden::Store::kLocal] = copy_runner.get();
        if (gog) install_runners[playden::Store::kGog] = gog->install_runner();
        if (epic) install_runners[playden::Store::kEpic] = epic->install_runner();
        if (ea) install_runners[playden::Store::kEa] = ea->install_runner();
        playden::steam::InstallService installs(std::move(install_runners), std::move(install_volumes));
        gog_installs = &installs;
        installs.SetMoveRunner(&game_mover);
        installs.SetLog([](const std::string& line) { playden::app::AppendLogLine(log_root, "install.log", line); });
        // Installed games' records, for their updates. Set before the controller asks for details; its
        // Shutdown joins the details worker before the install service stops.
        details_source.SetInstalled([&installs](std::uint32_t app) -> std::optional<playden::installs::InstalledRecord> {
            const auto snapshot = installs.Snapshot();
            for (const auto& game : snapshot.installed)
                if (game.id == playden::GameId::Steam(app) && game.available) return game.record;
            return std::nullopt;
        });
        details_source.SetInstallRoot([&installs](std::uint32_t app) -> std::optional<std::string> {
            const auto snapshot = installs.Snapshot();
            for (const auto& game : snapshot.installed)
                if (game.id == playden::GameId::Steam(app) && game.available) return game.root;
            return std::nullopt;
        });
        playden::steam::CmClient servers_cm(paths.trust_store, library_storage);
        servers_cm.SetOwner("servers");
        servers_cm.SetSharedSession(steam_cm);
        playden::steam::CdnClient servers_cdn(paths.trust_store);
        playden::LocalSessionRepository servers_sessions(user_root, {}, &session_vault);
        playden::steam::CdnDownloadServerSource servers_source(servers_cm, servers_cdn, [&installs] {
            const auto snapshot = installs.Snapshot();
            const playden::steam::InstalledGame* newest = nullptr;
            for (const auto& game : snapshot.installed)
                if (game.available && game.id.steam_app() && (!newest || game.finished_at > newest->finished_at)) newest = &game;
            return newest ? *newest->id.steam_app() : 0u;
        });
        playden::steam::DownloadServerService servers(servers_source, servers_sessions);
        // The Workshop items sheet's listings (#856): subscriptions over the shared session beside the bottle's items.
        playden::steam::CmClient workshop_cm(paths.trust_store, library_storage);
        workshop_cm.SetOwner("workshop");
        workshop_cm.SetSharedSession(steam_cm);
        playden::LocalSessionRepository workshop_sessions(user_root, {}, &session_vault);
        playden::steam::WorkshopListingConfig workshop_config;
        workshop_config.bottle = workshop_bottle;
        workshop_config.subscriptions = [&workshop_cm](const playden::StoredSession& session, std::uint32_t app,
                                                       const std::atomic<bool>& cancel) {
            return playden::steam::FetchWorkshopSubscriptions(workshop_cm, session, app, cancel, [](const std::string& line) {
                playden::app::AppendLogLine(log_root, "install.log", line);
            });
        };
        workshop_config.log = [](const std::string& line) { playden::app::AppendLogLine(log_root, "install.log", line); };
        playden::steam::WorkshopListingService workshop_listing(workshop_sessions, std::move(workshop_config));
        // Steam friends, online-steam only: kept on the shared session, read by the friends worker.
        std::unique_ptr<playden::steam::CmClient> friends_cm;
        std::unique_ptr<playden::LocalSessionRepository> friends_sessions;
        std::unique_ptr<playden::steam::CmFriendsSource> friends_source;
        std::unique_ptr<playden::steam::FriendsService> friends;
        if (playden::runtime::OnlineSteamEnabled()) {
            friends_cm = std::make_unique<playden::steam::CmClient>(paths.trust_store, library_storage);
            friends_cm->SetOwner("friends");
            friends_cm->SetSharedSession(steam_cm);
            friends_sessions = std::make_unique<playden::LocalSessionRepository>(user_root, playden::LocalSessionRepository::DiagnosticReport{}, &session_vault);
            friends_source = std::make_unique<playden::steam::CmFriendsSource>(*friends_cm, steam_cm);
            friends = std::make_unique<playden::steam::FriendsService>(*friends_source, *friends_sessions);
            friends->SetLog([](const std::string& line) { playden::app::AppendLogLine(log_root, "steam-cm.log", line); });
        }
        servers.SetLog([](std::uint32_t app, const char* step, const char* category, const char* detail) {
            char line[640];
            std::snprintf(line, sizeof(line), "app=%u step=%s result=%s detail=%s", app, step, category, detail);
            playden::app::AppendLogLine(log_root, "install.log", line);
        });
        // A games folder made over FTP is often root's and 0755: checked (and opened up) as a download starts.
        // Only the games folder itself: the primary volume's parent is /data, never chmodded.
        installs.SetFolderCheck([](const std::string& games_root) {
            const std::filesystem::path root(games_root);
            return playden::runtime::EnsureWritableFolders(
                {root},
                [](const std::function<bool()>& work) { return playden::ps5::WithRoot(work); },
                [](const std::string& line) { playden::app::AppendLogLine(log_root, "install.log", line); });
        });
        const auto auth_log = [](const std::string& line) { playden::app::AppendLogLine(log_root, "auth.log", "sign-in " + line); };
        playden::stores::Registry stores;
        stores.Add(std::make_unique<playden::stores::SteamAccount>(auth, sessions, auth_log));
        stores.Add(std::make_unique<playden::stores::SteamLibrarySource>(library_service));
        stores.Add(std::make_unique<playden::stores::SteamDetailsSource>(app_details));
        if (gog) gog->Register(stores, simulation);
        if (epic) epic->Register(stores, simulation);
        if (ea) ea->Register(stores, simulation);
        // Imported games: imports.json next to installs.json in the runtime state folder; their
        // folders in /data/playden-import and playden/import on each drive (a drive counts while mounted).
        // Recipe files from a paired browser, and the playden/recipe.json in a game's folder when it is added: kept through the
        // community service.
        auto recipe_imports = std::make_shared<playden::homebrew::WebRecipeImports>();
        recipe_imports->SetKeeper([service = community.get()](const std::string& bytes, std::string* error) {
            return service->KeepObject(bytes, error);
        }, community_keep);
        recipe_imports->SetFeatureCheck([online_steam = features.online_steam](const std::string& feature) {
            return feature == "online-steam" && online_steam;
        });
        playden::stores::local::LocalLibrarySource* local_library = nullptr;
        if (imports) {
            playden::stores::local::LocalLibraryConfig import_config;
            import_config.log = [](const std::string& line) { playden::app::AppendLogLine(log_root, "install.log", line); };
            // A drop-folder game's root-owned FTP files are opened (0777/0666) at Add and before each Play.
            playden::stores::local::DropFolderAccessOptions drop_access;
            drop_access.as_root = [](const std::function<bool()>& work) { return playden::ps5::WithRoot(work); };
            drop_access.log = import_config.log;
            import_config.open_drop_folder = playden::stores::local::MakeDropFolderOpener(std::move(drop_access));
            import_config.copy_into_playden = [&installs, runner = copy_runner.get()](
                                                  const playden::stores::local::ImportEntry& entry, const std::string& source,
                                                  const std::string& volume_id, std::uint32_t runtime_number) {
                return runner->Enqueue(installs, entry, source, volume_id, runtime_number);
            };
            import_config.move_into_playden = [&installs, runner = copy_runner.get()](
                                                  const playden::stores::local::ImportEntry& entry, const std::string& source,
                                                  std::uint32_t runtime_number) {
                return runner->Move(installs, entry, source, runtime_number);
            };
            import_config.remove_copy_folder = [runner = copy_runner.get()](const std::string& root) { return runner->Remove(root).empty(); };
            import_config.game_program = [](const std::string& folder, const std::string& program) {
                return playden::runtime::GameProgramInstead(folder, program);
            };
            import_config.keep_folder_recipe = playden::homebrew::FolderRecipeKeeper(recipe_imports);
            import_config.check_folder_art = [](const std::string& folder) { return playden::homebrew::CheckFolderArt(folder); };
            auto source = std::make_unique<playden::stores::local::LocalLibrarySource>(*imports, std::move(import_config));
            local_library = source.get();
            copy_runner->SetChanged([local_library] { local_library->Reload(); });
            stores.Add(std::move(source));
        }
        // Web access, phase 0: with /data/playden/dev/web-probe present, a bare listener on 7031 answers every
        // request with "ok" and logs each socket call to web.log, to learn whether a title can listen at all.
        playden::web::Server web_probe;
        const bool web_probe_on = !paths.runtime_data_root.empty() &&
                                  access((paths.runtime_data_root + "/dev/web-probe").c_str(), F_OK) == 0;
        if (web_probe_on) {
            const auto web_log = [](const std::string& line) { playden::app::AppendLogLine(log_root, "web.log", "probe " + line); };
            std::string netctl;
            const auto netctl_address = playden::ps5::ConsoleAddress(&netctl);
            const auto udp_address = playden::web::LocalAddress();
            web_log("address udp=" + (udp_address.empty() ? std::string("unknown") : udp_address) + " netctl=" +
                    (netctl_address.empty() ? std::string("unknown") : netctl_address) + " " + netctl);
            playden::web::ServerOptions probe;
            probe.first_port = probe.last_port = 7031;
            probe.verbose = true;
            probe.log = web_log;
            std::string error;
            if (web_probe.Start(probe, [](const playden::web::Request&, playden::web::Response& response) {
                    response.Send(200, "text/plain", "ok\n");
                }, &error))
                web_log("listening port=" + std::to_string(web_probe.port()));
        }
        // Web access: the logs page on the local network (off while the probe holds port 7031).
        playden::web::ServiceConfig web_config;
        web_config.paths = {log_root, "/data/homebrew", paths.runtime_data_root.empty() ? std::string() : paths.runtime_data_root + "/kits",
                            "/data/homebrew/" PLAYDEN_PS5_TITLE_ID};
        web_config.server.log = [](const std::string& line) { playden::app::AppendLogLine(log_root, "web.log", line); };
        web_config.address_fallback = [] { return playden::ps5::ConsoleAddress(); };
        // Files: path work waits for the runtime's batches, and never runs while root is raised (effective_uid.cpp).
        web_config.files.try_hold = [] { return playden::ps5::TryHoldEffectiveUid(); };
        web_config.files.free_space = [](const std::string& path) -> std::optional<std::uint64_t> {
            const auto space = playden::steam::QueryVolumeSpace(path, playden::steam::kConsoleSystemReserve);
            return space ? std::optional<std::uint64_t>(space->free_bytes) : std::nullopt;
        };
        for (const auto& private_path : playden::runtime::PrivateProfilePaths())
            web_config.files.private_profile_paths.push_back(private_path.generic_string());
        // Browsers paired with "Remember this browser": hashes of their tokens in user data, kept across restarts.
        web_config.files.pairing.store_root = user_root + "/web-access";
        // A game's page offers its exported recipe for download.
        web_config.files.exported_recipes = (std::filesystem::path(log_root).parent_path() / playden::kExportedRecipesFolder).string();
        web_config.files.import_recipe = [recipe_imports](const std::string& game, std::string file) {
            return recipe_imports->Import(game, std::move(file));
        };
        if (gog) gog->ConfigureWeb(web_config);
        playden::web::Service web(std::move(web_config));
        // Publisher accounts (Rockstar Games), signed in from the phone: the one-time page on the local
        // network (the default route's address, port 8099 or one of the next nine) hands the credential
        // to the runtime host, which keeps it. Declared before the controller, after the runtime host:
        // the pages close, and a check still running ends, before the host goes away.
        playden::homebrew::PublisherAccounts::Config publisher_config;
        publisher_config.now_unix = [] { return static_cast<std::int64_t>(std::time(nullptr)); };
        publisher_config.submit = [host = runtime_host.get()](playden::runtime::Publisher publisher, std::string credential) {
            playden::runtime::PhoneRelayAnswer answer;
            if (!host) {
                playden::steam::ZeroizeSecret(credential);
                answer.message = "The runtime services are unavailable.";
                return answer;
            }
            const auto outcome = host->SubmitPublisherSignInNow(publisher, std::move(credential), std::chrono::seconds(30));
            answer.ok = outcome.ok;
            answer.display = outcome.display;
            answer.message = outcome.message;
            return answer;
        };
        publisher_config.log = [](const std::string& line) { playden::app::AppendLogLine(log_root, "runtime.log", line); };
        playden::homebrew::PublisherAccounts publisher_accounts(std::move(publisher_config));
        playden::homebrew::Controller services(simulation, stores, &persistence, &installs, &cloud, runtime_host.get(), auth_log);
        services.SetPublisherAccounts(&publisher_accounts);
        services.SetDownloadServers(&servers);
        services.SetWorkshopListing(&workshop_listing);
        services.SetFriends(friends.get());
        if (gog) gog->Attach(services);
        if (!web_probe_on) services.SetWebAccess(&web);
        services.SetRecipeImports(recipe_imports);
        services.SetLocalLibrary(local_library);
        playden::steam::StoreDetailsService store_details(playden::homebrew::StoreFetch(paths.trust_store));
        if (epic) store_details.SetResolver(playden::Store::kEpic, epic->StoreDetailsResolver());
        if (ea) store_details.SetResolver(playden::Store::kEa, ea->StoreDetailsResolver());
        services.SetStoreDetails(&store_details);
        services.SetSelfUpdate(&self_update);
        // Without a runtime here the installed games' recipes are unknown: nothing is collected.
        services.SetCommunityRecipes(community.get(), community_keep, /*no_runtime_installs=*/false);
        services.SetSharing(sharing.get());
        // A game bought or added to the library elsewhere: Steam pushes the new license list.
        services.SetLicenseChanges([steam_cm] { return playden::steam::CmLicenseChanges(*steam_cm); });
        services.SetShutdownLog([](const std::string& line) { playden::app::AppendLogLine(log_root, "launch.log", line); });
        // "Saved UI data is unavailable" names no file or reason: the log does.
        services.SetPersistenceLog([](const std::string& line) { playden::app::AppendLogLine(log_root, "launch.log", line); });
        // Friends tab › Appear invisible: Playden's own Steam session shows the choice at once (online-steam only).
        services.SetSteamPersona([steam_cm, friends = steam_cm_options.friends](bool invisible) {
            if (friends)
                playden::steam::SetCmPersonaState(*steam_cm, invisible ? playden::steam::cm::kPersonaStateInvisible
                                                                       : playden::steam::cm::kPersonaStateOnline);
        });
        // One setting for all stores.
        services.SetStaySignedIn([&sessions, user_root, gog_services = gog.get(), epic_services = epic.get()](bool stay) {
            const auto moved = sessions.SetPersist(stay);
            playden::app::AppendLogLine(log_root, "auth.log", std::string("stay signed in ") + (stay ? "on" : "off") +
                                                                  " moved=" + (moved.ok() ? "1" : "0"));
            if (gog_services) gog_services->SetStaySignedIn(stay);
            playden::homebrew::ApplyEpicStaySignedIn(epic_services, stay, user_root, log_root);
        });
#endif
#if PLAYDEN_UI_SIMULATION
        playden::homebrew::Render renderer(paths.assets_root);
#else
        playden::homebrew::HttpArtworkBackend artwork_backend(paths.trust_store, art_cache_dir);
        // Games without store art show the icon inside their program, read from the game's files.
        playden::homebrew::ProgramIconArtworkBackend program_icons(artwork_backend);
        playden::homebrew::ArtworkService artwork(program_icons);
        playden::homebrew::Render renderer(paths.assets_root, &artwork);
#endif
        hui::ps5::Pad pad;
        pad.open();
        {
            // Playden reads every signed-in user's controller and takes input from the one
            // used last, starting with the foreground user's (the initial user's when there
            // is none); log both so a controller that does nothing can be explained.
            int initial = -1;
            uint32_t foreground = 0;
            const int initial_rc = sceUserServiceGetInitialUser(&initial);
            const int foreground_rc = sceUserServiceGetForegroundUser(&foreground);
            char line[160];
            std::snprintf(line, sizeof(line), "pad users initial=%d rc=0x%08x foreground=%u rc=0x%08x", initial,
                          unsigned(initial_rc), unsigned(foreground), unsigned(foreground_rc));
            playden::app::AppendLogLine(log_root, "launch.log", line);
        }
        int keyboard_user = -1;
        sceUserServiceGetInitialUser(&keyboard_user);
        playden::app::AppendLogLine(log_root, "launch.log", "keyboard preload status=" + std::to_string(keyboard_module));
        char system_keyboard_line[64];
        std::snprintf(system_keyboard_line, sizeof(system_keyboard_line), "system keyboard preload status=0x%08x",
                      unsigned(system_keyboard_module));
        playden::app::AppendLogLine(log_root, "launch.log", system_keyboard_line);
        UsbKeyboard keyboard(keyboard_user, log_root);
        playden::homebrew::KeyboardInput keyboard_input;
        // Text fields open the system keyboard, so Remote Play's keyboard can type into them;
        // Playden's own keyboard stays for a field the system keyboard refused.
        playden::ps5::SystemKeyboard system_keyboard;
        std::uint64_t offered_editor = 0;
        simulation.SetSystemKeyboardAvailable(system_keyboard_module == 0);
        hui::InputTracker tracker;
        std::array<hui::PadSample, 64> samples{};
        bool presented = false;
        bool was_connected = true;
        std::vector<playden::GameId> dev_prepares;  // imported games the request file asked to prepare
        std::uint64_t dev_prepares_until = 0;
        std::uint64_t last_render_us = 0;
        int slow_frames = 0;
        bool system_menu_open = false;
        for (;;) {
            const auto now = hui::sys::monotonic_us();
            const auto count = pad.read(samples);
            const auto input = tracker.update(std::span<const hui::PadSample>(samples.data(), count), now);
            if (pad.system_menu_open() != system_menu_open) {
                // Input is held back while a system menu covers Playden; log it so a
                // controller that seems to do nothing (or too much) can be explained.
                system_menu_open = pad.system_menu_open();
                playden::app::AppendLogLine(log_root, "launch.log",
                                            system_menu_open ? "pad system menu open" : "pad system menu closed");
            }
            if (input.connected != was_connected) {
                simulation.SetControllerConnected(input.connected);
                was_connected = input.connected;
            }
            const auto& editor = simulation.state().editor;
            // The frame the dialog closes in carries the press that closed it (Done, Enter, Escape): it
            // does not reach Playden, or it would also press the row under the field.
            bool dialog_closed = false;
            if (system_keyboard.active()) {
                // The field went away (a sign-in finished, for example): so does the dialog.
                if (!editor.active || editor.serial != offered_editor) system_keyboard.Close();
                const auto state = system_keyboard.Poll();
                dialog_closed = state != playden::ps5::SystemKeyboard::State::kOpen;
                if (dialog_closed) simulation.SetSystemKeyboardOpen(false);
                if (state == playden::ps5::SystemKeyboard::State::kAccepted) {
                    simulation.SubmitEditorText(system_keyboard.Take());
                    // A value the field refused (a duplicate name, say) leaves it open: offer it again.
                    if (simulation.state().editor.active) {
                        offered_editor = 0;
                        simulation.SetSystemKeyboardOpen(true);
                    }
                }
                else if (state == playden::ps5::SystemKeyboard::State::kCancelled && editor.active) simulation.action("circle");
                if (state != playden::ps5::SystemKeyboard::State::kOpen)
                    playden::app::AppendLogLine(log_root, "launch.log", "system keyboard closed state=" + std::to_string(static_cast<int>(state)));
            } else if (editor.active && editor.serial != offered_editor && !input.is_held(hui::Action::confirm) &&
                       !input.is_held(hui::Action::menu)) {
                offered_editor = editor.serial;
                std::string refused;
                // A value the field refused comes back with the reason in the title: the system keyboard hides Playden's notice.
                std::string title = editor.purpose;
                for (const auto& notice : simulation.state().notices)
                    if (notice.id == "setting-validation" && !notice.detail.empty()) title += ": " + notice.detail;
                const bool opened = system_keyboard.Open(title, editor.value, editor.secret, &refused);
                simulation.SetSystemKeyboardOpen(opened);
                playden::app::AppendLogLine(log_root, "launch.log", (opened ? std::string("system keyboard open") : "system keyboard refused") +
                                                                        (refused.empty() ? std::string() : " " + refused));
            }
            keyboard.ports.Open(now);
            // A field waiting for the button that opened it to come up already belongs to the system keyboard.
            const bool awaiting_dialog = editor.active && editor.system_keyboard && editor.serial != offered_editor;
            if (system_keyboard.active() || awaiting_dialog || dialog_closed) {
                // The dialog owns input; keys typed meanwhile go to it, not to Playden. The USB keyboard's
                // state is still followed, so a key held across the close is not read as a new press.
                keyboard_input.Follow(keyboard.ports.Read());
            } else {
                dispatch(simulation, input);
                // A USB keyboard types into the open text box and also moves around Playden.
                for (const auto& command : keyboard_input.Update(keyboard.ports.Read(), simulation.state().editor.active, now)) {
                    if (!command.text.empty()) simulation.text(command.text);
                    else simulation.action(command.action, command.repeat);
                }
            }
            simulation.controller_sample(playden::homebrew::diagnostic_sample(input));
            const auto dispatched = hui::sys::monotonic_us();
#if !PLAYDEN_UI_SIMULATION
            services.Tick();
            // Until the UI has the saved settings, its defaults would replace them.
            if (simulation.PreferencesLoaded()) {
                downloads_slow_network.store(simulation.state().downloads_slow_network);
                {
                    std::lock_guard lock(download_server_mutex);
                    download_server = simulation.state().download_server;
                }
                const std::lock_guard<std::mutex> guard(content_language_lock);
                content_language = simulation.state().content_language;
            }
#endif
            const auto ticked = hui::sys::monotonic_us();
            if (simulation.state().quit_requested) break;
            const float frame_dt = last_render_us == 0 ? 1.0F / 60.0F :
                static_cast<float>(now - last_render_us) / 1000000.0F;
            last_render_us = now;
            renderer.draw(simulation, display.width(), display.height(), frame_dt);
            const auto drawn = hui::sys::monotonic_us();
            if (!display.swap()) break;
            // Frames over 50 ms are logged with where the time went (milliseconds), at most a few hundred per run.
            if (const auto swapped = hui::sys::monotonic_us(); presented && swapped - now > 50000 && slow_frames < 400) {
                ++slow_frames;
                std::string line = "slow frame ms=" + std::to_string((swapped - now) / 1000) +
                                   " input=" + std::to_string((dispatched - now) / 1000) +
                                   " tick=" + std::to_string((ticked - dispatched) / 1000) +
                                   " draw=" + std::to_string((drawn - ticked) / 1000) +
                                   " swap=" + std::to_string((swapped - drawn) / 1000);
#if !PLAYDEN_UI_SIMULATION
                if (const auto profile = services.LastTickProfile(); !profile.empty()) line += " [" + profile + "]";
#endif
                playden::app::AppendLogLine(log_root, "frames.log", line);
            }
            if (!presented) {
                hui::sys::hide_splash_screen();
                presented = true;
                playden::app::AppendLogLine(log_root, "launch.log", "first frame presented");
#if !PLAYDEN_UI_SIMULATION
                for (const auto& request : take_install_requests(native_access.runtime_ready)) {
                    using Action = playden::steam::InstallRequest::Action;
                    using playden::homebrew::ImportRequest;
                    using playden::homebrew::ImportRequestKind;
                    const char* action = "queued";
                    const auto& game = request.game;
                    if (request.action == Action::kCopy) {
                        action = "copy";
                        simulation.RequestImport({ImportRequestKind::CopyIntoPlayden, game, request.volume, {}, {}});
                    } else if (request.action == Action::kMove && game.store != playden::Store::kLocal) {
                        // An installed game to another drive.
                        const auto refused = installs.Move(game, request.volume);
                        action = refused.empty() ? "move-installed" : "move-refused";
                        if (!refused.empty())
                            playden::app::AppendLogLine(log_root, "install.log", "install-request move refused: " + refused);
                    } else if (request.action == Action::kMove) {
                        action = "move";
                        simulation.RequestImport({ImportRequestKind::MoveIntoPlayden, game, {}, {}, {}});
                    } else if (request.action == Action::kImport) {
                        // The same path as the Import sheet's add: the Local store checks the folder and program.
                        action = "import";
                        simulation.RequestImport({ImportRequestKind::Add, {}, request.volume, request.folder, request.program});
                    } else if (game.store == playden::Store::kLocal) {
                        if (request.action == Action::kUninstall) {
                            action = "remove";
                            simulation.RequestImport({ImportRequestKind::Remove, game, {}, {}, {}});
                        } else {
                            // Prepared once the Local store has said where the game's folder is.
                            action = "prepare";
                            dev_prepares.push_back(game);
                        }
                    } else if (request.action == Action::kUninstall) { action = "uninstall"; installs.Uninstall(game); }
                    else if (request.action == Action::kCancel) { action = "cancel"; installs.Cancel(game); }
                    else installs.Install(game);
                    playden::app::AppendLogLine(log_root, "install.log", "install-request " + std::string(action) +
                                               (request.action == Action::kImport
                                                    ? " volume=" + request.volume + " folder=" + request.folder +
                                                          " program=" + request.program
                                                    : " game=" + playden::ToKey(game)));
                }
                dev_prepares_until = now + 60ull * 1000000ull;
#endif
            }
#if !PLAYDEN_UI_SIMULATION
            // dev/install-request.txt's imported games to prepare, once their folder is known (a minute at most).
            if (!dev_prepares.empty()) {
                for (auto it = dev_prepares.begin(); it != dev_prepares.end();) {
                    if (!simulation.state().runtime_games.count(*it)) { ++it; continue; }
                    simulation.RequestRuntimePrepare(*it);
                    it = dev_prepares.erase(it);
                }
                if (now > dev_prepares_until) {
                    for (const auto& game : dev_prepares)
                        playden::app::AppendLogLine(log_root, "install.log", "install-request prepare dropped game=" +
                                                                                 playden::ToKey(game) + ": no folder to play from");
                    dev_prepares.clear();
                }
            }
#endif
            // Work advances only through the documented manual fixture clock.
            pad.tick(1.0F / 60.0F);
        }
#if !PLAYDEN_UI_SIMULATION
        playden::app::AppendLogLine(log_root, "launch.log", "quit requested");
        if (web_probe.running()) {
            web_probe.Stop();
            playden::app::AppendLogLine(log_root, "web.log", "probe stopped");
        }
        // Finish setup's game starts from Home next: it gets what Play would hand it first.
        if (const auto game = simulation.FinishSetupGame())
            playden::app::AppendLogLine(log_root, "launch.log", "home handoff game=" + playden::ToKey(*game) +
                                                                    (services.HandOverForHome(*game) ? " done" : " not answered"));
        services.Shutdown();
        // Its Epic resolver reads the Epic library source: stopped here, not by declaration order.
        store_details.Shutdown();
        web.Shutdown();
        // The install service stops before the Local store goes (`stores` is destroyed before
        // `installs`): its copy runner's change callback calls into the Local store. Explicit here,
        // so it doesn't rest on the controller's shutdown or on declaration order.
        servers.Shutdown();
        workshop_listing.Shutdown();
        installs.Shutdown();
        if (copy_runner) copy_runner->SetChanged({});
        playden::app::AppendLogLine(log_root, "launch.log", "shutdown artwork start");
        artwork.Shutdown();
        playden::app::AppendLogLine(log_root, "launch.log", "shutdown community recipes start");
        community->Shutdown();
        playden::app::AppendLogLine(log_root, "launch.log", "shutdown sharing start");
        sharing->Shutdown();
        playden::app::AppendLogLine(log_root, "launch.log", "shutdown self-update start");
        self_update.Shutdown();
        playden::app::AppendLogLine(log_root, "launch.log", "shutdown done");
        if (self_update.Snapshot().restart_requested || self_update.Snapshot().rollback_requested) {
            // The relaunch payload starts first: it waits until Playden has gone, then opens it again.
            std::string elf, error;
            if (FILE* file = std::fopen((paths.title_root + "/self-update-relaunch.elf").c_str(), "rb")) {
                char buffer[4096];
                std::size_t n;
                while ((n = std::fread(buffer, 1, sizeof buffer, file)) > 0) elf.append(buffer, n);
                std::fclose(file);
            }
            const std::string request = "/data/playden/self-update/relaunch-title";
            FILE* title = std::fopen(request.c_str(), "w");
            const bool requested = title && std::fputs(PLAYDEN_PS5_TITLE_ID "\n", title) >= 0;
            if (title) std::fclose(title);
            const bool sent = !elf.empty() && requested && playden::ps5::SendToPayloadLoader(elf, &error);
            playden::app::AppendLogLine(log_root, "update.log", std::string("self-update: relaunch payload ") +
                                                                    (sent ? "sent" : "not sent: " + (elf.empty() ? std::string("missing") : error)));
            const bool swapped = self_update.ApplyAtQuit();
            playden::app::AppendLogLine(log_root, "update.log", std::string("self-update: quit ") +
                                                                    (swapped ? "with the new files in place" : "without changing the app"));
        }
        // Uninstall Playden finished this run: what the services wrote while stopping (logs, preferences) goes
        // too. Kept saves stay (a removal that deleted them left none to keep).
        if (simulation.state().playden_removed && simulation.state().playden_removed_complete)
            (void)playden::runtime::RemovePlaydenFiles(
                playden::runtime::ConsoleRemovalPaths(), true,
                [](const std::function<bool()>& work) { return playden::ps5::WithRoot(work); }, {});
#endif
    }
    display.close();
    hui::sys::quit();
}
