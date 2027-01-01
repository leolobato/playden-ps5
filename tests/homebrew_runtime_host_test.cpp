#include "open_modes_walk.h"
#include "homebrew/runtime_host.hpp"
#include "runtime/game_probe.h"
#include "runtime/publisher_runtime.h"
#include "tzst_fixture.h"
#include "gog/dependencies.h"
#include "installs/install_record.h"
#include "runtime_host_fixture.h"
#include "steam_stub_fixture.h"
#include "msi_fixture.h"
#include "ea_touchup_data_builder.h"
#include "stored_zip.h"
#include "runtime/steam_client_install.h"
#include "platform/managed_directory.h"
#include "platform/ps5/title_allow_list.h"
#include "platform/storage.h"
#include "runtime/layout_migration.h"
#include "runtime/artifact_hash.h"
#include "runtime/steam_host.h"
#include "runtime/steam_stub.h"
#include "runtime/publisher_account.h"

#include <miniz.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <set>
#include <thread>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <future>
#include <memory>
#include <unistd.h>

using namespace playden::homebrew;
using namespace playden::runtime;
using namespace playden::ps5;
using namespace playden::test::runtime_host;

namespace fs = std::filesystem;
namespace {
RuntimePrepareRequest Hl2() { return {220, "/data/homebrew/FAKE77031/games/220", "internal", "Half-Life \"2\""}; }

RuntimeInstall Record() {
  RuntimeInstall record;
  record.install_id = "steam-220"; record.runtime_number = 220; record.default_profile_id = "playden-steam-220";
  record.runtime_bundle_id = "wine-wow64"; record.recipe_id = "steam-220-hl2-v1"; record.recipe_version = "1";
  record.launch_entry_id = "hl2"; record.launch_path = "hl2.exe";
  record.install_path = "/data/homebrew/FAKE77031/games/220"; record.volume_id = "internal";
  return record;
}

// A kit before 0.10: game folders must be the app user's and 0700/0755, except on drives
// that record no owners, which it can't start games from.
RuntimeKit WithoutUnownedRoots(RuntimeKit kit) {
  kit.capabilities.erase(std::remove(kit.capabilities.begin(), kit.capabilities.end(), "game-root-unowned"),
                         kit.capabilities.end());
  return kit;
}
// The same kit with one shell for every game: its own param.json names the template title.
RuntimeKit AnyTitleKit(const fs::path& kit, const std::string& attribute3 = "64") {
  auto admitted = SyntheticKit(kit);
  const auto param = kit / "titles/variant/sce_sys/param.json";
  Write(param,
        "{\n  \"attribute3\": " + attribute3 + ",\n  \"conceptId\": \"78000\",\n  \"contentId\": \"UP9000-FAKE78000_00-PROSPEROWIN00001\",\n"
        "  \"downloadDataSize\": 256,\n  \"localizedParameters\": {\n    \"en-US\": {\n      \"titleName\": \"Prospero Win\"\n    }\n  },\n"
        "  \"titleId\": \"FAKE78000\"\n}\n", 0644);
  for (auto& file : admitted.view.files)
    if (file.path == "titles/variant/sce_sys/param.json") {
      file.size = fs::file_size(param);
      file.sha256 = *HashArtifactFile(param);
    }
  admitted.view.variants = {{"any-title", "FAKE78000", "titles/variant", true}};
  admitted.capabilities.push_back("title-any-id");
  return admitted;
}
}  // namespace

// A kit whose libvulkan.prx keeps 120 Hz under VRR (display-vrr) makes the game's title VRR-supported. A title made
// before it has the kit's attribute3 only: it is out of date until Update writes the bit with the new runtime.
// first_vrr: the first kit has display-vrr and the second not (a downgrade), else the other way round.
void TitleAttribute3FollowsTheKit(const std::string& kit_value, bool first_vrr, const std::string& first,
                                  const std::string& second) {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = AnyTitleKit(fixture.root / "kit", kit_value);
  auto vrr = kit;
  vrr.capabilities.push_back(kKitDisplayVrr);
  std::sort(vrr.capabilities.begin(), vrr.capabilities.end());
  const auto& first_kit = first_vrr ? vrr : kit;
  const auto& second_kit = first_vrr ? kit : vrr;
  config.admit_kit = [&first_kit](std::string*) { return std::optional<RuntimeKit>(first_kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.write_title_allow_list = [](const std::string&, std::string*) { return true; };
  Write(fixture.root / "data/homebrew/FAKE77031/games/220/hl2.exe", "existing-game", 0644);
  const auto param = fixture.root / "data/homebrew/FAKE78001/sce_sys/param.json";
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(Hl2());
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(220) ||
          (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    CHECK(!done.refusals.count(220) && done.installs[0].title_id == "FAKE78001" && done.installs[0].title_current);
    CHECK(Read(param).find("\"attribute3\": " + first + ",") != std::string::npos);
    host.Shutdown();
  }
  config.admit_kit = [&second_kit](std::string*) { return std::optional<RuntimeKit>(second_kit); };
  RuntimeHost host(config);
  CHECK(host.Start());
  const auto started = WaitFor(host, Started);
  CHECK(!started.installs[0].title_current);
  host.Prepare(Hl2());
  const auto updated = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && (s.installs[0].title_current || s.refusals.count(220));
  }, 60);
  if (updated.refusals.count(220)) std::fprintf(stderr, "Update refused: %s\n", updated.refusals.at(220).c_str());
  CHECK(!updated.refusals.count(220) && updated.installs[0].title_current);
  const auto written = Read(param);
  CHECK(written.find("\"attribute3\": " + second + ",") != std::string::npos);
  CHECK(written.find(R"("titleName": "Half-Life \"2\"")") != std::string::npos);
  host.Shutdown();
}

// A game title asks for no download-data area: the system would keep a 256 MiB download0.dat for it, which no game
// uses (#1001). A title an older Playden made with the shell's request stays current: only registering it again
// would free the file, so Update would change nothing.
void GameTitleAsksForNoDownloadData() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = AnyTitleKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.write_title_allow_list = [](const std::string&, std::string*) { return true; };
  Write(fixture.root / "data/homebrew/FAKE77031/games/220/hl2.exe", "existing-game", 0644);
  const auto param = fixture.root / "data/homebrew/FAKE78001/sce_sys/param.json";
  std::string install_id;
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(Hl2());
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(220) ||
          (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    CHECK(!done.refusals.count(220) && done.installs[0].title_current);
    install_id = done.installs[0].install_id;
    const auto written = Read(param);
    CHECK(written.find("downloadDataSize") == std::string::npos);
    // The rest of the shell's parameters are there, the title's own in place of the shell's.
    CHECK(written.find("\"attribute3\": 64,\n  \"conceptId\": \"78001\",\n  \"contentId\": "
                       "\"UP9000-FAKE78001_00-PROSPEROWIN00001\",\n  \"localizedParameters\"") != std::string::npos);
    CHECK(written.find("\"titleId\": \"FAKE78001\"") != std::string::npos);
    host.Shutdown();
  }
  // As an older Playden wrote it: the shell's request in the title and in Playden's copy of its metadata.
  const auto with_request = [](const fs::path& path) {
    auto text = Read(path);
    const auto at = text.find("  \"localizedParameters\"");
    CHECK(at != std::string::npos);
    text.insert(at, "  \"downloadDataSize\": 256,\n");
    std::error_code ignored;
    fs::permissions(path, fs::perms::owner_write, fs::perm_options::add, ignored);
    Write(path, text, 0600);
  };
  const auto stored = fixture.root / "data/playden/games" / install_id / "title-metadata/sce_sys/param.json";
  const auto mode = fs::status(param).permissions();
  with_request(param);
  fs::permissions(param, mode);
  with_request(stored);
  CHECK(Read(param) == Read(stored));
  RuntimeHost host(config);
  CHECK(host.Start());
  const auto started = WaitFor(host, Started);
  CHECK(!started.installs.empty() && started.installs[0].title_current);
  CHECK(Read(param).find("\"downloadDataSize\": 256,") != std::string::npos);
  host.Shutdown();
}

// Register PS5 title again (#1001): an older title keeps the download-data area it was registered with until the
// console registers it again. The title gets Playden's parameters first, the record waits for ShadowMountPlus's
// next scan as a new game does, and the folder, the bottle and its saves stay. A remover that fails leaves it Ready.
void RegisterTitleAgainFreesTheDownloadArea() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = AnyTitleKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-0000000000") + (uuids < 10 ? "0" : "") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.write_title_allow_list = [](const std::string&, std::string*) { return true; };
  config.removal_confirm_polls = 3;
  config.removal_poll_interval = std::chrono::milliseconds(1);
  Write(fixture.root / "data/homebrew/FAKE77031/games/220/hl2.exe", "existing-game", 0644);
  const auto param = fixture.root / "data/homebrew/FAKE78001/sce_sys/param.json";
  const auto bottle = fixture.root / "data/playden/games/steam-220";
  const auto save = bottle / "library/prefixes/game/drive_c/users/steamuser/AppData/Roaming/Game/save.dat";
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(Hl2());
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(220) ||
          (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    CHECK(!done.refusals.count(220) && done.installs[0].title_current);
    host.Shutdown();
  }
  // As an older Playden registered it: the shell's request in the title and in Playden's copy.
  const auto stored = bottle / "title-metadata/sce_sys/param.json";
  for (const auto& path : {param, stored}) {
    auto text = Read(path);
    text.insert(text.find("  \"localizedParameters\""), "  \"downloadDataSize\": 256,\n");
    const auto mode = fs::status(path).permissions();
    fs::permissions(path, fs::perms::owner_write, fs::perm_options::add);
    Write(path, text, 0600);
    fs::permissions(path, mode);
  }
  Write(save, "player-save", 0600);
  // The console as measured (FW 13.60, ShadowMountPlus 1.7): after the uninstall ShadowMountPlus lists the folder
  // unmanaged and app.db has no title; its next scan, postponed while any title runs, registers the folder again.
  enum class Console { kRegistered, kUnregistered } console = Console::kRegistered;
  bool scans_run = false;
  int mutations = 0;
  config.native.database = [&console](const std::string& title) {
    if (console != Console::kRegistered) return TitleDatabaseObservation{TitleAvailability::kFree, {}};
    return TitleDatabaseObservation{TitleAvailability::kOccupied,
        InstalledTitleIdentity{title, "UP9000-FAKE78001_00-PROSPEROWIN00001", "/user/app/FAKE78001/sce_sys"}};
  };
  config.registry_transport = [&](const std::string& route, const std::string&) -> std::optional<std::string> {
    if (route == "/api/v1/games/fakelib") return R"({"status":22,"error":"fakelib settings are only available for PS5 games"})";
    if (route != "/api/v1/games") {
      ++mutations;
      if (scans_run) console = Console::kRegistered;
      return R"({"status":0})";
    }
    if (console == Console::kRegistered)
      return R"({"status":0,"games":[{"title_id":"FAKE78001","installed":true,"managed":true,"mounted":false,)"
             R"("source_available":true,"source_type":"folder","runtime_path":"/data/homebrew/FAKE78001","path":"/data/homebrew/FAKE78001"}]})";
    return R"({"status":0,"games":[{"title_id":"FAKE78001","installed":false,"managed":false,"mounted":false,)"
           R"("source_available":true,"source_type":"folder","runtime_path":"/data/homebrew/FAKE78001","path":"/data/homebrew/FAKE78001"}]})";
  };
  int removals = 0;
  std::optional<std::uint32_t> remover_code = 0;
  config.unregister_title = [&](const std::string& title, const std::string& nonce) {
    ++removals;
    CHECK(title == "FAKE78001" && nonce.size() == 36);
    if (remover_code == std::optional<std::uint32_t>(0)) console = Console::kUnregistered;
    return TitleRemoverResult{true, remover_code, "answered"};
  };
  RuntimeHost host(config);
  CHECK(host.Start());
  auto started = WaitFor(host, Started);
  CHECK(started.installs[0].state == PreparationState::kReady && started.installs[0].title_current);
  host.SetTitleNames({{220, "Half-Life 2"}});
  const auto maintain = [&host]() {
    const auto before = host.Snapshot().maintenance_handled;
    host.Maintain(220, RuntimeMaintenance::kRegisterAgain);
    return WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60);
  };

  // Never while the game runs.
  fixture.activity->store(static_cast<int>(NativeActivity::kActive));
  auto result = maintain();
  CHECK(!result.maintenance.at(220).ok && result.maintenance.at(220).message == "Close the game first." && removals == 0);
  fixture.activity->store(static_cast<int>(NativeActivity::kStopped));

  // The console refuses the uninstall: the title is still registered, and the game Ready again.
  remover_code = 0x80990001u;
  result = maintain();
  if (result.maintenance.at(220).ok) std::fprintf(stderr, "refused: %s\n", result.maintenance.at(220).message.c_str());
  CHECK(!result.maintenance.at(220).ok && result.maintenance.at(220).message.find("refused") != std::string::npos);
  CHECK(removals == 1 && result.installs[0].state == PreparationState::kReady && !result.installs[0].recovery_pending);

  // Registered again: Playden's parameters first, then the uninstall, then the wait for the next scan.
  remover_code = 0;
  result = maintain();
  if (!result.maintenance.at(220).ok) std::fprintf(stderr, "register again: %s\n", result.maintenance.at(220).message.c_str());
  CHECK(result.maintenance.at(220).ok && removals == 2);
  CHECK(result.maintenance.at(220).message.find("once you quit Playden") != std::string::npos);
  CHECK(result.installs[0].awaiting_registration && result.installs[0].state == PreparationState::kRegistering);
  CHECK(Read(param).find("downloadDataSize") == std::string::npos);
  CHECK(Read(param).find("\"titleName\": \"Half-Life 2\"") != std::string::npos);
  CHECK(Read(save) == "player-save" && fs::exists(fixture.root / "data/homebrew/FAKE78001/eboot.bin"));

  // Playden closes, ShadowMountPlus scans: at the next start the title is Ready, the same bottle in place.
  host.Shutdown();
  scans_run = true;
  console = Console::kRegistered;
  RuntimeHost restarted(config);
  CHECK(restarted.Start());
  CHECK(WaitFor(restarted, Started).installs[0].awaiting_registration);
  restarted.Prepare(Hl2());  // what the controller asks for a title waiting for the PS5 at startup
  const auto ready = WaitFor(restarted, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && (s.refusals.count(220) || s.installs[0].state == PreparationState::kReady);
  }, 60);
  if (ready.refusals.count(220)) std::fprintf(stderr, "after scan: %s\n", ready.refusals.at(220).c_str());
  CHECK(!ready.refusals.count(220) && ready.installs[0].title_current && !ready.installs[0].awaiting_registration);
  CHECK(Read(save) == "player-save" && removals == 2);
  restarted.Shutdown();
}

void DisplayVrrKitDeclaresTheTitleVrrSupported() {
  TitleAttribute3FollowsTheKit("64", false, "64", "262208");
  // Without display-vrr the bit goes again. The value keeps its length, so only the title's contents tell it changed.
  TitleAttribute3FollowsTheKit("1048640", true, "1310784", "1048640");
}

// One shell for every game: the game gets a new title of its own (the lowest free FAKE78xxx),
// stamped with its own title ID, and its helper's allow-list names it before the title exists.
// Without a way to write that list nothing is prepared.
void AnyTitleKitMakesTheGameItsOwnTitle() {
  for (const int scenario : {0, 1, 2}) {
    const bool writer = scenario != 0;
    Fixture fixture;
    auto config = fixture.Config();
    config.host_namespace_prefix = fixture.root;
    config.package_paths.console_data_root = "/data";
    config.package_paths.host_data_root = fixture.root / "data";
    config.package_operations.hash_file = HashArtifactFile;
    config.package_operations.hash_bytes = HashArtifactBytes;
    config.package_operations.free_space_unverifiable = true;
    config.package_operations.validate_bottle = [](const fs::path& bottle) {
      return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
    };
    const auto kit = AnyTitleKit(fixture.root / "kit");
    config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
    unsigned uuids = 0;
    config.uuid = [&uuids]() -> std::optional<std::string> {
      ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
    };
    config.unix_time = [] { return std::int64_t{1760000000}; };
    std::vector<std::string> lists;
    if (writer)
      config.write_title_allow_list = [&lists, scenario](const std::string& contents, std::string*) {
        lists.push_back(contents);
        return scenario != 2 || lists.size() != 2;
      };
    Write(fixture.root / "data/homebrew/FAKE77031/games/220/hl2.exe", "existing-game", 0644);
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(Hl2());
    auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(220) ||
          (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (scenario == 2) {
      CHECK(done.refusals.count(220));
      host.Prepare(Hl2());
      done = WaitFor(host, [](const RuntimeSnapshot& s) {
        return !s.preparing_app && !s.installs.empty() && s.installs[0].state == PreparationState::kReady;
      }, 60);
    }
    if (!writer) {
      CHECK(done.refusals.count(220) && done.refusals.at(220) == "This console can't let new PS5 titles start.");
      CHECK(!fs::exists(fixture.root / "data/homebrew/FAKE78001"));
      host.Shutdown();
      continue;
    }
    if (done.refusals.count(220)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(220).c_str());
    CHECK(!done.refusals.count(220) && done.installs.size() == 1);
    CHECK(done.installs[0].state == PreparationState::kReady && done.installs[0].title_id == "FAKE78001");
    // Startup wrote the (empty) list; the reservation listed the new title before staging.
    CHECK(lists.size() == (scenario == 2 ? 3u : 2u) && lists[0].empty() && lists.back() == "FAKE78001\n");
    const auto param = Read(fixture.root / "data/homebrew/FAKE78001/sce_sys/param.json");
    CHECK(param.find(R"("titleId": "FAKE78001")") != std::string::npos);
    CHECK(param.find(R"("conceptId": "78001")") != std::string::npos);
    CHECK(param.find(R"("contentId": "UP9000-FAKE78001_00-PROSPEROWIN00001")") != std::string::npos);
    CHECK(param.find("FAKE78000") == std::string::npos && param.find(R"("titleName": "Half-Life \"2\"")") != std::string::npos);
    CHECK(Read(fixture.root / "data/homebrew/FAKE78001/eboot.bin") == "native");
    CHECK(done.installs[0].title_current && done.installs[0].admission == "ok");
    host.Shutdown();
    std::atomic<bool> list_writable{false};
    std::atomic<unsigned> retries{0};
    config.write_title_allow_list = [&](const std::string&, std::string*) { ++retries; return list_writable.load(); };
    RuntimeHost restarted(config);
    CHECK(restarted.Start());
    WaitFor(restarted, Started);
    restarted.Prepare(Hl2());
    const auto refused = WaitFor(restarted, [](const RuntimeSnapshot& s) { return s.refusals.count(220); });
    CHECK(retries >= 2);
    CHECK(refused.refusals.at(220) != "This game is already prepared.");
    list_writable = true;
    restarted.Prepare(Hl2());
    WaitFor(restarted, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && s.refusals.count(220) && s.refusals.at(220) == "This game is already prepared.";
    });
    restarted.Shutdown();
  }
}

// Without an admitted kit, the composed services start, report why preparation
// is unavailable and refuse Prepare without creating durable records.
void NoKitRefusesPreparationWithoutDurableEffects() {
  Fixture fixture;
  RuntimeHost host(fixture.Config());
  CHECK(host.Start());
  const auto started = WaitFor(host, Started);
  CHECK(started.status == RuntimeHostStatus::kReady);
  CHECK(!started.kit_available && started.kit_reason == "No verified runtime kit is installed.");
  CHECK(started.installs.empty());
  struct stat info{};
  // Open, so the console owner can delete it over FTP (#868).
  CHECK(stat((fixture.root / "data/runtime-state").c_str(), &info) == 0 && (info.st_mode & 0777) == 0777);
  host.Prepare(Hl2());
  const auto refused = WaitFor(host, [](const RuntimeSnapshot& s) { return s.refusals.count(220) != 0; });
  CHECK(refused.refusals.at(220) == "No verified runtime kit is installed.");
  host.Shutdown();
  CHECK(host.Snapshot().status == RuntimeHostStatus::kStopped);
  CHECK(!fs::exists(fixture.root / "data/runtime-state/installs.json"));
  CHECK(fixture.registry_mutations == 0);
  CHECK(fs::is_empty(fixture.root / "data/homebrew"));
}

// A kit put in place while Playden runs (the first-run kit download) is admitted by ReloadKit: the
// services start again with it, also over a kit already in use (one this version wasn't made for).
void ReloadKitAdmitsAKitInstalledWhileRunning() {
  Fixture fixture;
  auto config = fixture.Config();
  const auto kit = AnyTitleKit(fixture.root / "kit");
  std::atomic<bool> installed{false};
  std::atomic<int> admissions{0};
  config.admit_kit = [&](std::string* reason) -> std::optional<RuntimeKit> {
    ++admissions;
    if (installed) return kit;
    *reason = "No verified runtime kit is installed.";
    return std::nullopt;
  };
  RuntimeHost host(std::move(config));
  CHECK(host.Start());
  CHECK(!WaitFor(host, Started).kit_available);
  host.Prepare(Hl2());
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.refusals.count(220) != 0; });
  installed = true;
  host.ReloadKit();
  const auto reloaded = WaitFor(host, [](const RuntimeSnapshot& s) { return Started(s) && s.kit_available; });
  CHECK(reloaded.status == RuntimeHostStatus::kReady && reloaded.kit_reason.empty());
  CHECK(reloaded.refusals.empty());  // the refusal for want of a kit is gone
  CHECK(admissions == 2);
  // Preparation goes past the kit check now (this fixture has no game folder to prepare).
  host.Prepare(Hl2());
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) { return s.prepares_handled == 2; }, 60);
  CHECK(!done.refusals.count(220) || done.refusals.at(220) != "No verified runtime kit is installed.");
  host.ReloadKit();
  WaitFor(host, [&](const RuntimeSnapshot& s) { return Started(s) && admissions == 3; });
  CHECK(host.Snapshot().kit_available);
  host.Shutdown();
  CHECK(host.Snapshot().status == RuntimeHostStatus::kStopped);
}

// Root is process-wide on the console: while the worker starts up or works through a batch it holds
// the effective UID, so a root raise elsewhere (an update's cleanup) can't fail its ownership checks.
// Waiting for work, it holds nothing.
void HoldsEffectiveUidWhileWorking() {
  Fixture fixture;
  auto config = fixture.Config();
  std::atomic<int> holds{0};
  std::atomic<bool> admitted_while_held{false};
  config.hold_effective_uid = [&holds]() -> std::shared_ptr<void> {
    ++holds;
    return std::shared_ptr<void>(nullptr, [&holds](void*) { --holds; });
  };
  config.admit_kit = [&](std::string* reason) -> std::optional<RuntimeKit> {
    admitted_while_held = holds > 0;
    *reason = "No verified runtime kit is installed.";
    return std::nullopt;
  };
  RuntimeHost host(std::move(config));
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).status == RuntimeHostStatus::kReady);
  CHECK(admitted_while_held);
  host.Prepare(Hl2());
  CHECK(WaitFor(host, [](const RuntimeSnapshot& s) { return s.refusals.count(220) != 0; }).refusals.count(220));
  for (int i = 0; i < 200 && holds != 0; ++i) usleep(5000);
  CHECK(holds == 0);  // idle: root may be raised again
  host.Shutdown();
}

// A preparation asked for before the runtime is ready is published as queued until the worker
// takes it, so Play and Recreate bottle wait instead of reporting it lost.
void QueuedPreparationIsPublishedUntilTaken() {
  Fixture fixture;
  RuntimeHost host(fixture.Config());
  host.Prepare(Hl2());
  CHECK(host.Snapshot().queued_prepares == std::vector<std::uint32_t>{220});
  CHECK(host.Start());
  const auto refused = WaitFor(host, [](const RuntimeSnapshot& s) { return s.refusals.count(220) != 0; });
  CHECK(refused.queued_prepares.empty() && !refused.preparing_app);
  host.Shutdown();
}

RuntimePrepareRequest Game(std::uint32_t app) {
  return {app, "/data/homebrew/FAKE77031/games/" + std::to_string(app), "internal", "Game " + std::to_string(app)};
}

// The order the worker finished preparations in, from its log.
struct PrepareLog {
  std::mutex mutex;
  std::vector<std::uint32_t> order;
  void Attach(RuntimeHostConfig& config) {
    config.log = [this](const std::string& line) {
      constexpr const char* kResult = "prepare result app=";
      if (line.rfind(kResult, 0) != 0) return;
      std::lock_guard<std::mutex> lock(mutex);
      order.push_back(static_cast<std::uint32_t>(std::stoul(line.substr(std::strlen(kResult)))));
    };
  }
  std::vector<std::uint32_t> Order() {
    std::lock_guard<std::mutex> lock(mutex);
    return order;
  }
};

// Preparations run one at a time in the order asked. Prepare next moves a waiting game to the front even
// after the worker began a pass with every request waiting; the others keep their order. Asking again
// for a queued game keeps its place, and a game that is not queued is left alone.
void PrepareNextReordersWaitingPreparations() {
  Fixture fixture;
  auto config = fixture.Config();
  PrepareLog log;
  log.Attach(config);
  std::mutex gate_mutex;
  std::condition_variable gate_changed;
  bool block = false;
  bool blocked = false;
  config.hold_effective_uid = [&]() -> std::shared_ptr<void> {
    std::unique_lock<std::mutex> lock(gate_mutex);
    if (block) {
      blocked = true;
      gate_changed.notify_all();
      gate_changed.wait(lock, [&] { return !block; });
    }
    return nullptr;
  };
  config.admit_kit = [](std::string* reason) -> std::optional<RuntimeKit> {
    *reason = "No verified runtime kit is installed.";
    return std::nullopt;
  };
  RuntimeHost host(std::move(config));
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).status == RuntimeHostStatus::kReady);
  {
    std::lock_guard<std::mutex> lock(gate_mutex);
    block = true;
  }
  host.Prepare(Game(10));
  host.Prepare(Game(20));
  host.Prepare(Game(30));
  host.Prepare(Game(40));
  host.Prepare(Game(20));
  {
    std::unique_lock<std::mutex> lock(gate_mutex);
    CHECK(gate_changed.wait_for(lock, std::chrono::seconds(30), [&] { return blocked; }));
  }
  CHECK((host.Snapshot().queued_prepares == std::vector<std::uint32_t>{10, 20, 30, 40}));
  CHECK(host.PrepareNext(30));
  CHECK(host.PrepareNext(30));  // already first: nothing moves
  CHECK(!host.PrepareNext(99));
  CHECK((host.Snapshot().queued_prepares == std::vector<std::uint32_t>{30, 10, 20, 40}));
  // An uninstall takes a waiting game out; the others keep their order.
  CHECK(host.WithdrawPrepare(20) && !host.WithdrawPrepare(20));
  CHECK((host.Snapshot().queued_prepares == std::vector<std::uint32_t>{30, 10, 40}));
  {
    std::lock_guard<std::mutex> lock(gate_mutex);
    block = false;
  }
  gate_changed.notify_all();
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) { return s.prepares_handled == 3; });
  CHECK(done.queued_prepares.empty() && !done.preparing_app);
  CHECK((log.Order() == std::vector<std::uint32_t>{30, 10, 40}));
  CHECK(!host.PrepareNext(30));  // handled: no longer queued
  host.Shutdown();
}

// Pause all in Queue (#880): no waiting preparation starts, the waiting ones keep their order, a game asked for
// meanwhile joins the end, and resuming runs them in that order. A quit's hold ending doesn't resume a paused queue.
// (A pause never stops the preparation running: the worker only checks it before taking the next request.)
void PausedPreparationsWaitInOrder() {
  Fixture fixture;
  auto config = fixture.Config();
  PrepareLog log;
  log.Attach(config);
  RuntimeHost host(std::move(config));
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).status == RuntimeHostStatus::kReady);
  host.Prepare(Game(10));
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.prepares_handled == 1 && !s.preparing_app; });
  host.PausePreparations(true);
  host.Prepare(Game(20));
  host.Prepare(Game(30));
  usleep(200000);
  auto paused = host.Snapshot();
  CHECK(paused.prepares_handled == 1 && !paused.preparing_app);
  CHECK((paused.queued_prepares == std::vector<std::uint32_t>{20, 30}));
  // Prepare next and a withdrawal still work on a paused queue.
  host.Prepare(Game(40));
  CHECK(host.PrepareNext(30));
  CHECK(host.WithdrawPrepare(40));
  // A quit's hold that comes and goes leaves the pause in place.
  host.HoldPreparations(true);
  host.HoldPreparations(false);
  usleep(200000);
  paused = host.Snapshot();
  CHECK(paused.prepares_handled == 1 && (paused.queued_prepares == std::vector<std::uint32_t>{30, 20}));
  // Resuming under a quit's hold still waits for the hold.
  host.HoldPreparations(true);
  host.PausePreparations(false);
  usleep(200000);
  CHECK(host.Snapshot().prepares_handled == 1);
  host.HoldPreparations(false);
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) { return s.prepares_handled == 3; });
  CHECK(done.queued_prepares.empty() && !done.preparing_app);
  CHECK((log.Order() == std::vector<std::uint32_t>{10, 30, 20}));
  host.Shutdown();
}

// A quit to Home holds the queue: queued preparations wait until the hold is released.
void HeldPreparationsWait() {
  Fixture fixture;
  RuntimeHost host(fixture.Config());
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).status == RuntimeHostStatus::kReady);
  host.HoldPreparations(true);
  host.Prepare(Hl2());
  usleep(100000);
  const auto held = host.Snapshot();
  CHECK(held.prepares_handled == 0 && held.queued_prepares == std::vector<std::uint32_t>{220});
  host.HoldPreparations(false);
  const auto refused = WaitFor(host, [](const RuntimeSnapshot& s) { return s.refusals.count(220) != 0; });
  CHECK(refused.queued_prepares.empty());
  host.Shutdown();
}

// Startup reads durable records only. A journaled record is reported as needing
// recovery; it is not resumed, re-registered or rewritten.
void StartupReportsJournalsWithoutResuming() {
  Fixture fixture;
  auto config = fixture.Config();
  fs::create_directories(config.state_root); CHECK(chmod(config.state_root.c_str(), 0700) == 0);
  {
    auto storage = playden::Storage(config.state_root.string()).OpenTree();
    RuntimeInstallRepository repository(storage, "installs.json", [](const std::string&) {
      return NativeTitleAvailability{TitleAvailability::kFree, TitleAvailability::kFree};
    });
    CHECK(repository.Load().ok());
    const auto record = Record();
    ReserveRequest request;
    request.install_id = record.install_id; request.runtime_number = record.runtime_number;
    request.default_profile_id = record.default_profile_id; request.runtime_bundle_id = record.runtime_bundle_id;
    request.recipe_id = record.recipe_id; request.recipe_version = record.recipe_version;
    request.launch_entry_id = record.launch_entry_id; request.launch_path = record.launch_path;
    request.install_path = record.install_path; request.volume_id = record.volume_id;
    request.kit_title_variants = {"FAKE78001"};
    auto reserved = repository.Reserve(request); CHECK(reserved.ok());
    auto journaled = reserved.value();
    journaled.state = PreparationState::kRegistering;
    journaled.journal = PreparationJournal{"11111111-2222-4333-8444-555555555555", "settings-publication", "register"};
    CHECK(repository.Update(journaled).ok());
  }
  const auto before = Read(config.state_root / "installs.json");
  CHECK(!before.empty());
  const auto database_reads_before = fixture.database_reads;
  RuntimeHost host(config);
  CHECK(host.Start());
  const auto started = WaitFor(host, Started);
  CHECK(started.status == RuntimeHostStatus::kReady && started.installs.size() == 1);
  const auto& view = started.installs[0];
  CHECK(view.runtime_number == 220 && view.title_id == "FAKE78001" && view.state == PreparationState::kRegistering);
  CHECK(view.recovery_pending);
  host.Shutdown();
  CHECK(Read(config.state_root / "installs.json") == before);
  CHECK(fixture.registry_mutations == 0 && fixture.database_reads == database_reads_before);
}

// A game from another store gets a runtime number from the reserved range on first use, from any
// thread; its preparation is asked for with that number, and the snapshot names the game back.
// Steam games keep their app ID and add nothing to installs.json.
void LocalGameGetsRuntimeNumber() {
  const auto local_a = playden::GameId::Local("0f8fad5b-d9cb-469f-a165-70867728950e");
  const auto local_b = playden::GameId::Local("7c9e6679-7425-40de-944b-e07fc1f90ae7");
  Fixture fixture;
  auto config = fixture.Config();
  // A Local game with a record from an earlier run: its view carries the game.
  fs::create_directories(config.state_root); CHECK(chmod(config.state_root.c_str(), 0700) == 0);
  {
    auto storage = playden::Storage(config.state_root.string()).OpenTree();
    RuntimeInstallRepository repository(storage, "installs.json", [](const std::string&) {
      return NativeTitleAvailability{TitleAvailability::kFree, TitleAvailability::kFree};
    });
    CHECK(repository.Load().ok());
    const auto number = repository.RuntimeNumberFor(local_a);
    CHECK(number.ok() && number.value() == 0xF0000000u);
    const auto record = Record();
    ReserveRequest request;
    request.install_id = playden::ToInstallId(local_a); request.runtime_number = number.value(); request.game = local_a;
    request.default_profile_id = playden::ProfileId(local_a); request.runtime_bundle_id = record.runtime_bundle_id;
    request.recipe_id = playden::GeneratedRecipeId(local_a); request.recipe_version = record.recipe_version;
    request.launch_entry_id = record.launch_entry_id; request.launch_path = record.launch_path;
    request.install_path = "/data/playden-import/Game"; request.volume_id = record.volume_id;
    request.kit_title_variants = {"FAKE78001"};
    CHECK(repository.Reserve(request).ok());
  }
  std::mutex log_mutex;
  std::vector<std::string> lines;
  config.log = [&](const std::string& line) { std::lock_guard<std::mutex> lock(log_mutex); lines.push_back(line); };
  RuntimeHost host(config);
  CHECK(!host.RuntimeNumberFor(local_b));  // not started: no records to allocate from
  CHECK(host.RuntimeNumberFor(playden::GameId::Steam(220)) == 220u);
  CHECK(host.Start());
  const auto started = WaitFor(host, Started);
  CHECK(started.status == RuntimeHostStatus::kReady && started.installs.size() == 1);
  CHECK(started.installs[0].game == local_a && started.installs[0].runtime_number == 0xF0000000u);
  CHECK(started.runtime_games.at(0xF0000000u) == local_a);
  CHECK(host.RuntimeNumberFor(local_a) == 0xF0000000u);
  CHECK(host.RuntimeNumberFor(playden::GameId::Steam(220)) == 220u);

  // Several threads asking at once: one number per game, never one number for two games.
  std::vector<std::thread> threads;
  std::vector<std::optional<std::uint32_t>> answers(8);
  for (std::size_t i = 0; i < answers.size(); ++i)
    threads.emplace_back([&, i] { answers[i] = host.RuntimeNumberFor(i % 2 ? local_b : local_a); });
  for (auto& thread : threads) thread.join();
  for (std::size_t i = 0; i < answers.size(); ++i)
    CHECK(answers[i] == (i % 2 ? 0xF0000001u : 0xF0000000u));
  const auto allocated = host.Snapshot();
  CHECK(allocated.runtime_games.at(0xF0000001u) == local_b && !allocated.runtime_games.count(220));
  CHECK(Read(config.state_root / "installs.json").find("\"next_runtime_number\":4026531842") != std::string::npos);

  // The request reaches the worker with its number; the refusal maps back to the game.
  RuntimePrepareRequest prepare{*host.RuntimeNumberFor(local_b), "/data/playden-import/Other", "internal", "Other"};
  prepare.game = local_b;
  CHECK(prepare.runtime_number >= 0xF0000000u);
  host.Prepare(prepare);
  const auto refused = WaitFor(host, [](const RuntimeSnapshot& s) { return s.refusals.count(0xF0000001u) != 0; });
  CHECK(refused.runtime_games.at(0xF0000001u) == local_b);
  {
    std::lock_guard<std::mutex> lock(log_mutex);
    CHECK(std::find(lines.begin(), lines.end(), "runtime number for local-7c9e6679-7425-40de-944b-e07fc1f90ae7 is 4026531841") !=
          lines.end());
  }
  host.Shutdown();
  CHECK(!host.RuntimeNumberFor(playden::GameId::Local("9a1d1f2e-0000-4000-8000-000000000001")));
}

// A state root of the app user's at any mode is Playden's own (#868); a link in its place is refused
// rather than followed.
void PublicStateRootIsUnavailable() {
  Fixture fixture;
  auto config = fixture.Config();
  {
    fs::create_directories(config.state_root); CHECK(chmod(config.state_root.c_str(), 0755) == 0);
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).status == RuntimeHostStatus::kReady);
    host.Shutdown();
  }
  fs::remove_all(config.state_root);
  fs::create_directories(fixture.root / "elsewhere");
  CHECK(chmod((fixture.root / "elsewhere").c_str(), 0755) == 0);
  fs::create_directory_symlink(fixture.root / "elsewhere", config.state_root);
  RuntimeHost host(config);
  CHECK(host.Start());
  const auto started = WaitFor(host, Started);
  CHECK(started.status == RuntimeHostStatus::kUnavailable && !started.reason.empty());
  host.Prepare(Hl2());
  const auto refused = WaitFor(host, [](const RuntimeSnapshot& s) { return s.refusals.count(220) != 0; });
  CHECK(refused.refusals.at(220) == started.reason);
  host.Shutdown();
  struct stat info{};
  CHECK(lstat(config.state_root.c_str(), &info) == 0 && S_ISLNK(info.st_mode));
  CHECK(stat((fixture.root / "elsewhere").c_str(), &info) == 0 && (info.st_mode & 0777) == 0755 &&
        fs::is_empty(fixture.root / "elsewhere"));
}

// ShadowMountPlus registers a submitted title only once no title runs (Playden
// included): preparation ends as soon as the registration is submitted, with the
// game waiting for the console and no refusal. A later check only asks the console:
// once the title is registered it becomes Ready, never submitted again.
// A newer ShadowMountPlus (1.7beta6 and later) registers a title while Playden runs: the worker keeps asking the mounter
// about a game waiting for the PS5, names it once it is registered, never submits it again, and stops asking when no
// game waits. The overlay request (games/fakelib) gets ShadowMountPlus's refusal and changes nothing.
void WaitingRegistrationIsPolled() {
  Fixture fixture;
  fixture.registers = false;
  auto config = fixture.Config();
  config.registration_poll_interval = std::chrono::milliseconds(20);
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  Write(fixture.root / "data/homebrew/FAKE77031/games/220/hl2.exe", "existing-game", 0644);
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(Hl2());
  const auto waiting = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && (s.refusals.count(220) || s.installs[0].awaiting_registration);
  }, 60);
  if (waiting.refusals.count(220)) std::fprintf(stderr, "Prepare refused: %s\n", waiting.refusals.at(220).c_str());
  CHECK(!waiting.refusals.count(220) && waiting.installs[0].awaiting_registration);
  CHECK(fixture.overlay_requests == 1);
  const auto submissions = fixture.registry_mutations;
  // Still waiting: asked again and again, nothing named.
  const auto asked = fixture.registry_queries.load();
  WaitFor(host, [&](const RuntimeSnapshot&) { return fixture.registry_queries.load() >= asked + 3; });
  CHECK(host.Snapshot().registered_waiting.empty() && host.Snapshot().registered_serial == 0);

  // The mounter registered it with Playden open: named once, for the UI's check.
  fixture.registered = true;
  const auto named = WaitFor(host, [](const RuntimeSnapshot& s) { return s.registered_serial > 0; });
  CHECK(named.registered_waiting == std::set<std::uint32_t>{220} && named.registered_serial == 1);
  CHECK(named.installs[0].awaiting_registration);  // the check itself is the UI's, through Prepare
  CHECK(fixture.registry_mutations == submissions);

  // The UI's check finds it Ready; nothing waits, so the mounter is not asked any more.
  host.Prepare(Hl2());
  const auto ready = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && s.installs[0].state == PreparationState::kReady;
  }, 30);
  CHECK(!ready.installs[0].awaiting_registration && ready.registered_serial == 1);
  CHECK(fixture.registry_mutations == submissions && fixture.overlay_requests == 1);
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  const auto settled = fixture.registry_queries.load();
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  CHECK(fixture.registry_queries.load() == settled);
  CHECK(host.Snapshot().registered_waiting.empty());
  host.Shutdown();
}

void PreparationEndsAwaitingRegistration() {
  Fixture fixture;
  fixture.registers = false;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  Write(fixture.root / "data/homebrew/FAKE77031/games/220/hl2.exe", "existing-game", 0644);
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  const auto began = std::chrono::steady_clock::now();
  host.Prepare(Hl2());
  const auto waiting = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && (s.refusals.count(220) || s.installs[0].awaiting_registration);
  }, 60);
  if (waiting.refusals.count(220)) std::fprintf(stderr, "Prepare refused: %s\n", waiting.refusals.at(220).c_str());
  CHECK(!waiting.refusals.count(220) && waiting.installs[0].awaiting_registration);
  CHECK(waiting.installs[0].state != PreparationState::kReady && waiting.installs[0].recovery_pending);
  CHECK(waiting.prepared.empty());  // not done until the PS5 registers it
  CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds(20));  // no polling for the console
  const auto submissions = fixture.registry_mutations;
  CHECK(submissions > 0 && fixture.submitted && !fixture.registered);

  // Asked again while the console still has not registered it: still waiting, nothing resubmitted.
  host.Prepare(Hl2());
  auto again = WaitFor(host, [](const RuntimeSnapshot& s) { return s.preparing_app.has_value(); });
  again = WaitFor(host, [](const RuntimeSnapshot& s) { return !s.preparing_app; }, 30);
  CHECK(!again.refusals.count(220) && again.installs[0].awaiting_registration);
  CHECK(fixture.registry_mutations == submissions);

  // The player left Playden and ShadowMountPlus registered it: the check finds it Ready.
  fixture.registered = true;
  host.Prepare(Hl2());
  const auto ready = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(220) ||
        (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 30);
  CHECK(!ready.refusals.count(220) && ready.installs[0].state == PreparationState::kReady);
  CHECK(!ready.installs[0].awaiting_registration && !ready.installs[0].recovery_pending);
  CHECK(fixture.registry_mutations == submissions);
  // Registered: now it is listed as done, and Clear completed takes it off.
  const auto listed = WaitFor(host, [](const RuntimeSnapshot& s) { return !s.prepared.empty(); });
  CHECK(listed.prepared.size() == 1 && listed.prepared[0].runtime_number == 220);
  host.ClearPrepared();
  CHECK(WaitFor(host, [](const RuntimeSnapshot& s) { return s.prepared.empty(); }).prepared.empty());
  host.Shutdown();
}

// An existing download is prepared in place: the host stages its own title,
// copies a private bottle, publishes settings through OWNER, registers once and
// commits Ready. Game files, DLLs and saves are preserved byte for byte.
void PreparesExistingDownloadToReady() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.title_icon = [](const playden::GameId& game, const fs::path&, const fs::path&) -> std::optional<std::string> {
    return game == playden::GameId::Steam(220) ? std::optional<std::string>("game-icon-png") : std::nullopt;
  };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  Write(game / "hl2.exe", "existing-game", 0644);
  Write(game / "bin/steam_api.dll", "unchanged-original-dll", 0644);
  Write(game / "hl2/save/quick.sav", "existing-player-save", 0644);
  CHECK(chmod(game.c_str(), 0777) == 0);  // console downloads are world-writable

  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(Hl2());
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(220) ||
        (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (done.refusals.count(220)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(220).c_str());
  if (done.refusals.count(220)) std::fprintf(stderr, "refusal: %s\n", done.refusals.at(220).c_str());
  CHECK(!done.refusals.count(220));
  CHECK(done.installs.size() == 1);
  const auto& ready = done.installs[0];
  CHECK(ready.state == PreparationState::kReady && ready.title_id == "FAKE78001" && !ready.recovery_pending);
  CHECK(fixture.registry_mutations == 2 && uuids == 1);
  // Game files stay at the recorded download root and are untouched.
  CHECK(Read(game / "hl2.exe") == "existing-game");
  CHECK(Read(game / "bin/steam_api.dll") == "unchanged-original-dll");
  CHECK(Read(game / "hl2/save/quick.sav") == "existing-player-save");
  CHECK(!fs::exists(fixture.root / "data/homebrew/FAKE78001/games"));
  // The game folder stays world-writable (mods over FTP): the kit admits it as it is.
  struct stat game_info{};
  CHECK(stat(game.c_str(), &game_info) == 0 && (game_info.st_mode & 07777) == 0777);
  const auto metadata = Read(fixture.root / "data/playden/games/steam-220/library/profiles/.playden-publication");
  CHECK(metadata.find("schema=3\n") != std::string::npos && metadata.find("game_root.unowned=1\n") != std::string::npos);
  // The staged title is readable by ShadowMount and open to FTP (#868).
  struct stat title_info{};
  for (const auto* relative : {"data/homebrew/FAKE78001", "data/homebrew/FAKE78001/sce_sys"})
    CHECK(stat((fixture.root / relative).c_str(), &title_info) == 0 && (title_info.st_mode & 07777) == 0777);
  // The PS5 title shows the game's own name and icon, not the kit's.
  const auto param = Read(fixture.root / "data/homebrew/FAKE78001/sce_sys/param.json");
  CHECK(param.find(R"("titleName": "Half-Life \"2\"")") != std::string::npos);
  CHECK(param.find("Prospero Win") == std::string::npos && param.find("FAKE78001") != std::string::npos);
  CHECK(Read(fixture.root / "data/homebrew/FAKE78001/sce_sys/icon0.png") == "game-icon-png");
  CHECK(stat((fixture.root / "data/homebrew/FAKE78001/sce_sys/icon0.png").c_str(), &title_info) == 0 &&
        (title_info.st_mode & 07777) == 0644);
  CHECK(done.installs[0].title_current);
  // The descriptor binds the existing root; the bottle is private.
  const auto descriptor = Read(fixture.root / "data/homebrew/FAKE78001/game-launch.json");
  CHECK(descriptor.find(R"("schema_version":2)") != std::string::npos);
  CHECK(descriptor.find(R"("game_root":"/data/homebrew/FAKE77031/games/220")") != std::string::npos);
  struct stat info{};
  CHECK(stat((fixture.root / "data/playden/games/steam-220/library/prefixes/game").c_str(), &info) == 0 &&
        (info.st_mode & 0777) == 0700);
  // The finished publication's request is no longer named by any journal, so it goes with it.
  const auto request = fixture.root / "data/runtime-state/requests/settings-request-00000000-0000-4000-8000-000000000001.v1";
  CHECK(!fs::exists(request));
  CHECK(WaitFor(host, [](const RuntimeSnapshot& s) { return s.leftover_requests == 0; }).leftover_requests == 0);
  // A second request does not redo anything.
  host.Prepare(Hl2());
  const auto again = WaitFor(host, [](const RuntimeSnapshot& s) { return s.refusals.count(220) != 0; });
  CHECK(again.refusals.at(220) == "This game is already prepared.");
  CHECK(fixture.registry_mutations == 2);
  // Queue lists the finished preparation once; the refused second request adds nothing.
  CHECK((again.prepared == std::vector<PreparedGame>{{220, 1760000000}}));
  host.Shutdown();

  // The list survives a restart. A dismissal names its finish time; another time leaves it listed.
  {
    RuntimeHost restarted(config);
    CHECK(restarted.Start());
    // The list is published after the status turns ready: wait for it, not for the status alone.
    const std::vector<PreparedGame> listed{{220, 1760000000}};
    CHECK(WaitFor(restarted, [&](const RuntimeSnapshot& s) { return Started(s) && s.prepared == listed; }, 60).prepared == listed);
    restarted.DismissPrepared(220, 1759999999);
    restarted.DismissPrepared(220, 1760000000);
    CHECK(WaitFor(restarted, [](const RuntimeSnapshot& s) { return s.prepared.empty(); }).prepared.empty());
    restarted.Shutdown();
  }
  {
    RuntimeHost restarted(config);
    CHECK(restarted.Start());
    CHECK(WaitFor(restarted, Started).prepared.empty());
    restarted.Shutdown();
  }
  // Past kPreparedDays a preparation is no longer listed.
  Write(fixture.root / "data/runtime-state/prepared-history", "220\t1760000000\n", 0600);
  config.unix_time = [] { return std::int64_t{1760000000} + kPreparedDays * 24 * 60 * 60 + 1; };
  {
    RuntimeHost restarted(config);
    CHECK(restarted.Start());
    CHECK(WaitFor(restarted, Started).prepared.empty());
    restarted.Shutdown();
  }
}

// A folder made over FTP belongs to root and is 0755, so the app user can't write into it
// (#70): Prepare makes it 0777 as root first. Here 0555 stands in for it.
RuntimeHostConfig WritableFoldersConfig(Fixture& fixture, const RuntimeKit& kit) {
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  config.uuid = [] { return std::optional<std::string>("00000000-0000-4000-8000-000000000001"); };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.writable_folders = {"/data/homebrew", "/data/playden", "/data/playden-games", "/data/playden/user",
                             "/data/playden/logs"};
  return config;
}

void PrepareFixesRootOwnedHomebrewFolder() {
  if (geteuid() == 0) return;  // root writes anywhere
  Fixture fixture;
  const auto kit = SyntheticKit(fixture.root / "kit");
  auto config = WritableFoldersConfig(fixture, kit);
  std::atomic<int> raises{0};
  config.as_root = [&raises](const std::function<bool()>& work) { ++raises; return work(); };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  Write(game / "hl2.exe", "existing-game", 0644);
  const auto homebrew = fixture.root / "data/homebrew";
  CHECK(chmod(homebrew.c_str(), 0555) == 0);

  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(Hl2());
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(220) ||
        (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (done.refusals.count(220)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(220).c_str());
  if (done.refusals.count(220)) std::fprintf(stderr, "refusal: %s\n", done.refusals.at(220).c_str());
  CHECK(!done.refusals.count(220));
  CHECK(done.installs.size() == 1 && done.installs[0].state == PreparationState::kReady);
  CHECK(raises == 1);  // only the folder that failed its probe
  struct stat info{};
  CHECK(stat(homebrew.c_str(), &info) == 0 && (info.st_mode & 07777) == 01777);
  CHECK(fs::is_regular_file(fixture.root / "data/homebrew/FAKE78001/game-launch.json"));
  host.Shutdown();
}

void PrepareNamesUnfixableFolder() {
  if (geteuid() == 0) return;  // root writes anywhere
  Fixture fixture;
  const auto kit = SyntheticKit(fixture.root / "kit");
  auto config = WritableFoldersConfig(fixture, kit);
  std::atomic<int> raises{0};
  config.as_root = [&raises](const std::function<bool()>&) { ++raises; return false; };  // root refused
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  Write(game / "hl2.exe", "existing-game", 0644);
  const auto homebrew = fixture.root / "data/homebrew";
  CHECK(chmod(homebrew.c_str(), 0555) == 0);

  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(Hl2());
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) { return !s.preparing_app && s.refusals.count(220); }, 60);
  CHECK(done.refusals.at(220) == "Playden can't write to " + homebrew.string() +
                                 ". Make that folder writable over FTP (777 on the folder only, not its contents), then try again.");
  CHECK(raises == 1);
  CHECK(done.installs.empty());
  struct stat info{};
  CHECK(stat(homebrew.c_str(), &info) == 0 && (info.st_mode & 07777) == 0555);
  CHECK(!fs::exists(fixture.root / "data/homebrew/FAKE78001"));
  CHECK(!fs::exists(fixture.root / "data/playden"));
  CHECK(fixture.registry_mutations == 0);
  host.Shutdown();
  CHECK(chmod(homebrew.c_str(), 0755) == 0);  // so the fixture can clean up
}

// No free title is rarely the truth: the refusal names the source that could not answer.
void TitleRefusalNamesTheSourceThatCannotAnswer() {
  // ShadowMountPlus silent, answering with bad data, app.db unreadable, and the only title truly in use.
  for (const int scenario : {0, 1, 2, 3}) {
    Fixture fixture;
    const auto kit = SyntheticKit(fixture.root / "kit");
    auto config = WritableFoldersConfig(fixture, kit);
    std::atomic<int> unanswered{0};
    if (scenario == 0)
      config.registry_transport = [&unanswered](const std::string& route, const std::string&) -> std::optional<std::string> {
        if (route == "/api/v1/games") ++unanswered;
        return {};
      };
    else if (scenario == 1)
      config.registry_transport = [](const std::string&, const std::string&) -> std::optional<std::string> {
        return std::string(R"({"status":0,"games":[{"title_id":"odd"}]})");
      };
    else
      config.native.database = [scenario](const std::string&) {
        return TitleDatabaseObservation{scenario == 2 ? TitleAvailability::kUnknown : TitleAvailability::kOccupied, {}};
      };
    Write(fixture.root / "data/homebrew/FAKE77031/games/220/hl2.exe", "existing-game", 0644);
    config.writable_folders.clear();
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(Hl2());
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) { return !s.preparing_app && s.refusals.count(220); }, 60);
    const auto& refusal = done.refusals.at(220);
    if (scenario == 0) {
      CHECK(refusal == "ShadowMountPlus isn't answering. Load it again (or restart the PS5 and jailbreak it again), then try again.");
      CHECK(unanswered == 1);  // not once for every title that could be free (#1408)
    }
    else if (scenario == 3)
      CHECK(refusal == "Every PS5 title is in use. Uninstall a game or delete titles in Kept game data (Settings).");
    else
      CHECK(refusal == "Playden could not check that a PS5 title is free for this game. Try again; if it still fails, "
                       "open Logs in Settings for details.");
    CHECK(done.installs.empty() && fixture.registry_mutations == 0);
    host.Shutdown();
  }
}

// With a game on every title ID (#1408) Playden still starts and lists them all; one more is refused with what the
// player can do, and the records stay as they were.
void FullRegistryRefusalSaysWhatToDo() {
  Fixture fixture;
  const auto kit = SyntheticKit(fixture.root / "kit");
  auto config = WritableFoldersConfig(fixture, kit);
  config.writable_folders.clear();
  std::string reservations, installs;
  for (unsigned index = 0; index < RuntimeInstallRepository::kMaxRecords; ++index) {
    const auto app = std::to_string(1000000 + index), id = "steam-" + app, title = "FAKE" + std::to_string(78000 + index);
    const std::string comma = index ? "," : "";
    reservations += comma + R"({"install_id":")" + id + R"(","title_id":")" + title + "\"}";
    installs += comma + R"({"schema_version":1,"install_id":")" + id + R"(","title_id":")" + title + R"(","app_id":)" + app +
                R"(,"data_root":"/data/playden/games/)" + id + R"(","default_profile_id":"game","runtime_bundle_id":"wine-wow64",)"
                R"("recipe_id":")" + id + R"(-auto","recipe_version":"1","settings_revision":1,"exit_policy":"exit-title",)"
                R"("launch_entry_id":"0","launch_path":"Game.exe","launch_arguments":"","launch_working_directory":"",)"
                R"("install_path":"/data/playden-games/)" + app + R"(","volume_id":"internal","state":"downloaded",)"
                R"("artifacts":[],"last_failure":null,"journal":null})";
  }
  const auto registry = config.state_root / "installs.json";
  Write(registry, R"({"schema_version":1,"reservations":[)" + reservations + R"(],"installs":[)" + installs + "]}", 0600);
  CHECK(chmod(config.state_root.c_str(), 0700) == 0);
  const auto before = Read(registry);
  Write(fixture.root / "data/homebrew/FAKE77031/games/220/hl2.exe", "existing-game", 0644);
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started, 60).installs.size() == RuntimeInstallRepository::kMaxRecords);
  host.Prepare(Hl2());
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) { return !s.preparing_app && s.refusals.count(220); }, 60);
  CHECK(done.refusals.at(220) == "Every PS5 title is in use. Uninstall a game or delete titles in Kept game data (Settings).");
  CHECK(Read(registry) == before && fixture.registry_mutations == 0);
  host.Shutdown();
}

// A capture refused after control setup (a PS5 title folder of an unexpected
// mode) leaves a settings-control journal. An explicit Prepare resumes the
// saved request and reaches Ready with one registration.
void ResumesInterruptedCaptureFromSavedRequest(bool tamper_backup = false) {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  const auto staged = fixture.root / "data/homebrew/FAKE78001";
  unsigned uuids = 0;
  // Called just before capture: the first attempt sees a PS5 title folder of a mode Playden never
  // gives it (group-writable), which the capture's preflight refuses (game folders may be anything).
  config.uuid = [&uuids, staged]() -> std::optional<std::string> {
    if (++uuids == 1) CHECK(chmod(staged.c_str(), 0775) == 0);
    return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  Write(game / "hl2.exe", "existing-game", 0644);
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(Hl2());
  const auto failed = WaitFor(host, [](const RuntimeSnapshot& s) { return !s.preparing_app && s.refusals.count(220); }, 60);
  CHECK(failed.installs.size() == 1 && failed.installs[0].state != PreparationState::kReady);
  CHECK(failed.installs[0].recovery_pending);
  CHECK(chmod(staged.c_str(), 0777) == 0);
  // The saved request the journal names is in use: never leftover, never removed.
  CHECK(failed.leftover_requests == 0);
  host.CleanUpRequests();
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  CHECK(fs::is_regular_file(fixture.root / "data/runtime-state/requests/settings-request-00000000-0000-4000-8000-000000000001.v1"));
  const auto backup = fixture.root / "data/playden/games/steam-220/.playden-control" /
                      "registry-backup-00000000-0000-4000-8000-000000000001.v1";
  CHECK(fs::is_regular_file(backup));
  if (tamper_backup) {  // Same size, different bytes: not this capture's backup.
    auto bytes = Read(backup); bytes[0] = bytes[0] == 'X' ? 'Y' : 'X';
    Write(backup, bytes, 0600);
  }
  if (!tamper_backup) {
    // While the console cannot tell whether the title runs, the resume stops before it
    // rebuilds a title folder the player deleted (ShadowMount would put it back on Home).
    CHECK(failed.installs[0].state == PreparationState::kPreparing ||
          failed.installs[0].state == PreparationState::kRegistering);
    const auto title = fixture.root / "data/homebrew/FAKE78001", aside = fixture.root / "title-aside";
    fs::rename(title, aside);
    fixture.activity->store(static_cast<int>(NativeActivity::kUnknown));
    const auto asked = host.Snapshot().revision;
    host.Prepare(Hl2());
    WaitFor(host, [asked](const RuntimeSnapshot& s) {
      return s.revision > asked && !s.preparing_app && s.refusals.count(220) &&
             s.refusals.at(220).find("Restart the PS5") != std::string::npos;
    });
    CHECK(!fs::exists(title) && fixture.registry_mutations == 0);
    fs::rename(aside, title);
    fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
  }
  // Waits for this request's own answer: a refusal can come back before a poll sees the old one cleared.
  const auto before = host.Snapshot().prepares_handled;
  host.Prepare(Hl2());
  WaitFor(host, [before](const RuntimeSnapshot& s) { return s.prepares_handled > before; });
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() &&
        (s.installs[0].state == PreparationState::kReady || s.refusals.count(220));
  }, 60);
  if (tamper_backup) {
    CHECK(done.refusals.count(220) && done.refusals.at(220).find("orphan") != std::string::npos);
    CHECK(done.installs[0].state != PreparationState::kReady && fixture.registry_mutations == 0);
    host.Shutdown();
    return;
  }
  if (done.refusals.count(220)) std::fprintf(stderr, "Resume refused: %s\n", done.refusals.at(220).c_str());
  CHECK(done.installs[0].state == PreparationState::kReady && !done.installs[0].recovery_pending);
  CHECK(fixture.registry_mutations == 2 && uuids == 1);
  host.Shutdown();
}

// A respun kit with the same id, runtime and recipe (for example a new wrapper
// build) updates the installed title in place: changed files and owner markers
// only, no new registration, publication or bottle changes. A different kit id
// is refused.
void RefreshesInstalledTitleToRespunKit() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  // Every publication transaction takes a UUID: counting them shows that an Update which changes nothing the
  // settings write starts none.
  auto transactions = std::make_shared<int>(0);
  config.uuid = [transactions]() -> std::optional<std::string> {
    ++*transactions;
    return std::string("00000000-0000-4000-8000-000000000001");
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  Write(game / "hl2.exe", "existing-game", 0644);
  {
    const auto kit = SyntheticKit(fixture.root / "kit");
    auto first = config;
    first.admit_kit = [kit](std::string*) { return std::optional<RuntimeKit>(kit); };
    RuntimeHost host(first);
    CHECK(host.Start());
    host.Prepare(Hl2());
    const auto ready = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && !s.installs.empty() && s.installs[0].state == PreparationState::kReady;
    }, 60);
    CHECK(ready.installs[0].title_current);
    host.Shutdown();
  }
  const auto bottle_reg = fixture.root / "data/playden/games/steam-220/library/prefixes/game/user.reg";
  const auto registry_before = Read(bottle_reg);
  const auto installs_before = Read(fixture.root / "data/runtime-state/installs.json");
  const int transactions_before = *transactions;
  CHECK(fixture.registry_mutations == 2);
  {  // A different kit id is not a respin; it needs republication.
    const auto other = SyntheticKit(fixture.root / "kit-other", "native", "kit-2", 'b');
    auto second = config;
    second.admit_kit = [other](std::string*) { return std::optional<RuntimeKit>(other); };
    RuntimeHost host(second);
    CHECK(host.Start());
    CHECK(!WaitFor(host, Started).installs[0].title_current);
    host.Prepare(Hl2());
    const auto refused = WaitFor(host, [](const RuntimeSnapshot& s) { return !s.preparing_app && s.refusals.count(220); });
    CHECK(refused.refusals.at(220).find("compatible kit") != std::string::npos);
    host.Shutdown();
  }
  const auto respun = SyntheticKit(fixture.root / "kit-respun", "native-2", "kit-1", 'c');
  auto third = config;
  third.admit_kit = [respun](std::string*) { return std::optional<RuntimeKit>(respun); };
  RuntimeHost host(third);
  CHECK(host.Start());
  CHECK(!WaitFor(host, Started).installs[0].title_current);
  host.Prepare(Hl2());
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && (s.installs[0].title_current || s.refusals.count(220));
  }, 60);
  if (done.refusals.count(220)) std::fprintf(stderr, "Refresh refused: %s\n", done.refusals.at(220).c_str());
  CHECK(!done.refusals.count(220) && done.installs[0].state == PreparationState::kReady);
  CHECK(*transactions == transactions_before && !done.installs[0].recovery_pending);
  CHECK(Read(fixture.root / "data/homebrew/FAKE78001/eboot.bin") == "native-2");
  CHECK(Read(bottle_reg) == registry_before);
  CHECK(Read(fixture.root / "data/runtime-state/installs.json") == installs_before);
  CHECK(fixture.registry_mutations == 2);
  host.Shutdown();

  // A rebuilt runtime (same artifacts, new bytes) upgrades the title in place:
  // the new runtime reaches the title, the record keeps the new hashes, the
  // registration and bottle registry stay.
  const auto rebuilt = SyntheticKit(fixture.root / "kit-rebuilt", "native-2", "kit-1", 'd', "runtime-neutral", "rev-neutral");
  auto fourth = config;
  fourth.admit_kit = [rebuilt](std::string*) { return std::optional<RuntimeKit>(rebuilt); };
  RuntimeHost upgraded(fourth);
  CHECK(upgraded.Start());
  CHECK(!WaitFor(upgraded, Started).installs[0].title_current);
  upgraded.Prepare(Hl2());
  const auto up = WaitFor(upgraded, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && (s.installs[0].title_current || s.refusals.count(220));
  }, 60);
  if (up.refusals.count(220)) std::fprintf(stderr, "Upgrade refused: %s\n", up.refusals.at(220).c_str());
  CHECK(!up.refusals.count(220) && up.installs[0].state == PreparationState::kReady);
  CHECK(*transactions == transactions_before);
  CHECK(Read(fixture.root / "data/homebrew/FAKE78001/win/wine/lib/core.prx") == "runtime-neutral");
  const auto upgraded_installs = Read(fixture.root / "data/runtime-state/installs.json");
  CHECK(upgraded_installs != installs_before &&
        upgraded_installs.find(*HashArtifactBytes("runtime-neutral")) != std::string::npos);
  CHECK(Read(bottle_reg) == registry_before);
  CHECK(fixture.registry_mutations == 2);
  upgraded.Shutdown();
  // A restart keeps the upgraded title current.
  RuntimeHost again(fourth);
  CHECK(again.Start());
  CHECK(WaitFor(again, Started).installs[0].title_current);
  again.Shutdown();
}

// A preparation that failed under one kit and is retried under a rebuilt kit binds
// the new kit's artifacts, so validation compares the title with the kit it came from.
void RetryAfterKitRespinBindsTheNewArtifacts() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  config.uuid = []() -> std::optional<std::string> { return std::string("00000000-0000-4000-8000-000000000001"); };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  Write(fixture.root / "data/homebrew/FAKE77031/games/220/hl2.exe", "existing-game", 0644);
  {
    const auto kit = SyntheticKit(fixture.root / "kit");
    auto first = config;
    first.admit_kit = [kit](std::string*) { return std::optional<RuntimeKit>(kit); };
    first.package_operations.free_bytes = [](const fs::path&) { return std::optional<std::uint64_t>(0); };
    RuntimeHost host(first);
    CHECK(host.Start());
    host.Prepare(Hl2());
    const auto failed = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && !s.installs.empty() && s.installs[0].state == PreparationState::kFailed;
    }, 60);
    CHECK(failed.installs[0].state == PreparationState::kFailed);
    CHECK(failed.installs[0].failure_code == "space-unavailable");
    CHECK(failed.installs[0].failure == "insufficient verified free space for package copy");
    host.Shutdown();
  }
  const auto rebuilt = SyntheticKit(fixture.root / "kit-rebuilt", "native", "kit-1", 'd', "runtime-neutral", "rev-neutral");
  auto second = config;
  second.admit_kit = [rebuilt](std::string*) { return std::optional<RuntimeKit>(rebuilt); };
  second.package_operations.free_space_unverifiable = true;
  RuntimeHost host(second);
  CHECK(host.Start());
  WaitFor(host, Started);
  host.Prepare(Hl2());
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() &&
           (s.installs[0].state == PreparationState::kReady || s.refusals.count(220) ||
            (s.installs[0].state == PreparationState::kFailed &&
             s.installs[0].failure.find("free space") == std::string::npos));
  }, 60);
  if (done.refusals.count(220)) std::fprintf(stderr, "Retry refused: %s\n", done.refusals.at(220).c_str());
  if (done.installs[0].state != PreparationState::kReady)
    std::fprintf(stderr, "Retry state=%d step=%s failure=%s\n", static_cast<int>(done.installs[0].state),
                 done.installs[0].step.c_str(), done.installs[0].failure.c_str());
  CHECK(done.installs[0].state == PreparationState::kReady);
  CHECK(Read(fixture.root / "data/homebrew/FAKE78001/win/wine/lib/core.prx") == "runtime-neutral");
  CHECK(Read(fixture.root / "data/runtime-state/installs.json").find(*HashArtifactBytes("runtime-neutral")) !=
        std::string::npos);
  host.Shutdown();
}

// A preparation that stopped after its title and bottle were made, then a kit swap: the title is the
// earlier kit's, so every Try again would fail the same way. The snapshot says so, Prepare refuses
// with the way out instead of retrying, and Recreate bottle (remove, then prepare) finishes it.
// The same stop under the installed kit is not flagged: Try again finishes that one.
void SetupFromAnEarlierKitAsksForRecreate() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  // The bottle fails its check at first: the preparation stops with the title and bottle made.
  auto bottle_valid = std::make_shared<std::atomic<bool>>(false);
  config.package_operations.validate_bottle = [bottle_valid](const fs::path& bottle) {
    return *bottle_valid && fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-0000000000") + (uuids < 10 ? "0" : "") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.removal_confirm_polls = 3;
  config.removal_poll_interval = std::chrono::milliseconds(1);
  config.unregister_title = [&fixture](const std::string&, const std::string&) {
    fixture.registered = false; fixture.submitted = false;
    return TitleRemoverResult{true, 0, "answered"};
  };
  Write(fixture.root / "data/homebrew/FAKE77031/games/220/hl2.exe", "existing-game", 0644);
  const auto prepare = [](RuntimeHost& host) {
    const auto before = host.Snapshot().prepares_handled;
    host.Prepare(Hl2());
    return WaitFor(host, [before](const RuntimeSnapshot& s) { return !s.preparing_app && s.prepares_handled > before; }, 60);
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  {
    auto first = config;
    first.admit_kit = [kit](std::string*) { return std::optional<RuntimeKit>(kit); };
    RuntimeHost host(first);
    CHECK(host.Start());
    WaitFor(host, Started);
    const auto failed = prepare(host);
    CHECK(failed.installs.size() == 1 && failed.installs[0].state == PreparationState::kFailed);
    CHECK(fs::is_directory(fixture.root / "data/homebrew/FAKE78001"));
    // Stopped under the installed kit: nothing from another kit, and Try again goes on as before.
    CHECK(!failed.installs[0].setup_other_kit);
    const auto again = prepare(host);
    CHECK(!again.installs[0].setup_other_kit && again.installs[0].state == PreparationState::kFailed);
    CHECK(!again.refusals.count(220) || again.refusals.at(220).find("another runtime kit") == std::string::npos);
    host.Shutdown();
  }
  *bottle_valid = true;
  const auto save = fixture.root / "data/playden/games/steam-220/library/prefixes/game/drive_c/users/steamuser/save.dat";
  Write(save, "player-save", 0600);
  const auto other = SyntheticKit(fixture.root / "kit-other", "native", "kit-2", 'b');
  auto second = config;
  second.admit_kit = [other](std::string*) { return std::optional<RuntimeKit>(other); };
  RuntimeHost host(second);
  CHECK(host.Start());
  const auto started = WaitFor(host, Started);
  CHECK(started.installs.size() == 1 && started.installs[0].setup_other_kit);
  const auto records_before = Read(fixture.root / "data/runtime-state/installs.json");
  const auto refused = prepare(host);
  CHECK(refused.refusals.count(220) && refused.refusals.at(220).find("another runtime kit") != std::string::npos &&
        refused.refusals.at(220).find("Recreate bottle") != std::string::npos);
  CHECK(refused.installs[0].setup_other_kit && refused.installs[0].state == PreparationState::kFailed);
  // Nothing was rebound or retried.
  CHECK(Read(fixture.root / "data/runtime-state/installs.json") == records_before);

  // Recreate bottle: the title goes through the normal removal, keeping saves, then the game is prepared again.
  const auto removals = host.Snapshot().removals_handled;
  host.Remove(220, false);
  const auto removed = WaitFor(host, [removals](const RuntimeSnapshot& s) { return s.removals_handled > removals; }, 30);
  if (removed.removal_failures.count(220)) std::fprintf(stderr, "Remove failed: %s\n", removed.removal_failures.at(220).c_str());
  CHECK(!removed.removal_failures.count(220) && removed.installs.empty());
  const auto done = prepare(host);
  if (done.refusals.count(220)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(220).c_str());
  CHECK(!done.refusals.count(220) && done.installs.size() == 1 && done.installs[0].state == PreparationState::kReady);
  CHECK(done.installs[0].title_current && !done.installs[0].setup_other_kit);
  CHECK(Read(save) == "player-save");
  host.Shutdown();
}

// A Ready game whose PS5 title was deleted outside Playden (#1584). Update and Repair both read the title's folder, so
// they failed the same way on every try, under any kit. The snapshot says the title is gone, Prepare and maintenance
// refuse with the way out and change nothing, and Recreate bottle (remove, then prepare) makes it again with the saves.
void DeletedTitleAsksForRecreate() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-0000000000") + (uuids < 10 ? "0" : "") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.removal_confirm_polls = 3;
  config.removal_poll_interval = std::chrono::milliseconds(1);
  unsigned unregistered = 0;
  config.unregister_title = [&unregistered](const std::string&, const std::string&) {
    ++unregistered;
    return TitleRemoverResult{true, 0, "answered"};
  };
  Write(fixture.root / "data/homebrew/FAKE77031/games/220/hl2.exe", "existing-game", 0644);
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities.push_back(kKitPublicationOpenModes);
  std::sort(kit.capabilities.begin(), kit.capabilities.end());
  auto saved = std::make_shared<std::atomic<std::uint64_t>>(0);
  config.settings_record = [saved](const playden::GameId&) -> std::optional<GameSettingsRecord> {
    GameSettingsRecord record;
    record.revision = *saved;
    return record;
  };
  config.admit_kit = [kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  const auto prepare = [](RuntimeHost& host) {
    const auto before = host.Snapshot().prepares_handled;
    host.Prepare(Hl2());
    return WaitFor(host, [before](const RuntimeSnapshot& s) { return !s.preparing_app && s.prepares_handled > before; }, 60);
  };
  std::optional<RuntimeHost> first(std::in_place, config);
  RuntimeHost& host = *first;
  CHECK(host.Start());
  WaitFor(host, Started);
  const auto ready = prepare(host);
  CHECK(ready.installs.size() == 1 && ready.installs[0].state == PreparationState::kReady && !ready.installs[0].title_missing);
  const auto title = fixture.root / "data/homebrew" / ready.installs[0].title_id;
  const auto save = fixture.root / "data/playden/games/steam-220/library/prefixes/game/drive_c/users/steamuser/save.dat";
  Write(save, "player-save", 0600);
  const auto bottle_open = [&fixture] {
    struct stat info{};
    return lstat((fixture.root / "data/playden/games/steam-220").c_str(), &info) == 0 && (info.st_mode & 07777) == 0777;
  };
  CHECK(bottle_open());

  // The folder goes and the console no longer lists the title. The kit stays the same.
  fs::remove_all(title);
  fixture.registered = false; fixture.submitted = false;
  const auto records_before = Read(fixture.root / "data/runtime-state/installs.json");
  const auto refused = prepare(host);
  CHECK(refused.refusals.count(220) && refused.refusals.at(220).find("was deleted") != std::string::npos &&
        refused.refusals.at(220).find("Recreate bottle") != std::string::npos);
  CHECK(refused.installs.size() == 1 && refused.installs[0].title_missing);
  for (const auto action : {RuntimeMaintenance::kRepair, RuntimeMaintenance::kApplySettings}) {
    host.Maintain(220, action);
    const auto kept = WaitFor(host, [action](const RuntimeSnapshot& s) {
      const auto found = s.maintenance.find(220);
      return found != s.maintenance.end() && found->second.action == action && !found->second.running;
    }, 30);
    CHECK(!kept.maintenance.at(220).ok && kept.maintenance.at(220).message.find("Recreate bottle") != std::string::npos);
  }
  // Nothing was journaled or put back, and the bottle is still open to FTP.
  CHECK(Read(fixture.root / "data/runtime-state/installs.json") == records_before && !fs::exists(title) && bottle_open());
  host.Shutdown();

  // Settings saved since are published when Playden starts: not for this game, whose journal could never finish.
  *saved = 1;
  RuntimeHost again(config);
  CHECK(again.Start());
  const auto started = WaitFor(again, Started);
  CHECK(started.installs.size() == 1 && started.installs[0].title_missing && !started.installs[0].recovery_pending);
  CHECK(Read(fixture.root / "data/runtime-state/installs.json") == records_before && !fs::exists(title) && bottle_open());

  // Recreate bottle: the normal removal has no title left to retire, then the game is prepared again.
  fixture.registers = false;  // the console doesn't list the title, so nothing is unregistered
  const auto removals = again.Snapshot().removals_handled;
  again.Remove(220, false);
  const auto removed = WaitFor(again, [removals](const RuntimeSnapshot& s) { return s.removals_handled > removals; }, 30);
  CHECK(!removed.removal_failures.count(220) && removed.installs.empty() && unregistered == 0);
  fixture.registers = true; fixture.submitted = false;
  const auto done = prepare(again);
  CHECK(!done.refusals.count(220) && done.installs.size() == 1 && done.installs[0].state == PreparationState::kReady);
  CHECK(done.installs[0].title_current && !done.installs[0].title_missing);
  CHECK(Read(save) == "player-save");
  again.Shutdown();
}

// A game run that leaves the bottle registry wider than admission accepts
// (Wine saving with umask 0) is reported at startup, and Prepare repairs it.
void RepairsBottleRegistryModes() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  config.uuid = []() -> std::optional<std::string> { return std::string("00000000-0000-4000-8000-000000000001"); };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  Write(fixture.root / "data/homebrew/FAKE77031/games/220/hl2.exe", "existing-game", 0644);
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    host.Prepare(Hl2());
    WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && !s.installs.empty() && s.installs[0].state == PreparationState::kReady;
    }, 60);
    host.Shutdown();
  }
  const auto user_reg = fixture.root / "data/playden/games/steam-220/library/prefixes/game/user.reg";
  CHECK(chmod(user_reg.c_str(), 0666) == 0);
  RuntimeHost host(config);
  CHECK(host.Start());
  const auto started = WaitFor(host, Started);
  CHECK(started.installs[0].admission.find("stage 7") != std::string::npos);
  host.Prepare(Hl2());
  const auto repaired = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && s.installs[0].admission == "ok";
  }, 60);
  CHECK(!repaired.refusals.count(220));
  struct stat info{};
  CHECK(stat(user_reg.c_str(), &info) == 0 && (info.st_mode & 07777) == 0600);
  CHECK(fixture.registry_mutations == 2);
  host.Shutdown();

  // A title prepared before per-game names keeps the kit's name and icon: it
  // reports an update, and Update gives it the game's own without registering
  // again.
  std::error_code ignored;
  fs::remove_all(fixture.root / "data/playden/games/steam-220/title-metadata", ignored);
  const auto title_param = fixture.root / "data/homebrew/FAKE78001/sce_sys/param.json";
  CHECK(chmod(title_param.c_str(), 0644) == 0);
  Write(title_param, Read(fixture.root / "kit/titles/variant/sce_sys/param.json"), 0644);
  auto named = config;
  named.title_icon = [](const playden::GameId&, const fs::path&, const fs::path&) -> std::optional<std::string> {
    return std::string("game-icon-png");
  };
  RuntimeHost upgraded(named);
  CHECK(upgraded.Start());
  CHECK(!WaitFor(upgraded, Started).installs[0].title_current);
  upgraded.Prepare(Hl2());
  const auto renamed = WaitFor(upgraded, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && s.installs[0].title_current;
  }, 60);
  CHECK(!renamed.refusals.count(220));
  CHECK(Read(title_param).find("Half-Life") != std::string::npos);
  CHECK(Read(fixture.root / "data/homebrew/FAKE78001/sce_sys/icon0.png") == "game-icon-png");
  CHECK(fixture.registry_mutations == 2);
  // Asking for the store name in titles makes the title out of date; Update
  // renames it, still without registering again.
  upgraded.SetTitleNames({{220, "Half-Life \"2\" (Steam)"}});
  WaitFor(upgraded, [](const RuntimeSnapshot& s) { return !s.installs.empty() && !s.installs[0].title_current; }, 10);
  auto suffixed = Hl2();
  suffixed.title_name = "Half-Life \"2\" (Steam)";
  upgraded.Prepare(suffixed);
  WaitFor(upgraded, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && s.installs[0].title_current;
  }, 60);
  CHECK(Read(title_param).find(R"(Half-Life \"2\" (Steam))") != std::string::npos);
  CHECK(fixture.registry_mutations == 2);
  upgraded.Shutdown();
}

// The handoff can come several seconds after the worker's check (Play after a runtime update, a slow drive): a check
// that old still starts the title instead of failing as "native launch capability is unavailable".
void HandoffTrustsARecentCheck() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.session_data_root = fixture.root / "data";
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  auto offset = std::make_shared<std::atomic<std::int64_t>>(0);
  config.now_ms = [offset] {
    return static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch()).count()) + offset->load();
  };
  std::vector<std::string> launches;
  config.launch_title = [&launches](const std::string& title, const std::vector<std::string>&) {
    launches.push_back(title);
    return TitleResult{true, 0, "launch"};
  };
  Write(fixture.root / "data/homebrew/FAKE77031/games/220/hl2.exe", "existing-game", 0644);
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(Hl2());
  WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && s.installs[0].state == PreparationState::kReady;
  }, 60);
  host.Play(220);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  *offset += 10000;  // the player's Play reaches the handoff ten seconds after the check
  CHECK(host.Handoff());
  CHECK(launches.size() == 1 && launches[0] == "FAKE78001");
}

// #446: Playden keeps its own play history. A Playden session counts from the handoff to when the title last wrote
// its record (not to when Playden noticed: it may have been closed meanwhile), once. A game started from its Home
// tile counts when Playden starts again or is asked to look, with its date only.
void KeepsPlayHistoryOfPlaydenAndHomeSessions() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.session_data_root = fixture.root / "data";
  config.play_history_root = (fixture.root / "data/user").string();
  fs::create_directories(fixture.root / "data/user");  // Playden's user folder is there before the runtime starts
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  constexpr std::int64_t kHandoff = 1'760'000'000;
  auto clock = std::make_shared<std::atomic<std::int64_t>>(kHandoff * 1000);
  config.now_ms = [clock] { return clock->load(); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.launch_title = [](const std::string&, const std::vector<std::string>&) { return TitleResult{true, 0, "launch"}; };
  Write(fixture.root / "data/homebrew/FAKE77031/games/220/hl2.exe", "existing-game", 0644);
  const auto sessions = fixture.root / "data/playden/games/steam-220/logs/sessions";
  const auto record = [&](const std::string& id, const std::string& origin, const std::string& phase,
                          std::time_t modified) {
    const auto path = sessions / (id + ".json");
    Write(path, R"({"schema_version":1,"session_id":")" + id +
                R"(","install_id":"steam-220","title_id":"FAKE78001","origin":")" + origin +
                R"(","settings_revision":0,"runtime_bundle_id":"wine-wow64","phase":")" + phase + "\"}\n", 0600);
    struct timeval times[2] = {{modified, 0}, {modified, 0}};
    CHECK(::utimes(path.c_str(), times) == 0);
  };
  const auto entry = [](const RuntimeSnapshot& s) {
    const auto found = s.play_history.find(playden::GameId::Steam(220));
    return found == s.play_history.end() ? playden::PlayRecord{} : found->second;
  };
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    CHECK(host.Snapshot().play_history.empty());
    host.Prepare(Hl2());
    WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && !s.installs.empty() && s.installs[0].state == PreparationState::kReady;
    }, 60);
    host.Play(220);
    WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
    CHECK(host.Handoff());
    const std::string session = "00000000-0000-4000-8000-000000000002";
    fs::create_directories(sessions);
    CHECK(chmod(sessions.parent_path().c_str(), 0700) == 0);
    CHECK(chmod(sessions.c_str(), 0700) == 0);
    record(session, "playden", "running", kHandoff + 5);
    WaitFor(host, [](const RuntimeSnapshot& s) { return s.launch && s.launch->state == LaunchState::kRunning; }, 30);
    // The game ran two minutes; Playden sees the end an hour later. The record was last written a minute in (a game
    // closed from the PS5 menu never writes exited); the title's session report goes on to the end.
    *clock += 3600 * 1000;
    // Beside it, an older run's report and a later one's (started from Home before Playden noticed), and this run's
    // older chunk: none of them is when this run ended.
    const auto report = [&](const std::string& name, std::time_t modified) {
      const auto path = fixture.root / "data/playden/games/steam-220/library/logs" / name;
      Write(path, "PW_REPORT/1\n", 0600);
      struct timeval times[2] = {{modified, 0}, {modified, 0}};
      CHECK(::utimes(path.c_str(), times) == 0);
    };
    report("session-0.log", kHandoff - 100);
    report("session-1.previous.log", kHandoff + 30);
    report("session-1.log", kHandoff + 120);
    report("session-2.log", kHandoff + 1800);
    record(session, "playden", "exited", kHandoff + 60);
    const auto ended = WaitFor(host, [&](const RuntimeSnapshot& s) {
      return s.launch && s.launch->state == LaunchState::kExited && entry(s).last_played != 0;
    }, 30);
    CHECK(entry(ended) == (playden::PlayRecord{kHandoff + 120, 120}));
    CHECK(Read(fixture.root / "data/user/play-history.v1") == "version=1\n220 " + std::to_string(kHandoff + 120) + " 120\n");
    // More polls of the ended session don't count it again.
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));
    CHECK(entry(host.Snapshot()) == (playden::PlayRecord{kHandoff + 120, 120}));
    // Asked to look (Playden back from the background): an older record changes nothing, a Home start moves the date.
    const auto serial = host.Snapshot().play_history_serial;
    record("11111111-1111-4111-8111-000000000001", "home", "exited", kHandoff + 60);
    host.ScanPlayHistory();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    CHECK(host.Snapshot().play_history_serial == serial);
    record("11111111-1111-4111-8111-000000000002", "home", "exited", kHandoff + 3000);
    host.ScanPlayHistory();
    const auto scanned = WaitFor(host, [&](const RuntimeSnapshot& s) { return s.play_history_serial > serial; }, 30);
    CHECK(entry(scanned) == (playden::PlayRecord{kHandoff + 3000, 120}));
    // One dated ahead of the clock (set back since) is passed over.
    record("11111111-1111-4111-8111-000000000004", "home", "exited", kHandoff + 90000);
    const auto ahead = host.Snapshot().play_history_serial;
    host.ScanPlayHistory();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    CHECK(host.Snapshot().play_history_serial == ahead && entry(host.Snapshot()).last_played == kHandoff + 3000);
    host.Shutdown();
  }
  // Started again: the saved history is published at once, and a Home start since is found after the first frame.
  record("11111111-1111-4111-8111-000000000003", "home", "running", kHandoff + 3300);
  RuntimeHost restarted(config);
  CHECK(restarted.Start());
  const auto loaded = WaitFor(restarted, [&](const RuntimeSnapshot& s) { return entry(s).last_played == kHandoff + 3300; }, 30);
  CHECK(entry(loaded).played_seconds == 120);
  restarted.Shutdown();
  // A newer Playden's file is left alone: no history is published or saved over it.
  Write(fixture.root / "data/user/play-history.v1", "version=2\n220 1 1 1\n", 0644);
  RuntimeHost newer(config);
  CHECK(newer.Start());
  WaitFor(newer, Started);
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  CHECK(newer.Snapshot().play_history.empty());
  newer.Shutdown();
  CHECK(Read(fixture.root / "data/user/play-history.v1") == "version=2\n220 1 1 1\n");
}

// Play from Playden: the worker checks the Ready title and prepares a session;
// only Handoff on the application thread starts it, once, with the session
// argument. The wrapper's exit record ends the session and allows the next Play.
void PlaysReadyTitleThroughHandoff() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.session_data_root = fixture.root / "data";
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  std::vector<std::pair<std::string, std::vector<std::string>>> launches;
  config.launch_title = [&launches](const std::string& title, const std::vector<std::string>& arguments) {
    launches.emplace_back(title, arguments);
    return TitleResult{true, 0, "launch"};
  };
  Write(fixture.root / "data/homebrew/FAKE77031/games/220/hl2.exe", "existing-game", 0644);
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  CHECK(!host.Handoff());  // nothing prepared
  host.Prepare(Hl2());
  WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && s.installs[0].state == PreparationState::kReady;
  }, 60);

  // A kit update adds media metadata after this bottle was made. The next Play merges it before handoff.
  const auto media = kit.view.root / kit.view.runtime.path / "share/wine/media-build/media-registry.json";
  const auto hive = fixture.root / "data/playden/games/steam-220/library/prefixes/game/system.reg";
  CHECK(Read(hive).find("winegstreamer") == std::string::npos);
  Write(media, R"({"schema":"playden-media-registry/1","values":[
    {"key":"Software\\Classes\\CLSID\\media\\InprocServer32","name":"","data":"\"winegstreamer.dll\""},
    {"key":"Software\\Classes\\Wow6432Node\\CLSID\\media\\InprocServer32","name":"","data":"\"winegstreamer.dll\""}]})", 0644);
  // The bottle predates the media DLLs as well; the same Play copies them in.
  const auto windows = fixture.root / "data/playden/games/steam-220/library/prefixes/game/drive_c/windows";
  for (const auto* arch : {"x86_64-windows", "i386-windows"})
    Write(kit.view.root / kit.view.runtime.path / "lib/wine" / arch / "winegstreamer.dll", std::string("dll ") + arch, 0644);
  for (const auto* folder : {"system32", "syswow64"}) std::filesystem::create_directories(windows / folder);

  host.Play(220);
  const auto prepared = WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  const auto upgraded_hive = Read(hive);
  CHECK(upgraded_hive.find("@=\"winegstreamer.dll\"") != std::string::npos &&
        upgraded_hive.find("Wow6432Node") != std::string::npos);
  // The backup is the hive before the merge: the Visual C++ runtime key the preparation wrote, no media values.
  const auto media_backup = Read(hive.string() + ".playden-backup");
  CHECK(media_backup.find("winegstreamer") == std::string::npos && media_backup.find("14.50.35719.0") != std::string::npos);
  CHECK(Read(windows / "system32/winegstreamer.dll") == "dll x86_64-windows");
  CHECK(Read(windows / "syswow64/winegstreamer.dll") == "dll i386-windows");
  CHECK(prepared.launch && prepared.launch->runtime_number == 220 && prepared.launch->title_id == "FAKE78001");
  // Cloud saves under Windows folders use this game's private bottle.
  CHECK(prepared.installs[0].prefix_root == "/data/playden/games/steam-220/library/prefixes/game");
  CHECK(launches.empty());
  // Another thread cannot start the title.
  std::thread other([&host] { CHECK(host.Handoff()); });
  other.join();
  CHECK(launches.empty());
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  CHECK(host.Handoff());
  CHECK(launches.size() == 1 && launches[0].first == "FAKE78001");
  const std::string session = "00000000-0000-4000-8000-000000000002";
  CHECK(launches[0].second == std::vector<std::string>{"session=" + session});
  CHECK(!host.Handoff());
  CHECK(host.Snapshot().launch->state == LaunchState::kLaunching);
  // A second Play while the session is undecided is refused and stays visible
  // for that game; the pending session is untouched.
  const auto handled = host.Snapshot().plays_handled;
  host.Play(220);
  const auto refused = WaitFor(host, [handled](const RuntimeSnapshot& s) { return s.plays_handled > handled; }, 30);
  CHECK(refused.play_refusals.count(220) && refused.launch && refused.launch->state == LaunchState::kLaunching);
  // The launch service's own reason is for the logs: the player is told the game could not start.
  CHECK(!refused.play_refusals_for_player.count(220) && PlayRefusalFor(refused, 220).for_player.empty() &&
        !PlayRefusalFor(refused, 220).detail.empty());
  std::this_thread::sleep_for(std::chrono::milliseconds(2500));  // one more poll
  CHECK(host.Snapshot().play_refusals.count(220) && launches.size() == 1);

  // The game cannot be updated or repaired while its session is undecided.
  host.Prepare(Hl2());
  const auto held = WaitFor(host, [](const RuntimeSnapshot& s) { return s.refusals.count(220) != 0; }, 30);
  CHECK(held.refusals.at(220).find("Close the game") != std::string::npos);
  // The wrapper records the session in the private game data root.
  const auto sessions = fixture.root / "data/playden/games/steam-220/logs/sessions";
  fs::create_directories(sessions);
  CHECK(chmod((fixture.root / "data/playden/games/steam-220/logs").c_str(), 0700) == 0);
  CHECK(chmod(sessions.c_str(), 0700) == 0);
  const auto record = [&](const std::string& id, const std::string& phase) {
    return R"({"schema_version":1,"session_id":")" + id +
           R"(","install_id":"steam-220","title_id":"FAKE78001","origin":"playden","settings_revision":0,)"
           R"("runtime_bundle_id":"wine-wow64","phase":")" + phase + "\"}\n";
  };
  // Many earlier Home sessions do not hide this one.
  for (int i = 0; i < 300; ++i) {
    char id[37];
    std::snprintf(id, sizeof(id), "11111111-1111-4111-8111-%012d", i);
    Write(sessions / (std::string(id) + ".json"), record(id, "exited"), 0600);
  }
  Write(sessions / (session + ".json"), record(session, "running"), 0600);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.launch && s.launch->state == LaunchState::kRunning; }, 30);
  Write(sessions / (session + ".json"), record(session, "exited"), 0600);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.launch && s.launch->state == LaunchState::kExited; }, 30);
  // The ended session no longer blocks Play, and an accepted Play clears the
  // earlier refusal.
  host.Play(220);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  CHECK(host.Handoff());
  CHECK(Read(hive) == upgraded_hive);
  CHECK(launches.size() == 2 && launches[1].second[0] != launches[0].second[0]);
  CHECK(!host.Snapshot().play_refusals.count(220));
  // The system closes Playden when the game starts. If the game is then closed
  // from the system menu, its record still says running; the restarted host
  // ends that session once the title is seen stopped, and Play works again.
  const std::string third = "00000000-0000-4000-8000-000000000003";
  CHECK(launches[1].second[0] == "session=" + third);
  host.Shutdown();
  Write(sessions / (third + ".json"), record(third, "running"), 0600);
  RuntimeHost restarted(config);
  CHECK(restarted.Start());
  const auto ended = WaitFor(restarted, [](const RuntimeSnapshot& s) {
    return s.launch && s.launch->state == LaunchState::kExited;
  }, 30);
  CHECK(ended.launch->code == "title-ended-without-record");
  restarted.Play(220);
  WaitFor(restarted, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  CHECK(restarted.Handoff() && launches.size() == 3);
  // Evidence that does not belong to this session fails it, but while the title
  // runs the session stays pending and Play stays refused.
  const std::string fourth = "00000000-0000-4000-8000-000000000004";
  CHECK(launches[2].second[0] == "session=" + fourth);
  fixture.activity->store(static_cast<int>(NativeActivity::kActive));
  // Cloud asks the console through the worker: a running title answers active,
  // and every answer carries a newer serial.
  const auto serial = restarted.Snapshot().activity_serial;
  restarted.CheckActivity(220);
  const auto checked = WaitFor(restarted, [serial](const RuntimeSnapshot& s) { return s.activity_serial > serial; }, 10);
  CHECK(checked.activity.at(220).first == NativeActivity::kActive && checked.activity.at(220).second > serial);
  restarted.CheckActivity(999);  // no prepared title: nothing of it can run
  const auto unprepared = WaitFor(restarted, [](const RuntimeSnapshot& s) { return s.activity.count(999) != 0; }, 10);
  CHECK(unprepared.activity.at(999).first == NativeActivity::kStopped);
  // Another thread (the Cloud worker) can wait for a fresh answer.
  CHECK(restarted.ActivityNow(220, std::chrono::seconds(10)) == NativeActivity::kActive);
  CHECK(restarted.ActivityNow(999, std::chrono::seconds(10)) == NativeActivity::kStopped);
  auto foreign = record(fourth, "running");
  foreign.replace(foreign.find("\"playden\""), 9, "\"home\"");
  Write(sessions / (fourth + ".json"), foreign, 0600);
  WaitFor(restarted, [](const RuntimeSnapshot& s) { return s.launch && s.launch->state == LaunchState::kFailed; }, 30);
  std::this_thread::sleep_for(std::chrono::milliseconds(2500));
  const auto handled_before = restarted.Snapshot().plays_handled;
  restarted.Play(220);
  const auto refused_while_alive = WaitFor(restarted, [handled_before](const RuntimeSnapshot& s) {
    return s.plays_handled > handled_before;
  }, 30);
  CHECK(refused_while_alive.play_refusals.count(220) && launches.size() == 3);
  // Once the title is seen stopped, the failed session ends and Play works again.
  fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
  std::this_thread::sleep_for(std::chrono::milliseconds(2500));
  restarted.Play(220);
  WaitFor(restarted, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  CHECK(restarted.Handoff() && launches.size() == 4);
  restarted.Shutdown();
}

// A game Playden ships no recipe for is prepared from Steam's launch options; the
// generated recipe is saved and read back after a restart.
// A kit replaced while Playden runs (an upload with --replace) leaves the admitted paths behind:
// Play, preparation and maintenance say to restart Playden instead of failing on a missing file.
void ReplacedKitAsksForRestart() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.session_data_root = fixture.root / "data";
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  auto kit = SyntheticKit(fixture.root / "kit");
  Write(fixture.root / "kit/manifest.json", "{\"kit\":\"first\"}", 0644);
  kit.manifest_sha256 = *HashArtifactFile(fixture.root / "kit/manifest.json");
  config.admit_kit = [kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  std::vector<std::string> launches;
  config.launch_title = [&launches](const std::string& title, const std::vector<std::string>&) {
    launches.push_back(title);
    return TitleResult{true, 0, "launch"};
  };
  Write(fixture.root / "data/homebrew/FAKE77031/games/220/hl2.exe", "existing-game", 0644);
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(Hl2());
  WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && s.installs[0].state == PreparationState::kReady;
  }, 60);

  Write(fixture.root / "kit/manifest.json", "{\"kit\":\"second\"}", 0644);
  const auto handled = host.Snapshot().plays_handled;
  host.Play(220);
  const auto refused = WaitFor(host, [handled](const RuntimeSnapshot& s) { return s.plays_handled > handled; }, 30);
  CHECK(refused.play_refusals.count(220) &&
        refused.play_refusals.at(220).find("Quit Playden and start it again") != std::string::npos);
  CHECK(PlayRefusalFor(refused, 220).for_player.find("Quit Playden and start it again") != std::string::npos);
  CHECK(!refused.handoff_ready && launches.empty());
  host.Prepare(Hl2());
  const auto held = WaitFor(host, [](const RuntimeSnapshot& s) { return s.refusals.count(220) != 0; }, 30);
  CHECK(held.refusals.at(220).find("changed while Playden was running") != std::string::npos);
}

// Finish setup quits to Home, where the game waiting for the PS5 starts for the first time with nothing of Playden
// running. A game set to Online gets the Steam session there, as Play would hand it, but only with the settings its
// title published: newer ones reach it at Playden's next start. A game not set to Online, and a game that is not
// waiting for the PS5, are left alone.
void FinishSetupHandsOverForHome() {
  Fixture fixture;
  fixture.registers = false;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities.push_back(kKitHelperProcess);
  kit.capabilities.push_back(kKitLauncherMode);  // Start through a launcher, for the handoff's chain=1
  std::sort(kit.capabilities.begin(), kit.capabilities.end());
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.session_data_root = fixture.root / "data";
  std::mutex log_mutex;
  std::vector<std::string> lines;
  config.log = [&](const std::string& line) { std::lock_guard<std::mutex> lock(log_mutex); lines.push_back(line); };
  const auto logged = [&](const std::string& prefix) {
    std::lock_guard<std::mutex> lock(log_mutex);
    return std::any_of(lines.begin(), lines.end(), [&](const std::string& line) { return line.rfind(prefix, 0) == 0; });
  };
  // Valve's client, downloaded by the preparation of a game set to Online.
  const std::string client_dll = "MZ valve steamclient64";
  const auto client_zip = playden::test::StoredZip({{"steamclient64.dll", client_dll}});
  const std::string client_manifest = "\"win64\"\n{\n\t\"version\"\t\"1792618285\"\n\t\"bins_win64\"\n\t{\n\t\t\"file\"\t\"bins_win64.zip.t\"\n"
                                      "\t\t\"size\"\t\"" + std::to_string(client_zip.size()) + "\"\n\t\t\"sha2\"\t\"" +
                                      *HashArtifactBytes(client_zip) + "\"\n\t}\n}\n";
  config.fetch_text = [&](const std::string&, std::size_t, const std::atomic<bool>&, std::string*) -> std::optional<std::string> {
    return client_manifest;
  };
  config.fetch_range = [&](const std::string&, std::uint64_t offset, std::uint64_t length, const std::atomic<bool>&,
                           std::string*) -> std::optional<std::string> { return client_zip.substr(offset, length); };
  std::mutex settings_mutex;
  // Half-Life 2's recipe keeps its own Steam library; the player changed it anyway.
  const std::map<std::string, std::string> online = {{"steam_features", "online"}, {"unlock.steam_features", "1"}};
  const std::map<std::string, std::string> offline = {{"steam_features", "game"}};
  GameSettingsRecord saved;
  saved.overrides = online;
  config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> {
    std::lock_guard<std::mutex> lock(settings_mutex);
    return saved;
  };
  config.online_session = []() -> std::optional<OnlineSession> {
    OnlineSession session;
    session.steam_id = 76561198000000001ull;
    session.account_name = "player";
    session.refresh_token = "eyJ.token";
    session.login_id = 5;
    return session;
  };
  Write(fixture.root / "data/homebrew/FAKE77031/games/220/hl2.exe", "existing-game", 0644);
  RuntimeHost host(config);
  host.SetSteamAccount("player", 76561198000000001ull);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(Hl2());
  const auto waiting = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && (s.refusals.count(220) || s.installs[0].awaiting_registration);
  }, 60);
  if (waiting.refusals.count(220)) std::fprintf(stderr, "Prepare refused: %s\n", waiting.refusals.at(220).c_str());
  CHECK(!waiting.refusals.count(220) && waiting.installs[0].awaiting_registration);
  const auto handoff = fixture.root / "data/playden/games/steam-220/library/prefixes/game/drive_c/playden/online-session.txt";
  // At each Play: the preparation hands nothing over, so a start from Home would run without Steam.
  CHECK(!fs::exists(handoff));

  // Finish setup: the session, as Play writes it, for this start only.
  CHECK(host.HandOverForHome(220, std::chrono::seconds(30)));
  CHECK(logged("home handoff app=220 handed over"));
  const auto text = Read(handoff);
  CHECK(text.find("app_id=220\n") != std::string::npos && text.find("\nkeep=1\n") == std::string::npos);
  CHECK(text.find("eyJ.token") != std::string::npos);
  // Settings › Accounts › Steam sign-in notice is on unless the saved choice says otherwise: the host names the
  // account as the game starts.
  CHECK(text.find("\nnotice=1\n") != std::string::npos);
  CHECK(fs::remove(handoff));
  host.SetSteamOnlineNotice(false);
  CHECK(host.HandOverForHome(220, std::chrono::seconds(30)));
  CHECK(Read(handoff).find("notice=") == std::string::npos);
  host.SetSteamOnlineNotice(true);
  // At each Play through a launcher (#1423): each program the launcher starts is a new start of the title with a Steam
  // host of its own, so the file says chain=1 and the launcher's host leaves it to the program it starts. Not without
  // the launcher, and not for a kept session (it stays anyway).
  CHECK(Read(handoff).find("chain=") == std::string::npos);
  CHECK(fs::remove(handoff));
  {
    std::lock_guard<std::mutex> lock(settings_mutex);
    saved.overrides["start_through_launcher"] = "on";
  }
  CHECK(host.HandOverForHome(220, std::chrono::seconds(30)));
  CHECK(Read(handoff).find("\nchain=1\n") != std::string::npos && Read(handoff).find("keep=") == std::string::npos);
  CHECK(logged("online session app=220 handed over, for the launcher and the program it starts"));
  CHECK(fs::remove(handoff));
  {
    std::lock_guard<std::mutex> lock(settings_mutex);
    saved.overrides["steam_sign_in"] = "kept";
  }
  CHECK(host.HandOverForHome(220, std::chrono::seconds(30)));
  CHECK(Read(handoff).find("\nkeep=1\n") != std::string::npos && Read(handoff).find("chain=") == std::string::npos);
  {
    std::lock_guard<std::mutex> lock(settings_mutex);
    saved.overrides = online;
  }

  // Settings saved after the title was published don't reach it before Playden starts again: no session for a title
  // that may still be Offline.
  CHECK(fs::remove(handoff));
  {
    std::lock_guard<std::mutex> lock(settings_mutex);
    saved.revision = 1;
  }
  CHECK(host.HandOverForHome(220, std::chrono::seconds(30)));
  CHECK(logged("home handoff app=220 skipped: the title has older settings (revision 0, saved 1)"));
  CHECK(!fs::exists(handoff));

  // A game not set to Online is left as it was.
  {
    std::lock_guard<std::mutex> lock(settings_mutex);
    saved.revision = 0;
    saved.overrides = offline;
  }
  const auto before = [&] { std::lock_guard<std::mutex> lock(log_mutex); return lines.size(); }();
  CHECK(host.HandOverForHome(220, std::chrono::seconds(30)));
  CHECK(!fs::exists(handoff));
  {
    std::lock_guard<std::mutex> lock(log_mutex);
    CHECK(std::none_of(lines.begin() + static_cast<std::ptrdiff_t>(before), lines.end(),
                       [](const std::string& line) { return line.rfind("home handoff", 0) == 0; }));
  }

  // Registered once Playden quit: Ready, and Play hands the session over from now on.
  {
    std::lock_guard<std::mutex> lock(settings_mutex);
    saved.overrides = online;
  }
  fixture.registered = true;
  host.Prepare(Hl2());
  const auto ready = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(220) ||
        (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 30);
  CHECK(!ready.refusals.count(220) && ready.installs[0].state == PreparationState::kReady);
  CHECK(host.HandOverForHome(220, std::chrono::seconds(30)));
  CHECK(logged("home handoff app=220 skipped: not waiting for the PS5"));
  CHECK(!fs::exists(handoff));
  host.Shutdown();
}

void PreparesGameWithoutShippedRecipe() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  // A kit whose title runs Steam beside the game (helper-process), for the Online cases below. It can turn the network
  // adapters off (nsiproxy-switch), which the handoff passes on.
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities.push_back(kKitHelperProcess);
  kit.capabilities.push_back(kKitNsiproxySwitch);
  std::sort(kit.capabilities.begin(), kit.capabilities.end());
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    // Twelve digits, zero-padded: this test starts the game more than nine times.
    ++uuids;
    char tail[16];
    std::snprintf(tail, sizeof tail, "%012u", uuids);
    return std::string("00000000-0000-4000-8000-") + tail;
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.session_data_root = fixture.root / "data";
  std::mutex log_mutex;
  std::vector<std::string> lines;
  config.log = [&](const std::string& line) { std::lock_guard<std::mutex> lock(log_mutex); lines.push_back(line); };
  const auto logged = [&](const std::string& prefix) {
    std::lock_guard<std::mutex> lock(log_mutex);
    return std::any_of(lines.begin(), lines.end(), [&](const std::string& line) { return line.rfind(prefix, 0) == 0; });
  };
  std::vector<std::pair<std::string, std::vector<std::string>>> launches;
  config.launch_title = [&launches](const std::string& title, const std::vector<std::string>& arguments) {
    launches.emplace_back(title, arguments);
    return TitleResult{true, 0, "launch"};
  };
  // Copied after the start is published (CopyTitleLogs): read under the lock, waiting for the copy.
  std::mutex title_logs_mutex;
  std::map<std::string, std::string> title_logs;
  config.title_log = [&](const std::string& title, const std::string& text) {
    std::lock_guard<std::mutex> lock(title_logs_mutex);
    title_logs[title] = text;
  };
  const auto title_log_of = [&](const std::string& title) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    for (;;) {
      {
        std::lock_guard<std::mutex> lock(title_logs_mutex);
        if (const auto found = title_logs.find(title); found != title_logs.end()) return found->second;
      }
      CHECK(std::chrono::steady_clock::now() < deadline);
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/4242";
  // A 64-bit PE header is all the generator reads.
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(game / "Bin/Game.exe", pe, 0644);
  // The game's own Steam library (a 64-bit PE that asks for one interface).
  const std::string own_api = pe + std::string("\0SteamUser021\0", 14);
  Write(game / "Bin/steam_api64.dll", own_api, 0644);
  // 4270 was turned off at install: the game isn't told about it. Its Cloud saves go in a LocalLow folder (#714).
  Write(game / ".playden-steam", "depots=4243\ndlc=4250\nnodlc=4270\nsave=AppData/LocalLow/Studio/Example Game/Saves\n", 0644);
  // A Steam Input map whose right stick is in a mode the emulator does not have.
  Write(game / "Input/steam_input_manifest.vdf",
        "\"Action Manifest\" { \"configurations\" { \"controller_xboxone\" { \"0\" { \"path\" \"xbox.vdf\" } } } }\n", 0644);
  Write(game / "Input/xbox.vdf",
        "\"controller_mappings\" { \"actions\" { \"drive\" { } }\n"
        "\"group\" { \"id\" \"0\" \"mode\" \"joystick_move\" \"gameactions\" { \"drive\" \"steer\" } }\n"
        "\"group\" { \"id\" \"1\" \"mode\" \"flickstick\" \"gameactions\" { \"drive\" \"look\" } }\n"
        "\"preset\" { \"id\" \"0\" \"name\" \"drive\" \"group_source_bindings\" { \"0\" \"joystick active\" \"1\" "
        "\"right_joystick active\" } } }\n",
        0644);
  // The Library knows one more owned DLC than the download recorded (past listofdlc's 64 entries).
  std::vector<std::pair<std::uint64_t, std::uint32_t>> dlc_asked;
  config.owned_dlc = [&dlc_asked](std::uint64_t steam_id, std::uint32_t app_id) {
    dlc_asked.emplace_back(steam_id, app_id);
    return std::vector<std::uint32_t>{4260, 4250, 4242, 4270};
  };
  // The account owns Source SDK Base 2006, which a Source engine game checks before it starts.
  std::vector<std::uint64_t> sdk_asked;
  std::optional<std::vector<std::uint32_t>> sdk_owned = std::vector<std::uint32_t>{215};
  config.owned_sdk_apps = [&sdk_asked, &sdk_owned](std::uint64_t steam_id) {
    sdk_asked.push_back(steam_id);
    return sdk_owned;
  };

  // Valve's current client, as its manifest and package serve it (a stand-in DLL and its crash reporter), for the
  // Online cases: read at a Play.
  const std::string client_dll = "MZ valve steamclient64";
  const auto client_zip = playden::test::StoredZip({{"steamclient64.dll", client_dll}, {"crashhandler64.dll", "MZ reporter"}});
  const auto client_sha = *HashArtifactBytes(client_dll);
  const std::string client_manifest = "\"win64\"\n{\n\t\"version\"\t\"1792618285\"\n\t\"bins_win64\"\n\t{\n\t\t\"file\"\t\"bins_win64.zip.t\"\n"
                                      "\t\t\"size\"\t\"" + std::to_string(client_zip.size()) + "\"\n\t\t\"sha2\"\t\"" +
                                      *HashArtifactBytes(client_zip) + "\"\n\t}\n}\n";
  int manifest_reads = 0;
  config.fetch_text = [&](const std::string& url, std::size_t, const std::atomic<bool>&, std::string*) -> std::optional<std::string> {
    CHECK(url == std::string(kSteamClientCdn) + kSteamClientManifest);
    ++manifest_reads;
    return client_manifest;
  };
  config.fetch_range = [&](const std::string& url, std::uint64_t offset, std::uint64_t length, const std::atomic<bool>&,
                           std::string*) -> std::optional<std::string> {
    CHECK(url == std::string(kSteamClientCdn) + "bins_win64.zip.t");
    return client_zip.substr(offset, length);
  };

  std::map<std::string, std::string> saved_settings;
  config.settings_record = [&saved_settings](const playden::GameId&) -> std::optional<GameSettingsRecord> {
    if (saved_settings.empty()) return std::nullopt;
    GameSettingsRecord record;
    record.overrides = saved_settings;
    return record;
  };
  config.online_session = []() -> std::optional<OnlineSession> {
    OnlineSession session;
    session.steam_id = 76561198000000001ull;
    session.account_name = "player";
    session.refresh_token = "eyJ.token";
    session.login_id = 5;
    return session;
  };
  // What Steam says about the game's layout: the configuration its developer published (#1500), or its manifest's path.
  std::string steam_input_manifest;
  std::vector<std::pair<std::uint32_t, std::uint64_t>> steam_input_asked;
  config.steam_input_config = [&steam_input_asked, &steam_input_manifest](std::uint32_t app, const OnlineSession& session,
                                                   const std::atomic<bool>&,
                                                   std::string* detail) -> std::optional<SteamInputConfigCache> {
    steam_input_asked.emplace_back(app, session.steam_id);
    *detail = "bytes=1";
    SteamInputConfigCache cache;
    cache.manifest_path = steam_input_manifest;
    if (!cache.manifest_path.empty()) return cache;
    cache.published_file_id = 2249297099ull;
    cache.controller_type = "controller_xboxone";
    cache.text = "\"controller_mappings\" { \"actions\" { \"walk\" { } }\n"
                 "\"group\" { \"id\" \"0\" \"mode\" \"joystick_move\" \"gameactions\" { \"walk\" \"move\" } }\n"
                 "\"preset\" { \"id\" \"0\" \"name\" \"walk\" \"group_source_bindings\" { \"0\" \"joystick active\" } } }\n";
    return cache;
  };
  CHECK(chmod(game.c_str(), 0755) == 0);
  RuntimePrepareRequest request{4242, "/data/homebrew/FAKE77031/games/4242", "internal", "Example Game"};

  RuntimeHost host(config);
  host.SetSteamAccount("player", 76561198000000001ull);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  // Without Steam's launch options there is nothing to start.
  request.launch_reason = "Steam details are unavailable right now.";
  host.Prepare(request);
  auto refused = WaitFor(host, [](const RuntimeSnapshot& s) { return s.refusals.count(4242) != 0; });
  CHECK(refused.refusals.at(4242) == "Steam details are unavailable right now.");
  CHECK(refused.installs.empty() && fixture.registry_mutations == 0);

  request.launch_reason.clear();
  request.launches = {{"", "", "bin\\game.exe", "", "-windowed"}};
  host.Prepare(request);
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && ((s.refusals.count(4242) && s.refusals.at(4242) != "Steam details are unavailable right now.") ||
           (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (done.refusals.count(4242)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(4242).c_str());
  CHECK(done.installs.size() == 1 && done.installs[0].state == PreparationState::kReady);
  CHECK(done.generated_recipes.size() == 1 && done.generated_recipes[0].id == "steam-4242-auto");
  CHECK(done.generated_recipes[0].architecture == "pe64");
  CHECK(done.generated_recipes[0].launch_entries[0].executable == "Bin/Game.exe");
  CHECK(fs::is_regular_file(fixture.root / "data/runtime-state/recipe-steam-4242-auto.json"));
  const auto descriptor = Read(fixture.root / "data/homebrew/FAKE78001/game-launch.json");
  CHECK(descriptor.find("steam-4242-auto") != std::string::npos);
  // Steamworks: the emulator replaced the game's library, which is kept, and steam_settings/ was written.
  const auto emulator = Read(fs::path(g_runtime_dir) / "steamworks/steam_api64.dll");
  CHECK(Read(game / "Bin/steam_api64.dll") == emulator && Read(game / "Bin/steam_api64.dll.orig") == own_api);
  CHECK(Read(game / "Bin/steam_settings/configs.user.ini").find("account_name=player\n") != std::string::npos);
  CHECK(Read(game / "Bin/steam_settings/configs.app.ini") == "[app::dlcs]\nunlock_all=0\n4250=dlc4250\n4260=dlc4260\n");
  CHECK(!dlc_asked.empty() && dlc_asked.back() == std::make_pair(std::uint64_t{76561198000000001ull}, std::uint32_t{4242}));
  // runtime.log names the added DLC, so a report shows whether the one a player misses reached the emulator.
  {
    std::lock_guard<std::mutex> lock(log_mutex);
    CHECK(std::count(lines.begin(), lines.end(), "steamworks app=4242 owned dlc added=1 total=2 ids=4260") > 0);
  }
  // The added DLC and SDK apps stay with the download's facts, for a start before the next license read.
  CHECK(Read(game / ".playden-steam") == "depots=4243\ndlc=4250,4260\nnodlc=4270\napps=215\napps_account=76561198000000001\n"
                                         "save=AppData/LocalLow/Studio/Example Game/Saves\n");
  // The game's Cloud save folder is in the bottle before its first start, which may come from the PS5 Home screen.
  CHECK(fs::is_directory(fixture.root / "data/playden/games/steam-4242/library/prefixes/game/drive_c/users/prospero/"
                                        "AppData/LocalLow/Studio/Example Game/Saves"));
  CHECK(logged("save folders app=4242 added=AppData/LocalLow/Studio/Example Game/Saves"));
  // Owned SDK apps reach the emulator as owned_app_ids.txt; the depots stay the game's own.
  CHECK(Read(game / "Bin/steam_settings/owned_app_ids.txt") == "215\n");
  CHECK(Read(game / "Bin/steam_settings/depots.txt") == "4243\n");
  CHECK(!sdk_asked.empty() && sdk_asked.back() == 76561198000000001ull);
  CHECK(Read(game / "Bin/steam_settings/steam_interfaces.txt") == "SteamUser021\n");
  // The bottle's owner marker names the generated recipe, so the game's sessions are read.
  const auto marker = Read(fixture.root / "data/playden/games/steam-4242/library/prefixes/game/.playden-template-owner");
  CHECK(marker.find("\nrecipe_id=steam-4242-auto\n") != std::string::npos);
  // Steam Input on Automatic: the map would lose the right stick, so the game gets none and reads the pad itself.
  CHECK(!fs::exists(game / "Bin/steam_settings/controller"));
  CHECK(logged("steamworks app=4242 steam input map left out: lost=1 drive/look"));
  // The player asks for the game's own Steam files: Play puts them back before the game starts. What a Play asks of the
  // online bridge (join a lobby, invite friends) is not written for a game that is not Online.
  const auto handoff = fixture.root / "data/playden/games/steam-4242/library/prefixes/game/drive_c/playden/online-session.txt";
  const auto launch_file = handoff.parent_path() / "online-launch.txt";
  // Valve's Steam client saves its sign-in, a token, in the bottle, and its account list in the client folder: they go
  // with Playden's handoff, the list once no game keeps its sign-in.
  const auto client_token = handoff.parent_path().parent_path() / "users/prospero/AppData/Local/Steam/local.vdf";
  const auto client_list = fixture.root / "data/playden/steam-client/client/config/loginusers.vdf";
  const auto save_client_sign_in = [&] {
    Write(client_token, "\"MachineUserConfigStore\"\n", 0600);
    Write(client_list, "\"users\"\n", 0666);
  };
  const OnlineLaunch join_and_invite{109775241000000001ull, {76561198000000002ull, 76561198000000003ull}};
  // A game that is no longer Online: its Play removes the token the client saved while it was.
  save_client_sign_in();
  saved_settings = {{"steam_features", "game"}};
  host.Play(4242, {}, join_and_invite);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  CHECK(host.Handoff() && launches.size() == 1 && launches[0].first == "FAKE78001");
  CHECK(Read(game / "Bin/steam_api64.dll") == own_api);
  CHECK(!fs::exists(handoff) && !fs::exists(launch_file) && !fs::exists(client_token));
  const auto session = launches[0].second[0].substr(std::strlen("session="));
  const auto sessions = fixture.root / "data/playden/games/steam-4242/logs/sessions";
  fs::create_directories(sessions);
  CHECK(chmod((fixture.root / "data/playden/games/steam-4242/logs").c_str(), 0700) == 0);
  CHECK(chmod(sessions.c_str(), 0700) == 0);
  const auto record = [&](const std::string& phase) {
    return R"({"schema_version":1,"session_id":")" + session +
           R"(","install_id":"steam-4242","title_id":"FAKE78001","origin":"playden","settings_revision":0,)"
           R"("runtime_bundle_id":"wine-wow64","phase":")" + phase + "\"}\n";
  };
  Write(sessions / (session + ".json"), record("running"), 0600);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.launch && s.launch->state == LaunchState::kRunning; }, 30);
  Write(sessions / (session + ".json"), record("exited"), 0600);
  const auto ended = WaitFor(host, [](const RuntimeSnapshot& s) {
    return s.launch && s.launch->state != LaunchState::kRunning && s.launch->state != LaunchState::kLaunching;
  }, 30);
  CHECK(ended.launch->state == LaunchState::kExited);
  // Online, kept for the Home screen: Play leaves the session in the bottle with keep=1, and the game's end keeps it.
  // Game invites is Ask by default, which a runtime kit without title-notify runs as Off. The Play's request to the
  // host goes beside it, owner-only, for this start only.
  saved_settings = {{"steam_features", "online"}, {"steam_sign_in", "kept"}};
  save_client_sign_in();
  host.Play(4242, {}, join_and_invite);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  CHECK(host.Handoff() && launches.size() == 2 && fs::exists(client_token));
  const auto kept_text = Read(handoff);
  CHECK(kept_text.find("app_id=4242\n") != std::string::npos && kept_text.find("\nkeep=1\n") != std::string::npos);
  // The Play took Valve's current client from its manifest: installed without its crash reporter, recorded in Playden's
  // own state (version and DLL hash), and the handoff names the DLL so the host checks it. Before the install the kept
  // handoff waited: the host has nothing to check against yet.
  {
    const auto client_folder = fixture.root / "data/playden/steam-client/client";
    CHECK(manifest_reads >= 1 && logged("steam client app=4242 installed version=1792618285"));
    CHECK(logged("online session app=4242 none: Valve's client is not installed yet"));
    CHECK(Read(client_folder / "steamclient64.dll") == client_dll && !fs::exists(client_folder / "crashhandler64.dll"));
    CHECK(Read(config.state_root / "steam-client") == "1792618285 " + client_sha + " - -\n");
    struct stat status {};
    CHECK(::stat((config.state_root / "steam-client").c_str(), &status) == 0 && (status.st_mode & 0777) == 0666);
    CHECK(kept_text.find("\nclient_sha256=" + client_sha + "\n") != std::string::npos);
    CHECK(host.Snapshot().steam_client_version == "1792618285");
    // Where the client keeps an Online game's Steam storage, for Cloud saves (#1435).
    CHECK(host.Snapshot().steam_client_folder == client_folder.string());
    // Logging isn't Verbose: no notify file for the title.
    CHECK(!fs::exists(handoff.parent_path() / "steam-host.ready.notify"));
  }
  CHECK(kept_text.find("\ninvites=off\n") != std::string::npos && kept_text.find("\npersona=online\n") != std::string::npos);
  {
    // Dated, so the bridge can tell it from one a failed start left behind.
    const auto launch_text = Read(launch_file);
    const auto body = launch_text.find('\n');
    CHECK(launch_text.rfind("written=", 0) == 0 && body != std::string::npos);
    const auto written = std::strtoll(launch_text.c_str() + std::strlen("written="), nullptr, 10);
    CHECK(written > 0 && std::llabs(written - static_cast<long long>(std::time(nullptr))) <= 60);
    CHECK(launch_text.substr(body + 1) ==
          "connect_lobby=109775241000000001\ninvite=76561198000000002\ninvite=76561198000000003\n");
    struct stat status {};
    CHECK(::stat(launch_file.c_str(), &status) == 0 && (status.st_mode & 0777) == 0600);
  }
  // The title runs and exits (its session record, as the title shell writes it). It shows as active while it runs:
  // seen stopped too often, a running session counts as ended.
  const auto run_session = [&](const std::string& id) {
    const auto phase = [&](const std::string& name) {
      return R"({"schema_version":1,"session_id":")" + id +
             R"(","install_id":"steam-4242","title_id":"FAKE78001","origin":"playden","settings_revision":0,)"
             R"("runtime_bundle_id":"wine-wow64","phase":")" + name + "\"}\n";
    };
    fixture.activity->store(static_cast<int>(NativeActivity::kActive));
    Write(sessions / (id + ".json"), phase("running"), 0600);
    WaitFor(host, [](const RuntimeSnapshot& s) { return s.launch && s.launch->state == LaunchState::kRunning; }, 30);
    fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
    Write(sessions / (id + ".json"), phase("exited"), 0600);
    WaitFor(host, [](const RuntimeSnapshot& s) {
      return s.launch && s.launch->state != LaunchState::kRunning && s.launch->state != LaunchState::kLaunching;
    }, 30);
  };
  run_session(launches[1].second[0].substr(std::strlen("session=")));
  // The game ended without taking the request: it goes, the kept session stays.
  for (int i = 0; i < 300 && fs::exists(launch_file); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  CHECK(fs::exists(handoff) && !fs::exists(launch_file) && fs::exists(client_token));
  // A Play that does not start leaves no request behind, even beside a kept session; one that asks nothing writes none
  // and takes an earlier one away.
  {
    fixture.registered = false;  // the title is not installed: Play is refused after the handoff
    const auto handled = host.Snapshot().plays_handled;
    host.Play(4242, {}, join_and_invite);
    const auto refused = WaitFor(host, [handled](const RuntimeSnapshot& s) { return s.plays_handled > handled; }, 30);
    fixture.registered = true;
    CHECK(refused.play_refusals.count(4242) && !refused.handoff_ready && launches.size() == 2);
    CHECK(fs::exists(handoff) && !fs::exists(launch_file));
    CHECK(WriteOnlineLaunch(handoff.parent_path().parent_path().parent_path(), join_and_invite));
    host.Play(4242);
    WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
    CHECK(host.Handoff() && launches.size() == 3 && !fs::exists(launch_file));
    // The title ends (it may already be taken as ended without a record: the console's lists were just read again).
    const auto id = launches[2].second[0].substr(std::strlen("session="));
    Write(sessions / (id + ".json"),
          R"({"schema_version":1,"session_id":")" + id +
              R"(","install_id":"steam-4242","title_id":"FAKE78001","origin":"playden","settings_revision":0,)"
              R"("runtime_bundle_id":"wine-wow64","phase":"exited"})" "\n",
          0600);
    WaitFor(host, [](const RuntimeSnapshot& s) {
      return s.launch && s.launch->state != LaunchState::kRunning && s.launch->state != LaunchState::kLaunching;
    }, 30);
  }
  // Game invites changed in Game settings reaches the kept session at once, for the next start from the Home screen.
  {
    CHECK(Read(handoff).find("\ninvites=off\n") != std::string::npos);
    saved_settings["game_invites"] = "join";
    const auto maintained = host.Snapshot().maintenance_handled;
    host.Maintain(4242, RuntimeMaintenance::kApplySettings);
    WaitFor(host, [maintained](const RuntimeSnapshot& s) { return s.maintenance_handled > maintained; }, 60);
    CHECK(Read(handoff).find("\ninvites=join\n") != std::string::npos && !fs::exists(launch_file));
    saved_settings.erase("game_invites");
    // Appear invisible reaches a handoff written from then on.
    CHECK(Read(handoff).find("\npersona=online\n") != std::string::npos);
    host.SetSteamInvisible(true);
    const auto again = host.Snapshot().maintenance_handled;
    host.Maintain(4242, RuntimeMaintenance::kApplySettings);
    WaitFor(host, [again](const RuntimeSnapshot& s) { return s.maintenance_handled > again; }, 60);
    CHECK(Read(handoff).find("\npersona=invisible\n") != std::string::npos);
    host.SetSteamInvisible(false);
    // Network adapters Off holds for the Steam host too (adapters=off); by default there's no such line, and the host
    // lists them for Valve's client.
    CHECK(Read(handoff).find("adapters=") == std::string::npos);
    saved_settings["network_adapters"] = "off";
    const auto adapters = host.Snapshot().maintenance_handled;
    host.Maintain(4242, RuntimeMaintenance::kApplySettings);
    WaitFor(host, [adapters](const RuntimeSnapshot& s) { return s.maintenance_handled > adapters; }, 60);
    CHECK(Read(handoff).find("\nadapters=off\n") != std::string::npos);
    saved_settings.erase("network_adapters");
  }
  // Online at each Play: the client's saved sign-in goes as the settings apply, before anything is done about Valve's
  // client (outside a Play no manifest is read, and the installed client stays).
  {
    saved_settings = {{"steam_features", "online"}};
    save_client_sign_in();
    auto maintained = host.Snapshot().maintenance_handled;
    host.Maintain(4242, RuntimeMaintenance::kApplySettings);
    WaitFor(host, [maintained](const RuntimeSnapshot& s) { return s.maintenance_handled > maintained; }, 60);
    CHECK(!fs::exists(handoff) && !fs::exists(client_token) && !fs::exists(client_list));
    // Kept again: the handoff comes back, and the client's saved sign-in stays.
    saved_settings = {{"steam_features", "online"}, {"steam_sign_in", "kept"}};
    save_client_sign_in();
    maintained = host.Snapshot().maintenance_handled;
    host.Maintain(4242, RuntimeMaintenance::kApplySettings);
    WaitFor(host, [maintained](const RuntimeSnapshot& s) { return s.maintenance_handled > maintained; }, 60);
    CHECK(fs::exists(handoff) && fs::exists(client_token) && fs::exists(client_list));
    // Logging = Verbose: the notify file is there for the title (the host adds its steps to it); otherwise it isn't.
    const auto notify = handoff.parent_path() / "steam-host.ready.notify";
    saved_settings = {{"steam_features", "online"}, {"steam_sign_in", "kept"}, {"logging", "verbose"}};
    maintained = host.Snapshot().maintenance_handled;
    host.Maintain(4242, RuntimeMaintenance::kApplySettings);
    WaitFor(host, [maintained](const RuntimeSnapshot& s) { return s.maintenance_handled > maintained; }, 60);
    struct stat status {};
    CHECK(fs::exists(notify) && Read(notify).empty() && ::stat(notify.c_str(), &status) == 0 && (status.st_mode & 0777) == 0600);
    saved_settings = {{"steam_features", "online"}, {"steam_sign_in", "kept"}};
    maintained = host.Snapshot().maintenance_handled;
    host.Maintain(4242, RuntimeMaintenance::kApplySettings);
    WaitFor(host, [maintained](const RuntimeSnapshot& s) { return s.maintenance_handled > maintained; }, 60);
    CHECK(!fs::exists(notify) && fs::exists(handoff));
  }
  // A sign-out removes it, and the client's saved sign-in with it; signing in again does not bring it back without a
  // Play.
  CHECK(fs::exists(client_token) && fs::exists(client_list));
  host.SetSteamAccount({}, 0);
  for (int i = 0; i < 300 && fs::exists(client_list); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  CHECK(!fs::exists(handoff) && !fs::exists(client_token) && !fs::exists(client_list));
  host.SetSteamAccount("player", 76561198000000001ull);
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  CHECK(!fs::exists(handoff));
  // Steam Input asked for: Play gives the map without the lost stick. Game's own: the next Play takes it away. The
  // files are written before the handoff.
  saved_settings = {{"steam_input", "on"}};
  host.Play(4242);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  CHECK(Read(game / "Bin/steam_settings/controller/drive.txt") == "steer=LJOY=joystick_move\n");
  CHECK(logged("steamworks app=4242 steam input action sets=1 source=game lost=1 kept=settings xinput=shown"));
  CHECK(host.Handoff());
  const auto second = launches.back().second[0].substr(std::strlen("session="));
  auto second_record = [&](const std::string& phase) {
    auto text = record(phase);
    return text.replace(text.find(session), session.size(), second);
  };
  Write(sessions / (second + ".json"), second_record("running"), 0600);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.launch && s.launch->state == LaunchState::kRunning; }, 30);
  Write(sessions / (second + ".json"), second_record("exited"), 0600);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.launch && s.launch->state == LaunchState::kExited; }, 30);
  // Steam was asked once about the game's layout, and the manifest the game ships won. Without one, Play takes the
  // configuration its developer published on Steam, kept beside the game (#1500).
  CHECK(steam_input_asked.size() == 1);
  const auto manifest_text = Read(game / "Input/steam_input_manifest.vdf");
  fs::remove(game / "Input/steam_input_manifest.vdf");
  saved_settings.clear();
  const auto run_to_exit = [&] {
    CHECK(host.Handoff());
    const auto id = launches.back().second[0].substr(std::strlen("session="));
    auto record_of = [&](const std::string& phase) {
      auto text = record(phase);
      return text.replace(text.find(session), session.size(), id);
    };
    Write(sessions / (id + ".json"), record_of("running"), 0600);
    WaitFor(host, [](const RuntimeSnapshot& s) { return s.launch && s.launch->state == LaunchState::kRunning; }, 30);
    Write(sessions / (id + ".json"), record_of("exited"), 0600);
    WaitFor(host, [](const RuntimeSnapshot& s) { return s.launch && s.launch->state == LaunchState::kExited; }, 30);
  };
  for (int start = 0; start < 2; ++start) {
    host.Play(4242);
    WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
    CHECK(Read(game / "Bin/steam_settings/controller/walk.txt") == "move=LJOY=joystick_move\n");
    CHECK(!fs::exists(game / "Bin/steam_settings/controller/drive.txt"));
    // The emulator tells the game it has a PlayStation pad: PS4 for a game on SteamInput001 or the older interfaces.
    CHECK(Read(game / "Bin/steam_settings/configs.app.ini").find("\n[app::controller]\ntype=PS4\nhide_xinput=1\n") != std::string::npos);
    CHECK(steam_input_asked.size() == 1 &&
          steam_input_asked[0] == std::make_pair(std::uint32_t{4242}, std::uint64_t{76561198000000001ull}));
    run_to_exit();
  }
  CHECK(logged("steamworks app=4242 steam input config from steam: file=2249297099 type=controller_xboxone bytes=1"));
  CHECK(logged("steamworks app=4242 steam input action sets=1 source=steam xinput=hidden"));
  // With a Steam Input controller the game's own SDL doesn't also see the pad, or each press would come twice (#1523).
  const auto pad_reg = fixture.root / "data/playden/games/steam-4242/library/prefixes/game/user.reg";
  const std::string hidden_pad = "\"SDL_GAMECONTROLLER_IGNORE_DEVICES\"=\"0x045e/0x028e\"";
  CHECK(Read(pad_reg).find("[Environment]") != std::string::npos && Read(pad_reg).find(hidden_pad) != std::string::npos);
  CHECK(logged("steamworks app=4242 steam input pad hidden from sdl"));
  const auto kept_config = ReadSteamInputConfigCache(game.string());
  CHECK(kept_config && kept_config->published_file_id == 2249297099ull && kept_config->text.find("walk") != std::string::npos);
  // Kept from before Playden asked for the manifest's path: asked again. Two manifests the install holds say nothing
  // about which is the game's; the path from Steam does, and it wins over the kept configuration.
  Write(game / "Input/action_manifest_a.vdf", manifest_text, 0644);
  Write(game / "Input/action_manifest_b.vdf",
        "\"Action Manifest\" { \"configurations\" { \"controller_xboxone\" { \"0\" { \"path\" \"b.vdf\" } } } }\n", 0644);
  Write(game / "Input/b.vdf", kept_config ? kept_config->text : std::string(), 0644);
  Write(game / kSteamInputConfigFile, "playden-steam-input 1 2249297099 controller_xboxone " + std::to_string(std::time(nullptr)) +
        "\n" + (kept_config ? kept_config->text : std::string()), 0644);
  steam_input_manifest = "input/ACTION_MANIFEST_A.vdf";
  saved_settings = {{"steam_input", "on"}};
  host.Play(4242);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  CHECK(steam_input_asked.size() == 2);
  CHECK(logged("steamworks app=4242 steam input config from steam: manifest=input/ACTION_MANIFEST_A.vdf"));
  CHECK(fs::exists(game / "Bin/steam_settings/controller/drive.txt") && !fs::exists(game / "Bin/steam_settings/controller/walk.txt"));
  // What was kept stays, for an install that doesn't have the manifest Steam names.
  const auto with_path = ReadSteamInputConfigCache(game.string());
  CHECK(with_path && with_path->manifest_path == steam_input_manifest && with_path->published_file_id == 2249297099ull &&
        with_path->text == kept_config->text);
  run_to_exit();
  saved_settings = {{"steam_input", "off"}};
  host.Play(4242);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  CHECK(!fs::exists(game / "Bin/steam_settings/controller"));
  CHECK(logged("steamworks app=4242 steam input off: settings"));
  CHECK(Read(pad_reg).find("SDL_GAMECONTROLLER_IGNORE_DEVICES") == std::string::npos);
  CHECK(logged("steamworks app=4242 steam input pad shown to sdl"));
  // Back to Online, kept for the Home screen, for the restarts below.
  saved_settings = {{"steam_features", "online"}, {"steam_sign_in", "kept"}};
  host.Shutdown();
  // A kept file stays across a restart; once its game goes back to At each Play, Playden's next start removes it.
  OnlineSession left;
  left.app_id = 4242;
  left.steam_id = 76561198000000001ull;
  left.account_name = "player";
  left.refresh_token = "eyJ.token";
  left.login_id = 5;
  left.keep = true;
  CHECK(WriteOnlineSession(handoff.parent_path().parent_path().parent_path(), left) && fs::exists(handoff));
  CHECK(WriteOnlineLaunch(handoff.parent_path().parent_path().parent_path(), join_and_invite));
  save_client_sign_in();
  {
    RuntimeHost kept(config);  // still kept: a restart leaves it, but not a Play's request to the bridge
    CHECK(kept.Start());
    WaitFor(kept, Started);
    CHECK(fs::exists(handoff) && !fs::exists(launch_file) && fs::exists(client_token) && fs::exists(client_list));
    kept.Shutdown();
  }
  // Signed out (no stored session) by the next start: the kept file goes even while the game is still set to keep it.
  {
    auto signed_out = config;
    signed_out.online_session = []() -> std::optional<OnlineSession> { return std::nullopt; };
    RuntimeHost stale(signed_out);
    CHECK(stale.Start());
    WaitFor(stale, Started);
    CHECK(!fs::exists(handoff) && !fs::exists(client_token) && !fs::exists(client_list));
    stale.Shutdown();
  }
  // Without online-steam in features.txt a game set to keep it is not Online, so the next start removes the file and a
  // Play's request to the bridge (a Play then hands over nothing, as for a game not set to Online above).
  CHECK(WriteOnlineSession(handoff.parent_path().parent_path().parent_path(), left) && fs::exists(handoff));
  CHECK(WriteOnlineLaunch(handoff.parent_path().parent_path().parent_path(), join_and_invite));
  save_client_sign_in();
  saved_settings = {{"steam_features", "online"}, {"steam_sign_in", "kept"}, {"game_invites", "off"}};
  SetOnlineSteamEnabled(false);
  {
    RuntimeHost flag_off(config);
    CHECK(flag_off.Start());
    WaitFor(flag_off, Started);
    CHECK(!fs::exists(handoff) && !fs::exists(launch_file) && !fs::exists(client_token) && !fs::exists(client_list));
    flag_off.Shutdown();
  }
  SetOnlineSteamEnabled(true);
  // A runtime kit whose title shows notifications (title-notify) runs Game invites as chosen: a kept session the
  // account's next sign-in rewrites says so for the Home screen too.
  {
    auto notify_kit = kit;
    notify_kit.capabilities.push_back(kKitTitleNotify);
    std::sort(notify_kit.capabilities.begin(), notify_kit.capabilities.end());
    auto notify_config = config;
    notify_config.admit_kit = [&notify_kit](std::string*) { return std::optional<RuntimeKit>(notify_kit); };
    for (const auto& [chosen, written] : std::vector<std::pair<std::string, std::string>>{
             {"show", "show"}, {"", "ask"}, {"off", "off"}}) {
      saved_settings = {{"steam_features", "online"}, {"steam_sign_in", "kept"}};
      if (!chosen.empty()) saved_settings["game_invites"] = chosen;
      CHECK(WriteOnlineSession(handoff.parent_path().parent_path().parent_path(), left));
      CHECK(Read(handoff).find("invites=") == std::string::npos);
      RuntimeHost notify(notify_config);
      CHECK(notify.Start());
      WaitFor(notify, Started);
      notify.SetSteamAccount("player", 76561198000000001ull);
      for (int i = 0; i < 500 && Read(handoff).find("invites=") == std::string::npos; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      CHECK(Read(handoff).find("\ninvites=" + written + "\n") != std::string::npos);
      CHECK(!fs::exists(launch_file));  // a sign-in asks the bridge nothing
      notify.Shutdown();
    }
    // Without the capability, Only show is Off.
    saved_settings = {{"steam_features", "online"}, {"steam_sign_in", "kept"}, {"game_invites", "show"}};
    CHECK(WriteOnlineSession(handoff.parent_path().parent_path().parent_path(), left));
    RuntimeHost plain(config);
    CHECK(plain.Start());
    WaitFor(plain, Started);
    plain.SetSteamAccount("player", 76561198000000001ull);
    for (int i = 0; i < 500 && Read(handoff).find("invites=") == std::string::npos; ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(Read(handoff).find("\ninvites=off\n") != std::string::npos);
    plain.Shutdown();
  }
  // The sign-in at each start renews every kept handoff before the work behind it, such as the check that a game
  // waiting for the PS5 is on Home now (#1449): the renewal takes the client from the Steam host the title's published
  // profile starts, without reading the game's programs. A Steam CEG program added since the title was published
  // doesn't change it (it would ask for the 32-bit client, missing here, and the handoff would go); a profile that
  // starts the CEG host does, and one that can't be read is looked up from the programs.
  {
    Write(game / "Bin/Launcher.exe", std::string("MZ\x55\x8b\xec", 5) + "STEAM_DRM_IPC", 0644);
    saved_settings = {{"steam_features", "online"}, {"steam_sign_in", "kept"}};
    fs::path profile;
    for (const auto& entry : fs::directory_iterator(fixture.root / "data/playden/games/steam-4242/library/profiles"))
      if (entry.path().extension() == ".profile") profile = entry.path();
    // As a runtime kit whose title runs the Steam host publishes it (this one's runs no helper).
    const auto original = Read(profile);
    const auto published = original + "\n[helper]\nprogram = Z:\\data\\playden\\steam-client\\client\\steam.exe\n"
                                      "ready = C:\\playden\\steam-host.ready\nwait = 30\n";
    Write(profile, published, 0600);
    const auto lines_clear = [&] {
      std::lock_guard<std::mutex> lock(log_mutex);
      lines.clear();
    };
    const auto renew = [&](const char* expect_log) {
      CHECK(WriteOnlineSession(handoff.parent_path().parent_path().parent_path(), left));
      RuntimeHost renewed(config);
      CHECK(renewed.Start());
      WaitFor(renewed, Started);
      renewed.SetSteamAccount("player", 76561198000000001ull);
      for (int i = 0; i < 500 && !logged(expect_log); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
      CHECK(logged(expect_log));
      renewed.Shutdown();
    };
    renew("online session app=4242 kept for the Home screen invites=off persona=online notice=1 client=published ms=");
    CHECK(Read(handoff).find("\nclient_sha256=" + client_sha + "\n") != std::string::npos);
    // The title starts the CEG host: so does the renewal, whatever the programs say.
    fs::remove(game / "Bin/Launcher.exe");
    auto ceg = published;
    const std::string host = "\\steam.exe\n", ceg_host = "\\steam-ceg.exe\n";
    ceg.replace(ceg.find(host), host.size(), ceg_host);
    Write(profile, ceg, 0600);
    lines_clear();
    renew("online session app=4242 none: Valve's 32-bit CEG client files are missing");
    CHECK(!fs::exists(handoff));
    // No profile to read: the programs say.
    Write(game / "Bin/Launcher.exe", std::string("MZ\x55\x8b\xec", 5) + "STEAM_DRM_IPC", 0644);
    fs::rename(profile, profile.string() + ".aside");
    lines_clear();
    renew("online session app=4242 none: Valve's 32-bit CEG client files are missing");
    CHECK(!fs::exists(handoff));
    fs::rename(profile.string() + ".aside", profile);
    Write(profile, original, 0600);
    fs::remove(game / "Bin/Launcher.exe");
  }
  CHECK(WriteOnlineSession(handoff.parent_path().parent_path().parent_path(), left) && fs::exists(handoff));
  saved_settings = {{"steam_features", "online"}};
  {
    RuntimeHost cleaned(config);
    CHECK(cleaned.Start());
    WaitFor(cleaned, Started);
    CHECK(!fs::exists(handoff));
    cleaned.Shutdown();
  }
  saved_settings = {{"steam_features", "game"}};

  // After a restart the saved recipe is found without Steam, and the title log carries the
  // session report followed by the engine's own log from the bottle.
  const auto data = fixture.root / "data/playden/games/steam-4242";
  Write(data / "library/logs/session-0.log", "PW_REPORT/1 stopped\n", 0600);
  Write(data / "library/prefixes/game/drive_c/users/prospero/AppData/LocalLow/Studio/Game/Player.log",
        "NullReferenceException at Boot\n", 0600);
  RuntimeHost restarted(config);
  CHECK(restarted.Start());
  const auto reloaded = WaitFor(restarted, [](const RuntimeSnapshot& s) { return Started(s) && !s.generated_recipes.empty(); });
  CHECK(reloaded.generated_recipes[0].id == "steam-4242-auto");
  const auto title_log = title_log_of("FAKE78001");
  // Its first line names the game, without the store the title adds: the log keeps it once the title is gone.
  CHECK(title_log.rfind("PLAYDEN_TITLE_LOG/1 install=steam-4242 name=Example Game\n== session-0.log\n", 0) == 0);
  CHECK(title_log.find("== session-0.log\nPW_REPORT/1 stopped") != std::string::npos);
  CHECK(title_log.find("AppData/LocalLow/Studio/Game/Player.log\nNullReferenceException at Boot") != std::string::npos);
  // No Steam host ran: neither of its logs is there.
  CHECK(title_log.find("== steam-host.log") == std::string::npos && title_log.find("== helper-wine.log") == std::string::npos);
  restarted.Prepare({4242, "/data/homebrew/FAKE77031/games/4242", "internal", "Example Game"});
  const auto prepared = WaitFor(restarted, [](const RuntimeSnapshot& s) { return s.refusals.count(4242) != 0; });
  CHECK(prepared.refusals.at(4242) == "This game is already prepared.");
  restarted.Shutdown();
  // The start doesn't wait for the copies: with the copy held, the runtime is ready all the same (the first frame waits
  // for ready). Released, the copy is made.
  {
    std::mutex gate_mutex;
    std::condition_variable gate_changed;
    bool gate_open = false, copying = false;
    auto held = config;
    held.title_log = [&](const std::string&, const std::string&) {
      std::unique_lock<std::mutex> lock(gate_mutex);
      copying = true;
      gate_changed.notify_all();
      gate_changed.wait(lock, [&] { return gate_open; });
    };
    RuntimeHost waiting(held);
    CHECK(waiting.Start());
    CHECK(WaitFor(waiting, Started).status == RuntimeHostStatus::kReady);
    {
      std::unique_lock<std::mutex> lock(gate_mutex);
      CHECK(gate_changed.wait_for(lock, std::chrono::seconds(30), [&] { return copying; }));
      gate_open = true;
    }
    gate_changed.notify_all();
    waiting.Shutdown();
  }

  // Unity 5 writes output_log.txt beside the program instead; the newer log is the one shown.
  Write(game / "Bin/Game_Data/output_log.txt", "Initialize engine version: 5.3.6p5\n", 0600);
  std::filesystem::last_write_time(game / "Bin/Game_Data/output_log.txt",
                                   std::filesystem::file_time_type::clock::now() + std::chrono::seconds(10));
  {
    std::lock_guard<std::mutex> lock(title_logs_mutex);
    title_logs.clear();
  }
  RuntimeHost legacy(config);
  CHECK(legacy.Start());
  WaitFor(legacy, [](const RuntimeSnapshot& s) { return Started(s) && !s.generated_recipes.empty(); });
  CHECK(title_log_of("FAKE78001").find("== Game_Data/output_log.txt\nInitialize engine version: 5.3.6p5") !=
        std::string::npos);
  legacy.Prepare({4242, "/data/homebrew/FAKE77031/games/4242", "internal", "Example Game"});
  const auto again = WaitFor(legacy, [](const RuntimeSnapshot& s) { return s.refusals.count(4242) != 0; });
  CHECK(again.refusals.at(4242) == "This game is already prepared.");
  legacy.Shutdown();

  // Back on emulation: each start below is a fresh Playden (Play, then its title stays unstarted).
  saved_settings.clear();
  const std::string facts_215 = "depots=4243\ndlc=4250,4260\nnodlc=4270\napps=215\napps_account=76561198000000001\n"
                                "save=AppData/LocalLow/Studio/Example Game/Saves\n";
  const auto play_as = [&](std::uint64_t steam_id) {
    RuntimeHost started(config);
    started.SetSteamAccount("player", steam_id);
    CHECK(started.Start());
    WaitFor(started, [](const RuntimeSnapshot& s) { return Started(s) && !s.generated_recipes.empty(); });
    started.Play(4242);
    WaitFor(started, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
    started.Shutdown();
  };
  // No license read yet (or offline): the account keeps the SDK app the facts recorded for it. A save folder gone since
  // (deleted over FTP) is made again at Play.
  const auto save_folder = data / "library/prefixes/game/drive_c/users/prospero/AppData/LocalLow/Studio/Example Game/Saves";
  CHECK(fs::remove(save_folder));
  sdk_owned = std::nullopt;
  play_as(76561198000000001ull);
  CHECK(fs::is_directory(save_folder));
  CHECK(Read(game / "Bin/steam_api64.dll") == emulator);
  CHECK(Read(game / "Bin/steam_settings/owned_app_ids.txt") == "215\n");
  CHECK(Read(game / ".playden-steam") == facts_215);
  // Another account, before its license read, gets none, and the first account's list stays saved.
  play_as(76561198000000002ull);
  CHECK(!fs::exists(game / "Bin/steam_settings/owned_app_ids.txt"));
  CHECK(Read(game / ".playden-steam") == facts_215);
  // A license read that no longer grants it takes it away, from the game and the facts.
  sdk_owned = std::vector<std::uint32_t>{};
  play_as(76561198000000001ull);
  CHECK(!fs::exists(game / "Bin/steam_settings/owned_app_ids.txt"));
  CHECK(Read(game / ".playden-steam") == "depots=4243\ndlc=4250,4260\nnodlc=4270\nsave=AppData/LocalLow/Studio/Example Game/Saves\n");
  // A game that ran the Steam host (Steam features = Online): its log and the Wine log of its process follow.
  Write(data / "library/prefixes/game/drive_c/playden/steam-host.log", "client: pinned\nlogon: ok\n", 0600);
  Write(data / "library/helper-wine.log", "0024:err:module:import_dll Library x not found\n", 0600);
  {
    std::lock_guard<std::mutex> lock(title_logs_mutex);
    title_logs.clear();
  }
  RuntimeHost hosted(config);
  CHECK(hosted.Start());
  WaitFor(hosted, [](const RuntimeSnapshot& s) { return Started(s) && !s.generated_recipes.empty(); });
  CHECK(title_log_of("FAKE78001").find("== steam-host.log\nclient: pinned\nlogon: ok") != std::string::npos);
  CHECK(title_log_of("FAKE78001").find("== helper-wine.log\n0024:err:module:import_dll") != std::string::npos);
  hosted.Shutdown();
  // A long Wine log keeps its start, where the host's libraries load, and its end.
  Write(data / "library/helper-wine.log",
        "0024:trace:loaddll:build_module Loaded vulkan-1.dll\n" + std::string(200 * 1024, '.') + "\nlast line\n", 0600);
  {
    std::lock_guard<std::mutex> lock(title_logs_mutex);
    title_logs.clear();
  }
  RuntimeHost long_log(config);
  CHECK(long_log.Start());
  WaitFor(long_log, [](const RuntimeSnapshot& s) { return Started(s) && !s.generated_recipes.empty(); });
  CHECK(title_log_of("FAKE78001").find("== helper-wine.log\n0024:trace:loaddll:build_module Loaded vulkan-1.dll") !=
        std::string::npos);
  CHECK(title_log_of("FAKE78001").find("bytes left out") != std::string::npos);
  CHECK(title_log_of("FAKE78001").find("\nlast line\n") != std::string::npos);
  long_log.Shutdown();
  // A session log whose last 128 KiB start just after a launch code's key: the cut line goes, so the code never appears
  // without the key the copied log's redaction looks for.
  {
    const std::string code = "0123456789abcdef0123456789abcdef";
    std::string after = code + "\n";
    while (after.size() + 100 <= 128 * 1024) after += std::string(99, 'y') + "\n";
    after += std::string(128 * 1024 - after.size() - 1, 'z') + "\n";
    std::string before = "PW_REPORT/1 stopped\n";
    for (int i = 0; i < 2000; ++i) before += std::string(99, 'x') + "\n";
    Write(data / "library/logs/session-0.log", before + "exec epic-launch.exe -AUTH_PASSWORD=" + after, 0600);
    {
      std::lock_guard<std::mutex> lock(title_logs_mutex);
      title_logs.clear();
    }
    RuntimeHost cut_log(config);
    CHECK(cut_log.Start());
    WaitFor(cut_log, [](const RuntimeSnapshot& s) { return Started(s) && !s.generated_recipes.empty(); });
    const auto cut = title_log_of("FAKE78001");
    CHECK(cut.find(code) == std::string::npos);
    CHECK(cut.find("== session-0.log\nPW_REPORT/1 stopped\n") != std::string::npos);
    CHECK(cut.find("bytes left out ...\nyyy") != std::string::npos);
    cut_log.Shutdown();
    Write(data / "library/logs/session-0.log", "PW_REPORT/1 stopped\n", 0600);
  }

  // The game closed, the player started it again and opened Playden a few seconds later: the run that closed is the
  // one before the newest, and its end is shown as well as its start. An SCS game's own log and its crash file from
  // that run follow; a crash file from an older run does not.
  const auto now = std::filesystem::file_time_type::clock::now();
  Write(data / "library/logs/session-6.log", "PW_REPORT/1 older run\n", 0600);
  std::filesystem::last_write_time(data / "library/logs/session-6.log", now - std::chrono::seconds(600));
  Write(data / "library/logs/session-7.log",
        "PW_REPORT/1 closed run\n" + std::string(200 * 1024, '.') + "\nREC fault at the end\n", 0600);
  std::filesystem::last_write_time(data / "library/logs/session-7.log", now - std::chrono::seconds(60));
  Write(data / "library/logs/session-0.log", "PW_REPORT/1 short run\n", 0600);
  std::filesystem::last_write_time(data / "library/logs/session-0.log", now);
  const auto scs = data / "library/prefixes/game/drive_c/users/prospero/Documents/Euro Truck Simulator 2";
  Write(scs / "game.log.txt", "00:00:01.000 : [sys] Loading base.scs\n", 0600);
  std::filesystem::last_write_time(scs / "game.log.txt", now + std::chrono::seconds(20));
  Write(scs / "game.crash.txt", "Crash: Access violation at eurotrucks2.exe\n", 0600);
  std::filesystem::last_write_time(scs / "game.crash.txt", now - std::chrono::seconds(61));
  {
    std::lock_guard<std::mutex> lock(title_logs_mutex);
    title_logs.clear();
  }
  RuntimeHost reopened(config);
  CHECK(reopened.Start());
  WaitFor(reopened, [](const RuntimeSnapshot& s) { return Started(s) && !s.generated_recipes.empty(); });
  const auto reopened_log = title_log_of("FAKE78001");
  CHECK(reopened_log.find("== session-0.log\nPW_REPORT/1 short run") != std::string::npos);
  CHECK(reopened_log.find("== session-7.log (start and end)\nPW_REPORT/1 closed run") != std::string::npos);
  CHECK(reopened_log.find("\nREC fault at the end\n") != std::string::npos);
  CHECK(reopened_log.find("Documents/Euro Truck Simulator 2/game.log.txt\n00:00:01.000 : [sys] Loading base.scs") !=
        std::string::npos);
  CHECK(reopened_log.find("Documents/Euro Truck Simulator 2/game.crash.txt\nCrash: Access violation") != std::string::npos);
  reopened.Shutdown();
  // The newest run was long and left its older chunk, session-0.previous.log: that chunk is not a run, so the run
  // that closed is still session-7, and the crash file from it still shows.
  Write(data / "library/logs/session-0.previous.log", "PW_REPORT/1 short run, older chunk\n", 0600);
  std::filesystem::last_write_time(data / "library/logs/session-0.previous.log", now - std::chrono::seconds(30));
  {
    std::lock_guard<std::mutex> lock(title_logs_mutex);
    title_logs.clear();
  }
  RuntimeHost rotated(config);
  CHECK(rotated.Start());
  WaitFor(rotated, [](const RuntimeSnapshot& s) { return Started(s) && !s.generated_recipes.empty(); });
  CHECK(title_log_of("FAKE78001").find("== session-7.log (start and end)") != std::string::npos);
  CHECK(title_log_of("FAKE78001").find("game.crash.txt\nCrash: Access violation") != std::string::npos);
  rotated.Shutdown();
  CHECK(std::filesystem::remove(data / "library/logs/session-0.previous.log"));
  std::filesystem::last_write_time(scs / "game.crash.txt", now - std::chrono::seconds(900));
  {
    std::lock_guard<std::mutex> lock(title_logs_mutex);
    title_logs.clear();
  }
  RuntimeHost stale_crash(config);
  CHECK(stale_crash.Start());
  WaitFor(stale_crash, [](const RuntimeSnapshot& s) { return Started(s) && !s.generated_recipes.empty(); });
  CHECK(title_log_of("FAKE78001").find("game.crash.txt") == std::string::npos);
  stale_crash.Shutdown();
}

// A Steam game set to Steam library folder = Steam's folder, on a runtime kit that shows it in steamapps\\common
// (steam-library-path): its profile names its folder there, Steam's installdir when the preparation had it (kept on the
// record for later publications), the app ID otherwise, and with Steam features = Online the bottle's Steam library
// lists it (SteamLibraryStep). The profile keeps the game's real paths. A kit without the capability writes no [steam];
// nor does a game on Playden's folder: one installed before this Playden (no saved value) or the player's choice.
void SteamGameShownInSteamLibrary() {
  using Overrides = std::map<std::string, std::string>;
  const Overrides installed_here = {{"default.steam_library_path", "steam"}};
  struct Case { bool capability; const char* folder; Overrides overrides; const char* expected; };
  for (const Case& test : {Case{true, "The Named Game", installed_here, "\n[steam]\ninstall_dir = The Named Game\n"},
                           Case{true, "", installed_here, "\n[steam]\ninstall_dir = 4250\n"},
                           Case{false, "The Named Game", installed_here, nullptr},
                           Case{true, "The Named Game", {}, nullptr},
                           Case{true, "The Named Game", {{"default.steam_library_path", "steam"}, {"steam_library_path", "playden"}}, nullptr},
                           Case{true, "The Named Game", {{"steam_library_path", "steam"}}, "\n[steam]\ninstall_dir = The Named Game\n"}}) {
    Fixture fixture;
    auto config = fixture.Config();
    config.host_namespace_prefix = fixture.root;
    config.package_paths.console_data_root = "/data";
    config.package_paths.host_data_root = fixture.root / "data";
    config.package_operations.hash_file = HashArtifactFile;
    config.package_operations.hash_bytes = HashArtifactBytes;
    config.package_operations.free_space_unverifiable = true;
    config.package_operations.validate_bottle = [](const fs::path& bottle) {
      return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
    };
    // Steam features = Online runs Valve's client beside the game (helper-process), which the preparation downloads.
    auto kit = SyntheticKit(fixture.root / "kit");
    kit.capabilities.push_back(kKitHelperProcess);
    if (test.capability) kit.capabilities.push_back(kKitSteamLibraryPath);
    std::sort(kit.capabilities.begin(), kit.capabilities.end());
    const auto client_zip = playden::test::StoredZip({{"steamclient64.dll", "MZ valve steamclient64"}});
    const std::string client_manifest = "\"win64\"\n{\n\t\"version\"\t\"1792618285\"\n\t\"bins_win64\"\n\t{\n\t\t\"file\"\t\"bins_win64.zip.t\"\n"
                                        "\t\t\"size\"\t\"" + std::to_string(client_zip.size()) + "\"\n\t\t\"sha2\"\t\"" +
                                        *HashArtifactBytes(client_zip) + "\"\n\t}\n}\n";
    config.fetch_text = [&](const std::string&, std::size_t, const std::atomic<bool>&, std::string*) -> std::optional<std::string> {
      return client_manifest;
    };
    config.fetch_range = [&](const std::string&, std::uint64_t offset, std::uint64_t length, const std::atomic<bool>&,
                             std::string*) -> std::optional<std::string> { return client_zip.substr(offset, length); };
    config.online_session = []() -> std::optional<OnlineSession> {
      OnlineSession session;
      session.steam_id = 76561198000000001ull;
      session.account_name = "player";
      session.refresh_token = "eyJ.token";
      session.login_id = 5;
      return session;
    };
    std::mutex log_mutex;
    std::vector<std::string> lines;
    config.log = [&](const std::string& line) { std::lock_guard<std::mutex> lock(log_mutex); lines.push_back(line); };
    config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
    unsigned uuids = 0;
    config.uuid = [&uuids]() -> std::optional<std::string> {
      ++uuids; return std::string("00000000-0000-4000-8000-0000000000") + (uuids < 10 ? "0" : "") + std::to_string(uuids);
    };
    config.unix_time = [] { return std::int64_t{1760000000}; };
    config.session_data_root = fixture.root / "data";
    config.launch_title = [](const std::string&, const std::vector<std::string>&) { return TitleResult{true, 0, "launch"}; };
    std::string pe(0x80 + 26, '\0');
    pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
    pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
    const auto game = fixture.root / "data/homebrew/FAKE77031/games/4250";
    Write(game / "Bin/Game.exe", pe, 0644);
    CHECK(chmod(game.c_str(), 0755) == 0);
    GameSettingsRecord saved;
    saved.overrides = test.overrides;
    saved.overrides["steam_features"] = "online";
    config.settings_record = [saved](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
    RuntimePrepareRequest request{4250, "/data/homebrew/FAKE77031/games/4250", "internal", "Named Game"};
    request.launches = {{"", "", "Bin/Game.exe", "", ""}};
    request.steam_install_dir = test.folder;
    RuntimeHost host(config);
    host.SetSteamAccount("player", 76561198000000001ull);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(request);
    const auto ready = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(4250) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (ready.refusals.count(4250)) std::fprintf(stderr, "Prepare refused: %s\n", ready.refusals.at(4250).c_str());
    CHECK(ready.installs.size() == 1 && ready.installs[0].state == PreparationState::kReady);
    const auto profile =
        Read(fixture.root / "data/playden/games/steam-4250/library/profiles/playden-steam-4250.profile");
    CHECK(profile.find("executable = Z:\\data\\homebrew\\FAKE77031\\games\\4250\\Bin\\Game.exe\n") != std::string::npos);
    CHECK(test.expected ? profile.find(test.expected) != std::string::npos : profile.find("[steam]") == std::string::npos);
    host.Shutdown();
    {
      std::lock_guard<std::mutex> lock(log_mutex);
      CHECK(std::any_of(lines.begin(), lines.end(), [](const std::string& line) {
        return line.rfind("steam client app=4250 installed", 0) == 0;
      }));
      CHECK(std::any_of(lines.begin(), lines.end(), [](const std::string& line) {
        return line.rfind("steam library app=4250", 0) == 0;
      }) == (test.expected != nullptr));
    }
    // The name stays on the record for later publications, also from a kit without the capability.
    const auto installs = Read(config.state_root / "installs.json");
    CHECK((installs.find("\"steam_install_dir\":\"The Named Game\"") != std::string::npos) == (test.folder[0] != 0));
  }
}

// Workshop items (#856) with Steam features = Online: Valve's client keeps them only once its appworkshop file lists them
// as installed, so Play adds every item Playden holds there, turned off or not (Steam installs every subscription), while
// the game is in the bottle's Steam library. Playden's own folder for the game, or Offline emulation, leaves the file
// alone.
void OnlineWorkshopItemsReachSteamsFile() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities.push_back(kKitHelperProcess);
  kit.capabilities.push_back(kKitSteamLibraryPath);
  std::sort(kit.capabilities.begin(), kit.capabilities.end());
  const auto client_zip = playden::test::StoredZip({{"steamclient64.dll", "MZ valve steamclient64"}});
  const std::string client_manifest = "\"win64\"\n{\n\t\"version\"\t\"1792618285\"\n\t\"bins_win64\"\n\t{\n\t\t\"file\"\t\"bins_win64.zip.t\"\n"
                                      "\t\t\"size\"\t\"" + std::to_string(client_zip.size()) + "\"\n\t\t\"sha2\"\t\"" +
                                      *HashArtifactBytes(client_zip) + "\"\n\t}\n}\n";
  config.fetch_text = [&](const std::string&, std::size_t, const std::atomic<bool>&, std::string*) -> std::optional<std::string> {
    return client_manifest;
  };
  config.fetch_range = [&](const std::string&, std::uint64_t offset, std::uint64_t length, const std::atomic<bool>&,
                           std::string*) -> std::optional<std::string> { return client_zip.substr(offset, length); };
  config.online_session = []() -> std::optional<OnlineSession> {
    OnlineSession session;
    session.steam_id = 76561198000000001ull;
    session.account_name = "player";
    session.refresh_token = "eyJ.token";
    session.login_id = 5;
    return session;
  };
  std::mutex log_mutex;
  std::vector<std::string> lines;
  config.log = [&](const std::string& line) { std::lock_guard<std::mutex> lock(log_mutex); lines.push_back(line); };
  const auto workshop_lines = [&] {
    std::lock_guard<std::mutex> lock(log_mutex);
    std::vector<std::string> found;
    for (const auto& line : lines)
      if (line.rfind("steamworks app=4250 workshop", 0) == 0) found.push_back(line);
    return found;
  };
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-0000000000") + (uuids < 10 ? "0" : "") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.session_data_root = fixture.root / "data";
  config.steamworks_dir = (fs::path(g_runtime_dir) / "steamworks").string();
  config.launch_title = [](const std::string&, const std::vector<std::string>&) { return TitleResult{true, 0, "launch"}; };
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/4250";
  Write(game / "Bin/Game.exe", pe, 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  std::mutex settings_mutex;
  GameSettingsRecord saved;
  saved.overrides = {{"default.steam_library_path", "steam"}, {"steam_features", "online"}};
  config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> {
    std::lock_guard<std::mutex> lock(settings_mutex);
    return saved;
  };
  const auto set = [&](const char* key, const char* value) {
    std::lock_guard<std::mutex> lock(settings_mutex);
    saved.overrides[key] = value;
  };
  RuntimePrepareRequest request{4250, "/data/homebrew/FAKE77031/games/4250", "internal", "Named Game"};
  request.launches = {{"", "", "Bin/Game.exe", "", ""}};
  request.steam_install_dir = "The Named Game";
  RuntimeHost host(config);
  host.SetSteamAccount("player", 76561198000000001ull);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(request);
  const auto ready = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(4250) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (ready.refusals.count(4250)) std::fprintf(stderr, "Prepare refused: %s\n", ready.refusals.at(4250).c_str());
  CHECK(ready.installs.size() == 1 && ready.installs[0].state == PreparationState::kReady);
  // No Workshop folder: nothing to say.
  CHECK(workshop_lines().empty());
  fs::path bottle;
  for (const auto& entry : fs::recursive_directory_iterator(fixture.root / "data/playden/games"))
    if (entry.path().filename() == "user.reg") bottle = entry.path().parent_path();
  CHECK(!bottle.empty());
  const auto workshop = bottle / "drive_c/Program Files (x86)/Steam/steamapps/workshop";
  const auto acf = workshop / "appworkshop_4250.acf";
  // 111 on, 222 turned off (Online installs it anyway), 333 not downloaded yet, 444 held but its folder is gone.
  Write(workshop / "content/4250/111/mod.pck", "pck", 0644);
  Write(workshop / "content/4250/222/mod.pck", "pck", 0644);
  Write(workshop / ".playden-workshop-4250",
        "item=111,5,1700000000,2048,on,A mod\nitem=222,6,1700000001,10,off,Off mod\n"
        "item=333,0,1700000002,10,on,Not downloaded\nitem=444,8,1700000003,10,on,Gone\n", 0644);
  const auto apply = [&]() {
    const auto before = host.Snapshot().maintenance_handled;
    host.Maintain(4250, RuntimeMaintenance::kApplySettings);
    const auto done = WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60);
    if (!done.maintenance.at(4250).ok) std::fprintf(stderr, "Apply: %s\n", done.maintenance.at(4250).message.c_str());
    CHECK(done.maintenance.at(4250).ok);
  };
  apply();
  auto text = Read(acf);
  CHECK(text.rfind("\"AppWorkshop\"\n{\n\t\"appid\"\t\t\"4250\"\n\t\"SizeOnDisk\"\t\t\"2058\"\n", 0) == 0);
  CHECK(text.find("\t\t\"111\"\n\t\t{\n\t\t\t\"size\"\t\t\"2048\"\n\t\t\t\"timeupdated\"\t\t\"1700000000\"\n"
                  "\t\t\t\"manifest\"\t\t\"5\"\n") != std::string::npos);
  CHECK(text.find("\t\t\"222\"\n") != std::string::npos);
  CHECK(text.find("\"333\"") == std::string::npos && text.find("\"444\"") == std::string::npos);
  CHECK(text.find("\"NeedsDownload\"\t\t\"0\"") != std::string::npos);
  CHECK(workshop_lines() == std::vector<std::string>{"steamworks app=4250 workshop acf=written items=2"});
  // The next start finds them listed.
  apply();
  CHECK(Read(acf) == text && workshop_lines().back() == "steamworks app=4250 workshop acf=unchanged items=2");
  // Playden's own folder for the game: the client doesn't keep its items in the bottle's library; the file stays out.
  fs::remove(acf);
  set("steam_library_path", "playden");
  apply();
  CHECK(!fs::exists(acf) && workshop_lines().back() == "steamworks app=4250 workshop acf=skipped library=playden items=2");
  // Offline emulation hands the items to gbe_fork instead.
  set("steam_library_path", "steam");
  set("steam_features", "emulate");
  const auto said = workshop_lines().size();
  apply();
  CHECK(!fs::exists(acf));
  const auto after = workshop_lines();
  CHECK(std::none_of(after.begin() + static_cast<std::ptrdiff_t>(said), after.end(),
                     [](const std::string& line) { return line.find("workshop acf") != std::string::npos; }));
  host.Shutdown();
}

// A game set up before Playden's defaults for its engine changed takes the new ones on the next Play: its saved
// recipe is refreshed and its title published again, with no Recreate bottle, and a player's extra arguments stay.
// A game with no saved settings takes them too (1). Settings older than the title's can't be published, so the recipe
// keeps its old number (2). A publication refused before it began leaves nothing on the record: that Play starts the
// game as before, and the next one takes the new defaults (3).
void OlderEngineDefaultsArePublishedOnPlay(int scenario) {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities.push_back("wine-driver-threads");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-0000000000") + (uuids < 10 ? "0" : "") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.session_data_root = fixture.root / "data";
  config.launch_title = [](const std::string&, const std::vector<std::string>&) { return TitleResult{true, 0, "launch"}; };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/4244";
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(game / "Game.exe", pe, 0644);
  Write(game / "nw.dll", pe, 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  GameSettingsRecord saved;
  // Published first with the old arguments, as a build from before these flags left it.
  const std::string old_arguments = "--single-process --in-process-gpu --no-sandbox --disable-gpu-sandbox --disable-breakpad";
  saved.overrides["arguments"] = old_arguments;
  if (scenario == 2) saved.revision = 5;
  bool no_record = false;
  config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> {
    if (no_record) return std::nullopt;
    return saved;
  };
  RuntimePrepareRequest request{4244, "/data/homebrew/FAKE77031/games/4244", "internal", "NW Game"};
  request.launches = {{"", "", "Game.exe", "", ""}};
  const auto profile = fixture.root / "data/playden/games/steam-4244/library/profiles/playden-steam-4244.profile";
  const auto recipe_file = fixture.root / "data/runtime-state/recipe-steam-4244-auto.json";
  const std::string new_flag = "--js-flags=--max-old-space-size=1024";
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(request);
    const auto ready = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(4244) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (ready.refusals.count(4244)) std::fprintf(stderr, "Prepare refused: %s\n", ready.refusals.at(4244).c_str());
    CHECK(ready.installs.size() == 1 && ready.installs[0].state == PreparationState::kReady);
    CHECK(Read(profile).find(new_flag) == std::string::npos && Read(profile).find(old_arguments) != std::string::npos);
    host.Shutdown();
  }

  // The saved recipe as that build wrote it: the old arguments, no number. The arguments were never the player's.
  saved.overrides.erase("arguments");
  auto recipe_text = Read(recipe_file);
  const auto cut = [&](const std::string& what) {
    const auto at = recipe_text.find(what);
    CHECK(at != std::string::npos);
    recipe_text.erase(at, what.size());
  };
  cut(" --js-flags=--max-old-space-size=1024");
  cut(",\"defaults_revision\":2");
  CHECK(chmod(recipe_file.c_str(), 0600) == 0);
  Write(recipe_file, recipe_text, 0600);

  no_record = scenario == 1;
  if (scenario == 2) saved.revision = 1;
  const auto operation = fixture.root / "data/playden/games/steam-4244/.playden-control/settings-operation.v1";
  if (scenario == 3) {
    fs::remove(operation);
    fs::create_symlink("settings-operation.gone.v1", operation);
  }

  const auto play = [&](RuntimeHost& host) {
    CHECK(host.Start());
    const auto started = WaitFor(host, [](const RuntimeSnapshot& s) { return Started(s) && !s.generated_recipes.empty(); });
    CHECK(started.generated_recipes[0].defaults_revision == 0);
    host.Play(4244);
    const auto played = WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(4244) != 0; }, 30);
    if (played.play_refusals.count(4244)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(4244).c_str());
    CHECK(played.handoff_ready);
    return played;
  };
  if (scenario == 2 || scenario == 3) {
    RuntimeHost host(config);
    const auto played = play(host);
    CHECK(played.generated_recipes[0].defaults_revision == 0);
    CHECK(Read(recipe_file).find(new_flag) == std::string::npos);
    CHECK(Read(profile).find(new_flag) == std::string::npos);
    CHECK(Read(fixture.root / "data/runtime-state/installs.json").find("\"journal\":{") == std::string::npos);
    host.Shutdown();
    if (scenario == 2) return;
    fs::remove(operation);
  }
  RuntimeHost host(config);
  const auto played = play(host);
  CHECK(played.generated_recipes[0].defaults_revision == 2);
  CHECK(Read(recipe_file).find(new_flag) != std::string::npos);
  CHECK(Read(profile).find(new_flag) != std::string::npos);
  host.Shutdown();
}

// An update changed a Ready game's files (its marker in the game's folder): Play refuses until Prepare has
// made the launch again from the new files and Steam's options, as a fresh preparation would, and published
// it; then the marker goes. A program that is gone with no other to start keeps the marker and says why.
void UpdatedFilesSetUpTheLaunchAgain() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-0000000000") + (uuids < 10 ? "0" : "") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.session_data_root = fixture.root / "data";
  config.launch_title = [](const std::string&, const std::vector<std::string>&) { return TitleResult{true, 0, "launch"}; };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/4243";
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(game / "Bin/Game.exe", pe, 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  GameSettingsRecord saved;
  bool has_record = false;
  config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> {
    if (!has_record) return std::nullopt;
    return saved;
  };
  RuntimePrepareRequest request{4243, "/data/homebrew/FAKE77031/games/4243", "internal", "Updated Game"};
  request.launches = {{"", "", "bin\\game.exe", "", ""}};
  const auto profile = fixture.root / "data/playden/games/steam-4243/library/profiles/playden-steam-4243.profile";
  const auto marker = game / playden::installs::kFilesChangedName;

  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(request);
  const auto ready = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(4243) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (ready.refusals.count(4243)) std::fprintf(stderr, "Prepare refused: %s\n", ready.refusals.at(4243).c_str());
  CHECK(ready.installs.size() == 1 && ready.installs[0].state == PreparationState::kReady && !ready.installs[0].files_changed);
  CHECK(ready.installs[0].launch_path == "Bin/Game.exe" && Read(profile).find("Game.exe\n") != std::string::npos);

  // The update renamed the program and left its marker.
  fs::remove(game / "Bin/Game.exe");
  Write(game / "Bin/Game2.exe", pe, 0644);
  Write(marker, "v1\n", 0644);
  host.RecheckInstalls();
  WaitFor(host, [](const RuntimeSnapshot& s) { return !s.installs.empty() && s.installs[0].files_changed; });
  host.Play(4243);
  const auto refused = WaitFor(host, [](const RuntimeSnapshot& s) { return s.play_refusals.count(4243) != 0; });
  CHECK(refused.play_refusals.at(4243).find("was updated") != std::string::npos && !refused.handoff_ready);

  // Prepare with Steam's options for the new version: the launch is made again and published.
  request.launches = {{"", "", "bin\\game2.exe", "", ""}};
  const auto prepare = [&] {
    const auto before = host.Snapshot().prepares_handled;
    host.Prepare(request);
    return WaitFor(host, [before](const RuntimeSnapshot& s) { return s.prepares_handled > before && !s.preparing_app; }, 60);
  };
  auto done = prepare();
  if (done.refusals.count(4243)) std::fprintf(stderr, "Refresh refused: %s\n", done.refusals.at(4243).c_str());
  CHECK(!done.refusals.count(4243));
  CHECK(done.installs[0].launch_path == "Bin/Game2.exe" && !done.installs[0].files_changed && !done.installs[0].recovery_pending);
  CHECK(done.generated_recipes.size() == 1 && done.generated_recipes[0].launch_entries[0].executable == "Bin/Game2.exe");
  CHECK(Read(profile).find("Game2.exe\n") != std::string::npos && !fs::exists(marker));

  // The program is gone and Steam names no other: refused as a fresh preparation is, and the marker stays.
  fs::remove(game / "Bin/Game2.exe");
  Write(marker, "v1\n", 0644);
  host.RecheckInstalls();
  WaitFor(host, [](const RuntimeSnapshot& s) { return !s.installs.empty() && s.installs[0].files_changed; });
  done = prepare();
  CHECK(done.refusals.count(4243) && done.installs[0].files_changed && fs::exists(marker));
  CHECK(done.installs[0].launch_path == "Bin/Game2.exe");

  // It is back: the program stays, and the marker goes.
  Write(game / "Bin/Game2.exe", pe, 0644);
  done = prepare();
  if (done.refusals.count(4243)) std::fprintf(stderr, "Second refresh refused: %s\n", done.refusals.at(4243).c_str());
  CHECK(!done.installs[0].files_changed && done.installs[0].launch_path == "Bin/Game2.exe" && !fs::exists(marker));

  // A program the player chose in Game settings stays the one that starts while the update kept it, though
  // Steam's options name another now.
  Write(game / "Tool.exe", pe, 0644);
  has_record = true;
  saved.revision = 1;
  saved.overrides = {{"program", "Tool.exe"}, {"architecture", "pe64"}};
  fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
  const auto maintained = host.Snapshot().maintenance_handled;
  host.Maintain(4243, RuntimeMaintenance::kApplySettings);
  WaitFor(host, [maintained](const RuntimeSnapshot& s) { return s.maintenance_handled > maintained; }, 60);
  CHECK(host.Snapshot().installs[0].launch_path == "Tool.exe");
  Write(marker, "v1\n", 0644);
  host.RecheckInstalls();
  WaitFor(host, [](const RuntimeSnapshot& s) { return !s.installs.empty() && s.installs[0].files_changed; });
  done = prepare();
  if (done.refusals.count(4243)) std::fprintf(stderr, "Program refresh refused: %s\n", done.refusals.at(4243).c_str());
  CHECK(!done.installs[0].files_changed && !fs::exists(marker));
  CHECK(done.installs[0].launch_entry_id == kProgramEntryId && done.installs[0].launch_path == "Tool.exe");
  CHECK(Read(profile).find("Tool.exe\n") != std::string::npos);
  // Play goes ahead now.
  host.Play(4243);
  CHECK(WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30).handoff_ready);
  host.Shutdown();

  // A Playden update ships a recipe for the game: it keeps the generated one it was set up with, and its next update
  // still sets the launch up again instead of asking for a new bottle.
  const auto runtime = fixture.root / "runtime-update";
  Write(runtime / "presets.json", Read(fs::path(g_runtime_dir) / "presets.json"), 0644);
  for (const auto& entry : fs::directory_iterator(fs::path(g_runtime_dir) / "input"))
    Write(runtime / "input" / entry.path().filename(), Read(entry.path()), 0644);
  Write(runtime / "recipes/steam-4243-shipped-v1.json", R"({
  "recipe_id": "steam-4243-shipped-v1", "recipe_version": 1, "app_id": 4243, "name": "Updated Game",
  "launch_entries": [{"id": "launch-1", "label": "Updated Game", "executable": "Bin/Game2.exe"}],
  "architecture": "pe64", "runtime": "wine-wow64", "prefix": "game", "graphics": "dxvk"
})", 0644);
  Write(runtime / "recipes/recipes.lst", "steam-4243-shipped-v1.json\n", 0644);
  auto updated = config;
  updated.runtime_dir = runtime.string();
  updated.steamworks_dir = (fs::path(g_runtime_dir) / "steamworks").string();
  Write(marker, "v1\n", 0644);
  RuntimeHost shipped(updated);
  CHECK(shipped.Start());
  const auto started = WaitFor(shipped, Started);
  CHECK(started.installs.size() == 1 && started.installs[0].files_changed);
  const auto recipe_id = started.installs[0].recipe_id;
  const auto handled = started.prepares_handled;
  shipped.Prepare(request);
  done = WaitFor(shipped, [handled](const RuntimeSnapshot& s) { return s.prepares_handled > handled && !s.preparing_app; }, 60);
  if (done.refusals.count(4243)) std::fprintf(stderr, "Shipped refresh refused: %s\n", done.refusals.at(4243).c_str());
  CHECK(!done.refusals.count(4243) && !done.installs[0].files_changed && !fs::exists(marker));
  CHECK(done.installs[0].recipe_id == recipe_id && done.installs[0].launch_path == "Tool.exe");
  shipped.Shutdown();
}

// Run launcher or setup: Play with a program from the game folder publishes it, with the Mouse preset, for one start. The
// game's own settings come back with the next publication: when Playden sees the run end, on its next start, or on
// the next Play.
void RunsSetupProgramOnce() {
  Fixture fixture;
  auto config = fixture.Config();
  // A shipped recipe that binds buttons, one of them locked: the run has the Mouse preset's instead.
  const auto runtime = fixture.root / "runtime";
  Write(runtime / "presets.json", Read(fs::path(g_runtime_dir) / "presets.json"), 0644);
  for (const auto& entry : fs::directory_iterator(fs::path(g_runtime_dir) / "input"))
    Write(runtime / "input" / entry.path().filename(), Read(entry.path()), 0644);
  Write(runtime / "recipes/steam-4300-setuptest-v1.json", R"({
  "recipe_id": "steam-4300-setuptest-v1", "recipe_version": 1, "app_id": 4300, "name": "Setup Game",
  "launch_entries": [{"id": "game", "label": "Setup Game", "executable": "Binaries/Game.exe"}],
  "arguments": "", "dll_overrides": "", "architecture": "pe32", "runtime": "wine-wow64", "prefix": "game",
  "graphics": "dxvk", "defaults": {"button.options": "escape", "button.cross": "space"}, "locked": ["button.cross"]
})", 0644);
  Write(runtime / "recipes/recipes.lst", "steam-4300-setuptest-v1.json\n", 0644);
  config.runtime_dir = runtime.string();
  config.steamworks_dir = (fs::path(g_runtime_dir) / "steamworks").string();
  config.host_namespace_prefix = fixture.root;
  config.session_data_root = fixture.root / "data";
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  // A kit with controller layouts and Touchpad hold, so a layout or the hold the game has can be checked to stay out of
  // the run. (A held layout template needs launcher-map, which the pinned title parser doesn't read yet.)
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities.push_back(kKitInputMap);
  kit.capabilities.push_back(kKitTouchpadSwitch);
  std::sort(kit.capabilities.begin(), kit.capabilities.end());
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    char id[37];
    std::snprintf(id, sizeof(id), "00000000-0000-4000-8000-%012u", ++uuids);
    return std::string(id);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  std::vector<std::vector<std::string>> launches;
  config.launch_title = [&launches](const std::string&, const std::vector<std::string>& arguments) {
    launches.push_back(arguments);
    return TitleResult{true, 0, "launch"};
  };
  GameSettingsRecord saved;
  saved.overrides = {{"controller_preset", "gamepad"}, {"button.square", "e"}, {"touchpad_hold", "mouse"},
                     {"touchpad_hold_layout", FindControllerLayoutTemplate("arrows")->text}};
  config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/4300";
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x4c; pe[0x45] = 0x01; pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x01;
  Write(game / "Binaries/Game.exe", pe, 0644);
  Write(game / "Binaries/Launcher.exe", pe, 0644);
  RuntimePrepareRequest request{4300, "/data/homebrew/FAKE77031/games/4300", "internal", "Setup Game"};
  request.launches = {{"", "", "Binaries\\Game.exe", "", ""}};
  const auto profile = fixture.root / "data/playden/games/steam-4300/library/profiles/playden-steam-4300.profile";
  const auto installs = config.state_root / "installs.json";
  const auto sessions = fixture.root / "data/playden/games/steam-4300/logs/sessions";
  // The session record the title shell writes for a run.
  const auto session = [&](const std::string& argument, const char* phase) {
    const auto id = argument.substr(argument.find('=') + 1);
    fs::create_directories(sessions);
    CHECK(chmod(sessions.parent_path().c_str(), 0700) == 0 && chmod(sessions.c_str(), 0700) == 0);
    Write(sessions / (id + ".json"),
          R"({"schema_version":1,"session_id":")" + id + R"(","install_id":"steam-4300","title_id":"FAKE78001",)"
          R"("origin":"playden","settings_revision":)" + std::to_string(saved.revision) +
              R"(,"runtime_bundle_id":"wine-wow64","phase":")" + phase + "\"}\n", 0600);
  };
  const auto ended = [](const RuntimeSnapshot& s) { return s.launch && s.launch->state == LaunchState::kExited; };
  const auto handed_off = [&](RuntimeHost& host) {
    CHECK(WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30).handoff_ready);
    CHECK(host.Handoff());
  };
  const auto game_published = [&] {
    const auto text = Read(profile);
    return text.find("\\Binaries\\Game.exe\n") != std::string::npos && text.find("preset = gamepad") != std::string::npos &&
           text.find("cross = space\n") != std::string::npos && text.find("options = escape\n") != std::string::npos &&
           text.find("square = e\n") != std::string::npos && Read(installs).find("setup_program") == std::string::npos &&
           text.find("\n[launcher]\nchain = off\n") != std::string::npos;
  };
  const auto launcher_published = [&] {
    const auto text = Read(profile);
    return text.find("\\Binaries\\Launcher.exe\n") != std::string::npos && text.find("preset = mouse") != std::string::npos &&
           text.find("cross = ") == std::string::npos && text.find("options = ") == std::string::npos &&
           text.find("square = ") == std::string::npos && text.find("map = 1") == std::string::npos &&
           text.find("[launcher]") == std::string::npos &&
           Read(installs).find("\"setup_program\":\"Binaries/Launcher.exe\"") != std::string::npos;
  };
  const auto restored = [](const RuntimeSnapshot& s) {
    return !s.installs.empty() && s.installs[0].launch_path == "Binaries/Game.exe";
  };
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(request);
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(4300) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (done.refusals.count(4300)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(4300).c_str());
    CHECK(!done.refusals.count(4300) && game_published());
    fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
    // The launcher starts with the Mouse preset alone; the game's program and every button binding stay out.
    host.Play(4300, "Binaries/Launcher.exe");
    handed_off(host);
    CHECK(launcher_published() && host.Snapshot().installs[0].launch_path == "Binaries/Launcher.exe" && launches.size() == 1);
    // Closed from the PS5 menu: its record still says running when the system ends Playden.
    session(launches[0][0], "running");
    host.Shutdown();
  }
  {
    // Playden starts again and sees the title stopped: once the session ends, the game's settings are back.
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, [&](const RuntimeSnapshot& s) { return restored(s) && ended(s); }, 60).installs[0].launch_path ==
          "Binaries/Game.exe");
    CHECK(game_published());
    // The program quits by itself this time, while Playden is closed: its next start puts the game back.
    host.Play(4300, "Binaries/Launcher.exe");
    handed_off(host);
    CHECK(launcher_published() && launches.size() == 2);
    session(launches[1][0], "exited");
    WaitFor(host, [](const RuntimeSnapshot& s) { return s.launch && s.launch->state == LaunchState::kExited; }, 30);
    host.Shutdown();
  }
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, restored, 60).installs[0].launch_path == "Binaries/Game.exe" && game_published());

  // The next Play puts the game back before it starts, too.
  host.Play(4300, "Binaries/Launcher.exe");
  handed_off(host);
  CHECK(launcher_published() && launches.size() == 3);
  host.Play(4300);
  const auto busy = WaitFor(host, [](const RuntimeSnapshot& s) { return s.play_refusals.count(4300) != 0; }, 30);
  CHECK(busy.play_refusals.count(4300) && launcher_published());  // not while the program's session is open
  session(launches[2][0], "exited");
  WaitFor(host, ended, 30);
  CHECK(WaitFor(host, restored, 30).installs[0].launch_path == "Binaries/Game.exe" && game_published());
  host.Play(4300);
  handed_off(host);
  CHECK(game_published() && launches.size() == 4);
  session(launches[3][0], "exited");
  WaitFor(host, ended, 30);

  // A program that isn't there is refused, and the game's settings stay.
  const auto handled = host.Snapshot().plays_handled;
  host.Play(4300, "Binaries/Missing.exe");
  const auto refused = WaitFor(host, [handled](const RuntimeSnapshot& s) { return s.plays_handled > handled; }, 30);
  CHECK(refused.play_refusals.count(4300) && refused.play_refusals.at(4300).find("missing") != std::string::npos);
  // Settings publication's own wording stays in the logs: the player is told the game could not start.
  CHECK(!refused.play_refusals_for_player.count(4300) && PlayRefusalFor(refused, 4300).for_player.empty());
  CHECK(game_published() && launches.size() == 4);

  // A game with a controller layout: the run still has the Mouse preset alone.
  saved.overrides["controller_layout"] = FindControllerLayoutTemplate("wasd-mouse")->text;
  saved.overrides["controller"] = "keyboard";
  ++saved.revision;
  host.Play(4300, "Binaries/Launcher.exe");
  handed_off(host);
  CHECK(launcher_published() && launches.size() == 5);
  // Once the program ends, the game's own profile is published with the layout: map = 1, its lines, and no preset.
  session(launches[4][0], "exited");
  WaitFor(host, ended, 30);
  CHECK(WaitFor(host, restored, 30).installs[0].launch_path == "Binaries/Game.exe");
  const auto mapped = Read(profile);
  CHECK(mapped.find("\\Binaries\\Game.exe\n") != std::string::npos && mapped.find("map = 1\n") != std::string::npos);
  CHECK(mapped.find("left_stick_keys = w,s,a,d\n") != std::string::npos && mapped.find("cross = key:space\n") != std::string::npos);
  CHECK(mapped.find("preset = ") == std::string::npos && mapped.find("cross = space") == std::string::npos);
  host.Shutdown();
}

std::string ImportingDll(bool pe64, const std::string& import);

// Start through a launcher: the launcher starts another program of the folder through the exec chain, so that program
// is never the recipe's or the chosen one. A SteamStub-wrapped one is unpacked before the start all the same (Fallout:
// New Vegas, #1105), with the setting on or for a program run once in launcher mode, and left as it is otherwise.
// The game's PhysX is installed for that program too.
void UnpacksSteamStubProgramsALauncherStarts() {
  Fixture fixture;
  auto config = fixture.Config();
  const auto runtime = fixture.root / "runtime";
  Write(runtime / "presets.json", Read(fs::path(g_runtime_dir) / "presets.json"), 0644);
  for (const auto& entry : fs::directory_iterator(fs::path(g_runtime_dir) / "input"))
    Write(runtime / "input" / entry.path().filename(), Read(entry.path()), 0644);
  Write(runtime / "recipes/steam-4310-launchertest-v1.json", R"({
  "recipe_id": "steam-4310-launchertest-v1", "recipe_version": 1, "app_id": 4310, "name": "Launcher Game",
  "launch_entries": [{"id": "game", "label": "Launcher Game", "executable": "GameLauncher.exe"}],
  "arguments": "", "dll_overrides": "", "architecture": "pe32", "runtime": "wine-wow64", "prefix": "game",
  "graphics": "dxvk"
})", 0644);
  Write(runtime / "recipes/recipes.lst", "steam-4310-launchertest-v1.json\n", 0644);
  config.runtime_dir = runtime.string();
  config.steamworks_dir = (fs::path(g_runtime_dir) / "steamworks").string();
  config.host_namespace_prefix = fixture.root;
  config.session_data_root = fixture.root / "data";
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities.push_back(kKitLauncherMode);
  std::sort(kit.capabilities.begin(), kit.capabilities.end());
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    char id[37];
    std::snprintf(id, sizeof(id), "00000000-0000-4000-8000-%012u", ++uuids);
    return std::string(id);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  std::vector<std::vector<std::string>> launches;
  // What the programs are when the title starts: a later step must not be what unpacks them.
  std::function<bool()> unpacked_at_launch;
  std::vector<bool> unpacked_launches;
  config.launch_title = [&](const std::string&, const std::vector<std::string>& arguments) {
    launches.push_back(arguments);
    unpacked_launches.push_back(unpacked_at_launch());
    return TitleResult{true, 0, "launch"};
  };
  GameSettingsRecord saved;
  std::mutex saved_lock;
  config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> {
    std::lock_guard<std::mutex> lock(saved_lock);
    return saved;
  };
  const auto set_launcher = [&](const char* value) {
    std::lock_guard<std::mutex> lock(saved_lock);
    saved.overrides["start_through_launcher"] = value;
    ++saved.revision;
  };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/4310";
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x4c; pe[0x45] = 0x01; pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x01;
  Write(game / "GameLauncher.exe", pe, 0644);
  // The game the launcher starts, wrapped like FalloutNV.exe (SteamStub 2.1, 32-bit), and one in a subfolder that the
  // wrapper enters from a TLS callback (3.1, 64-bit).
  const auto wrapped = steam_stub_fixture::Build21();
  steam_stub_fixture::Spec tls_spec;
  tls_spec.tls = true;
  const auto wrapped_tls = steam_stub_fixture::Build(tls_spec);
  const auto wrap = [&] {
    Write(game / "Game.exe", wrapped, 0644);
    Write(game / "bin/Editor.exe", wrapped_tls, 0644);
  };
  wrap();
  // The game uses PhysX, whose package it ships with no script to name it; the launcher doesn't (Mass Effect 2).
  Write(game / "bin/Physics.exe", ImportingDll(false, "PhysXLoader.dll"), 0644);
  Write(game / "__Installer/physx/redist/PhysX-9.12.0613-SystemSoftware.msi",
        playden::test::msi::RuntimePackage("AGEIA Technologies", {{"PhysXCore.dll", "CORE"}}), 0644);
  const auto physx = fixture.root / "data/playden/games/steam-4310/library/prefixes/game/drive_c/Program Files (x86)"
                                    "/AGEIA Technologies/PhysXCore.dll";
  // One more that can't be unpacked where it is (its folder takes no .orig): the launcher may never start it, so it
  // doesn't stop the start.
  Write(game / "locked/Tool.exe", wrapped, 0644);
  CHECK(chmod((game / "locked").c_str(), 0555) == 0);
  const auto kind = [&](const char* program) { return InspectSteamStub((game / program).string()).kind; };
  const auto unpacked = [&] {
    // A wrapper entered from a TLS callback keeps its section after unpacking (steam_stub.h), so it reads as wrapped still.
    return kind("Game.exe") == SteamStubKind::kNone && Read(game / "bin/Editor.exe") != wrapped_tls &&
           Read(game / "Game.exe.orig") == wrapped && Read(game / "bin/Editor.exe.orig") == wrapped_tls &&
           kind("GameLauncher.exe") == SteamStubKind::kNone && !fs::exists(game / "GameLauncher.exe.orig") &&
           kind("locked/Tool.exe") == SteamStubKind::kSupported;
  };
  const auto still_wrapped = [&] {
    return Read(game / "Game.exe") == wrapped && Read(game / "bin/Editor.exe") == wrapped_tls;
  };
  unpacked_at_launch = unpacked;
  CHECK(still_wrapped());
  RuntimePrepareRequest request{4310, "/data/homebrew/FAKE77031/games/4310", "internal", "Launcher Game"};
  request.launches = {{"", "", "GameLauncher.exe", "", ""}};
  const auto sessions = fixture.root / "data/playden/games/steam-4310/logs/sessions";
  // The title records the settings revision it was published with.
  const auto host_revision = [&] {
    std::lock_guard<std::mutex> lock(saved_lock);
    return saved.revision;
  };
  const auto end_session = [&](const std::string& argument) {
    const auto id = argument.substr(argument.find('=') + 1);
    const auto revision = host_revision();
    fs::create_directories(sessions);
    CHECK(chmod(sessions.parent_path().c_str(), 0700) == 0 && chmod(sessions.c_str(), 0700) == 0);
    Write(sessions / (id + ".json"),
          R"({"schema_version":1,"session_id":")" + id + R"(","install_id":"steam-4310","title_id":"FAKE78001",)"
          R"("origin":"playden","settings_revision":)" + std::to_string(revision) +
          R"(,"runtime_bundle_id":"wine-wow64","phase":"exited"})" "\n", 0600);
  };
  const auto handed_off = [&](RuntimeHost& host) {
    CHECK(WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30).handoff_ready);
    CHECK(host.Handoff());
  };
  const auto play = [&](RuntimeHost& host, const std::string& program = {}) {
    fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
    host.Play(4310, program);
    handed_off(host);
    end_session(launches.back()[0]);
    WaitFor(host, [](const RuntimeSnapshot& s) {
      return s.launch && s.launch->state == LaunchState::kExited && !s.installs.empty() &&
             s.installs[0].launch_path == "GameLauncher.exe";
    }, 30);
  };
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(request);
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(4310) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (done.refusals.count(4310)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(4310).c_str());
  CHECK(!done.refusals.count(4310));
  // Without the setting the launcher can't start another program, so the others stay as they are.
  play(host);
  CHECK(launches.size() == 1 && !unpacked_launches[0] && still_wrapped() && !fs::exists(physx));
  // With it, every program in a form Playden unpacks is unpacked before the launcher starts.
  set_launcher("on");
  play(host);
  CHECK(launches.size() == 2 && unpacked_launches[1]);
  CHECK(fs::exists(physx) && Read(physx) == "CORE");
  // This stand-in package holds no real engine: a program that may never start doesn't make the game ask for one.
  CHECK(host.Snapshot().physx_needed.empty());
  // The next start finds them unpacked and changes nothing, the TLS one included (it still reads as wrapped).
  const auto editor = Read(game / "bin/Editor.exe"), editor_orig = Read(game / "bin/Editor.exe.orig");
  const auto game_exe = Read(game / "Game.exe");
  play(host);
  CHECK(launches.size() == 3 && unpacked_launches[2] && Read(game / "bin/Editor.exe") == editor &&
        Read(game / "bin/Editor.exe.orig") == editor_orig && Read(game / "Game.exe") == game_exe);
  // A game update brings the wrapped programs back; a launcher run once in launcher mode unpacks them too.
  set_launcher("off");
  wrap();
  play(host);
  CHECK(launches.size() == 4 && !unpacked_launches[3] && still_wrapped());
  play(host, "GameLauncher.exe");
  CHECK(launches.size() == 5 && unpacked_launches[4]);
  host.Shutdown();
  CHECK(chmod((game / "locked").c_str(), 0755) == 0);
}

// A game that hashes its own program on disk (DAVE THE DIVER, #1536) quits on the program Playden unpacks. Its shipped
// recipe keeps the SteamStub wrapper with Steam features = Online, where Valve's client answers it: the program starts
// as Steam installed it, Playden's unpack put back from the .orig. Other modes unpack it as before. A game prepared on
// the recipe Playden generated takes the shipped recipe's choice too.
void KeepsSteamStubProgramWithOnline() {
  Fixture fixture;
  auto config = fixture.Config();
  const auto runtime = fixture.root / "runtime";
  Write(runtime / "presets.json", Read(fs::path(g_runtime_dir) / "presets.json"), 0644);
  for (const auto& entry : fs::directory_iterator(fs::path(g_runtime_dir) / "input"))
    Write(runtime / "input" / entry.path().filename(), Read(entry.path()), 0644);
  Write(runtime / "recipes/steam-220-hl2-v1.json", Read(fs::path(g_runtime_dir) / "recipes/steam-220-hl2-v1.json"), 0644);
  Write(runtime / "recipes/recipes.lst", "steam-220-hl2-v1.json\n", 0644);
  config.runtime_dir = runtime.string();
  config.steamworks_dir = (fs::path(g_runtime_dir) / "steamworks").string();
  config.host_namespace_prefix = fixture.root;
  config.session_data_root = fixture.root / "data";
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  // Steam features = Online runs Valve's client beside the game (helper-process), which the preparation downloads.
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities.push_back(kKitHelperProcess);
  std::sort(kit.capabilities.begin(), kit.capabilities.end());
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  const auto client_zip = playden::test::StoredZip({{"steamclient64.dll", "MZ valve steamclient64"}});
  const std::string client_manifest = "\"win64\"\n{\n\t\"version\"\t\"1792618285\"\n\t\"bins_win64\"\n\t{\n\t\t\"file\"\t\"bins_win64.zip.t\"\n"
                                      "\t\t\"size\"\t\"" + std::to_string(client_zip.size()) + "\"\n\t\t\"sha2\"\t\"" +
                                      *HashArtifactBytes(client_zip) + "\"\n\t}\n}\n";
  config.fetch_text = [&](const std::string&, std::size_t, const std::atomic<bool>&, std::string*) -> std::optional<std::string> {
    return client_manifest;
  };
  config.fetch_range = [&](const std::string&, std::uint64_t offset, std::uint64_t length, const std::atomic<bool>&,
                           std::string*) -> std::optional<std::string> { return client_zip.substr(offset, length); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    char id[37];
    std::snprintf(id, sizeof(id), "00000000-0000-4000-8000-%012u", ++uuids);
    return std::string(id);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/4330";
  const auto wrapped = steam_stub_fixture::Build();
  Write(game / "Game.exe", wrapped, 0755);
  // What the program is when the title starts: a later step must not be what changes it.
  std::vector<std::string> programs_at_launch;
  std::vector<std::vector<std::string>> launches;
  config.launch_title = [&](const std::string&, const std::vector<std::string>& arguments) {
    launches.push_back(arguments);
    programs_at_launch.push_back(Read(game / "Game.exe"));
    return TitleResult{true, 0, "launch"};
  };
  GameSettingsRecord saved;
  std::mutex saved_lock;
  config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> {
    std::lock_guard<std::mutex> lock(saved_lock);
    return saved;
  };
  const auto set_features = [&](const char* value) {
    std::lock_guard<std::mutex> lock(saved_lock);
    saved.overrides["steam_features"] = value;
    ++saved.revision;
  };
  const auto sessions = fixture.root / "data/playden/games/steam-4330/logs/sessions";
  const auto play = [&](RuntimeHost& host) {
    fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
    const auto before = launches.size();
    host.Play(4330);
    CHECK(WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30).handoff_ready);
    CHECK(host.Handoff());
    CHECK(launches.size() == before + 1);
    const auto id = launches.back()[0].substr(launches.back()[0].find('=') + 1);
    int revision = 0;
    {
      std::lock_guard<std::mutex> lock(saved_lock);
      revision = saved.revision;
    }
    fs::create_directories(sessions);
    CHECK(chmod(sessions.parent_path().c_str(), 0700) == 0 && chmod(sessions.c_str(), 0700) == 0);
    Write(sessions / (id + ".json"),
          R"({"schema_version":1,"session_id":")" + id + R"(","install_id":"steam-4330","title_id":"FAKE78001",)"
          R"("origin":"playden","settings_revision":)" + std::to_string(revision) +
          R"(,"runtime_bundle_id":"wine-wow64","phase":"exited"})" "\n", 0600);
    WaitFor(host, [](const RuntimeSnapshot& s) { return s.launch && s.launch->state == LaunchState::kExited; }, 30);
    return programs_at_launch.back();
  };
  auto unpacked = wrapped;
  std::string why;
  CHECK(UnpackSteamStub(&unpacked, &why));
  {  // Prepared on the recipe Playden generates, as an install from before the shipped recipe: unpacked.
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    RuntimePrepareRequest request{4330, "/data/homebrew/FAKE77031/games/4330", "internal", "Kept Game"};
    request.launches = {{"", "", "Game.exe", "", ""}};
    host.Prepare(request);
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(4330) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (done.refusals.count(4330)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(4330).c_str());
    CHECK(!done.refusals.count(4330) && Read(game / "Game.exe") == unpacked && Read(game / "Game.exe.orig") == wrapped);
    host.Shutdown();
  }
  // The Playden update ships the game's recipe.
  Write(runtime / "recipes/steam-4330-keptgame-v1.json", R"({
  "recipe_id": "steam-4330-keptgame-v1", "recipe_version": 1, "app_id": 4330, "name": "Kept Game",
  "launch_entries": [{"id": "launch-1", "label": "Kept Game", "executable": "Game.exe"}],
  "architecture": "pe64", "runtime": "wine-wow64", "prefix": "game", "graphics": "dxvk",
  "defaults": {"steam_features": "online"}, "keep_steam_stub": true
})", 0644);
  Write(runtime / "recipes/recipes.lst", "steam-220-hl2-v1.json\nsteam-4330-keptgame-v1.json\n", 0644);
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  // Settings the player never changed: the install takes the shipped recipe's Online, and the title starts the program
  // as Steam installed it; again, nothing changes.
  CHECK(play(host) == wrapped && Read(game / "Game.exe.orig") == wrapped);
  CHECK(play(host) == wrapped);
  // Offline emulation can't answer the wrapper: unpacked again, and back for Online.
  set_features("emulate");
  CHECK(play(host) == unpacked && Read(game / "Game.exe.orig") == wrapped);
  set_features("online");
  CHECK(play(host) == wrapped);
  host.Shutdown();
  const auto generated = Read(fixture.root / "data/runtime-state/recipe-steam-4330-auto.json");
  CHECK(generated.find(R"("steam_features":"online")") != std::string::npos);
}

// Settings saved while the game is being prepared, after its profile was written, reach the title
// as soon as it is ready instead of waiting for the next Playden start.
void SettingsSavedDuringPrepareReachReadyTitle() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities = {"dxvk", "offline_bottle", "per_game_title", kKitDxvkConfig, "wow64_i386"};
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  std::int64_t now = 1760000000;
  config.unix_time = [&now] { return now; };
  config.session_data_root = fixture.root / "data";
  std::mutex mutex;
  GameSettingsRecord saved;
  bool applied_logged = false;
  config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> {
    std::lock_guard<std::mutex> lock(mutex);
    return saved;
  };
  // The player changes a setting right after the profile is written.
  config.log = [&](const std::string& line) {
    std::lock_guard<std::mutex> lock(mutex);
    if (line.rfind("prepare step app=220 from=publish-profile", 0) == 0) {
      saved.revision = 1;
      saved.overrides = {{"resolution", "1280x720"}};
    }
    if (line == "prepared settings app=220 applied") applied_logged = true;
  };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  Write(game / "hl2.exe", "existing-game", 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  const auto profile = fixture.root / "data/playden/games/steam-220/library/profiles/playden-steam-220.profile";

  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(Hl2());
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(220) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  CHECK(!done.refusals.count(220) && done.installs[0].state == PreparationState::kReady);
  CHECK(done.installs[0].settings_revision == 1 && Read(profile).find("desktop = 1280x720") != std::string::npos);
  {
    std::lock_guard<std::mutex> lock(mutex);
    CHECK(applied_logged);
  }
  host.Shutdown();
}

// Settings saved before the game's profile is written are the ones it publishes: the preparation
// takes them up, a program chosen meanwhile included, and a game that stopped there finishes when
// it is prepared again. Settings older than the preparation's are refused.
void SettingsSavedBeforeProfileArePublished() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities = {"dxvk", "offline_bottle", "per_game_title", kKitDxvkConfig, "wow64_i386"};
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  std::int64_t now = 1760000000;
  config.unix_time = [&now] { return now; };
  config.session_data_root = fixture.root / "data";
  std::mutex mutex;
  GameSettingsRecord saved;
  std::optional<GameSettingsRecord> before_profile;  // saved as the profile's step comes up, once
  config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> {
    std::lock_guard<std::mutex> lock(mutex);
    return saved;
  };
  config.log = [&](const std::string& line) {
    std::lock_guard<std::mutex> lock(mutex);
    if (before_profile && line.rfind("prepare step app=220 from=validate-artifacts", 0) == 0) {
      saved = *before_profile;
      before_profile.reset();
    }
  };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  Write(game / "hl2.exe", "existing-game", 0644);
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(game / "Tool.exe", pe, 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  const auto profile = fixture.root / "data/playden/games/steam-220/library/profiles/playden-steam-220.profile";
  const auto set = [&](std::uint64_t revision, std::map<std::string, std::string> overrides) {
    GameSettingsRecord record;
    record.revision = revision;
    record.overrides = std::move(overrides);
    return record;
  };
  const auto save = [&](const GameSettingsRecord& record) {
    std::lock_guard<std::mutex> lock(mutex);
    saved = record;
  };
  const auto stopped = [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(220) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  };

  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);

  // Settings older than the preparation's: refused, and nothing is published from them.
  save(set(5, {{"resolution", "1280x720"}}));
  before_profile = set(4, {{"resolution", "1920x1080"}});
  host.Prepare(Hl2());
  auto done = WaitFor(host, stopped, 60);
  CHECK(done.refusals.count(220) && done.refusals.at(220).find("older") != std::string::npos);
  CHECK(done.installs[0].settings_revision == 5 && !fs::exists(profile));

  // A program that isn't there is refused, and the record stays as it was.
  save(set(6, {{"program", "Missing.exe"}, {"architecture", "pe64"}}));
  host.Prepare(Hl2());
  done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && s.refusals.count(220) && s.refusals.at(220).find("Missing.exe") != std::string::npos;
  }, 60);
  CHECK(done.installs[0].settings_revision == 5 && done.installs[0].launch_path == "hl2.exe" && !fs::exists(profile));

  // Newer settings finish the game that stopped: the profile and the record have them.
  // The program's architecture comes from its file, whatever the settings say.
  save(set(7, {{"program", "Tool.exe"}, {"architecture", "pe32"}, {"resolution", "1280x720"}}));
  host.Prepare(Hl2());
  done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && s.installs[0].state == PreparationState::kReady;
  }, 60);
  CHECK(done.installs[0].settings_revision == 7 && done.installs[0].launch_path == "Tool.exe" &&
        done.installs[0].launch_entry_id == kProgramEntryId);
  CHECK(Read(profile).find("desktop = 1280x720") != std::string::npos &&
        Read(profile).find("\\games\\220\\Tool.exe\n") != std::string::npos &&
        Read(profile).find("\narchitecture = pe64\n") != std::string::npos);
  host.Shutdown();
}

// The same change during a first preparation needs no second try.
void SettingsSavedDuringFirstPrepareFinish() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities = {"dxvk", "offline_bottle", "per_game_title", kKitDxvkConfig, "wow64_i386"};
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  std::int64_t now = 1760000000;
  config.unix_time = [&now] { return now; };
  config.session_data_root = fixture.root / "data";
  std::mutex mutex;
  GameSettingsRecord saved;
  config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> {
    std::lock_guard<std::mutex> lock(mutex);
    return saved;
  };
  // The player changes a setting (a Steam app ID, say) while the game's files are being set up.
  config.log = [&](const std::string& line) {
    std::lock_guard<std::mutex> lock(mutex);
    if (line.rfind("prepare step app=220 from=validate-artifacts", 0) == 0) {
      saved.revision = 1;
      saved.steam_app_id = 440;
      saved.overrides = {{"resolution", "1280x720"}};
    }
  };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  Write(game / "hl2.exe", "existing-game", 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  const auto profile = fixture.root / "data/playden/games/steam-220/library/profiles/playden-steam-220.profile";

  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(Hl2());
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(220) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (done.refusals.count(220)) std::fprintf(stderr, "Refused: %s\n", done.refusals.at(220).c_str());
  CHECK(!done.refusals.count(220) && done.installs[0].state == PreparationState::kReady);
  CHECK(done.installs[0].settings_revision == 1 && Read(profile).find("desktop = 1280x720") != std::string::npos);
  host.Shutdown();
}

// A record naming one of the player's presets is resolved with it, read again each time; one that is gone (deleted, or
// my-presets.json unreadable) plays as Playden default with the game's own changes, logged once, and never blocks.
void PlayerPresetsResolveRecords(bool restart) {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities = {"dxvk", "game-root-unowned", "offline_bottle", "per_game_title", kKitDxvkConfig, "wow64_i386"};
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.session_data_root = fixture.root / "data";
  config.launch_title = [](const std::string&, const std::vector<std::string>&) { return TitleResult{true, 0, "launch"}; };
  const std::string id = "my-0123456789abcdef";
  std::mutex mutex;
  std::vector<std::string> gone_lines;
  config.log = [&](const std::string& line) {
    std::lock_guard<std::mutex> lock(mutex);
    if (line.rfind("settings preset " + id + " is gone", 0) == 0) gone_lines.push_back(line);
  };
  GameSettingsRecord saved;
  saved.preset_id = id;
  saved.overrides = {{"frame_limit", "30"}};
  std::vector<playden::runtime::MyPreset> mine;
  unsigned preset_reads = 0;
  config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> {
    std::lock_guard<std::mutex> lock(mutex);
    return saved;
  };
  config.my_presets = [&]() {
    std::lock_guard<std::mutex> lock(mutex);
    ++preset_reads;
    return mine;
  };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  Write(game / "hl2.exe", "existing-game", 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  const auto profile = fixture.root / "data/playden/games/steam-220/library/profiles/playden-steam-220.profile";
  const auto set = [&](std::uint64_t revision, std::vector<playden::runtime::MyPreset> presets) {
    std::lock_guard<std::mutex> lock(mutex);
    saved.revision = revision;
    mine = std::move(presets);
  };
  playden::runtime::MyPreset preset;
  preset.preset = {id, "Small screen", "", "", {{"resolution", "1280x720"}}};

  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  // Prepared while the preset is gone: Playden default and the game's own frame limit, not a refusal.
  host.Prepare(Hl2());
  auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(220) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (done.refusals.count(220)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(220).c_str());
  CHECK(!done.refusals.count(220) && done.installs[0].state == PreparationState::kReady);
  CHECK(Read(profile).find("desktop = 1920x1080") != std::string::npos);
  CHECK(Read(game / "dxvk.conf").find("maxFrameRate = 30") != std::string::npos);
  CHECK(preset_reads > 0);

  const auto apply = [&host]() {
    const auto before = host.Snapshot().maintenance_handled;
    host.Maintain(220, RuntimeMaintenance::kApplySettings);
    return WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60);
  };
  // The preset is there (made or restored): its settings, with the game's own on top.
  set(1, {preset});
  auto result = apply();
  CHECK(result.maintenance.at(220).ok && result.installs[0].settings_revision == 1);
  CHECK(Read(profile).find("desktop = 1280x720") != std::string::npos);
  CHECK(Read(game / "dxvk.conf").find("maxFrameRate = 30") != std::string::npos);
  // The preset changes: the bumped revision takes its new settings.
  preset.preset.settings["resolution"] = "2560x1440";
  set(2, {preset});
  result = apply();
  CHECK(result.maintenance.at(220).ok && result.installs[0].settings_revision == 2);
  CHECK(Read(profile).find("desktop = 2560x1440") != std::string::npos);
  // A lost/unreadable presets file does not bump the saved revision. Apply must still
  // replace the old preset profile with Playden defaults.
  set(2, {});
  result = apply();
  if (!result.maintenance.at(220).ok) std::fprintf(stderr, "apply: %s\n", result.maintenance.at(220).message.c_str());
  CHECK(result.maintenance.at(220).ok && result.installs[0].settings_revision == 2);
  CHECK(Read(profile).find("desktop = 1920x1080") != std::string::npos);
  CHECK(Read(game / "dxvk.conf").find("maxFrameRate = 30") != std::string::npos);
  const auto publications = uuids;
  result = apply();
  CHECK(result.maintenance.at(220).ok && uuids == publications);
  // Restoring the file also takes effect without a revision bump.
  set(2, {preset});
  result = apply();
  CHECK(result.maintenance.at(220).ok && result.installs[0].settings_revision == 2);
  CHECK(Read(profile).find("desktop = 2560x1440") != std::string::npos);
  // Startup and Play both repair a lost preset's profile, without a revision bump.
  set(2, {});
  std::unique_ptr<RuntimeHost> restarted;
  if (restart) {
    host.Shutdown();
    restarted = std::make_unique<RuntimeHost>(config);
    CHECK(restarted->Start());
    CHECK(WaitFor(*restarted, Started).kit_available);
    CHECK(Read(profile).find("desktop = 1920x1080") != std::string::npos);
  }
  auto& playing = restart ? *restarted : host;
  playing.Play(220);
  const auto played = WaitFor(playing, [](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(220); }, 30);
  if (played.play_refusals.count(220)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(220).c_str());
  CHECK(played.handoff_ready);
  CHECK(Read(profile).find("desktop = 1920x1080") != std::string::npos);
  playing.Shutdown();
  std::lock_guard<std::mutex> lock(mutex);
  CHECK(gone_lines.size() == (restart ? 2u : 1u));
}

// Settings saved after preparation reach the Ready title through a journaled update, from
// maintenance or from Play, only while the title is stopped; maintenance clears the shader
// cache, backs up the bottle's user folders and repairs the bottle.
void MaintainsReadyTitle() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities = {"dxvk", "game-root-unowned", "offline_bottle", "per_game_title", kKitDxvkConfig, "wow64_i386"};
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  bool loosen_next = false;  // the next armed update's capture sees a world-writable PS5 title folder
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  const auto staged = fixture.root / "data/homebrew/FAKE78001";
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  // Logged once the update is armed and before its capture: the seam for an interruption.
  unsigned full_inspections = 0, ownership_inspections = 0;
  config.log = [&loosen_next, staged, &full_inspections, &ownership_inspections](const std::string& line) {
    if (line.rfind("package inspect ownership ", 0) == 0) ++ownership_inspections;
    else if (line.rfind("package inspect ", 0) == 0) ++full_inspections;
    if (loosen_next && line.rfind("settings update request", 0) == 0 && line.find(" state=0 ") != std::string::npos) {
      loosen_next = false;
      CHECK(chmod(staged.c_str(), 0775) == 0);  // a mode Playden never gives a title: the capture refuses it
    }
  };
  std::int64_t now = 1760000000;
  config.unix_time = [&now] { return now; };
  config.session_data_root = fixture.root / "data";
  std::vector<std::string> launches;
  config.launch_title = [&launches](const std::string& title, const std::vector<std::string>&) {
    launches.push_back(title);
    return TitleResult{true, 0, "launch"};
  };
  GameSettingsRecord saved;
  config.settings_record = [&saved](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
  Write(game / "hl2.exe", "existing-game", 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  const auto data = fixture.root / "data/playden/games/steam-220";
  const auto profile = data / "library/profiles/playden-steam-220.profile";

  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(Hl2());
  auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(220) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  CHECK(!done.refusals.count(220) && done.installs[0].settings_revision == 0 && done.installs[0].launch_entry_id == "hl2");
  CHECK(Read(profile).find("desktop = 1920x1080") != std::string::npos && !fs::exists(game / "dxvk.conf"));

  const auto maintain = [&host](RuntimeMaintenance action) {
    const auto before = host.Snapshot().maintenance_handled;
    host.Maintain(220, action);
    CHECK(host.Snapshot().maintenance.at(220).running);
    return WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60);
  };
  // Saved while the game runs: nothing changes until it is stopped.
  saved.revision = 1;
  saved.overrides = {{"resolution", "1280x720"}, {"frame_limit", "30"}};
  fixture.activity->store(static_cast<int>(NativeActivity::kActive));
  auto result = maintain(RuntimeMaintenance::kApplySettings);
  CHECK(!result.maintenance.at(220).ok && result.maintenance.at(220).message == "Changes apply the next time Playden starts the game.");
  CHECK(result.installs[0].settings_revision == 0 && Read(profile).find("desktop = 1920x1080") != std::string::npos);
  fixture.activity->store(static_cast<int>(NativeActivity::kUnknown));
  CHECK(!maintain(RuntimeMaintenance::kClearShaderCache).maintenance.at(220).ok);
  fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
  full_inspections = ownership_inspections = 0;
  result = maintain(RuntimeMaintenance::kApplySettings);
  CHECK(result.maintenance.at(220).ok && result.maintenance.at(220).message == "Settings applied.");
  // The update checks the title's ownership once, before it changes anything, and never
  // walks its files and folders (14 full walks, then 11 ownership checks, before).
  CHECK(full_inspections == 0 && ownership_inspections == 1);
  CHECK(result.installs[0].settings_revision == 1 && !result.installs[0].recovery_pending);
  CHECK(Read(profile).find("desktop = 1280x720") != std::string::npos);
  CHECK(Read(game / "dxvk.conf").find("maxFrameRate = 30") != std::string::npos);
  CHECK(maintain(RuntimeMaintenance::kApplySettings).maintenance.at(220).message == "Settings are up to date.");

  // The shader cache of the launch program goes; nothing else in the folder does.
  Write(game / "hl2.dxvk-cache", "pipelines", 0644);
  CHECK(maintain(RuntimeMaintenance::kClearShaderCache).maintenance.at(220).ok);
  CHECK(!fs::exists(game / "hl2.dxvk-cache") && Read(game / "hl2.exe") == "existing-game");

  // Backups copy the Windows user folders; the newest three are kept.
  // A file with another link (here the bottle's registry linked into the profile) is not copied.
  Write(data / "library/prefixes/game/drive_c/users/prospero/Documents/save.dat", "progress", 0600);
  const auto linked = data / "library/prefixes/game/drive_c/users/prospero/Documents/linked.reg";
  CHECK(link((data / "library/prefixes/game/user.reg").c_str(), linked.c_str()) == 0);
  for (int index = 0; index < 4; ++index, ++now) CHECK(maintain(RuntimeMaintenance::kBackupSaves).maintenance.at(220).ok);
  const auto backups = fixture.root / "data/playden/games/steam-220.saves";
  CHECK(Read(backups / "1760000003/users/prospero/Documents/save.dat") == "progress");
  CHECK(!fs::exists(backups / "1760000003/users/prospero/Documents/linked.reg"));
  CHECK(unlink(linked.c_str()) == 0);
  CHECK(!fs::exists(backups / "1760000000") && fs::exists(backups / "1760000001"));
  result = host.Snapshot();
  CHECK(result.installs[0].save_backups == 3 && result.installs[0].latest_save_backup == 1760000003);

  CHECK(chmod((data / "library/prefixes/game/user.reg").c_str(), 0666) == 0);
  result = maintain(RuntimeMaintenance::kRepair);
  CHECK(result.maintenance.at(220).ok);
  struct stat info{};
  CHECK(stat((data / "library/prefixes/game/user.reg").c_str(), &info) == 0 && (info.st_mode & 0777) == 0600);
  // A kit without publication-open-modes keeps the bottle private: its way and its saves.
  for (const auto* folder : {"", "library", "library/prefixes", "library/prefixes/game", "library/prefixes/game/drive_c/users"})
    CHECK(lstat((data / folder).c_str(), &info) == 0 && (info.st_mode & 07777) == 0700);
  CHECK(lstat((data / "library/prefixes/game/drive_c/users/prospero/Documents/save.dat").c_str(), &info) == 0 &&
        (info.st_mode & 07777) == 0600);
  // No title uses a backup: it is open to FTP (#868).
  CHECK(lstat(backups.c_str(), &info) == 0 && (info.st_mode & 07777) == 0777);
  CHECK(lstat((backups / "1760000003/users/prospero/Documents/save.dat").c_str(), &info) == 0 &&
        (info.st_mode & 07777) == 0666);

  // An update interrupted after its arm keeps its journal: Play waits, and Resume (Prepare)
  // finishes the saved request instead of making a new one.
  saved.revision = 2;
  saved.overrides = {{"resolution", "1280x720"}, {"frame_limit", "60"}};
  loosen_next = true;
  result = maintain(RuntimeMaintenance::kApplySettings);
  CHECK(!result.maintenance.at(220).ok && result.installs[0].recovery_pending && result.installs[0].settings_revision == 1);
  const auto plays = host.Snapshot().plays_handled;
  host.Play(220);
  result = WaitFor(host, [plays](const RuntimeSnapshot& s) { return s.plays_handled > plays; }, 30);
  CHECK(result.play_refusals.count(220) && launches.empty());
  CHECK(chmod(staged.c_str(), 0755) == 0);
  host.Prepare(Hl2());
  result = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && (!s.installs[0].recovery_pending || s.refusals.count(220));
  }, 60);
  if (result.refusals.count(220)) std::fprintf(stderr, "Resume refused: %s\n", result.refusals.at(220).c_str());
  CHECK(!result.refusals.count(220) && !result.installs[0].recovery_pending && result.installs[0].settings_revision == 2);
  CHECK(Read(game / "dxvk.conf").find("maxFrameRate = 60") != std::string::npos);

  // Play publishes newer settings before the game starts, so Home starts the same profile.
  saved.revision = 3;
  saved.overrides = {{"resolution", "2560x1440"}};
  full_inspections = ownership_inspections = 0;
  host.Play(220);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  CHECK(host.Handoff() && launches.size() == 1);
  // Play's checks: one full inspection for the launch (two before, plus a separate start
  // check), the apply's one ownership check and a marker-only native query.
  CHECK(full_inspections == 1 && ownership_inspections == 2);
  CHECK(host.Snapshot().installs[0].settings_revision == 3);
  CHECK(Read(profile).find("desktop = 2560x1440") != std::string::npos && !fs::exists(game / "dxvk.conf"));
  host.Shutdown();
}

// #73: files a player adds or changes over FTP (a mod, a world-writable folder) are theirs.
// A kit that admits unowned game folders gets the folder as it is: Play, a settings update
// and Repair all work, and the added files and modes stay.
// Share runtime kit files (#1001): a game made before its runtime kit could share keeps its own copy; the action moves
// it to the shared folder once the game is stopped, and the result says what happened.
void SharesRuntimeFilesOfAStoppedGame() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities = {"dxvk", "game-root-unowned", "offline_bottle", "per_game_title", kKitDxvkConfig, "wow64_i386"};
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.session_data_root = fixture.root / "data";
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  const auto title = fixture.root / "data/homebrew/FAKE78001";
  Write(game / "hl2.exe", "existing-game", 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);

  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(Hl2());
  auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(220) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  CHECK(!done.refusals.count(220) && fs::is_directory(title / "win") && !fs::exists(title / "runtime-root"));
  CHECK(done.runtime_copies == 0);  // this kit can't share

  // The same files, from a runtime kit that can share them: the title is current and carries its own copy.
  kit.capabilities.push_back(std::string(kKitTitleSharedRuntime));
  host.ReloadKit();
  auto ready = WaitFor(host, [](const RuntimeSnapshot& s) { return s.runtime_copies == 1; }, 60);
  CHECK(ready.runtime_copy_bytes == 0);  // the first game's copy moves to the new folder: nothing is freed yet
  const auto share = [&host] {
    const auto before = host.Snapshot().runtime_shares_handled;
    host.ShareRuntimeFiles();
    return WaitFor(host, [before](const RuntimeSnapshot& s) { return s.runtime_shares_handled > before && !s.sharing_runtime; }, 60);
  };
  fixture.activity->store(static_cast<int>(NativeActivity::kActive));
  auto result = share();
  CHECK(result.runtime_share_message == "No game's files were shared. 1 game is running: close it and try again.");
  CHECK(fs::is_directory(title / "win") && !fs::exists(title / "runtime-root"));
  fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
  result = share();
  if (result.runtime_share_message != "1 game now shares the runtime kit's files.")
    std::fprintf(stderr, "share: %s\n", result.runtime_share_message.c_str());
  CHECK(result.runtime_share_ok && result.runtime_share_message == "1 game now shares the runtime kit's files.");
  CHECK(!fs::exists(title / "win") && Read(title / "runtime-root").rfind("/data/playden/runtimes/", 0) == 0);
  CHECK(result.runtime_copies == 0);
}

void ModdedGameFolderStillPlays() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities = {"dxvk", "game-root-unowned", "offline_bottle", "per_game_title", kKitDxvkConfig, "wow64_i386"};
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.session_data_root = fixture.root / "data";
  std::vector<std::string> launches;
  config.launch_title = [&launches](const std::string& title, const std::vector<std::string>&) {
    launches.push_back(title);
    return TitleResult{true, 0, "launch"};
  };
  GameSettingsRecord saved;
  config.settings_record = [&saved](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
  config.as_root = [](const std::function<bool()>& work) { return work(); };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  Write(game / "hl2.exe", "existing-game", 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);  // prepared by an older Playden, which tightened it
  const auto mode = [](const fs::path& path) {
    struct stat info{};
    CHECK(lstat(path.c_str(), &info) == 0);
    return unsigned(info.st_mode & 07777);
  };

  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(Hl2());
  auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(220) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  CHECK(!done.refusals.count(220) && done.installs[0].state == PreparationState::kReady);

  // The mod, as an FTP client leaves it: world-writable folders and files.
  Write(game / "GInput.asi", "mod-plugin", 0666);
  Write(game / "mods/GInput.ini", "mod-settings", 0666);
  CHECK(chmod((game / "mods").c_str(), 0777) == 0);
  CHECK(chmod(game.c_str(), 0777) == 0);
  const auto mod_kept = [&] {
    CHECK(Read(game / "GInput.asi") == "mod-plugin" && Read(game / "mods/GInput.ini") == "mod-settings");
    CHECK(mode(game) == 0777 && mode(game / "mods") == 0777 && mode(game / "GInput.asi") == 0666);
    CHECK(Read(game / "hl2.exe") == "existing-game");
  };

  const auto maintain = [&host](RuntimeMaintenance action) {
    const auto before = host.Snapshot().maintenance_handled;
    host.Maintain(220, action);
    return WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60);
  };
  // A settings update republishes into the opened-up folder. One the app user can't write
  // (root's 0755 after an FTP upload; 0555 stands in for it) is opened up first.
  if (geteuid() != 0) CHECK(chmod(game.c_str(), 0555) == 0);
  saved.revision = 1;
  saved.overrides = {{"frame_limit", "30"}};
  auto result = maintain(RuntimeMaintenance::kApplySettings);
  if (!result.maintenance.at(220).ok) std::fprintf(stderr, "Apply refused: %s\n", result.maintenance.at(220).message.c_str());
  CHECK(result.maintenance.at(220).ok && result.installs[0].settings_revision == 1);
  CHECK(Read(game / "dxvk.conf").find("maxFrameRate = 30") != std::string::npos);
  mod_kept();
  // Repair passes the start check and keeps the mod.
  result = maintain(RuntimeMaintenance::kRepair);
  if (!result.maintenance.at(220).ok) std::fprintf(stderr, "Repair refused: %s\n", result.maintenance.at(220).message.c_str());
  CHECK(result.maintenance.at(220).ok);
  mod_kept();
  // Prepare again (Update) is not refused for the folder either.
  host.Prepare(Hl2());
  done = WaitFor(host, [](const RuntimeSnapshot& s) { return !s.preparing_app && s.refusals.count(220); });
  CHECK(done.refusals.at(220) == "This game is already prepared.");
  mod_kept();
  // A dxvk.conf hard-linked by hand fails the title's start check; Repair makes it a copy of its own.
  const auto dxvk = Read(game / "dxvk.conf");
  CHECK(link((game / "dxvk.conf").c_str(), (game / "dxvk-copy.conf").c_str()) == 0);
  result = maintain(RuntimeMaintenance::kRepair);
  if (!result.maintenance.at(220).ok) std::fprintf(stderr, "Repair refused: %s\n", result.maintenance.at(220).message.c_str());
  CHECK(result.maintenance.at(220).ok);
  struct stat linked{};
  CHECK(lstat((game / "dxvk.conf").c_str(), &linked) == 0 && linked.st_nlink == 1);
  CHECK(Read(game / "dxvk.conf") == dxvk && Read(game / "dxvk-copy.conf") == dxvk);
  mod_kept();
  // Play publishes newer settings first, then starts the game.
  saved.revision = 2;
  saved.overrides = {{"frame_limit", "60"}};
  host.Play(220);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  CHECK(host.Handoff() && launches.size() == 1);
  CHECK(host.Snapshot().installs[0].settings_revision == 2);
  CHECK(Read(game / "dxvk.conf").find("maxFrameRate = 60") != std::string::npos);
  mod_kept();
  host.Shutdown();
}

// A game an older Playden or kit published owned (schema 2), which the player then opened for a
// mod. With a kit that admits unowned folders, each way back republishes it unowned: the
// startup pass (route 0), or with the title busy at startup, Repair (1), a settings update (2),
// Update (3) or Play (4). Owned 0755 folders that were tightened open up again (route 0), but
// never while the publication stays owned (5: the republication is refused). Such a game
// played before, so it still plays, Repairs and Updates under its owned publication (5).
void OwnedPublicationOpenedUpRecovers(int route) {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities = {"dxvk", "offline_bottle", "per_game_title", kKitDxvkConfig, "wow64_i386"};
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    char id[37]; std::snprintf(id, sizeof(id), "00000000-0000-4000-8000-%012u", ++uuids);
    return std::string(id);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.session_data_root = fixture.root / "data";
  config.launch_title = [](const std::string&, const std::vector<std::string>&) { return TitleResult{true, 0, "launch"}; };
  GameSettingsRecord saved;
  config.settings_record = [&saved](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
  std::vector<std::string> lines;
  std::mutex lines_mutex;
  config.log = [&](const std::string& line) { std::lock_guard<std::mutex> lock(lines_mutex); lines.push_back(line); };
  const auto logged = [&](const std::string& prefix) {
    std::lock_guard<std::mutex> lock(lines_mutex);
    return std::any_of(lines.begin(), lines.end(), [&](const std::string& line) { return line.rfind(prefix, 0) == 0; });
  };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  Write(game / "hl2.exe", "existing-game", 0644);
  CHECK(chmod(game.c_str(), 0777) == 0);
  const auto metadata = fixture.root / "data/playden/games/steam-220/library/profiles/.playden-publication";
  const auto mode = [](const fs::path& path) {
    struct stat info{};
    CHECK(lstat(path.c_str(), &info) == 0);
    return unsigned(info.st_mode & 07777);
  };
  if (route == 5) saved.revision = 1;
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(Hl2());
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(220) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    CHECK(!done.refusals.count(220) && done.installs[0].state == PreparationState::kReady);
    host.Shutdown();
  }
  CHECK(Read(metadata).find("schema=2\n") != std::string::npos && mode(game) == 0755);
  Write(game / "GInput.asi", "mod-plugin", 0666);
  if (route == 5) {
    saved.revision = 0;  // older than the title's: the republication is refused
    kit.capabilities = {"dxvk", "game-root-unowned", "offline_bottle", "per_game_title", kKitDxvkConfig, "wow64_i386"};
    RuntimeHost host(config);
    CHECK(host.Start());
    WaitFor(host, Started);
    CHECK(logged("startup unowned app=220 deferred: "));
    CHECK(Read(metadata).find("schema=2\n") != std::string::npos && mode(game) == 0755);
    const auto maintain = [&host](RuntimeMaintenance action) {
      const auto before = host.Snapshot().maintenance_handled;
      host.Maintain(220, action);
      return WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60).maintenance.at(220);
    };
    const auto repaired = maintain(RuntimeMaintenance::kRepair);
    if (!repaired.ok) std::fprintf(stderr, "route 5 Repair refused: %s\n", repaired.message.c_str());
    CHECK(repaired.ok && repaired.message.find("could not be published for mods") != std::string::npos);
    const auto before = host.Snapshot().prepares_handled;
    host.Prepare(Hl2());
    const auto updated = WaitFor(host, [before](const RuntimeSnapshot& s) { return s.prepares_handled > before; }, 60);
    CHECK(updated.refusals.count(220) && updated.refusals.at(220) == "This game is already prepared.");
    host.Play(220);
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(220); }, 30);
    if (done.play_refusals.count(220)) std::fprintf(stderr, "route 5 Play refused: %s\n", done.play_refusals.at(220).c_str());
    CHECK(done.handoff_ready && host.Handoff());
    CHECK(Read(metadata).find("schema=2\n") != std::string::npos && mode(game) == 0755);
    CHECK(Read(game / "GInput.asi") == "mod-plugin");
    host.Shutdown();
    return;
  }
  if (route != 0) CHECK(chmod(game.c_str(), 0777) == 0);  // opened over FTP
  kit.capabilities = {"dxvk", "game-root-unowned", "offline_bottle", "per_game_title", kKitDxvkConfig, "wow64_i386"};
  if (route != 0) fixture.activity->store(static_cast<int>(NativeActivity::kActive));

  RuntimeHost host(config);
  CHECK(host.Start());
  WaitFor(host, Started);
  if (route == 0) {
    CHECK(logged("startup unowned app=220 republished"));
  } else {
    CHECK(logged("startup unowned app=220 waits: "));
    CHECK(Read(metadata).find("schema=2\n") != std::string::npos);
    fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
  }
  const auto maintain = [&host](RuntimeMaintenance action) {
    const auto before = host.Snapshot().maintenance_handled;
    host.Maintain(220, action);
    return WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60).maintenance.at(220);
  };
  bool played = false;
  if (route == 1 || route == 2) {
    if (route == 2) { saved.revision = 1; saved.overrides = {{"frame_limit", "30"}}; }
    const auto result = maintain(route == 1 ? RuntimeMaintenance::kRepair : RuntimeMaintenance::kApplySettings);
    if (!result.ok) std::fprintf(stderr, "route %d refused: %s\n", route, result.message.c_str());
    CHECK(result.ok);
  } else if (route == 3) {
    const auto before = host.Snapshot().prepares_handled;
    host.Prepare(Hl2());
    const auto done = WaitFor(host, [before](const RuntimeSnapshot& s) { return s.prepares_handled > before; }, 60);
    if (done.refusals.count(220)) std::fprintf(stderr, "Update refused: %s\n", done.refusals.at(220).c_str());
    if (done.refusals.count(220)) std::fprintf(stderr, "refusal: %s\n", done.refusals.at(220).c_str());
  CHECK(!done.refusals.count(220));
  } else if (route == 4) {
    host.Play(220);
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(220); }, 30);
    if (done.play_refusals.count(220)) std::fprintf(stderr, "Play refused: %s\n", done.play_refusals.at(220).c_str());
    CHECK(done.handoff_ready && host.Handoff());
    played = true;
  }
  const auto published = Read(metadata);
  CHECK(published.find("schema=3\n") != std::string::npos && published.find("game_root.unowned=1\n") != std::string::npos);
  CHECK(mode(game) == 0777 && Read(game / "GInput.asi") == "mod-plugin" && mode(game / "GInput.asi") == 0666);
  if (!played) {
    host.Play(220);
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(220); }, 30);
    if (done.play_refusals.count(220)) std::fprintf(stderr, "Play refused: %s\n", done.play_refusals.at(220).c_str());
    CHECK(done.handoff_ready && host.Handoff());
  }
  host.Shutdown();
}

// A kit without game-root-unowned (before 0.10) keeps the old rule: an owned, world-writable
// game folder is tightened to 0755 and published owned (metadata schema 2). A folder owned by
// another user is refused; that needs root to set up, so it isn't tested here.
void KitWithoutUnownedRootsKeepsTightening() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = WithoutUnownedRoots(SyntheticKit(fixture.root / "kit"));
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  config.uuid = [] { return std::optional<std::string>("00000000-0000-4000-8000-000000000001"); };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  Write(game / "hl2.exe", "existing-game", 0644);
  CHECK(chmod(game.c_str(), 0777) == 0);
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(Hl2());
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(220) ||
        (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (done.refusals.count(220)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(220).c_str());
  CHECK(!done.refusals.count(220) && done.installs[0].state == PreparationState::kReady);
  struct stat info{};
  CHECK(stat(game.c_str(), &info) == 0 && (info.st_mode & 07777) == 0755);
  const auto metadata = Read(fixture.root / "data/playden/games/steam-220/library/profiles/.playden-publication");
  CHECK(metadata.find("schema=2\n") != std::string::npos && metadata.find("game_root.unowned") == std::string::npos);
  host.Shutdown();
}

// The test kit plus what a fixture needs for preparations and settings updates.
RuntimeHostConfig DisplayConfig(Fixture& fixture, unsigned* uuids, GameSettingsRecord* saved) {
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  config.uuid = [uuids]() -> std::optional<std::string> {
    ++*uuids; return "00000000-0000-4000-8000-" + std::string(12 - std::to_string(*uuids).size(), '0') + std::to_string(*uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.settings_record = [saved](const playden::GameId&) -> std::optional<GameSettingsRecord> { return *saved; };
  return config;
}

// A kit with 120 Hz output over a title still running an earlier kit's runtime: until Update, the title's profile
// has no frame_rate (its runtime would refuse the whole profile) and Frame limit stays DXVK's. Update alone
// publishes the saved settings again for the new runtime, and an Update back onto a kit without 120 Hz output
// takes them out again.
void StaleTitleWaitsForUpdateBefore120Hz() {
  Fixture fixture;
  unsigned uuids = 0;
  GameSettingsRecord saved;
  auto config = DisplayConfig(fixture, &uuids, &saved);
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  const auto profile = fixture.root / "data/playden/games/steam-220/library/profiles/playden-steam-220.profile";
  Write(game / "hl2.exe", "existing-game", 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  {
    auto kit = SyntheticKit(fixture.root / "kit");
    kit.capabilities = {"dxvk", "offline_bottle", "per_game_title", "wow64_i386"};
    auto first = config;
    first.admit_kit = [kit](std::string*) { return std::optional<RuntimeKit>(kit); };
    RuntimeHost host(first);
    CHECK(host.Start());
    host.Prepare(Hl2());
    const auto ready = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && !s.installs.empty() && s.installs[0].state == PreparationState::kReady;
    }, 60);
    CHECK(ready.installs[0].title_current && ready.installs[0].runtime_current);
    host.Shutdown();
  }
  const auto update = [](RuntimeHost& host) {
    host.Prepare(Hl2());
    const auto result = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && !s.installs.empty() && (s.installs[0].title_current || s.refusals.count(220));
    }, 60);
    if (result.refusals.count(220)) std::fprintf(stderr, "Update refused: %s\n", result.refusals.at(220).c_str());
    CHECK(!result.refusals.count(220) && result.installs[0].runtime_current);
    return result;
  };
  {
    auto display = SyntheticKit(fixture.root / "kit-display", "native-2", "kit-1", 'c');
    display.capabilities = {"display-120hz", "dxvk", "offline_bottle", "per_game_title", "wow64_i386"};
    auto second = config;
    second.admit_kit = [display](std::string*) { return std::optional<RuntimeKit>(display); };
    RuntimeHost host(second);
    CHECK(host.Start());
    const auto started = WaitFor(host, Started);
    CHECK(!started.installs[0].title_current && !started.installs[0].runtime_current);
    saved.revision = 1;
    saved.overrides = {{"refresh", "120"}, {"frame_limit", "60"}};
    const auto before = host.Snapshot().maintenance_handled;
    host.Maintain(220, RuntimeMaintenance::kApplySettings);
    const auto applied = WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60);
    if (!applied.maintenance.at(220).ok) std::fprintf(stderr, "stale apply: %s\n", applied.maintenance.at(220).message.c_str());
    CHECK(applied.maintenance.at(220).ok && applied.installs[0].settings_revision == 1);
    CHECK(Read(profile).find("frame_rate") == std::string::npos && Read(profile).find("refresh") == std::string::npos);
    CHECK(Read(game / "dxvk.conf").find("dxgi.maxFrameRate = 60") != std::string::npos);
    // Update alone rewrites them for the new runtime: the display paces the cap, DXVK no longer does.
    const auto updated = update(host);
    CHECK(updated.installs[0].settings_revision == 1);
    CHECK(Read(profile).find("\nrefresh = 120\nframe_rate = 60\n") != std::string::npos);
    CHECK(!fs::exists(game / "dxvk.conf") || Read(game / "dxvk.conf").find("maxFrameRate") == std::string::npos);
    host.Shutdown();
  }
  // Back to a kit revision without 120 Hz output: Update takes frame_rate out again, and DXVK caps the game.
  auto older = SyntheticKit(fixture.root / "kit-older", "native-3", "kit-1", 'e');
  older.capabilities = {"dxvk", "offline_bottle", "per_game_title", "wow64_i386"};
  config.admit_kit = [older](std::string*) { return std::optional<RuntimeKit>(older); };
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(!WaitFor(host, Started).installs[0].runtime_current);
    update(host);
    CHECK(Read(profile).find("frame_rate") == std::string::npos && Read(profile).find("refresh") == std::string::npos);
    CHECK(Read(game / "dxvk.conf").find("dxgi.maxFrameRate = 60") != std::string::npos);
    host.Shutdown();
  }
  // Title files that match the kit but runtime artifacts bound from another build: not this kit's runtime.
  const auto installs = fixture.root / "data/runtime-state/installs.json";
  auto records = Read(installs);
  const auto runtime_hash = *HashArtifactFile(fixture.root / "kit-older/runtime/wine/rev/lib/core.prx");
  const auto at = records.find(runtime_hash);
  CHECK(at != std::string::npos);
  records.replace(at, runtime_hash.size(), std::string(runtime_hash.size(), runtime_hash[0] == 'f' ? '0' : 'f'));
  Write(installs, records, static_cast<unsigned>(fs::status(installs).permissions()) & 0777u);
  RuntimeHost host(config);
  CHECK(host.Start());
  const auto mismatched = WaitFor(host, Started);
  CHECK(mismatched.installs.size() == 1 && mismatched.installs[0].title_current && !mismatched.installs[0].runtime_current);
  host.Shutdown();
}

// Prepares HL2 on a kit without 120 Hz output and publishes saved 120 Hz settings there (revision 1), then returns
// the kit with 120 Hz output that the title is not updated to yet.
RuntimeKit PrepareStaleFor120Hz(Fixture& fixture, RuntimeHostConfig config, GameSettingsRecord* saved) {
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  Write(game / "hl2.exe", "existing-game", 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities = {"dxvk", "offline_bottle", "per_game_title", "wow64_i386"};
  config.admit_kit = [kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  RuntimeHost host(config);
  CHECK(host.Start());
  host.Prepare(Hl2());
  WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && s.installs[0].state == PreparationState::kReady;
  }, 60);
  saved->revision = 1;
  saved->overrides = {{"refresh", "120"}, {"frame_limit", "60"}};
  const auto before = host.Snapshot().maintenance_handled;
  host.Maintain(220, RuntimeMaintenance::kApplySettings);
  const auto applied = WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60);
  CHECK(applied.maintenance.at(220).ok && applied.installs[0].settings_revision == 1);
  host.Shutdown();
  auto display = SyntheticKit(fixture.root / "kit-display", "native-2", "kit-1", 'c');
  display.capabilities = {"display-120hz", "dxvk", "offline_bottle", "per_game_title", "wow64_i386"};
  return display;
}

RuntimeSnapshot UpdateHl2(RuntimeHost& host) {
  const auto before = host.Snapshot().prepares_handled;
  host.Prepare(Hl2());
  return WaitFor(host, [before](const RuntimeSnapshot& s) { return s.prepares_handled > before && !s.preparing_app; }, 60);
}

// An Update that fails after the title was refreshed (here its start check) is finished by the next Update, even
// though the title is current by then, after a Playden restart in between.
void UpdateFinishesAFailedRepublish() {
  Fixture fixture;
  unsigned uuids = 0;
  GameSettingsRecord saved;
  auto config = DisplayConfig(fixture, &uuids, &saved);
  const auto display = PrepareStaleFor120Hz(fixture, config, &saved);
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  const auto profile = fixture.root / "data/playden/games/steam-220/library/profiles/playden-steam-220.profile";
  config.admit_kit = [display](std::string*) { return std::optional<RuntimeKit>(display); };
  // A dxvk.conf Playden did not write: the title fails its start check after the refresh.
  const auto published_config = Read(game / "dxvk.conf");
  Write(game / "dxvk.conf", "dxgi.maxFrameRate = 50\n", 0644);
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    const auto failed = UpdateHl2(host);
    CHECK(failed.refusals.count(220) && failed.installs[0].runtime_current);
    CHECK(Read(profile).find("frame_rate") == std::string::npos);
    host.Shutdown();
  }
  Write(game / "dxvk.conf", published_config, 0644);
  const auto transactions = uuids;
  RuntimeHost host(config);
  CHECK(host.Start());
  const auto started = WaitFor(host, Started);
  CHECK(started.installs[0].title_current);
  const auto done = UpdateHl2(host);
  if (done.refusals.count(220)) std::fprintf(stderr, "Second Update refused: %s\n", done.refusals.at(220).c_str());
  CHECK(!done.refusals.count(220) && !done.installs[0].recovery_pending && done.installs[0].settings_revision == 1);
  CHECK(Read(profile).find("\nrefresh = 120\nframe_rate = 60\n") != std::string::npos);
  // One publication in all: either the saved request resumed, or a new one when the first left none behind.
  CHECK(uuids - transactions <= 1);
  // Another Update has nothing left to publish.
  const auto again_transactions = uuids;
  const auto again = UpdateHl2(host);
  CHECK(again.refusals.count(220) && again.refusals.at(220) == "This game is already prepared.");
  CHECK(uuids == again_transactions && !again.installs[0].recovery_pending);
  host.Shutdown();
}

// Without the game's saved settings (missing or unreadable), Update publishes nothing: Playden defaults would replace
// what the title has.
void UpdateWithoutSavedSettingsKeepsThePublication() {
  Fixture fixture;
  unsigned uuids = 0;
  GameSettingsRecord saved;
  auto config = DisplayConfig(fixture, &uuids, &saved);
  const auto display = PrepareStaleFor120Hz(fixture, config, &saved);
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  const auto profile = fixture.root / "data/playden/games/steam-220/library/profiles/playden-steam-220.profile";
  const auto published = Read(profile);
  const auto config_before = Read(game / "dxvk.conf");
  config.admit_kit = [display](std::string*) { return std::optional<RuntimeKit>(display); };
  config.settings_record = [](const playden::GameId&) -> std::optional<GameSettingsRecord> { return std::nullopt; };
  const auto transactions = uuids;
  RuntimeHost host(config);
  CHECK(host.Start());
  const auto done = UpdateHl2(host);
  CHECK(!done.refusals.count(220) && done.installs[0].runtime_current && done.installs[0].settings_revision == 1);
  CHECK(uuids == transactions && Read(profile) == published && Read(game / "dxvk.conf") == config_before);
  host.Shutdown();
}

// 120 Hz output and Frame limit 120 chosen while the title still runs the older runtime: saving them publishes nothing
// that runtime would refuse (no refresh, no frame_rate, and no DXVK cap at 120), and the Update before Play publishes
// them for the kit's runtime, so that same launch runs at 120 Hz.
void StaleTitleKeeps120HzChoicesForUpdate() {
  Fixture fixture;
  unsigned uuids = 0;
  GameSettingsRecord saved;
  auto config = DisplayConfig(fixture, &uuids, &saved);
  const auto display = PrepareStaleFor120Hz(fixture, config, &saved);
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  const auto profile = fixture.root / "data/playden/games/steam-220/library/profiles/playden-steam-220.profile";
  config.admit_kit = [display](std::string*) { return std::optional<RuntimeKit>(display); };
  RuntimeHost host(config);
  CHECK(host.Start());
  const auto started = WaitFor(host, Started);
  CHECK(!started.installs[0].title_current && !started.installs[0].runtime_current);
  saved.revision = 2;
  saved.overrides = {{"refresh", "120"}, {"frame_limit", "120"}};
  const auto before = host.Snapshot().maintenance_handled;
  host.Maintain(220, RuntimeMaintenance::kApplySettings);
  const auto applied = WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60);
  if (!applied.maintenance.at(220).ok) std::fprintf(stderr, "stale apply: %s\n", applied.maintenance.at(220).message.c_str());
  CHECK(applied.maintenance.at(220).ok && applied.installs[0].settings_revision == 2);
  CHECK(Read(profile).find("frame_rate") == std::string::npos && Read(profile).find("refresh") == std::string::npos);
  CHECK(!fs::exists(game / "dxvk.conf") || Read(game / "dxvk.conf").find("maxFrameRate") == std::string::npos);
  const auto updated = UpdateHl2(host);
  if (updated.refusals.count(220)) std::fprintf(stderr, "Update refused: %s\n", updated.refusals.at(220).c_str());
  CHECK(!updated.refusals.count(220) && updated.installs[0].title_current && updated.installs[0].runtime_current);
  CHECK(updated.installs[0].settings_revision == 2);
  CHECK(Read(profile).find("\nrefresh = 120\nframe_rate = 120\n") != std::string::npos);
  CHECK(!fs::exists(game / "dxvk.conf") || Read(game / "dxvk.conf").find("maxFrameRate") == std::string::npos);
  host.Shutdown();
}

// A game prepared on a kit with 120 Hz output publishes its 120 Hz settings with the first profile.
void FreshPrepareOn120HzKitPublishesIt() {
  Fixture fixture;
  unsigned uuids = 0;
  GameSettingsRecord saved;
  saved.overrides = {{"refresh", "120"}, {"frame_limit", "40"}};
  auto config = DisplayConfig(fixture, &uuids, &saved);
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  Write(game / "hl2.exe", "existing-game", 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities = {"display-120hz", "dxvk", "offline_bottle", "per_game_title", "wow64_i386"};
  config.admit_kit = [kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  RuntimeHost host(config);
  CHECK(host.Start());
  host.Prepare(Hl2());
  const auto ready = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(220) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  CHECK(!ready.refusals.count(220) && ready.installs[0].runtime_current);
  const auto profile = Read(fixture.root / "data/playden/games/steam-220/library/profiles/playden-steam-220.profile");
  CHECK(profile.find("\nrefresh = 120\nframe_rate = 40\n") != std::string::npos);
  host.Shutdown();
}

// A kit respin while a settings update waits for recovery (#5): the title is still this
// install's, so Update first finishes the saved update, and the title only reports that
// it needs Update (not current) until a second Update refreshes it.
void KitRespinKeepsWaitingSettingsUpdate() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  bool loosen_next = false;  // interrupts the next armed update before its capture
  config.log = [&loosen_next, game](const std::string& line) {
    if (loosen_next && line.rfind("settings update request", 0) == 0 && line.find(" state=0 ") != std::string::npos) {
      loosen_next = false;
      CHECK(chmod(game.c_str(), 0777) == 0);
    }
  };
  GameSettingsRecord saved;
  config.settings_record = [&saved](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
  Write(game / "hl2.exe", "existing-game", 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  {
    auto kit = SyntheticKit(fixture.root / "kit");
    kit.capabilities = {"dxvk", "offline_bottle", "per_game_title", kKitDxvkConfig, "wow64_i386"};
    auto first = config;
    first.admit_kit = [kit](std::string*) { return std::optional<RuntimeKit>(kit); };
    RuntimeHost host(first);
    CHECK(host.Start());
    host.Prepare(Hl2());
    const auto ready = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && !s.installs.empty() && s.installs[0].state == PreparationState::kReady;
    }, 60);
    CHECK(ready.installs[0].title_current);
    saved.revision = 1;
    saved.overrides = {{"frame_limit", "30"}};
    loosen_next = true;
    const auto before = host.Snapshot().maintenance_handled;
    host.Maintain(220, RuntimeMaintenance::kApplySettings);
    const auto interrupted = WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60);
    CHECK(!interrupted.maintenance.at(220).ok && interrupted.installs[0].recovery_pending);
    host.Shutdown();
  }
  CHECK(chmod(game.c_str(), 0755) == 0);
  auto respun = SyntheticKit(fixture.root / "kit-respun", "native-2", "kit-1", 'c');
  respun.capabilities = {"dxvk", "offline_bottle", "per_game_title", kKitDxvkConfig, "wow64_i386"};
  config.admit_kit = [respun](std::string*) { return std::optional<RuntimeKit>(respun); };
  RuntimeHost host(config);
  CHECK(host.Start());
  const auto started = WaitFor(host, Started);
  CHECK(!started.installs[0].title_current && started.installs[0].recovery_pending);
  host.Prepare(Hl2());
  auto result = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && (!s.installs[0].recovery_pending || s.refusals.count(220));
  }, 60);
  if (result.refusals.count(220)) std::fprintf(stderr, "Resume after respin refused: %s\n", result.refusals.at(220).c_str());
  CHECK(!result.refusals.count(220) && result.installs[0].settings_revision == 1);
  CHECK(Read(game / "dxvk.conf").find("maxFrameRate = 30") != std::string::npos);
  CHECK(!result.installs[0].title_current);  // needs Update, not recovery
  host.Prepare(Hl2());
  result = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && (s.installs[0].title_current || s.refusals.count(220));
  }, 60);
  CHECK(!result.refusals.count(220) && result.installs[0].title_current);
  CHECK(Read(fixture.root / "data/homebrew/FAKE78001/eboot.bin") == "native-2");
  host.Shutdown();
}

// Uninstall removes the game's PS5 title: the title folder leaves ShadowMount's
// scan root, the title is unregistered through the remover, the bottle is kept
// (or deleted on request) and the record goes once the console no longer lists
// the title. Every step is journaled and continues after a failure or restart.
// A game installed again on another drive (its uninstall stopped part way and left the title):
// Prepare removes the old title, keeping its saves, and prepares the game where it is now.
void PreparesGameInstalledAgainElsewhere() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-0000000000") + (uuids < 10 ? "0" : "") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.removal_confirm_polls = 3;
  config.removal_poll_interval = std::chrono::milliseconds(1);
  std::vector<std::string> removed_titles;
  bool remover_works = false;  // silent at first: the console never confirms
  config.unregister_title = [&fixture, &removed_titles, &remover_works](const std::string& title, const std::string&) {
    removed_titles.push_back(title);
    if (!remover_works) return TitleRemoverResult{true, std::nullopt, "no answer"};
    fixture.registered = false; fixture.submitted = false;
    return TitleRemoverResult{true, 0, "answered"};
  };
  Write(fixture.root / "data/homebrew/FAKE77031/games/220/hl2.exe", "existing-game", 0644);
  const auto bottle = fixture.root / "data/playden/games/steam-220";
  const auto save = fs::path("library/prefixes/game/drive_c/users/steamuser/AppData/Roaming/Game/save.dat");
  const auto prepare = [](RuntimeHost& host, const RuntimePrepareRequest& request) {
    const auto before = host.Snapshot().prepares_handled;
    host.Prepare(request);
    const auto done = WaitFor(host, [before](const RuntimeSnapshot& s) {
      return !s.preparing_app && s.prepares_handled > before;
    }, 60);
    if (done.refusals.count(220)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(220).c_str());
    return done;
  };
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  auto first = prepare(host, Hl2());
  CHECK(!first.refusals.count(220) && first.installs.size() == 1 &&
        first.installs[0].install_path == "/data/homebrew/FAKE77031/games/220");
  Write(bottle / save, "player-save", 0600);
  // The player gave the title an icon, a background and a name with ArtSwap (#213): each original is kept as
  // <file>.old, and every language's titleName is set in a param.json printed again.
  const auto title = fixture.root / "data/homebrew" / first.installs[0].title_id / "sce_sys";
  const auto playden_param = Read(title / "param.json");
  auto custom_param = playden_param;
  for (std::size_t at = 0; (at = custom_param.find("\n  ", at)) != std::string::npos;) custom_param.replace(at, 3, "\n\t");
  const std::string name_key = "\"titleName\":";
  const auto name_at = custom_param.find("\"", custom_param.find(name_key) + name_key.size()) + 1;
  custom_param.replace(name_at, custom_param.find("\"\n", name_at) - name_at, "HL2: My Edition");
  CHECK(custom_param.find("HL2: My Edition") != std::string::npos && custom_param != playden_param);
  fs::rename(title / "param.json", title / "param.json.old");
  Write(title / "param.json", custom_param, 0666);
  fs::rename(title / "icon0.png", title / "icon0.png.old");
  Write(title / "icon0.png", "steamgriddb-icon", 0666);
  Write(title / "pic0.dds", "steamgriddb-background", 0666);
  // Play from Playden: the game is Ready, nothing is updated, and the art stays.
  const auto registrations = fixture.registry_mutations;
  const auto played = prepare(host, Hl2());
  CHECK(played.refusals.count(220) && played.refusals.at(220) == "This game is already prepared.");
  CHECK(played.installs[0].title_current && played.installs[0].runtime_current);
  CHECK(Read(title / "icon0.png") == "steamgriddb-icon" && Read(title / "param.json") == custom_param);
  CHECK(Read(title / "pic0.dds") == "steamgriddb-background" && fixture.registry_mutations == registrations);
  // The download went away with an uninstall that stopped; the game is on the USB drive now.
  fs::remove_all(fixture.root / "data/homebrew/FAKE77031/games/220");
  auto elsewhere = Hl2();
  elsewhere.install_path = "/mnt/usb0/playden/games/220";
  elsewhere.volume_id = "usb0";
  // Not there yet: nothing is removed.
  auto refused = prepare(host, elsewhere);
  CHECK(refused.refusals.count(220) && refused.refusals.at(220).find("missing") != std::string::npos);
  CHECK(removed_titles.empty() && refused.installs.size() == 1);
  const auto usb = fixture.root / "mnt/usb0/playden/games/220";
  Write(usb / "hl2.exe", "existing-game", 0644);
  for (const auto& folder : {fixture.root / "mnt", fixture.root / "mnt/usb0", fixture.root / "mnt/usb0/playden",
                             fixture.root / "mnt/usb0/playden/games", usb})
    CHECK(chmod(folder.c_str(), 0755) == 0);
  // The console doesn't confirm the old title is gone: the move waits, recorded as a move, so the
  // game page offers to finish it rather than an uninstall.
  const auto stopped = prepare(host, elsewhere);
  CHECK(stopped.refusals.count(220) && stopped.refusals.at(220).find("Play tries again") != std::string::npos);
  CHECK(stopped.installs.size() == 1 && stopped.installs[0].state == PreparationState::kRemoving &&
        stopped.installs[0].moving);
  remover_works = true;
  const auto moved = prepare(host, elsewhere);
  CHECK(!moved.refusals.count(220) && moved.installs.size() == 1 && !moved.installs[0].moving);
  CHECK(moved.installs[0].install_path == "/mnt/usb0/playden/games/220");
  CHECK(removed_titles.size() == 2 && removed_titles[1] == first.installs[0].title_id);
  CHECK(Read(bottle / save) == "player-save" && moved.kept_bottles.empty());
  // The move brought the saves back and says so in the bottle.
  CHECK(fs::exists(bottle / ".playden-saves-restored"));
  // The new title has the player's art, with its name in Playden's own parameters, and is current.
  const auto moved_title = fixture.root / "data/homebrew" / moved.installs[0].title_id / "sce_sys";
  CHECK(Read(moved_title / "icon0.png") == "steamgriddb-icon" && Read(moved_title / "pic0.dds") == "steamgriddb-background");
  CHECK(Read(moved_title / "icon0.png.old") == "kit-icon" && Read(moved_title / "param.json.old") == playden_param);
  CHECK(Read(moved_title / "param.json").find("\"titleName\": \"HL2: My Edition\"") != std::string::npos);
  CHECK(moved.installs[0].title_current);
  // A kept copy whose saves never came back (a preparation stopped before that, so no mark): an
  // uninstall keeping saves leaves it as it is and sets the newer bottle aside beside it.
  fs::remove(bottle / ".playden-saves-restored");
  const auto kept = fixture.root / "data/playden/games/steam-220.kept";
  Write(kept / save, "original-save", 0600);
  // The bottle set aside stays whole, its Windows folder too (#1450 trims only a bottle that becomes the kept copy).
  const auto system_file = fs::path("library/prefixes/game/drive_c/windows/system32/kernel32.dll");
  Write(bottle / system_file, "kernel32", 0644);
  const auto before = host.Snapshot().removals_handled;
  host.Remove(220, false);
  const auto removed = WaitFor(host, [before](const RuntimeSnapshot& s) { return s.removals_handled > before; }, 30);
  CHECK(!removed.removal_failures.count(220) && removed.installs.empty());
  CHECK(Read(kept / save) == "original-save" && !fs::exists(bottle));
  bool aside = false;
  for (const auto& entry : fs::directory_iterator(fixture.root / "data/playden/games"))
    aside |= entry.path().filename().string().rfind("steam-220.set-aside-", 0) == 0 &&
             Read(entry.path() / save) == "player-save" && Read(entry.path() / system_file) == "kernel32";
  CHECK(aside);
  host.Shutdown();
}

// A game from another store gets its Steamworks app ID from its own steam_appid.txt (the program's folder,
// then the game folder), else from Game settings, else none (it keeps its own Steam DLL). Its runtime number
// is never one, the account follows the Steam session, and Playden's own steam_appid.txt never stands in for
// the game's.
// #1433: an imported folder that ships a Steam emulator Playden knows (gbe_fork's own build is one of its retired pins),
// with no .orig beside it, finishes setup with that DLL as it is, in the game's mode and in emulation.
void LocalGameShipsSteamEmulator() {
  const auto local = playden::GameId::Local("0f8fad5b-d9cb-469f-a165-70867728950e");
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-0000000000") + (uuids < 10 ? "0" : "") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.steamworks_dir = (fs::path(g_runtime_dir) / "steamworks").string();
  std::mutex log_mutex;
  std::vector<std::string> lines;
  config.log = [&](const std::string& line) { std::lock_guard<std::mutex> lock(log_mutex); lines.push_back(line); };
  const auto logged = [&](const std::string& prefix) {
    std::lock_guard<std::mutex> lock(log_mutex);
    return std::any_of(lines.begin(), lines.end(), [&](const std::string& line) { return line.rfind(prefix, 0) == 0; });
  };
  std::mutex settings_mutex;
  GameSettingsRecord saved;
  config.settings_record = [&](const playden::GameId& game) -> std::optional<GameSettingsRecord> {
    std::lock_guard<std::mutex> lock(settings_mutex);
    CHECK(game == local);
    return saved;
  };
  const auto set_field = [&](std::uint32_t app) { std::lock_guard<std::mutex> lock(settings_mutex); saved.steam_app_id = app; };
  const auto game = fixture.root / "data/playden-import/Imported";
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(game / "Bin/Game.exe", pe, 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  const auto emulator = Read(fs::path(g_runtime_dir) / "steamworks/steam_api64.dll");
  Write(game / "Bin/steam_api64.dll", emulator, 0644);
  const auto settings_app = [&] { return Read(game / "Bin/steam_settings/steam_appid.txt"); };

  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  const auto number = *host.RuntimeNumberFor(local);
  CHECK(number >= 0xF0000000u);
  // No steam_appid.txt and no app ID in Game settings: no emulation, the game's own DLL stays. No Steam
  // session is needed for any of it.
  RuntimePrepareRequest request{number, "/data/playden-import/Imported", "internal", "Imported"};
  request.launches = {{"", "", "Bin/Game.exe", "", ""}};
  request.game = local;
  host.Prepare(request);
  const auto ready = WaitFor(host, [number](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(number) ||
        (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (ready.refusals.count(number)) std::fprintf(stderr, "Prepare refused: %s\n", ready.refusals.at(number).c_str());
  CHECK(!ready.refusals.count(number) && ready.installs.size() == 1);
  CHECK(Read(game / "Bin/steam_api64.dll") == emulator && !fs::exists(game / "Bin/steam_api64.dll.orig"));
  CHECK(ready.steamworks_apps.at(number) == SteamworksAppView{});
  CHECK(logged("steamworks app=" + std::to_string(number) + " steam_app_id=- source=none"));
  CHECK(logged("steamworks app=" + std::to_string(number) + " mode=game found=1 changed=- shipped_emulator=Bin/steam_api64.dll"));
  // Emulation with an app ID from Game settings: the shipped emulator stays and gets Playden's settings.
  set_field(4000);
  const auto before = host.Snapshot().maintenance_handled;
  host.Maintain(number, RuntimeMaintenance::kApplySettings);
  const auto done = WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; });
  if (!done.maintenance.at(number).ok) std::fprintf(stderr, "Apply: %s\n", done.maintenance.at(number).message.c_str());
  CHECK(done.maintenance.at(number).ok);
  CHECK(Read(game / "Bin/steam_api64.dll") == emulator && !fs::exists(game / "Bin/steam_api64.dll.orig"));
  CHECK(settings_app() == "4000");
  CHECK(logged("steamworks app=" + std::to_string(number) + " mode=emulate found=1 changed=- shipped_emulator=Bin/steam_api64.dll"));
  host.Shutdown();
}

void LocalGameSteamworksAppId() {
  const auto local = playden::GameId::Local("0f8fad5b-d9cb-469f-a165-70867728950e");
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities.push_back(kKitHelperProcess);  // Steam features = Online, at the end
  kit.capabilities.push_back(kKitEnvironment);    // and Environment variables with it
  std::sort(kit.capabilities.begin(), kit.capabilities.end());
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-0000000000") + (uuids < 10 ? "0" : "") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.steamworks_dir = (fs::path(g_runtime_dir) / "steamworks").string();
  std::mutex log_mutex;
  std::vector<std::string> lines;
  config.log = [&](const std::string& line) { std::lock_guard<std::mutex> lock(log_mutex); lines.push_back(line); };
  const auto logged = [&](const std::string& prefix) {
    std::lock_guard<std::mutex> lock(log_mutex);
    return std::any_of(lines.begin(), lines.end(), [&](const std::string& line) { return line.rfind(prefix, 0) == 0; });
  };
  std::mutex settings_mutex;
  GameSettingsRecord saved;
  config.settings_record = [&](const playden::GameId& game) -> std::optional<GameSettingsRecord> {
    std::lock_guard<std::mutex> lock(settings_mutex);
    CHECK(game == local);
    return saved;
  };
  const auto set_field = [&](std::uint32_t app) { std::lock_guard<std::mutex> lock(settings_mutex); saved.steam_app_id = app; };
  const auto game = fixture.root / "data/playden-import/Imported";
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(game / "Bin/Game.exe", pe, 0644);
  const std::string own_api = pe + std::string("\0SteamUser021\0", 14);
  Write(game / "Bin/steam_api64.dll", own_api, 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  const auto emulator = Read(fs::path(g_runtime_dir) / "steamworks/steam_api64.dll");
  const auto settings_app = [&] { return Read(game / "Bin/steam_settings/steam_appid.txt"); };
  const auto account = [&] {
    const auto user = Read(game / "Bin/steam_settings/configs.user.ini");
    const auto at = user.find("account_name=");
    return at == std::string::npos ? std::string() : user.substr(at + 13, user.find('\n', at) - at - 13);
  };

  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  const auto number = *host.RuntimeNumberFor(local);
  CHECK(number >= 0xF0000000u);
  // No steam_appid.txt and no app ID in Game settings: no emulation, the game's own DLL stays. No Steam
  // session is needed for any of it.
  RuntimePrepareRequest request{number, "/data/playden-import/Imported", "internal", "Imported"};
  request.launches = {{"", "", "Bin/Game.exe", "", ""}};
  request.game = local;
  host.Prepare(request);
  const auto ready = WaitFor(host, [number](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(number) ||
        (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (ready.refusals.count(number)) std::fprintf(stderr, "Prepare refused: %s\n", ready.refusals.at(number).c_str());
  CHECK(!ready.refusals.count(number) && ready.installs.size() == 1);
  CHECK(Read(game / "Bin/steam_api64.dll") == own_api && !fs::exists(game / "Bin/steam_api64.dll.orig"));
  CHECK(ready.steamworks_apps.at(number) == SteamworksAppView{});
  CHECK(logged("steamworks app=" + std::to_string(number) + " steam_app_id=- source=none"));
  CHECK(logged("steamworks app=" + std::to_string(number) + " mode=game found=1 changed=-"));

  // Each call applies the saved settings again, as Play does before the game starts.
  const auto apply = [&]() {
    const auto before = host.Snapshot().maintenance_handled;
    host.Maintain(number, RuntimeMaintenance::kApplySettings);
    const auto done = WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; });
    if (!done.maintenance.at(number).ok) std::fprintf(stderr, "Apply: %s\n", done.maintenance.at(number).message.c_str());
    CHECK(done.maintenance.at(number).ok);
    return done.steamworks_apps.at(number);
  };
  using Source = SteamworksAppView::Source;
  // The app ID from Game settings only: emulated with it, signed out (the emulator's default account).
  // No steam_appid.txt of Playden's beside the DLL; the emulator's own copy has the app ID.
  set_field(4000);
  CHECK((apply() == SteamworksAppView{4000, Source::kSettings, false}));
  CHECK(Read(game / "Bin/steam_api64.dll") == emulator && Read(game / "Bin/steam_api64.dll.orig") == own_api);
  CHECK(settings_app() == "4000" && !fs::exists(game / "Bin/steam_appid.txt") && account() == "Playden");
  // A new app ID in Game settings reaches the emulator.
  set_field(4001);
  CHECK((apply() == SteamworksAppView{4001, Source::kSettings, false}) && settings_app() == "4001");
  // Signed in, the emulator names the account; signed out again, the default.
  host.SetSteamAccount("player", 76561198000000001ull);
  apply();
  CHECK(account() == "player");
  host.SetSteamAccount({}, 0);
  apply();
  CHECK(account() == "Playden");
  // The game's own file in its folder wins over Game settings, which shows as overridden.
  Write(game / "steam_appid.txt", "99700\n", 0644);
  CHECK((apply() == SteamworksAppView{99700, Source::kGameFile, true}) && settings_app() == "99700");
  CHECK(Read(game / "steam_appid.txt") == "99700\n");  // the game's own stays
  // One in the program's folder comes first; whitespace around the number is fine.
  Write(game / "Bin/steam_appid.txt", " 99701\r\n", 0644);
  CHECK((apply() == SteamworksAppView{99701, Source::kGameFile, true}) && settings_app() == "99701");
  CHECK(Read(game / "Bin/steam_appid.txt") == " 99701\r\n");
  // A malformed one (a leading zero, words, zero, beyond 32 bits) is not an app ID: the next place is asked.
  for (const char* malformed : {"099701", "app 99701", "0", "4294967296", "-5", ""}) {
    Write(game / "Bin/steam_appid.txt", malformed, 0644);
    CHECK((apply() == SteamworksAppView{99700, Source::kGameFile, true}));
  }
  // The same app ID as Game settings is no conflict.
  set_field(99700);
  CHECK((apply() == SteamworksAppView{99700, Source::kGameFile, false}));
  // Neither a file nor the field: the game's own Steam DLL comes back.
  fs::remove(game / "steam_appid.txt");
  set_field(0);
  CHECK(apply() == SteamworksAppView{});
  CHECK(Read(game / "Bin/steam_api64.dll") == own_api);
  CHECK(logged("steamworks app=" + std::to_string(number) + " mode=game found=1 changed=Bin/steam_api64.dll"));
  // The runtime number never reached the emulator.
  {
    std::lock_guard<std::mutex> lock(log_mutex);
    CHECK(std::none_of(lines.begin(), lines.end(), [&](const std::string& line) {
      return line.find("steam_app_id=" + std::to_string(number)) != std::string::npos;
    }));
  }

  // Offline emulation, game's library: the game's own DLL stays where it is, gbe_fork's client goes in the bottle with
  // its settings, and the bottle's user.reg names it as a running Steam would. Any other mode takes those values away.
  fs::path bottle;
  for (const auto& entry : fs::recursive_directory_iterator(fixture.root / "data/playden/games"))
    if (entry.path().filename() == "user.reg" && entry.path().parent_path().filename() == "game")
      bottle = entry.path().parent_path();
  CHECK(!bottle.empty());
  const auto client = bottle / "drive_c/playden/steamclient";
  const auto set_features = [&](const char* value) {
    std::lock_guard<std::mutex> lock(settings_mutex);
    saved.overrides["steam_features"] = value;
  };
  host.SetSteamAccount("player", 76561198000000001ull);
  set_field(4000);
  set_features("steamclient");
  apply();
  CHECK(Read(game / "Bin/steam_api64.dll") == own_api && !fs::exists(game / "Bin/steam_settings/steamclient64.dll"));
  CHECK(Read(client / "steamclient64.dll") == Read(fs::path(g_runtime_dir) / "steamworks/steamclient64.dll"));
  CHECK(Read(client / "steamclient.dll") == Read(fs::path(g_runtime_dir) / "steamworks/steamclient.dll"));
  CHECK(Read(client / "steam_settings/steam_appid.txt") == "4000");
  CHECK(Read(client / "steam_settings/configs.user.ini").find("account_name=player\n") != std::string::npos);
  // Another store's game gets no steam_appid.txt of Playden's in its folder, as with the Steam host: the (empty) one
  // above stays as it is, and none appears in the game folder.
  CHECK(Read(game / "Bin/steam_appid.txt").empty() && !fs::exists(game / "steam_appid.txt"));
  auto reg = Read(bottle / "user.reg");
  CHECK(reg.find("[Software\\\\Valve\\\\Steam\\\\ActiveProcess]") != std::string::npos);
  CHECK(reg.find("\"pid\"=dword:00000020\n") != std::string::npos);
  CHECK(reg.find("\"SteamClientDll64\"=\"C:\\\\playden\\\\steamclient\\\\steamclient64.dll\"\n") != std::string::npos);
  CHECK(reg.find("\"SteamClientDll\"=\"C:\\\\playden\\\\steamclient\\\\steamclient.dll\"\n") != std::string::npos);
  CHECK(reg.find("\"ActiveUser\"=dword:025e4c01\n") != std::string::npos);
  CHECK(reg.find("\"SteamPath\"=\"C:\\\\playden\\\\steamclient\"\n") != std::string::npos);
  CHECK(logged("steamworks app=" + std::to_string(number) + " mode=steamclient found=1 changed=- client=written"));
  // The next start finds the client in place.
  apply();
  CHECK(logged("steamworks app=" + std::to_string(number) + " mode=steamclient found=1 changed=- client=kept"));
  // Workshop items (#856): the ones turned on, whose folder is in the bottle, reach gbe_fork as mods.json beside the
  // client, or beside the emulated DLL; any other mode takes Playden's file away.
  {
    const auto workshop = bottle / "drive_c/Program Files (x86)/Steam/steamapps/workshop";
    Write(workshop / "content/4000/111/mod.pck", "pck", 0644);
    Write(workshop / "content/4000/222/mod.pck", "pck", 0644);
    Write(workshop / ".playden-workshop-4000",
          "item=111,5,1700000000,2048,on,A \"quoted\" mod\nitem=222,6,1700000001,10,off,Off mod\n"
          "item=333,7,1700000002,10,on,Not downloaded\n", 0644);
    const auto client_mods = client / "steam_settings/mods.json";
    const auto game_mods = game / "Bin/steam_settings/mods.json";
    apply();
    auto text = Read(client_mods);
    CHECK(text.find("\"111\": {") != std::string::npos && text.find("\"title\": \"A \\\"quoted\\\" mod\"") != std::string::npos);
    CHECK(text.find("C:\\\\Program Files (x86)\\\\Steam\\\\steamapps\\\\workshop\\\\content\\\\4000\\\\111\"") !=
          std::string::npos);
    CHECK(text.find("\"222\"") == std::string::npos && text.find("\"333\"") == std::string::npos);
    CHECK(fs::exists(client / "steam_settings/.playden-mods") && !fs::exists(game_mods));
    CHECK(logged("steamworks app=" + std::to_string(number) +
                 " workshop mods mode=steamclient items=1 missing=1 hand_placed=0 written=1"));
    // Emulation: beside the game's DLL, and gone from the client's folder.
    set_features("emulate");
    apply();
    CHECK(Read(game_mods) == text && !fs::exists(client_mods) && !fs::exists(client / "steam_settings/.playden-mods"));
    CHECK(fs::exists(game / "Bin/steam_settings/.playden-mods"));
    // A hand-placed folder in the emulator's settings stays listed beside the items.
    fs::create_directories(game / "Bin/steam_settings/mods/987");
    apply();
    CHECK(Read(game_mods).find("\"987\": {}") != std::string::npos);
    // A state file Playden can't read hands over nothing; the game still starts.
    Write(workshop / ".playden-workshop-4000", "not a state file\n", 0644);
    apply();
    CHECK(!fs::exists(game_mods) && fs::is_directory(game / "Bin/steam_settings/mods/987"));
    CHECK(logged("steamworks app=" + std::to_string(number) +
                 " workshop mods mode=emulate items=0 missing=0 hand_placed=0 state=unreadable removed=1"));
    // A mods.json of the player's own is left as it is.
    Write(game_mods, "{\"5\": {}}", 0644);
    Write(workshop / ".playden-workshop-4000", "item=111,5,1700000000,2048,on,A mod\n", 0644);
    apply();
    CHECK(Read(game_mods) == "{\"5\": {}}");
    fs::remove(game_mods);
    apply();
    CHECK(Read(game_mods).find("\"111\": {") != std::string::npos);
    // Game's own files: Playden's mods.json goes.
    set_features("game");
    apply();
    CHECK(!fs::exists(game_mods) && !fs::exists(game / "Bin/steam_settings/.playden-mods"));
    fs::remove_all(game / "Bin/steam_settings/mods");
    set_features("steamclient");
    apply();
  }
  // Game's own files: Valve's library must not find the client any more; the files may stay.
  set_features("game");
  apply();
  reg = Read(bottle / "user.reg");
  CHECK(reg.find("steamclient") == std::string::npos && reg.find("\"pid\"=dword:00000020") == std::string::npos);
  CHECK(logged("steamworks app=" + std::to_string(number) + " steamclient registry removed=6"));
  // Offline emulation takes the DLL's place again, with no client values left either.
  set_features("steamclient");
  apply();
  set_features("emulate");
  apply();
  CHECK(Read(game / "Bin/steam_api64.dll") == emulator && Read(bottle / "user.reg").find("steamclient") == std::string::npos);
  // A user.reg Playden can't read (here a link) stops the preparation instead of passing for one without the values.
  const auto hive_copy = bottle / "user.reg.test-copy";
  fs::rename(bottle / "user.reg", hive_copy);
  fs::create_symlink(hive_copy, bottle / "user.reg");
  {
    const auto before = host.Snapshot().maintenance_handled;
    host.Maintain(number, RuntimeMaintenance::kApplySettings);
    const auto done = WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; });
    CHECK(!done.maintenance.at(number).ok);
    CHECK(done.maintenance.at(number).message.find("registry") != std::string::npos);
  }
  fs::remove(bottle / "user.reg");
  fs::rename(hive_copy, bottle / "user.reg");
  apply();
  // #1625: Online runs Valve's client, and the game's own library needs the app ID to connect to it. It comes from the
  // bottle: a file of Playden's in the game folder would pass for the game's own at the next start.
  const auto environment_app = [&](const std::string& app) {
    const auto text = Read(bottle / "user.reg");
    return text.find("\"SteamAppId\"=\"" + app + "\"\n") != std::string::npos &&
           text.find("\"SteamGameId\"=\"" + app + "\"\n") != std::string::npos;
  };
  fs::remove(game / "Bin/steam_appid.txt");
  CHECK(Read(bottle / "user.reg").find("SteamAppId") == std::string::npos);
  set_features("online");
  for (int start = 0; start < 2; ++start) {
    CHECK((apply() == SteamworksAppView{4000, Source::kSettings, false}));
    CHECK(environment_app("4000"));
    CHECK(!fs::exists(game / "Bin/steam_appid.txt") && !fs::exists(game / "steam_appid.txt"));
  }
  CHECK(logged("steamworks app=" + std::to_string(number) + " mode=steam-host"));
  // A new app ID in Game settings takes its place; an emptied one, or another mode, takes it away.
  set_field(4001);
  CHECK((apply() == SteamworksAppView{4001, Source::kSettings, false}));
  CHECK(environment_app("4001"));
  set_field(0);
  CHECK(apply() == SteamworksAppView{});
  CHECK(Read(bottle / "user.reg").find("SteamAppId") == std::string::npos);
  set_field(4000);
  apply();
  CHECK(environment_app("4000"));
  // The player's own, in Environment variables, takes both away; once it is off the list, that same start brings
  // Playden's back.
  const auto set_environment = [&](const char* value) {
    std::lock_guard<std::mutex> lock(settings_mutex);
    saved.overrides["environment"] = value;
  };
  set_environment("SteamAppId=480");
  apply();
  CHECK(Read(bottle / "user.reg").find("\"SteamAppId\"=\"480\"\n") != std::string::npos);
  CHECK(Read(bottle / "user.reg").find("SteamGameId\"=") == std::string::npos);
  set_environment("");
  apply();
  CHECK(environment_app("4000"));
  set_features("game");
  apply();
  CHECK(Read(bottle / "user.reg").find("SteamAppId") == std::string::npos);
  host.Shutdown();
}

// Kept bottles are not Steam-only: an imported game's marker names its game, lists after a restart
// and gives the game its runtime number back. A Steam marker from before (fixture) still lists.
// A first number for a Local game is written to installs.json, which takes the process-wide
// effective-UID hold. The worker keeps that hold around its whole startup (and each batch) while
// using the repository: a lookup that took the repository's lock first and then waited for the hold
// stopped both threads for good (Playden froze on its first frame with a copy request in
// dev/install-request.txt). The lookup takes the hold first and waits for the worker, or, asked not
// to wait, says the worker is busy and gives nothing out.
void RuntimeNumberWaitsForTheWorkersHold() {
  const auto local_a = playden::GameId::Local("0f8fad5b-d9cb-469f-a165-70867728950e");
  const auto local_b = playden::GameId::Local("7c9e6679-7425-40de-944b-e07fc1f90ae7");
  Fixture fixture;
  auto config = fixture.Config();
  // The console's hold: one recursive lock shared with every durable write.
  config.hold_effective_uid = playden::ps5::HoldEffectiveUid;
  config.try_hold_effective_uid = [](bool* busy) {
    auto held = playden::ps5::TryHoldEffectiveUid();
    *busy = !held;
    return held;
  };
  // The worker stops inside its startup, hold taken and records shared, until the test lets it go.
  std::mutex gate_mutex;
  std::condition_variable gate_changed;
  bool gated = true, at_gate = false;
  config.log = [&](const std::string& line) {
    if (line.rfind("startup records loaded", 0) != 0) return;
    std::unique_lock<std::mutex> lock(gate_mutex);
    at_gate = true;
    gate_changed.notify_all();
    gate_changed.wait(lock, [&] { return !gated; });
  };
  RuntimeHost host(std::move(config));
  CHECK(host.Start());
  {
    std::unique_lock<std::mutex> lock(gate_mutex);
    CHECK(gate_changed.wait_for(lock, std::chrono::seconds(10), [&] { return at_gate; }));
  }
  // Each lookup runs on its own thread: one that never answers (the lookup inside the repository,
  // the worker waiting for it) fails the test instead of stopping it.
  struct Answer { std::optional<std::uint32_t> number; bool busy = false; };
  const auto ask = [&host](const playden::GameId& game, bool wait) {
    return std::async(std::launch::async, [&host, game, wait] {
      Answer answer;
      answer.number = host.RuntimeNumberFor(game, wait ? nullptr : &answer.busy);
      return answer;
    });
  };
  const auto answered = [](std::future<Answer>& answer, int seconds) {
    return answer.wait_for(std::chrono::seconds(seconds)) == std::future_status::ready;
  };
  // Asked not to wait (the application thread, every frame): busy, nothing given out, no number taken.
  auto at_once = ask(local_a, false);
  CHECK(answered(at_once, 20));
  const auto refused = at_once.get();
  CHECK(!refused.number && refused.busy);
  auto steam = ask(playden::GameId::Steam(220), false);
  CHECK(answered(steam, 20));
  const auto steam_answer = steam.get();
  CHECK(steam_answer.number == 220u && !steam_answer.busy);
  // Asked to wait (the Local store's worker): the number arrives once the worker's startup is over.
  auto waiting = ask(local_a, true);
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  CHECK(!answered(waiting, 0));  // still waiting
  {
    std::lock_guard<std::mutex> lock(gate_mutex);
    gated = false;
  }
  gate_changed.notify_all();
  CHECK(answered(waiting, 20));
  const auto given = waiting.get();
  CHECK(given.number == 0xF0000000u && !given.busy);
  CHECK(WaitFor(host, Started).status == RuntimeHostStatus::kReady);
  CHECK(host.Snapshot().runtime_games.at(0xF0000000u) == local_a);
  bool busy = false;
  CHECK(host.RuntimeNumberFor(local_a, &busy) == 0xF0000000u && !busy);  // known: no hold needed
  // Idle, the worker holds nothing: a new number is given out at once.
  std::optional<std::uint32_t> second;
  for (int i = 0; i < 2500 && !second; ++i) {
    second = host.RuntimeNumberFor(local_b, &busy);
    if (!second) { CHECK(busy); std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
  }
  CHECK(second == 0xF0000001u);
  host.Shutdown();
}

void LocalGameKeepsItsBottle() {
  const auto local = playden::GameId::Local("0f8fad5b-d9cb-469f-a165-70867728950e");
  const auto other = playden::GameId::Local("7c9e6679-7425-40de-944b-e07fc1f90ae7");
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-0000000000") + (uuids < 10 ? "0" : "") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.removal_confirm_polls = 3;
  config.removal_poll_interval = std::chrono::milliseconds(1);
  std::vector<playden::GameId> icons;
  std::vector<fs::path> icon_programs;
  std::vector<fs::path> icon_files;
  config.title_icon = [&icons, &icon_programs, &icon_files](const playden::GameId& game, const fs::path& program,
                                                          const fs::path& icon_file) -> std::optional<std::string> {
    icon_files.push_back(icon_file);
    icons.push_back(game);
    icon_programs.push_back(program);
    if (icon_file.empty()) return std::nullopt;
    return std::optional<std::string>("icon-from-" + icon_file.filename().string());
  };
  config.unregister_title = [&fixture](const std::string&, const std::string&) {
    fixture.registered = false; fixture.submitted = false;
    return TitleRemoverResult{true, 0, "answered"};
  };
  const auto game = fixture.root / "data/playden-import/Imported";
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(game / "Bin/Game.exe", pe, 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  const auto games = fixture.root / "data/playden/games";
  const auto steam_kept = games / "steam-220.kept";
  Write(steam_kept / "playden-kept.json",
        Read(fs::path(g_runtime_dir) / "../tests/fixtures/identity/playden-kept.json"), 0600);
  const auto kept = games / "local-0f8fad5b-d9cb-469f-a165-70867728950e.kept";
  const auto save = fs::path("library/prefixes/game/drive_c/users/steamuser/save.dat");
  std::uint32_t number = 0;
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    const auto started = WaitFor(host, Started);
    CHECK(started.kit_available && started.kept_bottles.size() == 1);
    CHECK(started.kept_bottles[0].game == playden::GameId::Steam(220) && started.kept_bottles[0].runtime_number == 220);
    CHECK(started.kept_bottles[0].name == "Half-Life 2" && started.kept_bottles[0].bytes == 4096);
    number = *host.RuntimeNumberFor(local);
    CHECK(number == 0xF0000000u);
    RuntimePrepareRequest request{number, "/data/playden-import/Imported", "internal", "Imported"};
    request.launches = {{"", "", "Bin/Game.exe", "", ""}};
    request.game = local;
    host.Prepare(request);
    const auto ready = WaitFor(host, [number](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(number) ||
          (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (ready.refusals.count(number)) std::fprintf(stderr, "Prepare refused: %s\n", ready.refusals.at(number).c_str());
    CHECK(!ready.refusals.count(number) && ready.installs.size() == 1 && ready.installs[0].game == local);
    CHECK(ready.installs[0].install_id == "local-0f8fad5b-d9cb-469f-a165-70867728950e");
    CHECK(std::find(icons.begin(), icons.end(), local) != icons.end());  // named by game, not by number
    // With the program the title starts, on the host, for a game without cover art.
    CHECK(!icon_programs.empty() && icon_programs.back() == fixture.root / "data/playden-import/Imported/Bin/Game.exe");
    // Without a GOG icon file: none for the poster or the title, and the marker records no source.
    const auto icon_marker = games / ready.installs[0].install_id / "title-metadata/.generated";
    const auto title_icon = fixture.root / "data/homebrew" / ready.installs[0].title_id / "sce_sys/icon0.png";
    CHECK(icon_files.back().empty() && ready.installs[0].title_icon_file.empty() && ready.installs[0].title_icon_current);
    CHECK(Read(icon_marker) == "2\n\n");
    {
      // Metadata written before icon sources were recorded stays current: Prepare writes nothing again.
      Write(icon_marker, "1\n", 0600);
      const auto written = icons.size();
      const auto handled = host.Snapshot().prepares_handled;
      host.Prepare(request);
      const auto again = WaitFor(host, [handled](const RuntimeSnapshot& s) { return s.prepares_handled > handled; }, 60);
      CHECK(again.refusals.count(number) && again.refusals.at(number) == "This game is already prepared.");
      CHECK(again.installs[0].title_icon_current && icons.size() == written);
      CHECK(Read(icon_marker) == "1\n");
    }
    {
      // A GOG copy's files arrive: the game's icon file is now known, so the old marker is stale (not a runtime kit
      // update), and the poster names the same file the title's icon is made from.
      Write(game / "goggame-77.info", R"({"gameId":"77","rootGameId":"77","playTasks":[
        {"category":"launcher","isPrimary":true,"path":"Launcher.exe","type":"FileTask"},
        {"category":"game","icon":"goggame-77.ico","path":"Bin\\Game.exe","type":"FileTask"}]})", 0644);
      Write(game / "goggame-77.ico", "ico", 0644);
      host.RecheckInstalls();
      const auto stale = WaitFor(host, [](const RuntimeSnapshot& s) {
        return !s.installs.empty() && !s.installs[0].title_icon_current;
      }, 30);
      CHECK(stale.installs[0].title_current);
      CHECK(stale.installs[0].title_icon_file == "/data/playden-import/Imported/goggame-77.ico");
      const auto handled = stale.prepares_handled;
      host.Prepare(request);
      const auto rewritten = WaitFor(host, [handled](const RuntimeSnapshot& s) { return s.prepares_handled > handled; }, 60);
      if (rewritten.refusals.count(number)) std::fprintf(stderr, "Prepare refused: %s\n", rewritten.refusals.at(number).c_str());
      CHECK(!rewritten.refusals.count(number) && rewritten.installs[0].title_icon_current && rewritten.installs[0].title_current);
      CHECK(icon_files.back() == game / "goggame-77.ico");
      // The poster's console path is the title icon's file, on the host.
      CHECK(fixture.root / fs::path(rewritten.installs[0].title_icon_file).relative_path() == icon_files.back());
      CHECK(Read(icon_marker) == "2\nfile:goggame-77.ico\n");
      CHECK(Read(title_icon) == "icon-from-goggame-77.ico");
      // Current now: a further Prepare writes nothing again.
      const auto written = icons.size();
      const auto next = rewritten.prepares_handled;
      host.Prepare(request);
      const auto quiet = WaitFor(host, [next](const RuntimeSnapshot& s) { return s.prepares_handled > next; }, 60);
      CHECK(quiet.refusals.count(number) && quiet.refusals.at(number) == "This game is already prepared.");
      CHECK(quiet.installs[0].title_icon_current && icons.size() == written);
      // Another icon file (the .info now names another): stale again.
      Write(game / "goggame-77.info", R"({"playTasks":[{"category":"game","icon":"other.ico","path":"Bin/Game.exe"}]})", 0644);
      Write(game / "other.ico", "ico", 0644);
      host.RecheckInstalls();
      const auto changed = WaitFor(host, [](const RuntimeSnapshot& s) {
        return !s.installs.empty() && !s.installs[0].title_icon_current;
      }, 30);
      CHECK(changed.installs[0].title_icon_file == "/data/playden-import/Imported/other.ico");
      fs::remove(game / "goggame-77.info");
      fs::remove(game / "goggame-77.ico");
      fs::remove(game / "other.ico");
    }
    CHECK(ready.generated_recipes.size() == 1 && ready.generated_recipes[0].id == playden::GeneratedRecipeId(local) &&
          playden::runtime::RecipeGame(ready.generated_recipes[0]) == local);
    // A store's name in the title name (any store's) is not the game's: the kept bottle names the game.
    host.SetTitleNames({{number, "Imported (Epic)"}});
    Write(games / "local-0f8fad5b-d9cb-469f-a165-70867728950e" / save, "player-save", 0600);
    const auto before = host.Snapshot().removals_handled;
    host.Remove(number, false);
    const auto removed = WaitFor(host, [before](const RuntimeSnapshot& s) { return s.removals_handled > before; }, 30);
    if (removed.removal_failures.count(number)) std::fprintf(stderr, "Remove: %s\n", removed.removal_failures.at(number).c_str());
    CHECK(removed.installs.empty() && removed.kept_bottles.size() == 2);
    const auto marker = Read(kept / "playden-kept.json");
    CHECK(marker.find("{\"schema\":1,\"install_id\":\"local-0f8fad5b-d9cb-469f-a165-70867728950e\",\"app_id\":4026531840,"
                      "\"store\":\"local\",\"game\":\"0f8fad5b-d9cb-469f-a165-70867728950e\",\"name\":\"Imported\",") == 0);
    host.Shutdown();
  }
  {
    // After a restart the kept bottle lists with its game, which gets its number back.
    RuntimeHost host(config);
    CHECK(!host.RuntimeNumberFor(local));
    CHECK(host.Start());
    const auto started = WaitFor(host, Started);
    CHECK(started.kept_bottles.size() == 2);
    const auto found = std::find_if(started.kept_bottles.begin(), started.kept_bottles.end(),
                                    [&](const KeptBottleView& view) { return view.game == local; });
    CHECK(found != started.kept_bottles.end() && found->runtime_number == number && found->name == "Imported");
    CHECK(started.runtime_games.at(number) == local);
    CHECK(host.RuntimeNumberFor(local) == number);
    const auto next = host.RuntimeNumberFor(other);
    CHECK(next && *next != number && *next >= 0xF0000000u);
    CHECK(Read(kept / save) == "player-save");
    // Deleted by its number: only its own folder goes.
    // Asked for data kept at another time (since replaced under the same number): refused, and nothing deleted.
    host.DeleteKeptBottle(number, found->kept_at + 1);
    const auto refused = WaitFor(host, [number](const RuntimeSnapshot& s) { return s.kept_delete_failures.count(number) > 0; });
    CHECK(refused.kept_delete_failures.at(number).find("changed after it was chosen") != std::string::npos);
    CHECK(fs::exists(kept) && refused.kept_bottles.size() == 2);
    // It is listed as waiting at once, so the player sees it before the worker gets to it, and asking again
    // queues nothing more. The data it was chosen as is deleted.
    host.DeleteKeptBottle(number, found->kept_at);
    host.DeleteKeptBottle(number);
    {
      const auto asked = host.Shared();
      CHECK((asked->queued_kept_deletes == std::vector<std::uint32_t>{number} || asked->deleting_kept == number ||
             asked->kept_bottles.size() == 1));
    }
    const auto deleted = WaitFor(host, [](const RuntimeSnapshot& s) {
      return s.kept_bottles.size() == 1 && s.queued_kept_deletes.empty() && !s.deleting_kept;
    });
    CHECK(deleted.kept_bottles[0].game == playden::GameId::Steam(220));
    CHECK(deleted.kept_delete_failures.empty());
    CHECK(!fs::exists(kept) && fs::exists(steam_kept));
    host.Shutdown();
  }
  // A marker whose game doesn't match its folder, or a Local number outside the range, is not listed.
  Write(kept / "playden-kept.json",
        "{\"schema\":1,\"install_id\":\"local-0f8fad5b-d9cb-469f-a165-70867728950e\",\"app_id\":220,"
        "\"store\":\"local\",\"game\":\"0f8fad5b-d9cb-469f-a165-70867728950e\",\"name\":\"X\",\"kept_at\":1,\"bytes\":1}\n", 0600);
  const auto mismatch = games / "local-7c9e6679-7425-40de-944b-e07fc1f90ae7.kept";
  Write(mismatch / "playden-kept.json",
        "{\"schema\":1,\"install_id\":\"local-7c9e6679-7425-40de-944b-e07fc1f90ae7\",\"app_id\":4026531841,"
        "\"store\":\"local\",\"game\":\"0f8fad5b-d9cb-469f-a165-70867728950e\",\"name\":\"X\",\"kept_at\":1,\"bytes\":1}\n", 0600);
  const auto epic_kept = games / "epic-0f8fad5bd9cb469fa16570867728950e.kept";
  Write(epic_kept / "playden-kept.json",
        "{\"schema\":1,\"install_id\":\"epic-0f8fad5bd9cb469fa16570867728950e\",\"app_id\":4026531842,"
        "\"store\":\"epic\",\"game\":\"0f8fad5bd9cb469fa16570867728950e\",\"name\":\"Delores (Epic)\","
        "\"kept_at\":1700000005,\"bytes\":2048}\n",
        0600);
  const auto bad_epic_kept = games / "epic-1.kept";
  Write(bad_epic_kept / "playden-kept.json",
        "{\"schema\":1,\"install_id\":\"epic-1\",\"app_id\":4026531843,\"store\":\"epic\",\"game\":\"1\","
        "\"name\":\"Bad\",\"kept_at\":1,\"bytes\":1}\n",
        0600);
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    const auto started = WaitFor(host, Started);
    CHECK(started.kept_bottles.size() == 2);
    const auto epic_id = playden::GameId::Epic("0f8fad5bd9cb469fa16570867728950e");
    const auto found_epic = std::find_if(started.kept_bottles.begin(), started.kept_bottles.end(),
                                         [&](const KeptBottleView& view) { return view.game == epic_id; });
    CHECK(found_epic != started.kept_bottles.end() && found_epic->runtime_number == 4026531842u &&
          found_epic->name == "Delores");
    CHECK(host.RuntimeNumberFor(epic_id) == 4026531842u);
    host.Shutdown();
  }
}

// One unreadable file in the kept saves (put there over FTP, #569): Prepare brings back the rest and logs the one
// skipped. The kept copy stays, as it still holds that file; a later Prepare does not copy it over newer saves, and the
// next uninstall keeps the newer bottle and sets the older copy aside. Nothing is deleted.
void RestoresReadableKeptSaves() {
  if (geteuid() == 0) return;  // root reads a file of mode 000
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-0000000000") + (uuids < 10 ? "0" : "") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.removal_confirm_polls = 3;
  config.removal_poll_interval = std::chrono::milliseconds(1);
  config.unregister_title = [&fixture](const std::string&, const std::string&) {
    fixture.registered = false; fixture.submitted = false;
    return TitleRemoverResult{true, 0, "answered"};
  };
  auto log_mutex = std::make_shared<std::mutex>();
  auto lines = std::make_shared<std::vector<std::string>>();
  config.log = [log_mutex, lines](const std::string& line) {
    std::lock_guard<std::mutex> lock(*log_mutex);
    lines->push_back(line);
  };
  const auto logged = [log_mutex, lines](const std::string& part) {
    std::lock_guard<std::mutex> lock(*log_mutex);
    return std::any_of(lines->begin(), lines->end(), [&](const std::string& line) { return line.find(part) != std::string::npos; });
  };
  Write(fixture.root / "data/homebrew/FAKE77031/games/220/hl2.exe", "existing-game", 0644);
  const auto games = fixture.root / "data/playden/games";
  const auto bottle = games / "steam-220";
  const auto kept = games / "steam-220.kept";
  const auto users = fs::path("library/prefixes/game/drive_c/users");
  const auto folder = users / "steamuser/Documents/Game/savegames";
  const auto prepare = [](RuntimeHost& host) {
    const auto before = host.Snapshot().prepares_handled;
    host.Prepare(Hl2());
    return WaitFor(host, [before](const RuntimeSnapshot& s) { return !s.preparing_app && s.prepares_handled > before; }, 60);
  };
  const auto remove = [](RuntimeHost& host) {
    const auto before = host.Snapshot().removals_handled;
    host.Remove(220, false);
    return WaitFor(host, [before](const RuntimeSnapshot& s) { return s.removals_handled > before; }, 30);
  };
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  CHECK(!prepare(host).refusals.count(220));
  host.SetTitleNames({{220, "Half-Life 2"}});
  for (const char* name : {"SGTA400", "SGTA401", "SGTA402"}) Write(bottle / folder / name, std::string("save ") + name, 0600);
  auto removed = remove(host);
  CHECK(!removed.removal_failures.count(220) && removed.installs.empty() && fs::is_directory(kept));
  CHECK(chmod((kept / folder / "SGTA401").c_str(), 0) == 0);
  // A folder that can be listed but not searched: its files cannot be looked at either.
  const auto profiles = users / "steamuser/Documents/Game/Profiles";
  Write(kept / profiles / "profile.dat", "profile", 0600);
  CHECK(chmod((kept / profiles).c_str(), 0444) == 0);

  // Prepared again: the readable saves come back, the unreadable one is named in the log, Prepare succeeds.
  auto ready = prepare(host);
  if (ready.refusals.count(220)) std::fprintf(stderr, "Prepare refused: %s\n", ready.refusals.at(220).c_str());
  CHECK(!ready.refusals.count(220) && ready.installs.size() == 1 && ready.installs[0].state == PreparationState::kReady);
  CHECK(Read(bottle / folder / "SGTA400") == "save SGTA400" && Read(bottle / folder / "SGTA402") == "save SGTA402");
  CHECK(!fs::exists(bottle / folder / "SGTA401"));
  CHECK(logged("saves copy skips steamuser/Documents/Game/savegames/SGTA401: cannot read (errno " +
               std::to_string(EACCES) + ")"));
  CHECK(logged("saves copy skips steamuser/Documents/Game/Profiles/profile.dat: cannot read (errno " +
               std::to_string(EACCES) + ")"));
  CHECK(logged("restore kept saves app=220 skipped=2 kept_removed=0"));
  CHECK(!fs::exists(bottle / profiles / "profile.dat"));
  CHECK(fs::is_directory(kept) && Read(kept / folder / "SGTA400") == "save SGTA400");

  // The game is played, then updated: Update's Prepare does not bring the older saves back over the newer ones.
  Write(bottle / folder / "SGTA400", "newer save", 0600);
  Write(fixture.root / "data/homebrew/FAKE77031/games/220/hl2.exe", "updated-game", 0644);
  Write(fixture.root / "data/homebrew/FAKE77031/games/220" / playden::installs::kFilesChangedName, "v1\n", 0644);
  host.RecheckInstalls();
  WaitFor(host, [](const RuntimeSnapshot& s) { return !s.installs.empty() && s.installs[0].files_changed; });
  ready = prepare(host);
  if (ready.refusals.count(220)) std::fprintf(stderr, "Prepare refused: %s\n", ready.refusals.at(220).c_str());
  CHECK(!ready.refusals.count(220));
  CHECK(Read(bottle / folder / "SGTA400") == "newer save");

  // Uninstalled again keeping saves: the newer bottle becomes the kept copy; the older one, with the file that
  // could not be read, is set aside.
  CHECK(chmod((kept / folder / "SGTA401").c_str(), 0600) == 0);
  CHECK(chmod((kept / profiles).c_str(), 0700) == 0);
  removed = remove(host);
  CHECK(!removed.removal_failures.count(220) && removed.installs.empty());
  CHECK(Read(kept / folder / "SGTA400") == "newer save" && !fs::exists(bottle));
  bool aside = false;
  for (const auto& entry : fs::directory_iterator(games))
    aside |= entry.path().filename().string().rfind("steam-220.set-aside-", 0) == 0 &&
             Read(entry.path() / folder / "SGTA401") == "save SGTA401" &&
             Read(entry.path() / profiles / "profile.dat") == "profile";
  CHECK(aside);
  host.Shutdown();
}

void RemovesTitleKeepingSaves() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-0000000000") + (uuids < 10 ? "0" : "") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.removal_confirm_polls = 3;
  config.removal_poll_interval = std::chrono::milliseconds(1);
  // The remover: silent at first (the console never drops the title), then working.
  auto remover_works = std::make_shared<std::atomic<bool>>(false);
  auto remover_calls = std::make_shared<std::atomic<int>>(0);
  config.unregister_title = [&fixture, remover_works, remover_calls](const std::string& title, const std::string& nonce) {
    ++*remover_calls;
    CHECK(title == "FAKE78001" && nonce.size() == 36);
    if (!*remover_works) return TitleRemoverResult{true, std::nullopt, "no answer"};
    fixture.registered = false; fixture.submitted = false;
    return TitleRemoverResult{true, 0, "answered"};
  };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  Write(game / "hl2.exe", "existing-game", 0644);
  const auto bottle = fixture.root / "data/playden/games/steam-220";
  const auto kept = fixture.root / "data/playden/games/steam-220.kept";
  const auto save = fs::path("library/prefixes/game/drive_c/users/steamuser/AppData/Roaming/Game/save.dat");
  const auto client_token = fs::path("library/prefixes/game/drive_c/users/prospero/AppData/Local/Steam/local.vdf");
  const auto prepare = [](RuntimeHost& host) {
    host.Prepare(Hl2());
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(220) ||
          (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (done.refusals.count(220)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(220).c_str());
    CHECK(!done.refusals.count(220) && done.installs.size() == 1);
    return done;
  };
  const auto remove = [](RuntimeHost& host, bool delete_saves) {
    const auto before = host.Snapshot().removals_handled;
    host.Remove(220, delete_saves);
    return WaitFor(host, [before](const RuntimeSnapshot& s) { return s.removals_handled > before; }, 30);
  };
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    CHECK(prepare(host).prepared.size() == 1);
    host.SetTitleNames({{220, "Half-Life 2"}});
    Write(bottle / save, "player-save", 0600);
    for (const auto* part : {"library/prefixes/game/drive_c/users", "library/prefixes/game/drive_c/users/steamuser",
                             "library/prefixes/game/drive_c/users/steamuser/AppData",
                             "library/prefixes/game/drive_c/users/steamuser/AppData/Roaming",
                             "library/prefixes/game/drive_c/users/steamuser/AppData/Roaming/Game"})
      CHECK(chmod((bottle / part).c_str(), 0700) == 0);
    // The player gave the title an icon and a background with ArtSwap (#213): an uninstall that keeps the saves keeps them.
    const auto art = fixture.root / "data/homebrew/FAKE78001/sce_sys";
    fs::rename(art / "icon0.png", art / "icon0.png.old");
    Write(art / "icon0.png", "steamgriddb-icon", 0666);
    Write(art / "pic0.dds", "steamgriddb-background", 0666);

    // A running title is never removed.
    fixture.activity->store(static_cast<int>(NativeActivity::kActive));
    auto removed = remove(host, false);
    CHECK(removed.removal_failures.at(220) == "Close the game before uninstalling it.");
    CHECK(removed.installs[0].state == PreparationState::kReady && *remover_calls == 0);
    fixture.activity->store(static_cast<int>(NativeActivity::kStopped));

    // The remover is silent: the folder already left the scan root, nothing is
    // recorded as failed by the console, and the record waits at "unregister".
    removed = remove(host, false);
    CHECK(removed.removal_failures.at(220).find("has not confirmed") != std::string::npos);
    CHECK(removed.installs.size() == 1 && removed.installs[0].state == PreparationState::kRemoving);
    CHECK(removed.installs[0].step == "unregister" && !removed.installs[0].removal_deletes_saves);
    CHECK(removed.prepared.empty());  // no longer Ready
    CHECK(!fs::exists(fixture.root / "data/homebrew/FAKE78001"));
    CHECK(fs::is_directory(fixture.root / "data/runtime-state/trash/FAKE78001-00000000-0000-4000-8000-000000000002"));
    CHECK(*remover_calls == 1);
    // Preparation waits for the removal to finish.
    host.Prepare(Hl2());
    const auto refused = WaitFor(host, [](const RuntimeSnapshot& s) { return s.refusals.count(220) != 0; });
    CHECK(refused.refusals.at(220).find("still being removed") != std::string::npos);
    host.Shutdown();
  }
  {
    // After a restart the removal is reported, not resumed, until asked. Asked again,
    // it continues with the first choice (keep saves) even when asked to delete them.
    RuntimeHost host(config);
    CHECK(host.Start());
    const auto started = WaitFor(host, Started);
    CHECK(started.installs.size() == 1 && started.installs[0].state == PreparationState::kRemoving);
    CHECK(started.installs[0].failure.find("has not confirmed") != std::string::npos);
    CHECK(!fs::exists(fixture.root / "data/runtime-state/trash/FAKE78001-00000000-0000-4000-8000-000000000002"));
    // The PS5 title carries the store name; the kept saves are named for the game.
    host.SetTitleNames({{220, "Half-Life 2 (Steam)"}});
    // A read-only games folder stops the bottle step; the next attempt continues there.
    const auto games = fixture.root / "data/playden/games";
    CHECK(chmod(games.c_str(), 0500) == 0);
    *remover_works = true;
    auto removed = remove(host, true);
    CHECK(chmod(games.c_str(), 0700) == 0);
    CHECK(removed.installs.size() == 1 && removed.installs[0].step == "bottle");
    CHECK(removed.removal_failures.at(220).find("could not be kept") != std::string::npos);
    CHECK(!fixture.registered && *remover_calls == 2);
    // Valve's Steam client's saved sign-in (an Online game) does not stay in a bottle kept without its game.
    Write(bottle / client_token, "\"MachineUserConfigStore\"\n", 0600);
    // Nor does an Epic ownership token left by a start cut short, or its temporary file.
    Write(bottle / "library/prefixes/game/drive_c/playden/epic.ovt", "entitlement", 0600);
    Write(bottle / "library/prefixes/game/drive_c/playden/.session.tmp", "entitlement", 0600);
    // The runtime kit's Windows folder (about 480 MB on the console) is not kept with the saves (#1450): the next
    // install makes it again, and brings back only the Windows user folders. Nor does it count in the kept size.
    const auto windows = fs::path("library/prefixes/game/drive_c/windows");
    const std::string system_file(1 << 20, 'w');
    Write(bottle / windows / "system32/kernel32.dll", system_file, 0644);
    fs::create_directories(bottle / windows / "Fonts");
    fs::create_directory_symlink(fixture.root / "data/playden", bottle / windows / "Fonts/outside");
    removed = remove(host, true);
    CHECK(!removed.removal_failures.count(220) && removed.installs.empty());
    CHECK(*remover_calls == 2);  // the console no longer listed the title: never sent again
    CHECK(!fs::exists(bottle) && Read(kept / save) == "player-save" && !fs::exists(kept / client_token));
    CHECK(!fs::exists(kept / "library/prefixes/game/drive_c/playden/epic.ovt"));
    CHECK(!fs::exists(kept / "library/prefixes/game/drive_c/playden/.session.tmp"));
    CHECK(removed.kept_bottles.size() == 1 && removed.kept_bottles[0].runtime_number == 220);
    CHECK(removed.kept_bottles[0].name == "Half-Life 2" && removed.kept_bottles[0].kept_at == 1760000000);
    CHECK(removed.kept_bottles[0].bytes > 0 && removed.kept_bottles[0].bytes < system_file.size());
    CHECK(!fs::exists(kept / windows) && fs::is_directory(kept / "library/prefixes/game/drive_c/users"));
    CHECK(fs::is_directory(fixture.root / "data/playden/games"));  // the link was removed, never followed
    CHECK(Read(kept / "playden-kept.json").find("\"install_id\":\"steam-220\"") != std::string::npos);
    CHECK(Read(game / "hl2.exe") == "existing-game");  // the download is the controller's to remove
    // The kept bottle says where it is, and its Windows user folders can be measured (the Saves tab).
    CHECK(removed.kept_bottles[0].data_root.size() > 14 &&
          removed.kept_bottles[0].data_root.compare(removed.kept_bottles[0].data_root.size() - 14, 14, "steam-220.kept") == 0);
    host.MeasureSaves();
    const auto measured = WaitFor(host, [](const RuntimeSnapshot& s) { return s.save_bytes.count(220) > 0; });
    CHECK(measured.save_bytes.at(220) >= std::string("player-save").size());

    // Prepared again, the game gets its saves back and the kept copy goes.
    const auto ready = prepare(host);
    CHECK(ready.kept_bottles.empty() && !fs::exists(kept));
    // ... and its title gets the player's art back.
    const auto again = fixture.root / "data/homebrew" / ready.installs[0].title_id / "sce_sys";
    CHECK(Read(again / "icon0.png") == "steamgriddb-icon" && Read(again / "pic0.dds") == "steamgriddb-background");
    CHECK(!ready.work_progress);  // the copy's progress ends with the preparation
    CHECK(Read(bottle / save) == "player-save");
    struct stat info{};
    CHECK(stat((bottle / "library/prefixes/game/drive_c/users/steamuser").c_str(), &info) == 0 &&
          (info.st_mode & 0777) == 0700);

    // An uninstall that deletes the saves and stops part way says so (#1441): the game's page can't offer to keep
    // them, since finishing it deletes them whatever is asked.
    *remover_works = false;
    removed = remove(host, true);
    CHECK(removed.installs.size() == 1 && removed.installs[0].state == PreparationState::kRemoving);
    CHECK(removed.installs[0].removal_deletes_saves && Read(bottle / save) == "player-save");
    *remover_works = true;
    removed = remove(host, false);
    CHECK(!removed.removal_failures.count(220) && removed.installs.empty());
    CHECK(!fs::exists(bottle) && !fs::exists(kept) && removed.kept_bottles.empty());
    prepare(host);
    Write(bottle / save, "player-save", 0600);

    // Deleting saves removes the bottle without following its links.
    const auto outside = fixture.root / "outside";
    Write(outside / "keep.txt", "not the bottle's", 0644);
    fs::create_directories(bottle / "library/prefixes/game/dosdevices");
    fs::create_directory_symlink(outside, bottle / "library/prefixes/game/dosdevices/z:");
    removed = remove(host, true);
    CHECK(!removed.removal_failures.count(220) && removed.installs.empty());
    CHECK(!fs::exists(bottle) && !fs::exists(kept) && removed.kept_bottles.empty());
    CHECK(!removed.work_progress);  // the deletion's progress ends with it
    CHECK(Read(outside / "keep.txt") == "not the bottle's");

    // A kept bottle can be deleted on its own.
    prepare(host);
    // Drive C linked elsewhere by the player (#868): the Windows folder there is not the bottle's, and stays.
    const auto drive_c = bottle / "library/prefixes/game/drive_c";
    const auto linked_drive = fixture.root / "linked-drive_c";
    fs::rename(drive_c, linked_drive);
    Write(linked_drive / "windows/system32/kernel32.dll", "not the bottle's", 0644);
    fs::create_directory_symlink(linked_drive, drive_c);
    removed = remove(host, false);
    CHECK(removed.kept_bottles.size() == 1);
    CHECK(Read(linked_drive / "windows/system32/kernel32.dll") == "not the bottle's");
    host.DeleteKeptBottle(220);
    WaitFor(host, [](const RuntimeSnapshot& s) { return s.kept_bottles.empty(); });
    CHECK(!fs::exists(kept));

    // A removal whose record cannot be written (a full drive) changes nothing, and the next
    // one reads the records again instead of taking the empty list for "no PS5 title".
    prepare(host);
    CHECK(fixture.registered);
    const auto records = config.state_root / "installs.json";
    fs::rename(records, config.state_root / "installs.aside");
    fs::create_directory(records);  // the record can be neither replaced nor read
    removed = remove(host, false);
    CHECK(removed.removal_failures.at(220).find("could not be recorded") != std::string::npos);
    CHECK(fixture.registered && fs::is_directory(bottle));
    // The empty list is published as unknown, so an uninstall still asks for the removal.
    CHECK(removed.installs.empty() && !removed.installs_known);
    removed = remove(host, false);
    CHECK(removed.removal_failures.at(220).find("cannot be read") != std::string::npos);
    CHECK(fixture.registered && fs::is_directory(bottle));
    fs::remove(records);
    fs::rename(config.state_root / "installs.aside", records);
    removed = remove(host, false);
    CHECK(!removed.removal_failures.count(220) && removed.installs.empty() && removed.installs_known);
    CHECK(!fixture.registered && !fs::exists(bottle) && fs::is_directory(kept));
    host.Shutdown();
  }
  {
    // #1473: once the title folder is in the trash, the console can go on resolving its old name, to that same
    // folder, until the folder is deleted. The uninstall finishes. Another folder under that name still stops it.
    enum class Name { kReal, kRetired, kOther };
    auto name = std::make_shared<std::atomic<Name>>(Name::kReal);
    const auto trash = config.state_root / "trash";
    const auto other = fixture.root / "other-folder";
    fs::create_directories(other);
    auto stale = config;
    stale.lstat_title_source = [name, trash, other](const fs::path& path, struct stat* info) {
      // Only once the folder has left its name: before that, the name is the folder itself.
      if (*name == Name::kOther && lstat(path.c_str(), info) != 0) return lstat(other.c_str(), info);
      if (*name == Name::kRetired && lstat(path.c_str(), info) != 0) {
        std::error_code error;
        for (fs::directory_iterator it(trash, error), end; !error && it != end; it.increment(error))
          if (it->path().filename().string().rfind(path.filename().string() + "-", 0) == 0)
            return lstat(it->path().c_str(), info);
        errno = ENOENT;
        return -1;
      }
      return lstat(path.c_str(), info);
    };
    auto lines = std::make_shared<std::vector<std::string>>();
    auto log_mutex = std::make_shared<std::mutex>();
    stale.log = [lines, log_mutex](const std::string& line) {
      std::lock_guard<std::mutex> lock(*log_mutex);
      lines->push_back(line);
    };
    const auto logged = [lines, log_mutex](const std::string& text) {
      std::lock_guard<std::mutex> lock(*log_mutex);
      return std::any_of(lines->begin(), lines->end(), [&](const std::string& line) { return line.find(text) != std::string::npos; });
    };
    // Once unregistered, the retired folder can be made undeletable: its sce_sys folder loses write access.
    auto lock_retired = std::make_shared<std::atomic<bool>>(false);
    stale.unregister_title = [inner = config.unregister_title, lock_retired, trash](const std::string& title, const std::string& nonce) {
      const auto result = inner(title, nonce);
      std::error_code error;
      if (*lock_retired)
        for (fs::directory_iterator it(trash, error), end; !error && it != end; it.increment(error))
          CHECK(chmod((it->path() / "sce_sys").c_str(), 0500) == 0);
      return result;
    };
    RuntimeHost host(stale);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    prepare(host);
    *name = Name::kRetired;
    // The retired folder can't be deleted: the old name would outlast the record, so the uninstall stops and keeps its
    // journal; the next try deletes it and finishes.
    *lock_retired = true;
    auto stopped = remove(host, true);
    *lock_retired = false;
    CHECK(stopped.removal_failures.at(220) == "The PS5 title's folder is still there; try again to finish.");
    CHECK(stopped.installs.size() == 1 && stopped.installs[0].step == "erase");
    for (fs::directory_iterator it(trash), end; it != end; ++it) CHECK(chmod((it->path() / "sce_sys").c_str(), 0700) == 0);
    auto removed = remove(host, true);
    CHECK(!removed.removal_failures.count(220) && removed.installs.empty());
    CHECK(logged("remove source name leads to the retired folder title=FAKE78001"));
    CHECK(fs::is_empty(trash) && !fs::exists(bottle));

    // A folder that is not the retired one stops the uninstall in one short sentence; trying again finishes it once it's gone.
    *name = Name::kReal;
    prepare(host);
    *name = Name::kOther;
    removed = remove(host, true);
    CHECK(removed.removal_failures.at(220) == "The PS5 title's folder is still there; try again to finish.");
    CHECK(removed.installs.size() == 1 && removed.installs[0].step == "erase");
    CHECK(logged("source=present"));
    *name = Name::kReal;
    removed = remove(host, true);
    CHECK(!removed.removal_failures.count(220) && removed.installs.empty() && fs::is_empty(trash));
    CHECK(fs::is_directory(other));  // never touched
    host.Shutdown();
  }
}

// A game on a drive that records no file owners (exFAT) keeps its folder as it
// is. Its publication says so (metadata schema 3), and only a kit that can start
// games from such drives prepares it.
void PreparesGameOnUnownedDrive() {
  playden::platform::SetOwnershipProbeForTesting([](const fs::path&) { return std::optional<bool>(false); });
  for (const bool capable : {false, true}) {
    Fixture fixture;
    auto config = fixture.Config();
    config.host_namespace_prefix = fixture.root;
    config.package_paths.console_data_root = "/data";
    config.package_paths.host_data_root = fixture.root / "data";
    config.package_operations.hash_file = HashArtifactFile;
    config.package_operations.hash_bytes = HashArtifactBytes;
    config.package_operations.free_space_unverifiable = true;
    config.package_operations.validate_bottle = [](const fs::path& bottle) {
      return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
    };
    auto kit = capable ? SyntheticKit(fixture.root / "kit") : WithoutUnownedRoots(SyntheticKit(fixture.root / "kit"));
    config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
    unsigned uuids = 0;
    config.uuid = [&uuids]() -> std::optional<std::string> {
      ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
    };
    config.unix_time = [] { return std::int64_t{1760000000}; };
    const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
    Write(game / "hl2.exe", "existing-game", 0644);
    CHECK(chmod(game.c_str(), 0777) == 0);  // what exFAT reports for every folder

    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(Hl2());
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(220) ||
          (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    struct stat game_info{};
    CHECK(stat(game.c_str(), &game_info) == 0 && (game_info.st_mode & 07777) == 0777);
    if (!capable) {
      CHECK(done.refusals.count(220) && done.refusals.at(220).find("doesn't keep file owners") != std::string::npos);
      CHECK(done.installs.empty());
    } else {
      if (done.refusals.count(220)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(220).c_str());
      if (done.refusals.count(220)) std::fprintf(stderr, "refusal: %s\n", done.refusals.at(220).c_str());
  CHECK(!done.refusals.count(220));
      CHECK(done.installs.size() == 1 && done.installs[0].state == PreparationState::kReady);
      const auto metadata = Read(fixture.root / "data/playden/games/steam-220/library/profiles/.playden-publication");
      CHECK(metadata.find("schema=3\n") != std::string::npos);
      CHECK(metadata.find("game_root.unowned=1\n") != std::string::npos);
    }
    host.Shutdown();
  }
  playden::platform::SetOwnershipProbeForTesting(nullptr);
}

// Selaco (issue 52): Steam lists only .bat files, so Playden refuses it, but the program the
// player picks in Game settings prepares and starts; later settings updates keep that program.
void SteamEntryWithoutFolderStartsInInstallRoot() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  bool no_random = false;
  config.uuid = [&uuids, &no_random]() -> std::optional<std::string> {
    if (no_random) return std::nullopt;
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.session_data_root = fixture.root / "data";
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/646570";
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  // Slay the Spire: Steam starts jre/bin/javaw.exe -jar desktop-1.0.jar in the install root.
  Write(game / "jre/bin/javaw.exe", pe, 0644);
  Write(game / "desktop-1.0.jar", "jar", 0644);
  CHECK(chmod(game.c_str(), 0755) == 0 && chmod((game / "jre").c_str(), 0755) == 0 && chmod((game / "jre/bin").c_str(), 0755) == 0);
  GameSettingsRecord saved;
  config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
  RuntimePrepareRequest request{646570, "/data/homebrew/FAKE77031/games/646570", "internal", "Slay the Spire"};
  request.launches = {{"", "Play", "jre\\bin\\javaw.exe", "", "-jar desktop-1.0.jar"}};
  const auto profile = fixture.root / "data/playden/games/steam-646570/library/profiles/playden-steam-646570.profile";
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(request);
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && s.installs[0].state == PreparationState::kReady;
  }, 60);
  if (done.refusals.count(646570)) std::fprintf(stderr, "refused: %s\n", done.refusals.at(646570).c_str());
  CHECK(!done.installs.empty() && done.installs[0].launch_in_install_root && done.installs[0].launch_working_directory.empty());
  CHECK(Read(profile).find("working_directory = Z:\\data\\homebrew\\FAKE77031\\games\\646570\n") != std::string::npos);
  // The program's own folder, chosen in Game settings, reaches the title and the record; "." goes back to the game folder.
  fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
  const auto apply = [&](std::uint64_t revision) {
    saved.revision = revision;
    const auto before = host.Snapshot().maintenance_handled;
    host.Maintain(646570, RuntimeMaintenance::kApplySettings);
    return WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60);
  };
  saved.overrides = {{"program_folder", "jre/bin"}};
  auto applied = apply(1);
  if (!applied.maintenance.at(646570).ok) std::fprintf(stderr, "apply: %s\n", applied.maintenance.at(646570).message.c_str());
  CHECK(applied.maintenance.at(646570).ok && !applied.installs[0].launch_in_install_root &&
        applied.installs[0].launch_working_directory == "jre/bin");
  CHECK(Read(profile).find("working_directory = Z:\\data\\homebrew\\FAKE77031\\games\\646570\\jre\\bin\n") != std::string::npos);
  saved.overrides = {{"program_folder", "."}};
  applied = apply(2);
  CHECK(applied.maintenance.at(646570).ok && applied.installs[0].launch_in_install_root &&
        applied.installs[0].launch_working_directory.empty());
  CHECK(Read(profile).find("working_directory = Z:\\data\\homebrew\\FAKE77031\\games\\646570\n") != std::string::npos);
  // A published folder the player deleted doesn't stop the settings changing, and doesn't come back.
  std::filesystem::create_directories(game / "extras/deep");
  CHECK(chmod((game / "extras").c_str(), 0755) == 0 && chmod((game / "extras/deep").c_str(), 0755) == 0);
  saved.overrides = {{"program_folder", "extras/deep"}};
  applied = apply(3);
  CHECK(applied.maintenance.at(646570).ok && applied.installs[0].launch_working_directory == "extras/deep");
  std::filesystem::remove_all(game / "extras");
  saved.overrides = {{"program_folder", "."}};
  applied = apply(4);
  if (!applied.maintenance.at(646570).ok) std::fprintf(stderr, "apply: %s\n", applied.maintenance.at(646570).message.c_str());
  CHECK(applied.maintenance.at(646570).ok && applied.installs[0].launch_in_install_root);
  CHECK(!std::filesystem::exists(game / "extras"));
  // The new settings still start the program there: the folder stays, as the title's start check needs it.
  std::filesystem::create_directories(game / "extras/deep");
  CHECK(chmod((game / "extras").c_str(), 0755) == 0 && chmod((game / "extras/deep").c_str(), 0755) == 0);
  saved.overrides = {{"program_folder", "extras/deep"}};
  applied = apply(5);
  CHECK(applied.maintenance.at(646570).ok);
  std::filesystem::remove_all(game / "extras");
  saved.overrides = {{"program_folder", "extras/deep"}, {"arguments", "-windowed"}};
  applied = apply(6);
  if (!applied.maintenance.at(646570).ok) std::fprintf(stderr, "apply: %s\n", applied.maintenance.at(646570).message.c_str());
  CHECK(applied.maintenance.at(646570).ok && std::filesystem::is_directory(game / "extras/deep"));
  // A try that fails before its publication leaves no folder behind for the next try to keep.
  std::filesystem::remove_all(game / "extras");
  no_random = true;
  applied = apply(7);
  no_random = false;
  CHECK(!applied.maintenance.at(646570).ok && !std::filesystem::exists(game / "extras"));
  std::filesystem::create_directories(game / "extras/deep");
  CHECK(chmod((game / "extras").c_str(), 0755) == 0 && chmod((game / "extras/deep").c_str(), 0755) == 0);
  // A link in the deleted folder's place: nothing is made through it, and the check refuses it.
  const auto outside = fixture.root / "outside";
  std::filesystem::create_directories(outside);
  std::filesystem::remove_all(game / "extras");
  std::filesystem::create_directory_symlink(outside, game / "extras");
  saved.overrides = {{"program_folder", "."}};
  applied = apply(8);
  CHECK(!applied.maintenance.at(646570).ok && !std::filesystem::exists(outside / "deep"));
  host.Shutdown();
}

// A link above the game folder: a settings change makes no folder through it.
void SettingsChangeMakesNoFolderThroughLinkAboveGame() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.session_data_root = fixture.root / "data";
  const auto games = fixture.root / "data/homebrew/FAKE77031/games";
  const auto game = games / "646570";
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(game / "game.exe", pe, 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  fs::create_directories(game / "extras");
  CHECK(chmod((game / "extras").c_str(), 0755) == 0);
  GameSettingsRecord saved;
  config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
  RuntimePrepareRequest request{646570, "/data/homebrew/FAKE77031/games/646570", "internal", "Game"};
  request.launches = {{"", "Play", "game.exe", "", ""}};
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(request);
  WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && s.installs[0].state == PreparationState::kReady;
  }, 60);
  fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
  const auto apply = [&](std::uint64_t revision) {
    saved.revision = revision;
    const auto before = host.Snapshot().maintenance_handled;
    host.Maintain(646570, RuntimeMaintenance::kApplySettings);
    return WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60);
  };
  saved.overrides = {{"program_folder", "extras"}};
  CHECK(apply(1).maintenance.at(646570).ok);
  fs::remove_all(game / "extras");
  const auto elsewhere = fixture.root / "games-elsewhere";
  fs::rename(games, elsewhere);
  fs::create_directory_symlink(elsewhere, games);
  saved.overrides = {{"program_folder", "."}};
  apply(2);
  CHECK(!fs::exists(elsewhere / "646570/extras"));
  host.Shutdown();
}

// Steam's options all for other branches (Monster Boy lists x64/Launcher64.exe and x86/Launcher.exe
// for a debug branch): preparing waits for the player's choice when two of their programs are in the
// folder, then starts the chosen one as Steam's option. One clear program is used without asking.
void PreparesSteamProgramChosenAfterDownload() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.session_data_root = fixture.root / "data";
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/449610";
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  std::filesystem::create_directories(game / "x64");
  std::filesystem::create_directories(game / "x86");
  Write(game / "x64/Launcher64.exe", pe, 0644);
  Write(game / "x86/Launcher.exe", pe, 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  GameSettingsRecord saved;
  config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
  RuntimePrepareRequest request{449610, "/data/homebrew/FAKE77031/games/449610", "internal", "Monster Boy"};
  // Missing.exe (another branch's program) isn't in the download, so it isn't offered.
  request.launches = {{"", "", "x64\\Launcher64.exe", "", ""}, {"", "", "Missing.exe", "", ""},
                      {"", "", "x86\\Launcher.exe", "", "-safe"}};
  request.launches_any_branch = true;

  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(request);
  const auto asked = WaitFor(host, [](const RuntimeSnapshot& s) { return s.refusals.count(449610) != 0; });
  CHECK(asked.refusals.at(449610).find("Choose the program") != std::string::npos && asked.installs.empty());
  const auto& choices = asked.game_setups.at(449610).steam_choices;
  CHECK(choices.size() == 2 && choices[0].path == "x64/Launcher64.exe" && choices[1].path == "x86/Launcher.exe" &&
        !choices[0].helper && !asked.game_setups.at(449610).draft);

  // The player chooses the second: it is prepared as Steam's option, with Steam's arguments.
  saved.steam_launch = "x86/Launcher.exe";
  host.Prepare(request);
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && s.installs[0].state == PreparationState::kReady;
  }, 60);
  if (done.refusals.count(449610)) std::fprintf(stderr, "refused: %s\n", done.refusals.at(449610).c_str());
  CHECK(!done.refusals.count(449610) && done.game_setups.at(449610).steam_choices.empty());
  CHECK(done.generated_recipes.size() == 1 && done.generated_recipes[0].launch_entries[0].executable == "x86/Launcher.exe" &&
        done.generated_recipes[0].launch_entries[0].id != kProgramEntryId &&
        done.generated_recipes[0].launch_entries[0].arguments == "-safe");
  host.Shutdown();
}

void PreparesProgramChosenInSettings() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.session_data_root = fixture.root / "data";
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/1592280";
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(game / "SELACO.exe", pe, 0644);
  Write(game / "Launch.bat", "start Launcher.exe\n", 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  GameSettingsRecord saved;
  bool has_record = false;
  config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> {
    if (!has_record) return std::nullopt;
    return saved;
  };
  RuntimePrepareRequest request{1592280, "/data/homebrew/FAKE77031/games/1592280", "internal", "Selaco"};
  request.launches = {{"", "Play", "Launch.bat", "", ""}};
  const auto profile = fixture.root / "data/playden/games/steam-1592280/library/profiles/playden-steam-1592280.profile";

  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(request);
  const auto refused = WaitFor(host, [](const RuntimeSnapshot& s) { return s.refusals.count(1592280) != 0; });
  CHECK(refused.refusals.at(1592280).find("no Windows program") != std::string::npos && refused.installs.empty());
  // Game settings gets a draft to start from and the folder's programs to pick.
  const auto& setup = refused.game_setups.at(1592280);
  CHECK(setup.draft && setup.draft->launch_entries.empty() && setup.refusal_soft && setup.scanned);
  CHECK(setup.programs.size() == 1 && setup.programs[0].path == "SELACO.exe" && setup.programs[0].architecture == "pe64");

  // The player picks SELACO.exe: Prepare makes the recipe from it and the title starts it.
  has_record = true;
  saved.overrides = {{"program", "SELACO.exe"}, {"architecture", "pe64"}};
  host.Prepare(request);
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && s.installs[0].state == PreparationState::kReady;
  }, 60);
  CHECK(!done.refusals.count(1592280) && !done.game_setups.at(1592280).draft);
  CHECK(done.generated_recipes.size() == 1 && done.generated_recipes[0].launch_entries[0].id == kProgramEntryId);
  CHECK(Read(profile).find("\\games\\1592280\\SELACO.exe\n") != std::string::npos);
  CHECK(Read(profile).find("\narchitecture = pe64\n") != std::string::npos);

  // A later update applies the program's folder too, without preparing the game again; a folder
  // that isn't there is refused and the title keeps what it had.
  fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
  const auto apply = [&](std::uint64_t revision) {
    saved.revision = revision;
    const auto before = host.Snapshot().maintenance_handled;
    host.Maintain(1592280, RuntimeMaintenance::kApplySettings);
    return WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60);
  };
  saved.overrides["program_arguments"] = "-nostartup";
  saved.overrides["program_folder"] = "Elsewhere";
  auto applied = apply(1);
  CHECK(!applied.maintenance.at(1592280).ok &&
        applied.maintenance.at(1592280).message.find("Elsewhere chosen in Game settings is missing") != std::string::npos);
  CHECK(Read(profile).find("working_directory = Z:\\data\\homebrew\\FAKE77031\\games\\1592280\n") != std::string::npos);
  CHECK(applied.installs[0].launch_working_directory.empty() && applied.installs[0].launch_path == "SELACO.exe" &&
        !applied.installs[0].recovery_pending);
  std::filesystem::create_directory(game / "Elsewhere");
  CHECK(chmod((game / "Elsewhere").c_str(), 0755) == 0);
  applied = apply(2);
  if (!applied.maintenance.at(1592280).ok) std::fprintf(stderr, "apply: %s\n", applied.maintenance.at(1592280).message.c_str());
  CHECK(applied.maintenance.at(1592280).ok);
  CHECK(Read(profile).find("\narguments = -nostartup\n") != std::string::npos);
  CHECK(Read(profile).find("working_directory = Z:\\data\\homebrew\\FAKE77031\\games\\1592280\\Elsewhere\n") !=
        std::string::npos);
  CHECK(applied.installs[0].launch_working_directory == "Elsewhere");
  struct stat elsewhere{};  // an owned 0755 folder on the way to dxvk.conf opens for FTP
  CHECK(stat((game / "Elsewhere").c_str(), &elsewhere) == 0 && (elsewhere.st_mode & 07777) == 0777);
  // Another program from the folder: the profile and the install record both name it.
  Write(game / "Other.exe", pe, 0644);
  saved.overrides = {{"program", "Other.exe"}, {"architecture", "pe64"}};
  applied = apply(3);
  if (!applied.maintenance.at(1592280).ok) std::fprintf(stderr, "switch: %s\n", applied.maintenance.at(1592280).message.c_str());
  CHECK(applied.maintenance.at(1592280).ok);
  CHECK(Read(profile).find("\\games\\1592280\\Other.exe\n") != std::string::npos);
  CHECK(applied.installs[0].launch_path == "Other.exe" && applied.installs[0].launch_entry_id == kProgramEntryId &&
        applied.installs[0].launch_working_directory.empty() && applied.installs[0].settings_revision == 3);
  // A program that isn't there is refused before anything changes.
  saved.overrides = {{"program", "Missing.exe"}, {"architecture", "pe64"}};
  applied = apply(4);
  CHECK(!applied.maintenance.at(1592280).ok && applied.maintenance.at(1592280).message.find("missing") != std::string::npos);
  CHECK(Read(profile).find("\\games\\1592280\\Other.exe\n") != std::string::npos &&
        applied.installs[0].launch_path == "Other.exe" && applied.installs[0].settings_revision == 3);
  host.Shutdown();
}

// An Unreal Engine 3 (UDK) game asks for its EULA through UnSetup.exe, which the PS5 cannot
// start; preparing it marks the EULA accepted in the bottle's system.reg instead, once.
void PreparesUdkGameWithEulaAccepted() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.session_data_root = fixture.root / "data";
  std::vector<std::string> lines;
  std::mutex lines_mutex;
  config.log = [&](const std::string& line) {
    std::lock_guard<std::mutex> lock(lines_mutex);
    lines.push_back(line);
  };
  const auto eula_lines = [&] {
    std::lock_guard<std::mutex> lock(lines_mutex);
    std::vector<std::string> found;
    for (const auto& line : lines)
      if (line.rfind("ue3 eula ", 0) == 0) found.push_back(line);
    return found;
  };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/219890";
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x4c; pe[0x45] = 0x01; pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x01;
  Write(game / "Binaries/Win32/UDK.exe", pe, 0644);
  Write(game / "Binaries/UnSetup.exe", "MZ", 0644);
  Write(game / "Binaries/InstallInfo.xml",
        "<?xml version=\"1.0\"?>\r\n<InstallInfo>\r\n  <InstallGuidString>dcf140f3-829e-4033-950d-b3be8d76b933"
        "</InstallGuidString>\r\n</InstallInfo>", 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  RuntimePrepareRequest request{219890, "/data/homebrew/FAKE77031/games/219890", "internal", "Antichamber"};
  request.launches = {{"", "Play", "Binaries\\Win32\\UDK.exe", "", ""}};

  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(request);
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(219890) ||
        (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (done.refusals.count(219890)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(219890).c_str());
  CHECK(!done.refusals.count(219890) && done.installs.size() == 1);
  const auto bottle = fixture.root / "data/playden/games/steam-219890/library/prefixes/game";
  const auto key = std::string("Microsoft\\\\Windows\\\\CurrentVersion\\\\Uninstall\\\\UDK-dcf140f3-829e-4033-950d-b3be8d76b933]");
  const auto system_reg = Read(bottle / "system.reg");
  CHECK(system_reg.find("[Software\\\\" + key) != std::string::npos);
  CHECK(system_reg.find("[Software\\\\Wow6432Node\\\\" + key) != std::string::npos);
  // The Visual C++ runtime key follows (VcRuntimeStep), so the backup is the hive with the EULA already in it.
  CHECK(system_reg.find("[Software\\\\Microsoft\\\\VisualStudio\\\\14.0\\\\VC\\\\Runtimes\\\\x64]") != std::string::npos);
  CHECK(system_reg.find("\"Version\"=\"14.50.35719.0\"") != std::string::npos);
  CHECK(Read(bottle / "system.reg.playden-backup").find("[Software\\\\" + key) != std::string::npos);
  CHECK(Read(bottle / "system.reg.playden-backup").find("VisualStudio") == std::string::npos);
  auto logged = eula_lines();
  CHECK(!logged.empty() && logged.front() == "ue3 eula app=219890 guid=dcf140f3-829e-4033-950d-b3be8d76b933 written=1");

  // Repair runs the fixups again: the value is already there, so nothing is rewritten.
  fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
  const auto before = host.Snapshot().maintenance_handled;
  host.Maintain(219890, RuntimeMaintenance::kRepair);
  const auto repaired = WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60);
  if (!repaired.maintenance.at(219890).ok) std::fprintf(stderr, "repair: %s\n", repaired.maintenance.at(219890).message.c_str());
  CHECK(repaired.maintenance.at(219890).ok);
  CHECK(Read(bottle / "system.reg") == system_reg);
  logged = eula_lines();
  CHECK(logged.back() == "ue3 eula app=219890 guid=dcf140f3-829e-4033-950d-b3be8d76b933 written=0");
  host.Shutdown();
}

// #1329: a Source game with an add-on installer (Left 4 Dead 2) runs bin\addoninstaller.exe /register when .vpk
// files aren't registered, and the PS5 cannot start it; preparing the game registers them in system.reg instead, once.
void PreparesSourceGameWithVpkRegistered() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.session_data_root = fixture.root / "data";
  std::vector<std::string> lines;
  std::mutex lines_mutex;
  config.log = [&](const std::string& line) {
    std::lock_guard<std::mutex> lock(lines_mutex);
    lines.push_back(line);
  };
  const auto addon_lines = [&] {
    std::lock_guard<std::mutex> lock(lines_mutex);
    std::vector<std::string> found;
    for (const auto& line : lines)
      if (line.rfind("source addons ", 0) == 0) found.push_back(line);
    return found;
  };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/550";
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x4c; pe[0x45] = 0x01; pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x01;
  Write(game / "left4dead2.exe", pe, 0644);
  Write(game / "bin/engine.dll", "MZ", 0644);
  Write(game / "bin/addoninstaller.exe", "MZ", 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  RuntimePrepareRequest request{550, "/data/homebrew/FAKE77031/games/550", "internal", "Left 4 Dead 2"};
  request.launches = {{"", "Play", "left4dead2.exe", "", ""}};

  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(request);
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(550) ||
        (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (done.refusals.count(550)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(550).c_str());
  CHECK(!done.refusals.count(550) && done.installs.size() == 1);
  const auto bottle = fixture.root / "data/playden/games/steam-550/library/prefixes/game";
  const auto system_reg = Read(bottle / "system.reg");
  CHECK(system_reg.find("[Software\\\\Classes\\\\.vpk] 1760000000\n@=\"sourceaddonfile\"\n") != std::string::npos);
  CHECK(system_reg.find("[Software\\\\Classes\\\\sourceaddonfile\\\\shell\\\\open\\\\command] 1760000000\n"
                        "@=\"Z:\\\\data\\\\homebrew\\\\FAKE77031\\\\games\\\\550\\\\bin\\\\addoninstaller.exe %1\"\n") !=
        std::string::npos);
  auto logged = addon_lines();
  CHECK(logged.size() == 1 && logged.front() == "source addons app=550 registered .vpk");

  // Repair runs the fixups again: the values are already there, so nothing is rewritten or logged.
  fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
  const auto before = host.Snapshot().maintenance_handled;
  host.Maintain(550, RuntimeMaintenance::kRepair);
  const auto repaired = WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60);
  if (!repaired.maintenance.at(550).ok) std::fprintf(stderr, "repair: %s\n", repaired.maintenance.at(550).message.c_str());
  CHECK(repaired.maintenance.at(550).ok);
  CHECK(Read(bottle / "system.reg") == system_reg);
  CHECK(addon_lines().size() == 1);
  host.Shutdown();
}

// A Windows DLL that imports one other DLL: a PE32 or PE32+ header, one section, an import table.
std::string ImportingDll(bool pe64, const std::string& import) {
  std::string bytes(0x600, '\0');
  const auto put16 = [&](std::size_t at, unsigned value) { bytes[at] = char(value & 0xff); bytes[at + 1] = char(value >> 8); };
  const auto put32 = [&](std::size_t at, std::uint32_t value) { put16(at, value & 0xffff); put16(at + 2, value >> 16); };
  const std::size_t optional_size = pe64 ? 0xf0 : 0xe0, optional = 0x58;
  bytes[0] = 'M'; bytes[1] = 'Z'; put32(0x3c, 0x40); bytes[0x40] = 'P'; bytes[0x41] = 'E';
  put16(0x44, pe64 ? 0x8664 : 0x014c);
  put16(0x46, 1);
  put16(0x54, static_cast<unsigned>(optional_size));
  put16(optional, pe64 ? 0x20b : 0x10b);
  put32(optional + (pe64 ? 112 : 96) + 8, 0x1000);  // imports at the section's start
  const std::size_t row = optional + optional_size;
  bytes.replace(row, 5, ".data");
  put32(row + 8, 0x200); put32(row + 12, 0x1000); put32(row + 16, 0x200); put32(row + 20, 0x400);
  put32(0x400 + 12, 0x1100);  // the descriptor's DLL name
  bytes.replace(0x500, import.size(), import);
  return bytes;
}

// A game whose plugin imports Microsoft's MFC gets MFC's files in its bottle from the Visual C++ redistributable.
// An upgrade, not a condition: the preparation that can't download it still ends Ready. Start-up never downloads
// (settings published there leave MFC for Play); a Play that can't download it still starts the game with a notice,
// and the next Play installs it with a progress line; later Plays neither walk the folder nor download again.
void PlayInstallsMfcForGameThatImportsIt() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.session_data_root = fixture.root / "data";
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return "00000000-0000-4000-8000-" + std::string(11 - std::to_string(uuids).size(), '0') + "1" + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  std::string session;
  config.launch_title = [&session](const std::string&, const std::vector<std::string>& arguments) {
    session = arguments.at(0).substr(8);  // "session=<UUID>"
    return TitleResult{true, 0, "launch"};
  };
  GameSettingsRecord saved;
  config.settings_record = [&saved](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
  std::vector<std::string> lines;
  std::mutex lines_mutex;
  config.log = [&](const std::string& line) {
    std::lock_guard<std::mutex> lock(lines_mutex);
    lines.push_back(line);
  };
  const auto logged = [&](const char* prefix) {
    std::lock_guard<std::mutex> lock(lines_mutex);
    std::vector<std::string> found;
    for (const auto& line : lines)
      if (line.rfind(prefix, 0) == 0) found.push_back(line);
    return found;
  };
  // Microsoft's bundles stand in for by synthetic ones, at their own pinned hashes.
  const auto x64_bundle = playden::test::msi::MfcBundle(true), x86_bundle = playden::test::msi::MfcBundle(false);
  const auto vc2005_setup = playden::test::msi::Vc2005Setup();
  config.vc_redists = {
      {"x86", "https://download.example/x86/VC_redist.x86.exe", *HashArtifactBytes(x86_bundle), x86_bundle.size(),
       "vcRuntimeAdditional_x86", "14.44.35211"},
      {"x64", "https://download.example/x64/VC_redist.x64.exe", *HashArtifactBytes(x64_bundle), x64_bundle.size(),
       "vcRuntimeAdditional_x64", "14.44.35211"},
      {"x86", "https://download.example/vc2005/vcredist_x86.EXE", *HashArtifactBytes(vc2005_setup), vc2005_setup.size(),
       "vcredist.msi", "8.0.50727.6195", "80"}};
  config.redist_retry_wait = std::chrono::seconds(1);
  std::atomic<bool> online{false};
  std::atomic<int> fetches{0};
  std::atomic<RuntimeHost*> current_host{nullptr};
  std::atomic<bool> progress_shown{false};
  config.fetch_range = [&](const std::string& url, std::uint64_t offset, std::uint64_t length, const std::atomic<bool>&,
                           std::string* error) -> std::optional<std::string> {
    ++fetches;
    if (auto* host = current_host.load()) {
      const auto progress = host->Snapshot().play_progress;
      if (progress.count(220) && progress.at(220) == kPlayDownloadingMfc) progress_shown = true;
    }
    if (!online) {
      *error = "offline";
      return std::nullopt;
    }
    const auto& bundle = url.find("vc2005") != std::string::npos ? vc2005_setup
                         : url.find("x64") != std::string::npos ? x64_bundle : x86_bundle;
    return bundle.substr(offset, length);
  };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  Write(game / "hl2.exe", "existing-game", 0644);
  Write(game / "bin/chroma.dll", ImportingDll(true, "MFC140U.dll"), 0644);
  const auto windows = fixture.root / "data/playden/games/steam-220/library/prefixes/game/drive_c/windows";
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(Hl2());
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(220) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (done.refusals.count(220)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(220).c_str());
    CHECK(!done.refusals.count(220) && done.installs.size() == 1);
    const auto upgrades = logged("mfc upgrade ");
    CHECK(upgrades.size() == 2);
    CHECK(upgrades[0] == "mfc upgrade app=220 arch=x64 mfc=140 program=bin/chroma.dll skipped: the download failed at byte 0: offline");
    // Three attempts; the preparation's later pass over its steps doesn't wait for the network again.
    CHECK(upgrades[1] == "mfc upgrade app=220 arch=x64 mfc=140 program=bin/chroma.dll skipped: its download failed 0 s ago; "
                         "it is tried again from 1 s");
    CHECK(fetches == 3);
    CHECK(logged("mfc scan app=220 programs=").size() >= 1);
    CHECK(!fs::exists(windows / "system32/mfc140u.dll"));
    host.Shutdown();
  }
  // Settings saved while Playden was closed are published at start-up, which doesn't download.
  saved.revision = 1;
  saved.overrides = {{"resolution", "1280x720"}};
  online = true;
  RuntimeHost host(config);
  current_host = &host;
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  CHECK(!logged("startup settings app=220 applied").empty());
  CHECK(fetches == 3);
  CHECK(logged("mfc upgrade ").back() ==
        "mfc upgrade app=220 arch=x64 mfc=140 program=bin/chroma.dll waits for Play: start-up and background work don't download");
  const auto end_session = [&] {
    const auto sessions = fixture.root / "data/playden/games/steam-220/logs/sessions";
    fs::create_directories(sessions);
    CHECK(chmod((fixture.root / "data/playden/games/steam-220/logs").c_str(), 0700) == 0);
    CHECK(chmod(sessions.c_str(), 0700) == 0);
    Write(sessions / (session + ".json"),
          R"({"schema_version":1,"session_id":")" + session +
              R"(","install_id":"steam-220","title_id":"FAKE78001","origin":"playden","settings_revision":1,)"
              R"("runtime_bundle_id":"wine-wow64","phase":"exited"})" "\n", 0600);
    WaitFor(host, [](const RuntimeSnapshot& s) { return s.launch && s.launch->state == LaunchState::kExited; }, 30);
  };
  // A Play that can't download it still starts the game, and says why it may stop.
  online = false;
  host.Play(220);
  auto played = WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  CHECK(played.play_notices.count(220) && played.play_notices.at(220) == kPlayMfcNotDownloaded);
  CHECK(!played.play_progress.count(220) && progress_shown);
  CHECK(host.Handoff());
  end_session();

  // The game updates with a 32-bit tool that needs MFC as well, and a 32-bit program that needs Visual C++ 2005's
  // (Fahrenheit Remastered's game); the next Play installs all three.
  Write(game / "tools/editor.dll", ImportingDll(false, "mfc140.dll"), 0644);
  Write(game / "FahrenheitSub.exe", ImportingDll(false, "MFC80.DLL"), 0644);
  online = true;
  progress_shown = false;
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));  // past the retry wait
  host.Play(220);
  played = WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  CHECK(progress_shown && !played.play_progress.count(220) && !played.play_notices.count(220));
  CHECK(Read(windows / "system32/mfc140u.dll") == "MFC64U" && Read(windows / "system32/mfcm140.dll") == "MFCM64");
  CHECK(Read(windows / "syswow64/mfc140u.dll") == "MFC32U");
  CHECK(!fs::exists(windows / "system32/msvcp140.dll") && !fs::exists(windows / "syswow64/msvcp140.dll"));
  CHECK(Read(fixture.root / "data/playden/redist/vc-14.44.35211/x64/VC_redist.x64.exe") == x64_bundle);
  CHECK(Read(fixture.root / "data/playden/redist/vc-14.44.35211/x86/VC_redist.x86.exe") == x86_bundle);
  // MFC 8 as side-by-side assemblies, where Wine looks them up; its C runtime stays Wine's.
  const std::string mfc80 = playden::test::msi::kVc2005MfcFolder;
  CHECK(Read(windows / "winsxs" / mfc80 / "mfc80.dll") == "MFC80");
  CHECK(Read(windows / "winsxs/manifests" / (mfc80 + ".manifest")) == "<assembly>MFC</assembly>");
  CHECK(!fs::exists(windows / "winsxs/x86_microsoft.vc80.crt_1fc8b3b9a1e18e3b_8.0.50727.6195_none_d09154e044272b9a"));
  CHECK(Read(fixture.root / "data/playden/redist/vc-8.0.50727.6195/x86/vcredist_x86.EXE") == vc2005_setup);
  auto upgrades = logged("mfc upgrade ");
  CHECK(upgrades[upgrades.size() - 3].rfind("mfc upgrade app=220 arch=x64 mfc=140 program=bin/chroma.dll installed files=2 from=download ms=", 0) == 0);
  CHECK(upgrades[upgrades.size() - 2].rfind("mfc upgrade app=220 arch=x86 mfc=140 program=tools/editor.dll installed files=2 from=download ms=", 0) == 0);
  CHECK(upgrades.back().rfind("mfc upgrade app=220 arch=x86 mfc=80 program=FahrenheitSub.exe installed files=8 from=download ms=", 0) == 0);
  CHECK(host.Handoff());
  end_session();

  // Installed once: the next Play neither walks the game folder nor downloads, even without the kept copy.
  const auto count = logged("mfc ").size();
  const int fetched = fetches;
  fs::remove_all(fixture.root / "data/playden/redist");
  host.Play(220);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  CHECK(logged("mfc ").size() == count && fetches == fetched);
  CHECK(Read(windows / "system32/mfc140u.dll") == "MFC64U");
  CHECK(host.Handoff());
  end_session();

  // With everything found installed, an update the game's file list shows is still walked again: it may bring a
  // program that needs another MFC. A scan from a known file list is kept while the list stays the same.
  const auto prefix = fixture.root / "data/playden/games/steam-220/library/prefixes/game";
  fs::remove(prefix / ".playden-mfc");
  Write(game / ".playden-files", "f\thl2.exe\n", 0644);
  const auto scans = [&] { return logged("mfc scan app=220 ").size(); };
  auto before = scans();
  host.Play(220);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  CHECK(scans() == before + 1);
  CHECK(host.Handoff());
  end_session();
  before = scans();
  host.Play(220);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  CHECK(scans() == before);
  CHECK(host.Handoff());
  end_session();
  Write(game / ".playden-files", "f\thl2.exe\nf\tnew.exe\n", 0644);
  host.Play(220);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  CHECK(scans() == before + 1);
  current_host = nullptr;
  host.Shutdown();
}

// MFC from Steam's shared depots (app 228980) first: Kenshi's MFC 10, which no pinned download carries, and MFC 14
// without Microsoft's download. A depot Steam refuses falls back to the pinned download (MFC 8); one that can't be
// had without a pinned one leaves the game to start without it, with the notice. Start-up only takes kept copies.
void PlayInstallsMfcFromSteamsSharedDepots() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.session_data_root = fixture.root / "data";
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return "00000000-0000-4000-8000-" + std::string(11 - std::to_string(uuids).size(), '0') + "1" + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  std::string session;
  config.launch_title = [&session](const std::string&, const std::vector<std::string>& arguments) {
    session = arguments.at(0).substr(8);  // "session=<UUID>"
    return TitleResult{true, 0, "launch"};
  };
  GameSettingsRecord saved;
  config.settings_record = [&saved](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
  std::vector<std::string> lines;
  std::mutex lines_mutex;
  config.log = [&](const std::string& line) {
    std::lock_guard<std::mutex> lock(lines_mutex);
    lines.push_back(line);
  };
  const auto logged = [&](const char* prefix) {
    std::lock_guard<std::mutex> lock(lines_mutex);
    std::vector<std::string> found;
    for (const auto& line : lines)
      if (line.rfind(prefix, 0) == 0) found.push_back(line);
    return found;
  };
  // Microsoft's pinned downloads, synthetic at their own hashes: MFC 14 for x64 and MFC 8 for x86.
  const auto x64_bundle = playden::test::msi::MfcBundle(true);
  const auto vc2005_setup = playden::test::msi::Vc2005Setup();
  config.vc_redists = {
      {"x64", "https://download.example/x64/VC_redist.x64.exe", *HashArtifactBytes(x64_bundle), x64_bundle.size(),
       "vcRuntimeAdditional_x64", "14.44.35211"},
      {"x86", "https://download.example/vc2005/vcredist_x86.EXE", *HashArtifactBytes(vc2005_setup), vc2005_setup.size(),
       "vcredist.msi", "8.0.50727.6195", "80"}};
  config.redist_retry_wait = std::chrono::seconds(10);  // longer than a Play on a loaded machine
  std::vector<std::string> fetched_urls;
  std::mutex fetch_mutex;
  std::atomic<bool> online{true};
  config.fetch_range = [&](const std::string& url, std::uint64_t offset, std::uint64_t length, const std::atomic<bool>&,
                           std::string* error) -> std::optional<std::string> {
    std::lock_guard<std::mutex> lock(fetch_mutex);
    fetched_urls.push_back(url);
    if (!online) {
      *error = "offline";
      return std::nullopt;
    }
    const auto& bundle = url.find("vc2005") != std::string::npos ? vc2005_setup : x64_bundle;
    return bundle.substr(offset, length);
  };
  // Steam's depots: what each holds once downloaded, and how Steam answers.
  const auto steam_root = fixture.root / "data/playden/redist/steam";
  std::map<std::uint32_t, std::pair<std::string, std::string>> depot_files = {
      {228989, {"_CommonRedist/vcredist/2022/VC_redist.x64.exe", playden::test::msi::MfcBundle(true)}},
      {228983, {"_CommonRedist/vcredist/2010/vcredist_x86.exe", playden::test::msi::Vc2010Setup(false)}},
      {229033, {"_CommonRedist/PhysX/9.14.0702/PhysX-9.14.0702-SystemSoftware.msi",
                playden::test::msi::RuntimePackage("AGEIA Technologies", {{"PhysXCore.dll", "CORE"}})}}};
  std::map<std::uint32_t, RuntimeHostConfig::SharedDepot::Status> answers = {
      {228989, RuntimeHostConfig::SharedDepot::Status::kReady},
      {228983, RuntimeHostConfig::SharedDepot::Status::kReady},
      {229033, RuntimeHostConfig::SharedDepot::Status::kReady},
      {228981, RuntimeHostConfig::SharedDepot::Status::kRefused},
      {228984, RuntimeHostConfig::SharedDepot::Status::kUnavailable}};
  std::set<std::uint32_t> kept;
  std::vector<std::pair<std::uint32_t, bool>> asked;  // depot, download
  std::atomic<RuntimeHost*> current_host{nullptr};
  std::atomic<bool> progress_shown{false};
  std::mutex depot_mutex;
  // The signed-in account, read by the worker before its hold; only it lets the hook download.
  config.online_session = []() -> std::optional<playden::runtime::OnlineSession> {
    playden::runtime::OnlineSession session;
    session.steam_id = 76561197960287930ull;
    session.account_name = "player";
    session.refresh_token = "token";
    return session;
  };
  config.shared_redist = [&](std::uint32_t depot, const std::string& file_name, const playden::runtime::OnlineSession* account,
                             const std::atomic<bool>&) {
    std::lock_guard<std::mutex> lock(depot_mutex);
    const bool download = account != nullptr;
    CHECK(!account || (account->account_name == "player" && account->refresh_token == "token"));
    asked.emplace_back(depot, download);
    if (download)
      if (auto* host = current_host.load()) {
        const auto progress = host->Snapshot().play_progress;
        if (progress.count(220) && progress.at(220) == kPlayDownloadingMfc) progress_shown = true;
      }
    RuntimeHostConfig::SharedDepot out;
    const auto folder = steam_root / std::to_string(depot);
    const auto file = [&] {
      const auto& path = depot_files.at(depot).first;
      CHECK(fs::path(path).filename() == file_name);
      return (folder / path).string();
    };
    if (kept.count(depot)) {
      out.status = RuntimeHostConfig::SharedDepot::Status::kReady;
      out.file = file();
      return out;
    }
    out.status = RuntimeHostConfig::SharedDepot::Status::kNotCached;
    if (!download) return out;
    out.status = !online ? RuntimeHostConfig::SharedDepot::Status::kUnavailable
                 : answers.count(depot) ? answers.at(depot) : RuntimeHostConfig::SharedDepot::Status::kFailed;
    if (out.status != RuntimeHostConfig::SharedDepot::Status::kReady) {
      out.detail = "steam said no";
      return out;
    }
    const auto& [path, bytes] = depot_files.at(depot);
    Write(folder / path, bytes, 0644);
    kept.insert(depot);
    out.file = file();
    out.downloaded = true;
    return out;
  };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  // The game's program uses PhysX 2.8.1 (its NxCooking.dll says so) and ships no package for it.
  Write(game / "hl2.exe", ImportingDll(false, "PhysXLoader.dll"), 0644);
  {
    std::string resource("MZ", 2);
    for (const char value : std::string("VS_VERSION_INFO")) { resource += value; resource += '\0'; }
    resource += std::string(6, '\0');
    resource += std::string("\xBD\x04\xEF\xFE\x00\x00\x01\x00", 8);  // signature, struct version
    resource += std::string("\x08\x00\x02\x00\x0F\x00\x01\x00", 8);  // 2.8 and 1.15, low words first
    Write(game / "NxCooking.dll", resource, 0644);
  }
  Write(game / "bin/chroma.dll", ImportingDll(true, "MFC140U.dll"), 0644);
  Write(game / "kenshi.exe", ImportingDll(false, "mfc100u.dll"), 0644);
  Write(game / "FahrenheitSub.exe", ImportingDll(false, "MFC80.DLL"), 0644);
  Write(game / "tools/old.dll", ImportingDll(true, "mfc110.dll"), 0644);
  const auto windows = fixture.root / "data/playden/games/steam-220/library/prefixes/game/drive_c/windows";
  const auto end_session = [&](RuntimeHost& host) {
    const auto sessions = fixture.root / "data/playden/games/steam-220/logs/sessions";
    fs::create_directories(sessions);
    CHECK(chmod((fixture.root / "data/playden/games/steam-220/logs").c_str(), 0700) == 0);
    CHECK(chmod(sessions.c_str(), 0700) == 0);
    Write(sessions / (session + ".json"),
          R"({"schema_version":1,"session_id":")" + session +
              R"(","install_id":"steam-220","title_id":"FAKE78001","origin":"playden","settings_revision":1,)"
              R"("runtime_bundle_id":"wine-wow64","phase":"exited"})" "\n", 0600);
    WaitFor(host, [](const RuntimeSnapshot& s) { return s.launch && s.launch->state == LaunchState::kExited; }, 30);
  };
  // Offline while the game is set up: nothing is installed, and the game is ready all the same.
  online = false;
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(Hl2());
    const auto prepared = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(220) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    CHECK(!prepared.refusals.count(220));
    CHECK(!fs::exists(windows / "system32/mfc140u.dll") && kept.empty());
    host.Shutdown();
  }
  {
    std::lock_guard<std::mutex> lock(depot_mutex);
    asked.clear();
  }
  // Settings saved while Playden was closed are published at start-up, which doesn't download.
  saved.revision = 1;
  saved.overrides = {{"resolution", "1280x720"}};
  online = true;
  std::this_thread::sleep_for(std::chrono::milliseconds(10100));  // past the retry wait
  RuntimeHost host(config);
  current_host = &host;
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  CHECK(!logged("startup settings app=220 applied").empty());
  CHECK(kept.empty());
  {
    std::lock_guard<std::mutex> lock(depot_mutex);
    CHECK(!asked.empty() && std::all_of(asked.begin(), asked.end(), [](const auto& call) { return !call.second; }));
  }
  {
    std::lock_guard<std::mutex> lock(fetch_mutex);
    fetched_urls.clear();
  }
  host.Play(220);
  auto played = WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  // MFC 14 and 10 from Steam's depots, downloaded once; MFC 8's depot refused, so Microsoft's download; MFC 11 can't be
  // had at all (Steam unavailable, no pinned download): the game starts, with the notice.
  CHECK(Read(windows / "system32/mfc140u.dll") == "MFC64U");
  CHECK(Read(windows / "syswow64/mfc100u.dll") == "MFC100U-32" && !fs::exists(windows / "syswow64/msvcr100.dll"));
  CHECK(Read(windows / "winsxs" / playden::test::msi::kVc2005MfcFolder / "mfc80.dll") == "MFC80");
  CHECK(!fs::exists(windows / "system32/mfc110.dll"));
  CHECK(played.play_notices.count(220) && played.play_notices.at(220) == kPlayMfcNotDownloaded);
  CHECK(progress_shown && !played.play_progress.count(220));
  {
    std::lock_guard<std::mutex> lock(fetch_mutex);
    CHECK(fetched_urls.size() == 1 && fetched_urls[0].find("vc2005") != std::string::npos);  // never MFC 14's
  }
  const auto upgrades = logged("mfc upgrade app=220 ");
  const auto has = [&](const std::string& start) {
    return std::any_of(upgrades.begin(), upgrades.end(), [&](const std::string& line) { return line.rfind(start, 0) == 0; });
  };
  CHECK(has("mfc upgrade app=220 arch=x64 mfc=140 program=bin/chroma.dll installed files=2 from=steam depot 228989 downloaded ms="));
  CHECK(has("mfc upgrade app=220 arch=x86 mfc=100 program=kenshi.exe installed files=3 from=steam depot 228983 downloaded ms="));
  CHECK(has("mfc upgrade app=220 arch=x86 mfc=80 program=FahrenheitSub.exe steam depot 228981 refused: steam said no; "
            "Microsoft's download instead"));
  CHECK(has("mfc upgrade app=220 arch=x86 mfc=80 program=FahrenheitSub.exe installed files=8 from=download ms="));
  CHECK(has("mfc upgrade app=220 arch=x64 mfc=110 program=tools/old.dll skipped: depot 228984 unavailable: steam said no"));
  // PhysX 2.8.1's package from depot 229033, as nothing in the game folder carries it.
  const auto physx = logged("redist app=220 physx engine=");
  CHECK(std::any_of(physx.begin(), physx.end(), [](const std::string& line) {
    return line.rfind("redist app=220 physx engine=2.8.1 depot 229033 result=installed downloaded "
                      "detail=PhysX-9.14.0702-SystemSoftware.msi files=1 ms=", 0) == 0;
  }));
  CHECK(Read(windows.parent_path() / "Program Files (x86)/AGEIA Technologies/PhysXCore.dll") == "CORE");
  CHECK(host.Handoff());
  end_session(host);

  // Installed: the next Play neither downloads nor installs again, from either source; MFC 11's failed download isn't
  // tried again right away.
  {
    std::lock_guard<std::mutex> lock(depot_mutex);
    asked.clear();
  }
  const auto count = logged("mfc upgrade ").size();
  host.Play(220);
  played = WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  {
    std::lock_guard<std::mutex> lock(depot_mutex);
    // Only kept copies are looked for: MFC 11's depot (its download failed a moment ago) and PhysX's (this stand-in
    // package has no real engine, so the engine still reads as missing; the package is not installed again).
    CHECK(!asked.empty() && std::all_of(asked.begin(), asked.end(), [](const auto& call) {
      return !call.second && (call.first == 228984 || call.first == 229033);
    }));
    CHECK(std::any_of(asked.begin(), asked.end(), [](const auto& call) { return call.first == 228984; }));
  }
  const auto again = logged("redist app=220 physx engine=");
  CHECK(again.back().rfind("redist app=220 physx engine=2.8.1 depot 229033 result=already kept", 0) == 0);
  const auto after = logged("mfc upgrade ");
  CHECK(after.size() > count && after.back().find("depot 228984 download failed ") != std::string::npos &&
        after.back().find(" s ago") != std::string::npos);
  {
    std::lock_guard<std::mutex> lock(fetch_mutex);
    CHECK(fetched_urls.size() == 1);
  }
  CHECK(host.Handoff());
  end_session(host);

  // Once Steam gives it, MFC 11 comes in too (past the retry wait), from a fresh download.
  answers[228984] = RuntimeHostConfig::SharedDepot::Status::kReady;
  depot_files[228984] = {"_CommonRedist/vcredist/2012/vcredist_x64.exe", playden::test::msi::MfcBundle(true, true, true, 64)};
  std::this_thread::sleep_for(std::chrono::milliseconds(10100));
  host.Play(220);
  played = WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  // This synthetic bundle carries MFC 14's files only: the wrong package for MFC 11 is refused and nothing goes in.
  const auto last = logged("mfc upgrade ");
  CHECK(last.size() > after.size() &&
        last.back().rfind("mfc upgrade app=220 arch=x64 mfc=110 program=tools/old.dll skipped: depot 228984: ", 0) == 0);
  CHECK(kept.count(228984) && !fs::exists(windows / "system32/mfc110.dll"));
  CHECK(played.play_notices.count(220) && played.play_notices.at(220) == kPlayMfcNotInstalled);
  current_host = nullptr;
  host.Shutdown();
}

// Playden ships more recipes than the one the kit carries: a game with its own shipped recipe
// (FF XIII) is prepared by a kit packaged for HL2, with the recipe's bottle values written.
void ShippedRecipePreparesWithAnotherKitsRecipe() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  Write(fixture.root / "data/homebrew/FAKE77031/games/292120/white_data/prog/win/bin/ffxiiiimg.exe", "existing-game", 0644);
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare({292120, "/data/homebrew/FAKE77031/games/292120", "internal", "Final Fantasy XIII"});
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(292120) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (done.refusals.count(292120)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(292120).c_str());
  CHECK(!done.refusals.count(292120) && done.installs.size() == 1 && done.installs[0].runtime_number == 292120);
  CHECK(Read(config.state_root / "installs.json").find("\"recipe_id\":\"steam-292120-ffxiii-v1\"") != std::string::npos);
  const auto game = fixture.root / "data/playden/games/steam-292120";
  CHECK(Read(game / "library/profiles/playden-steam-292120.profile").find("ffxiiiimg.exe") != std::string::npos);
  CHECK(Read(game / "library/prefixes/game/user.reg").find("\"VideoMemorySize\"=\"4096\"") != std::string::npos);
  // A restart resolves the record again through the same rule.
  host.Shutdown();
  RuntimeHost restarted(config);
  CHECK(restarted.Start());
  const auto reloaded = WaitFor(restarted, Started);
  CHECK(reloaded.installs.size() == 1 && reloaded.installs[0].state == PreparationState::kReady);
  restarted.Shutdown();
}

// Batman: Arkham Asylum's shipped recipe writes Language into the game folder's UserEngine.ini at preparation, so
// the game does not start its launcher; a language already there stays.
void ShippedRecipeWritesGameIni(bool language_chosen) {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/35140";
  Write(game / "Binaries/ShippingPC-BmGame.exe", "existing-game", 0644);
  const std::string shipped = "[Configuration]\r\nBasedOn=..\\BmGame\\Config\\DefaultEngine.ini\r\n\r\n"
                              "[Engine.Engine]\r\nbSubtitlesEnabled=FALSE\r\n";
  const auto ini = shipped + (language_chosen ? "Language=deu\r\n" : "");
  Write(game / "BmGame/Config/UserEngine.ini", ini, 0644);
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare({35140, "/data/homebrew/FAKE77031/games/35140", "internal", "Batman: Arkham Asylum GOTY Edition"});
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(35140) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (done.refusals.count(35140)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(35140).c_str());
  CHECK(!done.refusals.count(35140) && done.installs.size() == 1);
  CHECK(Read(config.state_root / "installs.json").find("\"recipe_id\":\"steam-35140-arkhamasylum-v1\"") != std::string::npos);
  CHECK(Read(game / "BmGame/Config/UserEngine.ini") == (language_chosen ? ini : shipped + "Language=int\r\n"));
  host.Shutdown();
}

// UNCHARTED: Legacy of Thieves Collection saves the GPU's device ID in screeninfo.cfg and asks, in a Windows box the
// controller can't answer, whether to reset its graphics settings when the ID it reads at start differs (#1298). The
// ID changed with Playden (Intel's 56a0 from the old recipe, 0 from older runtime kits), so Playden puts the one this
// start reports in the file before every start and keeps the rest: the published dxvk.conf's, else RADV's on a title
// runtime that reports one. An older title runtime with no dxvk.conf ID leaves the file alone.
void UnchartedSavedGpuIdFollowsRuntime(bool amd_ags) {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  auto kit = SyntheticKit(fixture.root / "kit");
  if (amd_ags) kit.capabilities.push_back(kKitAmdAgs);
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  std::vector<std::string> logged;
  std::mutex log_mutex;
  config.log = [&](const std::string& line) {
    std::lock_guard<std::mutex> lock(log_mutex);
    if (line.rfind("saved gpu id ", 0) == 0) logged.push_back(line);
  };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/1659420";
  Write(game / "u4.exe", "existing-game", 0644);
  const auto screen = [](const std::string& device) {
    return "DisplayMode=1\nResolutionWidth=1920\nResolutionHeight=1080\nAspectRatioMode=0\nWindowX=0\nWindowY=0\n"
           "DeviceId=" + device + "\nMonitor=0\nDLSS=0\nFSR2=4\nAdvDisplayPreset=4\n";
  };
  const auto saved = game / "Uncharted4_data/screeninfo.cfg";
  Write(saved, screen("56a0"), 0666);
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare({1659420, "/data/homebrew/FAKE77031/games/1659420", "internal", "UNCHARTED: Legacy of Thieves Collection"});
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(1659420) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (done.refusals.count(1659420)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(1659420).c_str());
  CHECK(!done.refusals.count(1659420) && done.installs.size() == 1);
  CHECK(Read(config.state_root / "installs.json").find("\"recipe_id\":\"steam-1659420-uncharted-v1\"") != std::string::npos);
  CHECK(Read(saved) == screen(amd_ags ? "13fe" : "56a0"));
  // An older runtime kit wrote 0, and a player who started the game there comes back: Play puts the ID right again.
  Write(saved, screen("0"), 0666);
  host.Play(1659420);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.plays_handled > 0; }, 30);
  CHECK(Read(saved) == screen(amd_ags ? "13fe" : "0"));
  // A copy still published with the Intel recipe's dxvk.conf reports Intel's ID until it is published again: that is
  // the one it gets.
  Write(game / "dxvk.conf", "# Playden\ndxgi.customVendorId = 8086\nd3d9.customVendorId = 8086\n"
                            "dxgi.customDeviceId = 56a0\nd3d9.customDeviceId = 56a0\n", 0644);
  Write(saved, screen("0"), 0666);
  host.Play(1659420);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.plays_handled > 1; }, 30);
  CHECK(Read(saved) == screen("56a0"));
  host.Shutdown();
  std::lock_guard<std::mutex> lock(log_mutex);
  if (amd_ags)
    CHECK(logged == (std::vector<std::string>{
                        "saved gpu id app=1659420 Uncharted4_data/screeninfo.cfg 56a0 -> 13fe",
                        "saved gpu id app=1659420 Uncharted4_data/screeninfo.cfg 0 -> 13fe",
                        "saved gpu id app=1659420 Uncharted4_data/screeninfo.cfg 0 -> 56a0"}));
  else
    CHECK(logged == (std::vector<std::string>{"saved gpu id app=1659420 Uncharted4_data/screeninfo.cfg 0 -> 56a0"}));
}

// A Play that publishes new settings runs the preparation steps before the publication rewrites dxvk.conf. The saved
// GPU follows the dxvk.conf the publication leaves: Reported graphics card = Intel, then back to the default.
void UnchartedSavedGpuIdFollowsPublishedConfig() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities.push_back(kKitAmdAgs);
  kit.capabilities.push_back(kKitDxvkConfig);
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  GameSettingsRecord saved;
  saved.revision = 1;
  saved.overrides = {{"reported_gpu", "intel"}};
  std::mutex saved_mutex;
  config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> {
    std::lock_guard<std::mutex> lock(saved_mutex);
    return saved;
  };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/1659420";
  Write(game / "u4.exe", "existing-game", 0644);
  const auto screen = [](const std::string& device) { return "DisplayMode=1\nDeviceId=" + device + "\nMonitor=0\n"; };
  const auto file = game / "Uncharted4_data/screeninfo.cfg";
  Write(file, screen("13fe"), 0666);
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare({1659420, "/data/homebrew/FAKE77031/games/1659420", "internal", "UNCHARTED: Legacy of Thieves Collection"});
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(1659420) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (done.refusals.count(1659420)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(1659420).c_str());
  CHECK(!done.refusals.count(1659420) && done.installs.size() == 1);
  CHECK(Read(game / "dxvk.conf").find("dxgi.customDeviceId = 56a0") != std::string::npos);
  CHECK(Read(file) == screen("56a0"));
  // Back to the default: Play publishes a dxvk.conf without Intel's ID, and the saved one becomes RADV's.
  {
    std::lock_guard<std::mutex> lock(saved_mutex);
    saved.revision = 2;
    saved.overrides.clear();
  }
  fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
  host.Play(1659420);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.plays_handled > 0; }, 60);
  CHECK(!fs::exists(game / "dxvk.conf") || Read(game / "dxvk.conf").find("customDeviceId") == std::string::npos);
  CHECK(Read(file) == screen("13fe"));
  host.Shutdown();
}

// Euro Truck Simulator 2 saves in each of the player's profiles which controller drives the truck, and offers its own
// one only while no Steam Input controller is there: a profile from before Playden gave it the game's layout has to
// follow, or nothing answers in the truck. Back on the game's own support, it follows back. American Truck Simulator,
// whose profiles haven't been tried, stays on its own support with Automatic.
void TruckProfileFollowsSteamInput(std::uint32_t app, bool automatic_gives_layout) {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities.push_back(kKitHelperProcess);
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-0000000000") + (uuids < 10 ? "0" : "") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.steamworks_dir = (fs::path(g_runtime_dir) / "steamworks").string();
  std::mutex mutex;
  GameSettingsRecord saved;
  saved.revision = 1;
  config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> {
    std::lock_guard<std::mutex> lock(mutex);
    return saved;
  };
  std::vector<std::string> lines;
  config.log = [&](const std::string& line) { std::lock_guard<std::mutex> lock(mutex); lines.push_back(line); };
  const auto id = std::to_string(app);
  const auto migrations = [&] {
    std::vector<std::string> found;
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto& line : lines)
      if (line.rfind("game migration ", 0) == 0) found.push_back(line);
    return found;
  };
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  const auto game = fixture.root / "data/homebrew/FAKE77031/games" / id;
  Write(game / "bin/truck.exe", pe, 0644);
  Write(game / "bin/steam_api64.dll", pe + std::string("\0SteamUser021\0", 14), 0644);
  Write(game / "steam_input_manifest.vdf",
        "\"Action Manifest\" { \"configurations\" { \"controller_xboxone\" { \"0\" { \"path\" \"xbox.vdf\" } } } }\n", 0644);
  Write(game / "xbox.vdf",
        "\"controller_mappings\" { \"actions\" { \"driving\" { } }\n"
        "\"group\" { \"id\" \"0\" \"mode\" \"joystick_move\" \"gameactions\" { \"driving\" \"steering\" } }\n"
        "\"preset\" { \"id\" \"0\" \"name\" \"driving\" \"group_source_bindings\" { \"0\" \"joystick active\" } } }\n",
        0644);
  const std::string own = " config_lines[2]: \"device joy `xinput.xinput_gamepad_1`\"\r\n";
  const std::string steam = " config_lines[2]: \"device joy `steam.fusion`\"\r\n";
  // The profile kept when the game was uninstalled: preparing it again brings it back, after the Steam files are in
  // place, and the game can start from Home without another preparation.
  const auto games = fixture.root / "data/playden/games";
  const std::string relative = std::string("library/prefixes/game/drive_c/users/prospero/Documents/") +
                               (automatic_gives_layout ? "Euro" : "American") + " Truck Simulator 2/profiles/6C656F/controls.sii";
  const auto profile = games / ("steam-" + id) / relative;
  Write(games / ("steam-" + id + ".kept") / relative, own, 0666);
  RuntimeHost host(config);
  host.SetSteamAccount("player", 76561198000000001ull);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  RuntimePrepareRequest request{app, "/data/homebrew/FAKE77031/games/" + id, "internal", "Truck Simulator"};
  request.launches = {{"", "", "bin\\truck.exe", "", ""}};
  host.Prepare(request);
  const auto done = WaitFor(host, [app](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(app) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (done.refusals.count(app)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(app).c_str());
  CHECK(!done.refusals.count(app));
  const auto layout = game / "bin/steam_settings/controller/driving.txt";
  CHECK(fs::exists(layout) == automatic_gives_layout);
  CHECK(Read(profile) == (automatic_gives_layout ? steam : own));
  Write(profile, own, 0666);
  std::uint64_t plays = 0;
  // Play prepares the game; this fixture has no title to start after that.
  const auto play = [&](const char* steam_input, bool online = false) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      ++saved.revision;
      saved.overrides.clear();
      if (*steam_input) saved.overrides["steam_input"] = steam_input;
      if (online) saved.overrides["steam_features"] = "online";
    }
    fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
    host.Play(app);
    ++plays;
    WaitFor(host, [&](const RuntimeSnapshot& s) { return s.plays_handled >= plays; }, 60);
  };
  play("");
  CHECK(fs::exists(layout) == automatic_gives_layout);
  CHECK(Read(profile) == (automatic_gives_layout ? steam : own));
  play("off");
  CHECK(!fs::exists(layout) && Read(profile) == own);
  play("on");
  CHECK(fs::exists(layout) && Read(profile) == (automatic_gives_layout ? steam : own));
  // Steam features = Online: Steam's own client gives no Steam Input controller on the console.
  play("", true);
  CHECK(Read(profile) == own);
  // Automatic takes away a layout the player had asked for, for a game it keeps on its own support.
  play("on");
  play("");
  CHECK(fs::exists(layout) == automatic_gives_layout && Read(profile) == (automatic_gives_layout ? steam : own));
  host.Shutdown();
  std::vector<std::string> expected;
  if (automatic_gives_layout)
    for (const char* given : {"1", "1", "0", "1", "0", "1"})  // kept, automatic, off, on, online, on (then nothing to do)
      expected.push_back("game migration app=" + id + " steam_input=" + given + " files=1 changed=1");
  CHECK(migrations() == expected);
}

// A copy of Arkham Asylum prepared before Playden shipped its recipe keeps the recipe Playden generated, and still
// gets the shipped recipe's INI values the next time it is played.
void GeneratedRecipeGetsShippedIni() {
  Fixture fixture;
  auto config = fixture.Config();
  const auto runtime = fixture.root / "runtime";
  Write(runtime / "presets.json", Read(fs::path(g_runtime_dir) / "presets.json"), 0644);
  Write(runtime / "recipes/steam-220-hl2-v1.json", Read(fs::path(g_runtime_dir) / "recipes/steam-220-hl2-v1.json"), 0644);
  Write(runtime / "recipes/recipes.lst", "steam-220-hl2-v1.json\n", 0644);
  config.runtime_dir = runtime.string();
  config.steamworks_dir = (fs::path(g_runtime_dir) / "steamworks").string();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/35140";
  // A 32-bit PE header is all the generator reads.
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x4c; pe[0x45] = 0x01; pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x01;
  Write(game / "Binaries/ShippingPC-BmGame.exe", pe, 0644);
  const std::string shipped = "[Engine.Engine]\r\nbSubtitlesEnabled=FALSE\r\n";
  Write(game / "BmGame/Config/UserEngine.ini", shipped, 0644);
  RuntimePrepareRequest request{35140, "/data/homebrew/FAKE77031/games/35140", "internal", "Batman: Arkham Asylum GOTY Edition"};
  request.launches = {{"", "", "Binaries\\ShippingPC-BmGame.exe", "", ""}};
  const auto prepared = [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(35140) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  };
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(request);
    const auto done = WaitFor(host, prepared, 60);
    if (done.refusals.count(35140)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(35140).c_str());
    CHECK(!done.refusals.count(35140) && done.installs.size() == 1);
    CHECK(Read(config.state_root / "installs.json").find("\"recipe_id\":\"steam-35140-auto\"") != std::string::npos);
    CHECK(Read(game / "BmGame/Config/UserEngine.ini") == shipped);
    host.Shutdown();
  }
  // Playden now ships the recipe: the game keeps its own, and its files get the value.
  Write(runtime / "recipes/steam-35140-arkhamasylum-v1.json",
        Read(fs::path(g_runtime_dir) / "recipes/steam-35140-arkhamasylum-v1.json"), 0644);
  Write(runtime / "recipes/recipes.lst", "steam-220-hl2-v1.json\nsteam-35140-arkhamasylum-v1.json\n", 0644);
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Play(35140);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.plays_handled > 0; }, 30);
  CHECK(Read(config.state_root / "installs.json").find("\"recipe_id\":\"steam-35140-auto\"") != std::string::npos);
  CHECK(Read(game / "BmGame/Config/UserEngine.ini") == shipped + "Language=int\r\n");
  host.Shutdown();
}

// A shipped recipe changed in place by a Playden update (same id and version; Project Zomboid dropping -nosteam, #1319)
// reaches a game prepared with it at its next Play, with the player's own settings kept, and without a revision bump;
// a Play that finds the profile unchanged publishes nothing.
void ShippedRecipeEditReachesPreparedGame() {
  Fixture fixture;
  auto config = fixture.Config();
  const auto runtime = fixture.root / "runtime";
  Write(runtime / "presets.json", Read(fs::path(g_runtime_dir) / "presets.json"), 0644);
  const auto recipe = [&](const std::string& arguments, const std::string& dll_overrides) {
    Write(runtime / "recipes/steam-4320-refreshtest-v1.json", R"({
  "recipe_id": "steam-4320-refreshtest-v1", "recipe_version": 1, "app_id": 4320, "name": "Refresh Game",
  "launch_entries": [{"id": "game", "label": "Refresh Game", "executable": "Game.exe"}],
  "arguments": ")" + arguments + R"(", "dll_overrides": ")" + dll_overrides + R"(", "architecture": "pe32", "runtime": "wine-wow64",
  "prefix": "game", "graphics": "dxvk", "defaults": {}, "locked": []
})", 0644);
    Write(runtime / "recipes/recipes.lst", "steam-4320-refreshtest-v1.json\n", 0644);
  };
  recipe("-nosteam", "");
  config.runtime_dir = runtime.string();
  config.steamworks_dir = (fs::path(g_runtime_dir) / "steamworks").string();
  config.host_namespace_prefix = fixture.root;
  config.session_data_root = fixture.root / "data";
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    char id[37];
    std::snprintf(id, sizeof(id), "00000000-0000-4000-8000-%012u", ++uuids);
    return std::string(id);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.launch_title = [](const std::string&, const std::vector<std::string>&) { return TitleResult{true, 0, "launch"}; };
  GameSettingsRecord saved;
  saved.revision = 1;
  saved.overrides = {{"extra_arguments", "-mine"}};
  config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/4320";
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x4c; pe[0x45] = 0x01; pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x01;
  Write(game / "Game.exe", pe, 0644);
  RuntimePrepareRequest request{4320, "/data/homebrew/FAKE77031/games/4320", "internal", "Refresh Game"};
  request.launches = {{"", "", "Game.exe", "", ""}};
  const auto profile = fixture.root / "data/playden/games/steam-4320/library/profiles/playden-steam-4320.profile";
  const auto installs = config.state_root / "installs.json";
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(request);
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(4320) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (done.refusals.count(4320)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(4320).c_str());
    CHECK(!done.refusals.count(4320) && done.installs.size() == 1 && done.installs[0].settings_revision == 1);
    CHECK(Read(installs).find("\"recipe_id\":\"steam-4320-refreshtest-v1\"") != std::string::npos);
    CHECK(Read(profile).find("\narguments = -nosteam -mine\n") != std::string::npos);
    CHECK(Read(profile).find("d3d11") == std::string::npos);
    host.Shutdown();
  }
  // The update ships the recipe without the flag and with DXVK's libraries (#1586), under the same id and version.
  recipe("", kDxvkOverrides);
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Play(4320);
  const auto played = WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(4320); }, 30);
  if (played.play_refusals.count(4320)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(4320).c_str());
  CHECK(played.handoff_ready);
  CHECK(Read(profile).find("\narguments = -mine\n") != std::string::npos);
  CHECK(Read(profile).find(std::string("\ndll_overrides = ") + kDxvkOverrides) != std::string::npos);
  CHECK(host.Snapshot().installs[0].settings_revision == 1);
  host.Shutdown();
  // Unchanged now: Apply settings publishes nothing.
  RuntimeHost again(config);
  CHECK(again.Start());
  CHECK(WaitFor(again, Started).kit_available);
  const auto publications = uuids;
  const auto before = again.Snapshot().maintenance_handled;
  again.Maintain(4320, RuntimeMaintenance::kApplySettings);
  const auto applied = WaitFor(again, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60);
  CHECK(applied.maintenance.count(4320) && applied.maintenance.at(4320).ok);
  CHECK(uuids == publications && Read(profile).find("\narguments = -mine\n") != std::string::npos);
  again.Shutdown();
}

// Half-Life 2's recipe moved from the game's own Steam files to the emulator. A game prepared before the change takes it
// at its next Play, and a new one is prepared with it. Either way the game's own library, the saves and the settings
// stay, and a player who chose the game's own files keeps them.
void HalfLife2MovesToEmulator() {
  const auto shipped = Read(fs::path(g_runtime_dir) / "recipes/steam-220-hl2-v1.json");
  const std::string line = "    \"steam_features\": \"emulate\",\n";
  CHECK(shipped.find(line) != std::string::npos);
  auto earlier = shipped;
  earlier.erase(earlier.find(line), line.size());
  const auto emulator = Read(fs::path(g_runtime_dir) / "steamworks/steam_api64.dll");
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  const std::string own_api = pe + std::string("\0SteamUser021\0", 14);
  using Player = std::map<std::string, std::string>;
  struct Case { bool existing; Player player; bool emulated; };
  for (const auto& test : {Case{false, {}, true}, Case{true, {}, true}, Case{true, {{"resolution", "1280x720"}}, true},
                           Case{true, {{"steam_features", "game"}, {"unlock.steam_features", "on"}}, false}}) {
    Fixture fixture;
    auto config = fixture.Config();
    const auto runtime = fixture.root / "runtime";
    Write(runtime / "presets.json", Read(fs::path(g_runtime_dir) / "presets.json"), 0644);
    Write(runtime / "recipes/recipes.lst", "steam-220-hl2-v1.json\n", 0644);
    Write(runtime / "recipes/steam-220-hl2-v1.json", test.existing ? earlier : shipped, 0644);
    config.runtime_dir = runtime.string();
    config.steamworks_dir = (fs::path(g_runtime_dir) / "steamworks").string();
    config.host_namespace_prefix = fixture.root;
    config.session_data_root = fixture.root / "data";
    config.package_paths.console_data_root = "/data";
    config.package_paths.host_data_root = fixture.root / "data";
    config.package_operations.hash_file = HashArtifactFile;
    config.package_operations.hash_bytes = HashArtifactBytes;
    config.package_operations.free_space_unverifiable = true;
    config.package_operations.validate_bottle = [](const fs::path& bottle) {
      return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
    };
    const auto kit = SyntheticKit(fixture.root / "kit");
    config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
    unsigned uuids = 0;
    config.uuid = [&uuids]() -> std::optional<std::string> {
      char id[37];
      std::snprintf(id, sizeof(id), "00000000-0000-4000-8000-%012u", ++uuids);
      return std::string(id);
    };
    config.unix_time = [] { return std::int64_t{1760000000}; };
    config.launch_title = [](const std::string&, const std::vector<std::string>&) { return TitleResult{true, 0, "launch"}; };
    GameSettingsRecord saved;
    saved.revision = 1;
    saved.overrides = test.player;
    config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
    const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
    Write(game / "hl2.exe", pe, 0644);
    Write(game / "bin/steam_api64.dll", own_api, 0644);
    Write(game / "hl2/save/quick.sav", "player-save", 0644);
    Write(game / "hl2/cfg/config.cfg", "player-settings", 0644);
    CHECK(chmod(game.c_str(), 0777) == 0);
    const auto start = [&](RuntimeHost& host) {
      host.SetSteamAccount("player", 76561198000000001ull);
      CHECK(host.Start());
      CHECK(WaitFor(host, Started).kit_available);
    };
    const auto play = [&](RuntimeHost& host) {
      host.Play(220);
      const auto played = WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(220); }, 30);
      if (played.play_refusals.count(220)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(220).c_str());
      CHECK(played.handoff_ready);
    };
    {
      RuntimeHost host(config);
      start(host);
      host.Prepare(Hl2());
      const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
        return !s.preparing_app && (s.refusals.count(220) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
      }, 60);
      if (done.refusals.count(220)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(220).c_str());
      CHECK(!done.refusals.count(220) && done.installs.size() == 1);
      CHECK(Read(game / "bin/steam_api64.dll") == (test.existing ? own_api : emulator));
      host.Shutdown();
    }
    // The update ships the recipe with the emulator, under the same id and version.
    Write(runtime / "recipes/steam-220-hl2-v1.json", shipped, 0644);
    RuntimeHost host(config);
    start(host);
    play(host);
    CHECK(Read(game / "bin/steam_api64.dll") == (test.emulated ? emulator : own_api));
    CHECK(!test.emulated || Read(game / "bin/steam_api64.dll.orig") == own_api);
    CHECK(Read(game / "hl2/save/quick.sav") == "player-save" && Read(game / "hl2/cfg/config.cfg") == "player-settings");
    CHECK(host.Snapshot().installs[0].settings_revision == 1);
    host.Shutdown();
  }
}

// Drunken Goddess Reflux's videos were solid green on the defaults of an earlier Playden (#1560). A game set up with
// those takes the new ones at its next Play, without a new setup or a revision bump; the player's own Video decoding
// stays.
void DrunkenGoddessVideosLeaveDirect3D12() {
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  for (const bool player_chose : {false, true}) {
    Fixture fixture;
    auto config = fixture.Config();
    config.steamworks_dir = (fs::path(g_runtime_dir) / "steamworks").string();
    config.host_namespace_prefix = fixture.root;
    config.session_data_root = fixture.root / "data";
    config.package_paths.console_data_root = "/data";
    config.package_paths.host_data_root = fixture.root / "data";
    config.package_operations.hash_file = HashArtifactFile;
    config.package_operations.hash_bytes = HashArtifactBytes;
    config.package_operations.free_space_unverifiable = true;
    config.package_operations.validate_bottle = [](const fs::path& bottle) {
      return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
    };
    auto kit = SyntheticKit(fixture.root / "kit");
    kit.capabilities.push_back(playden::runtime::kKitUsbHid);  // from after Video decoding
    kit.capabilities.push_back(playden::runtime::kKitOpenGLZink);  // the profile's [debug] env lines
    kit.capabilities.push_back(playden::runtime::kKitVkd3dProton);  // so a recipe asking for it would get it
    std::sort(kit.capabilities.begin(), kit.capabilities.end());
    config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
    unsigned uuids = 0;
    config.uuid = [&uuids]() -> std::optional<std::string> {
      char id[37];
      std::snprintf(id, sizeof(id), "00000000-0000-4000-8000-%012u", ++uuids);
      return std::string(id);
    };
    config.unix_time = [] { return std::int64_t{1760000000}; };
    config.launch_title = [](const std::string&, const std::vector<std::string>&) { return TitleResult{true, 0, "launch"}; };
    GameSettingsRecord saved;
    saved.revision = 1;
    const std::map<std::string, std::string> player =
        player_chose ? std::map<std::string, std::string>{{"video_decoding", "kit"}} : std::map<std::string, std::string>{};
    // The profile of the earlier Playden: vkd3d-proton and no variable.
    saved.overrides = {{"video_decoding", "kit"}, {"d3d12", "vkd3d-proton"}};
    config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
    const auto game = fixture.root / "data/homebrew/FAKE77031/games/4150720";
    Write(game / "Goddess.exe", pe, 0644);
    CHECK(chmod(game.c_str(), 0777) == 0);
    RuntimePrepareRequest request{4150720, "/data/homebrew/FAKE77031/games/4150720", "internal", "Drunken Goddess Reflux"};
    request.launches = {{"", "", "Goddess.exe", "", ""}};
    const auto start = [&](RuntimeHost& host) {
      CHECK(host.Start());
      CHECK(WaitFor(host, Started).kit_available);
    };
    {
      RuntimeHost host(config);
      start(host);
      host.Prepare(request);
      const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
        return !s.preparing_app && (s.refusals.count(4150720) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
      }, 60);
      if (done.refusals.count(4150720)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(4150720).c_str());
      CHECK(!done.refusals.count(4150720) && done.installs.size() == 1);
      host.Shutdown();
    }
    const auto profile = fixture.root / "data/playden/games/steam-4150720/library/profiles/playden-steam-4150720.profile";
    CHECK(Read(profile).find("PW_MEDIA_NO_D3D11") == std::string::npos && Read(profile).find("d3d12core=n") != std::string::npos);
    saved.overrides = player;
    // Its recipe as the earlier Playden left it, read from the real program's files.
    const auto recipe_file = fixture.root / "data/runtime-state/recipe-steam-4150720-auto.json";
    GameRecipe earlier;
    std::string reason;
    CHECK(ParseGameRecipe(Read(recipe_file), &earlier, &reason));
    earlier.detected = "unreal5,dx11-12 graphics=dxvk";
    earlier.defaults_revision = DefaultsRevision(earlier.detected);
    earlier.defaults["d3d12"] = "vkd3d-proton";
    earlier.defaults.erase("video_decoding");
    Write(recipe_file, SerializeGameRecipe(earlier), 0600);
    RuntimeHost host(config);
    start(host);
    // Game settings shows the new defaults before the first Play.
    const auto shown = host.Snapshot().generated_recipes;
    CHECK(shown.size() == 1 && shown[0].defaults.count("video_decoding") &&
          shown[0].defaults.at("video_decoding") == "memory");
    host.Play(4150720);
    const auto played = WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(4150720); }, 30);
    if (played.play_refusals.count(4150720)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(4150720).c_str());
    CHECK(played.handoff_ready);
    CHECK((Read(profile).find("\nenv = PW_MEDIA_NO_D3D11=1\n") != std::string::npos) == !player_chose);
    CHECK((Read(profile).find("d3d12core") == std::string::npos) == !player_chose);
    const auto kept = Read(recipe_file);
    CHECK(kept.find(R"("video_decoding":"memory")") != std::string::npos);
    CHECK(host.Snapshot().installs[0].settings_revision == 1);
    host.Shutdown();
  }
}

// Quantum Break starts on its own Steam library, answered by the emulator (#1211): a new setup, and a copy set up before, whose saved recipe says
// Offline emulation, at its next Play or when Steam's update of it is set up. No Recreate bottle, and the saves stay. A
// player who chose Offline emulation or Game's own files keeps it.
void QuantumBreakMovesToItsOwnSteamLibrary() {
  const auto emulator = Read(fs::path(g_runtime_dir) / "steamworks/steam_api64.dll");
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  const std::string own_api = pe + std::string("\0SteamUser021\0", 14);
  using Player = std::map<std::string, std::string>;
  struct Case { bool existing; bool updated; Player player; std::string features; };
  for (const auto& test : {Case{false, false, {}, "steamclient"}, Case{true, false, {}, "steamclient"},
                           Case{true, true, {}, "steamclient"},
                           Case{true, false, {{"resolution", "1280x720"}}, "steamclient"},
                           Case{true, false, {{"steam_features", "emulate"}}, "emulate"},
                           Case{true, false, {{"steam_features", "game"}}, "game"}}) {
    Fixture fixture;
    auto config = fixture.Config();
    config.steamworks_dir = (fs::path(g_runtime_dir) / "steamworks").string();
    config.host_namespace_prefix = fixture.root;
    config.session_data_root = fixture.root / "data";
    config.package_paths.console_data_root = "/data";
    config.package_paths.host_data_root = fixture.root / "data";
    config.package_operations.hash_file = HashArtifactFile;
    config.package_operations.hash_bytes = HashArtifactBytes;
    config.package_operations.free_space_unverifiable = true;
    config.package_operations.validate_bottle = [](const fs::path& bottle) {
      return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
    };
    const auto kit = SyntheticKit(fixture.root / "kit");
    config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
    unsigned uuids = 0;
    config.uuid = [&uuids]() -> std::optional<std::string> {
      char id[37];
      std::snprintf(id, sizeof(id), "00000000-0000-4000-8000-%012u", ++uuids);
      return std::string(id);
    };
    config.unix_time = [] { return std::int64_t{1760000000}; };
    config.launch_title = [](const std::string&, const std::vector<std::string>&) { return TitleResult{true, 0, "launch"}; };
    GameSettingsRecord saved;
    saved.revision = 1;
    saved.overrides = test.player;
    // A copy from before is prepared on the emulator; its saved recipe is then written as that Playden left it.
    if (test.existing) saved.overrides["steam_features"] = "emulate";
    config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
    const auto game = fixture.root / "data/homebrew/FAKE77031/games/474960";
    const auto drive = fixture.root / "data/playden/games/steam-474960/library/prefixes/game/drive_c";
    const auto save = drive / "users/prospero/AppData/Local/QuantumBreak/1/savegames/save";
    Write(game / "dx11/QuantumBreak.exe", pe, 0644);
    Write(game / "dx11/steam_api64.dll", own_api, 0644);
    CHECK(chmod(game.c_str(), 0777) == 0);
    RuntimePrepareRequest request{474960, "/data/homebrew/FAKE77031/games/474960", "internal", "Quantum Break"};
    request.launches = {{"", "", "dx11\\QuantumBreak.exe", "", ""}};
    const auto start = [&](RuntimeHost& host) {
      host.SetSteamAccount("player", 76561198000000001ull);
      CHECK(host.Start());
      CHECK(WaitFor(host, Started).kit_available);
    };
    const auto play = [&](RuntimeHost& host) {
      host.Play(474960);
      const auto played = WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(474960); }, 30);
      if (played.play_refusals.count(474960)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(474960).c_str());
      CHECK(played.handoff_ready);
    };
    {
      RuntimeHost host(config);
      start(host);
      host.Prepare(request);
      const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
        return !s.preparing_app && (s.refusals.count(474960) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
      }, 60);
      if (done.refusals.count(474960)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(474960).c_str());
      CHECK(!done.refusals.count(474960) && done.installs.size() == 1);
      CHECK(Read(game / "dx11/steam_api64.dll") == (test.existing ? emulator : own_api));
      host.Shutdown();
    }
    const auto recipe_file = fixture.root / "data/runtime-state/recipe-steam-474960-auto.json";
    if (test.existing) {
      auto text = Read(recipe_file);
      const std::string now = R"("steam_features":"steamclient")";
      CHECK(text.find(now) != std::string::npos);
      text.replace(text.find(now), now.size(), R"("steam_features":"emulate")");
      Write(recipe_file, text, 0600);
      saved.overrides = test.player;
      Write(save, "player-save", 0600);
    }
    if (test.updated) Write(game / playden::installs::kFilesChangedName, "v1\n", 0644);
    RuntimeHost host(config);
    start(host);
    // Game settings shows the new default before the first Play, so choosing Offline emulation there is saved.
    const auto shown = host.Snapshot().generated_recipes;
    CHECK(shown.size() == 1 && shown[0].defaults.at("steam_features") == "steamclient");
    if (test.updated) {
      host.Prepare(request);
      const auto done = WaitFor(host, [](const RuntimeSnapshot& s) { return s.prepares_handled == 1 && !s.preparing_app; }, 60);
      if (done.refusals.count(474960)) std::fprintf(stderr, "Update refused: %s\n", done.refusals.at(474960).c_str());
      CHECK(!done.refusals.count(474960) && !done.installs[0].files_changed);
      CHECK(Read(game / "dx11/steam_api64.dll") == own_api);
    }
    play(host);
    CHECK(Read(game / "dx11/steam_api64.dll") == (test.features == "emulate" ? emulator : own_api));
    const auto registry = Read(drive.parent_path() / "user.reg");
    CHECK((registry.find("\"SteamClientDll64\"=\"C:\\\\playden\\\\steamclient\\\\steamclient64.dll\"") != std::string::npos) ==
          (test.features == "steamclient"));
    CHECK(fs::exists(drive / "playden/steamclient/steamclient64.dll") == (test.features == "steamclient"));
    CHECK(!test.existing || Read(save) == "player-save");
    CHECK(Read(recipe_file).find(R"("steam_features":"steamclient")") != std::string::npos);
    CHECK(host.Snapshot().installs[0].settings_revision == 1);
    host.Shutdown();
  }
}

// A copy of Clair Obscur: Expedition 33 prepared before Playden shipped its recipe keeps the recipe Playden generated,
// and still gets the shipped recipe's copy of its Steam library the next time it is played. The game's own Steam files
// take the copy away.
void GeneratedRecipeGetsShippedSteamApiCopy() {
  Fixture fixture;
  auto config = fixture.Config();
  const auto runtime = fixture.root / "runtime";
  Write(runtime / "presets.json", Read(fs::path(g_runtime_dir) / "presets.json"), 0644);
  Write(runtime / "recipes/steam-220-hl2-v1.json", Read(fs::path(g_runtime_dir) / "recipes/steam-220-hl2-v1.json"), 0644);
  Write(runtime / "recipes/recipes.lst", "steam-220-hl2-v1.json\n", 0644);
  config.runtime_dir = runtime.string();
  config.steamworks_dir = (fs::path(g_runtime_dir) / "steamworks").string();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  std::map<std::string, std::string> saved_settings;
  config.settings_record = [&saved_settings](const playden::GameId&) -> std::optional<GameSettingsRecord> {
    if (saved_settings.empty()) return std::nullopt;
    GameSettingsRecord record;
    record.overrides = saved_settings;
    return record;
  };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/1903340";
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  const std::string engine = "Engine/Binaries/ThirdParty/Steamworks/Steamv157/Win64/steam_api64.dll";
  const std::string copy = "Sandfall/Binaries/Win64/steam_api64.dll";
  const std::string own_api = pe + std::string("\0SteamUser021\0", 14);
  Write(game / "Sandfall/Binaries/Win64/SandFall-Win64-Shipping.exe", pe, 0644);
  Write(game / engine, own_api, 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  RuntimePrepareRequest request{1903340, "/data/homebrew/FAKE77031/games/1903340", "internal", "Clair Obscur: Expedition 33"};
  request.launches = {{"", "", "Sandfall\\Binaries\\Win64\\SandFall-Win64-Shipping.exe", "", ""}};
  const auto prepared = [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(1903340) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  };
  const auto emulator = Read(fs::path(g_runtime_dir) / "steamworks/steam_api64.dll");
  {
    RuntimeHost host(config);
    host.SetSteamAccount("player", 76561198000000001ull);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(request);
    const auto done = WaitFor(host, prepared, 60);
    if (done.refusals.count(1903340)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(1903340).c_str());
    CHECK(!done.refusals.count(1903340) && done.installs.size() == 1);
    CHECK(Read(config.state_root / "installs.json").find("\"recipe_id\":\"steam-1903340-auto\"") != std::string::npos);
    CHECK(Read(game / engine) == emulator && !fs::exists(game / copy));
    host.Shutdown();
  }
  // Playden now ships the recipe: the game keeps its own, and its folder gets the copy.
  Write(runtime / "recipes/steam-1903340-expedition33-v1.json",
        Read(fs::path(g_runtime_dir) / "recipes/steam-1903340-expedition33-v1.json"), 0644);
  Write(runtime / "recipes/recipes.lst", "steam-220-hl2-v1.json\nsteam-1903340-expedition33-v1.json\n", 0644);
  RuntimeHost host(config);
  host.SetSteamAccount("player", 76561198000000001ull);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Play(1903340);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.plays_handled > 0; }, 30);
  CHECK(Read(config.state_root / "installs.json").find("\"recipe_id\":\"steam-1903340-auto\"") != std::string::npos);
  CHECK(Read(game / engine) == emulator && Read(game / copy) == own_api);
  saved_settings = {{"steam_features", "game"}};
  host.Play(1903340);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.plays_handled > 1; }, 30);
  CHECK(Read(game / engine) == own_api && !fs::exists(game / copy));
  host.Shutdown();
}

// Project Zomboid prepared before Playden shipped its recipe keeps the recipe Playden generated, and still gets the
// file the shipped recipe names the next time it is played. A game that brings its own keeps it.
void GeneratedRecipeGetsShippedGameFile() {
  Fixture fixture;
  auto config = fixture.Config();
  const auto runtime = fixture.root / "runtime";
  Write(runtime / "presets.json", Read(fs::path(g_runtime_dir) / "presets.json"), 0644);
  Write(runtime / "recipes/steam-220-hl2-v1.json", Read(fs::path(g_runtime_dir) / "recipes/steam-220-hl2-v1.json"), 0644);
  Write(runtime / "recipes/recipes.lst", "steam-220-hl2-v1.json\n", 0644);
  config.runtime_dir = runtime.string();
  config.steamworks_dir = (fs::path(g_runtime_dir) / "steamworks").string();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/108600";
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  const std::string placed = "zombie/DebugFileWatcher.class";
  Write(game / "ProjectZomboid64.exe", pe, 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  RuntimePrepareRequest request{108600, "/data/homebrew/FAKE77031/games/108600", "internal", "Project Zomboid"};
  request.launches = {{"", "", "ProjectZomboid64.exe", "", ""}};
  const auto prepared = [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(108600) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  };
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(request);
    const auto done = WaitFor(host, prepared, 60);
    if (done.refusals.count(108600)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(108600).c_str());
    CHECK(!done.refusals.count(108600) && done.installs.size() == 1);
    CHECK(Read(config.state_root / "installs.json").find("\"recipe_id\":\"steam-108600-auto\"") != std::string::npos);
    CHECK(!fs::exists(game / placed));
    host.Shutdown();
  }
  // Playden now ships the recipe and the file: the game keeps its own recipe, and its folder gets the file.
  const auto shipped = Read(fs::path(g_runtime_dir) / "recipes/files/steam-108600-projectzomboid-v1" / placed);
  Write(runtime / "recipes/steam-108600-projectzomboid-v1.json",
        Read(fs::path(g_runtime_dir) / "recipes/steam-108600-projectzomboid-v1.json"), 0644);
  Write(runtime / "recipes/files/steam-108600-projectzomboid-v1" / placed, shipped, 0644);
  Write(runtime / "recipes/recipes.lst", "steam-220-hl2-v1.json\nsteam-108600-projectzomboid-v1.json\n", 0644);
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Play(108600);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.plays_handled > 0; }, 30);
  CHECK(Read(config.state_root / "installs.json").find("\"recipe_id\":\"steam-108600-auto\"") != std::string::npos);
  CHECK(Read(game / placed) == shipped);
  Write(game / placed, "the game's own", 0644);
  host.Play(108600);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.plays_handled > 1; }, 30);
  CHECK(Read(game / placed) == "the game's own");
  host.Shutdown();
}

// A shipped recipe's requirements are checked against the kit's template, as the kit's packager
// checks the kit's own recipe: without PS5 audio in the template, a recipe that needs it is refused.
void ShippedRecipeRequirementsFollowTheKit(bool template_audio_ps5) {
  Fixture fixture;
  auto config = fixture.Config();
  const auto runtime = fixture.root / "runtime";
  Write(runtime / "presets.json", Read(fs::path(g_runtime_dir) / "presets.json"), 0644);
  Write(runtime / "recipes/recipes.lst", Read(fs::path(g_runtime_dir) / "recipes/recipes.lst"), 0644);
  Write(runtime / "recipes/steam-220-hl2-v1.json", Read(fs::path(g_runtime_dir) / "recipes/steam-220-hl2-v1.json"), 0644);
  auto ffxiii = Read(fs::path(g_runtime_dir) / "recipes/steam-292120-ffxiii-v1.json");
  ffxiii.replace(ffxiii.find("\"locked\""), 0, "\"requirements\": {\"audio\": \"ps5\"},\n  ");
  Write(runtime / "recipes/steam-292120-ffxiii-v1.json", ffxiii, 0644);
  config.runtime_dir = runtime.string();
  config.steamworks_dir = (fs::path(g_runtime_dir) / "steamworks").string();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.view.template_audio_ps5 = template_audio_ps5;
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  Write(fixture.root / "data/homebrew/FAKE77031/games/292120/white_data/prog/win/bin/ffxiiiimg.exe", "existing-game", 0644);
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare({292120, "/data/homebrew/FAKE77031/games/292120", "internal", "Final Fantasy XIII"});
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(292120) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (template_audio_ps5) {
    if (done.refusals.count(292120)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(292120).c_str());
    CHECK(!done.refusals.count(292120) && done.installs.size() == 1);
    // Swapped for a kit without PS5 audio, Play is refused before the bottle or the game's files change.
    host.Shutdown();
    const auto user_reg = fixture.root / "data/playden/games/steam-292120/library/prefixes/game/user.reg";
    auto marked = Read(user_reg);
    marked.replace(marked.find("\"VideoMemorySize\"=\"4096\""), 24, "\"VideoMemorySize\"=\"1234\"");
    Write(user_reg, marked, 0600);
    kit.view.template_audio_ps5 = false;
    RuntimeHost swapped(config);
    CHECK(swapped.Start());
    CHECK(WaitFor(swapped, Started).kit_available);
    swapped.Play(292120);
    const auto played = WaitFor(swapped, [](const RuntimeSnapshot& s) { return s.plays_handled > 0; }, 30);
    if (played.play_refusals.count(292120)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(292120).c_str());
    CHECK(played.play_refusals.count(292120) &&
          played.play_refusals.at(292120).find("lacks what this game needs (PS5 audio)") != std::string::npos);
    CHECK(Read(user_reg).find("\"VideoMemorySize\"=\"1234\"") != std::string::npos);
    swapped.Shutdown();
    return;
  } else {
    CHECK(done.refusals.count(292120) && done.installs.empty());
    CHECK(done.refusals.at(292120).find("lacks what this game needs (PS5 audio)") != std::string::npos);
  }
  host.Shutdown();
}

// The 0.6 layout moves /data/homebrew/FAKE77031/games to /data/playden-games in one rename at
// startup. The runtime host then rewrites the records and republishes each moved Ready game, so
// its descriptor, profile and dxvk.conf name the new folder and it starts from Home again.
struct GamesMove {
  std::mutex mutex;
  std::optional<std::pair<std::string, std::string>> journal;  // at "games-moved"
  int done = 0;
  std::vector<std::string> lines;
  void Wire(RuntimeHostConfig& config) {
    config.moved_games_root = [this] { std::lock_guard<std::mutex> lock(mutex); return journal; };
    config.finish_games_move = [this](std::string*) {
      std::lock_guard<std::mutex> lock(mutex);
      journal.reset(); ++done;
      return true;
    };
    config.log = [this](const std::string& line) { std::lock_guard<std::mutex> lock(mutex); lines.push_back(line); };
  }
  bool Logged(const std::string& prefix) {
    std::lock_guard<std::mutex> lock(mutex);
    return std::any_of(lines.begin(), lines.end(), [&](const std::string& line) { return line.rfind(prefix, 0) == 0; });
  }
  int Done() { std::lock_guard<std::mutex> lock(mutex); return done; }
};
constexpr const char* kOldGames = "/data/homebrew/FAKE77031/games";
constexpr const char* kNewGames = "/data/playden-games";

RuntimeHostConfig MoveConfig(Fixture& fixture, const RuntimeKit& kit, unsigned* uuids, GamesMove& move) {
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.session_data_root = fixture.root / "data";
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  config.uuid = [uuids]() -> std::optional<std::string> {
    char id[37]; std::snprintf(id, sizeof(id), "00000000-0000-4000-8000-%012u", ++*uuids);
    return std::string(id);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.settings_record = [](const playden::GameId&) -> std::optional<GameSettingsRecord> {
    GameSettingsRecord saved; saved.revision = 1; saved.overrides = {{"resolution", "1280x720"}};
    return saved;
  };
  config.launch_title = [](const std::string&, const std::vector<std::string>&) { return TitleResult{true, 0, "launch"}; };
  move.Wire(config);
  return config;
}

// HL2 prepared under the old games root, with an install script and a Cloud index; then the
// startup rename moves the tree, and the journal says so.
void PrepareThenMoveGames(Fixture& fixture, const RuntimeHostConfig& config, GamesMove& move) {
  const auto old_games = fixture.root / "data/homebrew/FAKE77031/games";
  Write(old_games / "220/hl2.exe", "existing-game", 0644);
  CHECK(chmod((old_games / "220").c_str(), 0755) == 0);
  Write(old_games / "220/installscript.vdf",
        "\"InstallScript\"\n{\n \"Registry\"\n {\n  \"HKEY_LOCAL_MACHINE\\\\SOFTWARE\\\\Valve\\\\HL2\"\n  {\n"
        "   \"string\"\n   {\n    \"Installed Path\" \"%INSTALLDIR%\\\\\"\n   }\n  }\n"
        // A redistributable's older Visual C++ runtime key: the runtime key step runs after it and raises it.
        "  \"HKEY_LOCAL_MACHINE\\\\SOFTWARE\\\\Microsoft\\\\VisualStudio\\\\14.0\\\\VC\\\\Runtimes\\\\x64\"\n  {\n"
        "   \"dword\"\n   {\n    \"Minor\" \"20\"\n   }\n  }\n }\n}\n", 0644);
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(Hl2());
    const auto ready = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(220) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (ready.refusals.count(220)) std::fprintf(stderr, "Prepare refused: %s\n", ready.refusals.at(220).c_str());
    CHECK(!ready.refusals.count(220) && ready.installs[0].settings_revision == 1);
    host.Shutdown();
  }
  const auto system_reg = Read(fixture.root / "data/playden/games/steam-220/library/prefixes/game/system.reg");
  CHECK(system_reg.find("FAKE77031\\\\games\\\\220") != std::string::npos);
  Write(old_games / ".playden-saves/220/cloud-index.txt",
        "version=1\naccount=a\nchange=7\ngame_root=/data/homebrew/FAKE77031/games/220\n"
        "prefix_root=/data/playden/games/steam-220/library/prefixes/game\nrule\tg\t1\tsave\t*\tsave/\n"
        "file\tg\t3\t5\tsave/game_root=/data/homebrew/FAKE77031/games/220\n", 0666);  // Cloud writes it under umask 0
  fs::rename(old_games, fixture.root / "data/playden-games");
  std::lock_guard<std::mutex> lock(move.mutex);
  move.journal = std::make_pair(std::string(kOldGames), std::string(kNewGames));
}

// The worker owns the actual rename, with every title excluded until records name the new root.
void WorkerMovesGamesUnderPublicationLease() {
  Fixture fixture;
  auto kit = SyntheticKit(fixture.root / "kit");
  unsigned uuids = 0;
  GamesMove move;
  auto config = MoveConfig(fixture, kit, &uuids, move);
  PrepareThenMoveGames(fixture, config, move);
  const auto old = fixture.root / "data/homebrew/FAKE77031/games";
  const auto target = fixture.root / "data/playden-games";
  fs::rename(target, old);
  config.layout_paths = LayoutPaths{old.parent_path(), fixture.root / "data/playden/user",
      fixture.root / "data/playden/logs", target, config.state_root, fixture.root / "data"};
  const std::string text = "{\"step\":\"games\",\"from\":\"" + old.string() + "\",\"to\":\"" + target.string() + "\"}";
  CHECK(playden::Storage(config.state_root.string()).OpenTree().WriteDurable(kLayoutJournal, playden::Bytes(text.begin(), text.end())).ok());
  const auto lock_path = fixture.root / "data/playden/games/steam-220/.playden-control/publication.lock";
  const auto busy = [&] {
    const int fd = ::open(lock_path.c_str(), O_RDONLY);
    CHECK(fd >= 0);
    const bool held = ::flock(fd, LOCK_SH | LOCK_NB) != 0;
    ::close(fd);
    return held;
  };
  unsigned rename_checks = 0, record_checks = 0;
  config.layout_operations.rename = [&](const fs::path& from, const fs::path& to) -> std::error_code {
    CHECK(from == old && to == target && busy());
    ++rename_checks;
    return ::rename(from.c_str(), to.c_str()) == 0 ? std::error_code{} : std::error_code{errno, std::generic_category()};
  };
  config.moved_games_root = [&]() -> std::optional<std::pair<std::string, std::string>> {
    const auto journal = LoadLayoutJournal(config.state_root);
    if (!journal || journal->step != "games-moved") return std::nullopt;
    CHECK(busy());  // Called by MoveGameRecords before UpdateAll publishes the new paths.
    ++record_checks;
    return std::make_pair(std::string(kOldGames), std::string(kNewGames));
  };
  config.finish_games_move = {};
  // A Home launch's reader lease prevents the rename even if the activity query says stopped.
  const int reader = ::open(lock_path.c_str(), O_RDONLY);
  CHECK(reader >= 0 && ::flock(reader, LOCK_SH | LOCK_NB) == 0);
  {
    RuntimeHost host(config);
    CHECK(host.Start() && host.WaitForStartup());
    CHECK(fs::exists(old) && !fs::exists(target) && rename_checks == 0 && record_checks == 0);
    host.Shutdown();
  }
  ::close(reader);
  // An active or suspended title also postpones after the writer lease is acquired.
  fixture.activity->store(static_cast<int>(NativeActivity::kActive));
  {
    RuntimeHost host(config);
    CHECK(host.Start() && host.WaitForStartup());
    CHECK(fs::exists(old) && !fs::exists(target) && rename_checks == 0);
    host.Shutdown();
  }
  fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
  if (geteuid() != 0) {
    CHECK(::chmod(old.c_str(), 0000) == 0);
    RuntimeHost host(config);
    CHECK(host.Start() && host.WaitForStartup());
    CHECK(rename_checks == 0 && record_checks == 0);
    host.Shutdown();
    CHECK(::chmod(old.c_str(), 0755) == 0);
  }
  {
    RuntimeHost host(config);
    CHECK(host.Start() && host.WaitForStartup());
    CHECK(!fs::exists(old) && fs::exists(target) && rename_checks == 1 && record_checks == 1);
    CHECK(!busy());
    CHECK(host.Snapshot().installs.front().install_path == std::string(kNewGames) + "/220");
    host.Shutdown();
  }
}

// What the moved game's published files and record name after the move finished.
void CheckRepublishedAtNewRoot(Fixture& fixture) {
  const auto records = Read(fixture.root / "data/runtime-state/installs.json");
  CHECK(records.find(R"("install_path":"/data/playden-games/220")") != std::string::npos);
  CHECK(records.find("moved_from") == std::string::npos && records.find("FAKE77031") == std::string::npos);
  const auto descriptor = Read(fixture.root / "data/homebrew/FAKE78001/game-launch.json");
  CHECK(descriptor.find(R"("game_root":"/data/playden-games/220")") != std::string::npos);
  CHECK(descriptor.find(R"("settings_revision":1)") != std::string::npos);
  const auto profiles = fixture.root / "data/playden/games/steam-220/library/profiles";
  const auto profile = Read(profiles / "playden-steam-220.profile");
  CHECK(profile.find("playden-games") != std::string::npos && profile.find("FAKE77031") == std::string::npos);
  CHECK(profile.find("desktop = 1280x720") != std::string::npos);  // the saved settings are kept
  // The metadata keeps paths in hex.
  const auto hex = [](const std::string& text) {
    std::string out;
    for (const unsigned char c : text) { char pair[3]; std::snprintf(pair, sizeof(pair), "%02x", c); out += pair; }
    return out;
  };
  const auto metadata = Read(profiles / ".playden-publication");
  CHECK(metadata.find("dxvk.path_hex=" + hex("/data/playden-games/220/dxvk.conf") + "\n") != std::string::npos);
  // The install script's path follows the folder (ApplyPreparationSteps runs in the republication).
  const auto system_reg = Read(fixture.root / "data/playden/games/steam-220/library/prefixes/game/system.reg");
  CHECK(system_reg.find("playden-games\\\\220") != std::string::npos && system_reg.find("FAKE77031") == std::string::npos);
  // The install script's older Visual C++ runtime Minor (20) was raised to the builtin DLLs' 14.50 after it.
  CHECK(system_reg.find("\"Minor\"=dword:00000032") != std::string::npos &&
        system_reg.find("\"Minor\"=dword:00000014") == std::string::npos);
}

void MigrationRewritesInstallPathsAndRepublishes() {
  Fixture fixture;
  GamesMove move;
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities = {"dxvk", "offline_bottle", "per_game_title", kKitDxvkConfig, "wow64_i386"};
  unsigned uuids = 0;
  const auto config = MoveConfig(fixture, kit, &uuids, move);
  PrepareThenMoveGames(fixture, config, move);
  const auto registrations = fixture.registry_mutations;

  RuntimeHost host(config);
  CHECK(host.Start());
  const auto started = WaitFor(host, Started);
  CHECK(started.installs.size() == 1 && started.installs[0].state == PreparationState::kReady);
  CHECK(started.installs[0].admission == "ok" && started.installs[0].settings_revision == 1);
  CHECK(move.Logged("startup moved app=220 republished") && move.Done() == 1);
  CheckRepublishedAtNewRoot(fixture);
  // No new registration: the title stays the one Home lists.
  CHECK(fixture.registry_mutations == registrations);
  // The Cloud index follows the game folder; the bottle (prefix_root) did not move.
  const auto index_path = fixture.root / "data/playden-games/.playden-saves/220/cloud-index.txt";
  const auto index = Read(index_path);
  struct stat index_info{};  // the rewrite keeps the file's mode, whatever the umask
  CHECK(stat(index_path.c_str(), &index_info) == 0 && (index_info.st_mode & 07777) == 0666);
  CHECK(index == "version=1\naccount=a\nchange=7\ngame_root=/data/playden-games/220\n"
                 "prefix_root=/data/playden/games/steam-220/library/prefixes/game\nrule\tg\t1\tsave\t*\tsave/\n"
                 "file\tg\t3\t5\tsave/game_root=/data/homebrew/FAKE77031/games/220\n");
  // Play passes the title's whole start check.
  host.Play(220);
  const auto played = WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(220); }, 30);
  if (played.play_refusals.count(220)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(220).c_str());
  CHECK(played.handoff_ready);
  host.Shutdown();
  // Nothing is left to do on the next start.
  RuntimeHost again(config);
  CHECK(again.Start());
  WaitFor(again, Started);
  CHECK(move.Done() == 1);
  again.Shutdown();
}

// A game an older Playden prepared (owned publication, schema 2) and the player then opened up
// over FTP (#73): with a kit that admits unowned folders, the move republishes it unowned.
void MovedModdedGameRepublishesUnowned() {
  Fixture fixture;
  GamesMove move;
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities = {"dxvk", "offline_bottle", "per_game_title", kKitDxvkConfig, "wow64_i386"};
  unsigned uuids = 0;
  const auto config = MoveConfig(fixture, kit, &uuids, move);
  PrepareThenMoveGames(fixture, config, move);
  const auto profiles = fixture.root / "data/playden/games/steam-220/library/profiles";
  CHECK(Read(profiles / ".playden-publication").find("schema=2\n") != std::string::npos);
  const auto game = fixture.root / "data/playden-games/220";
  Write(game / "GInput.asi", "mod-plugin", 0666);
  CHECK(chmod(game.c_str(), 0777) == 0);
  kit.capabilities = {"dxvk", "game-root-unowned", "offline_bottle", "per_game_title", kKitDxvkConfig, "wow64_i386"};

  RuntimeHost host(config);
  CHECK(host.Start());
  const auto started = WaitFor(host, Started);
  CHECK(started.installs.size() == 1 && started.installs[0].state == PreparationState::kReady);
  CHECK(started.installs[0].admission == "ok");
  CHECK(move.Logged("startup moved app=220 republished") && move.Done() == 1);
  CheckRepublishedAtNewRoot(fixture);
  const auto metadata = Read(profiles / ".playden-publication");
  CHECK(metadata.find("schema=3\n") != std::string::npos && metadata.find("game_root.unowned=1\n") != std::string::npos);
  struct stat info{};
  CHECK(stat(game.c_str(), &info) == 0 && (info.st_mode & 07777) == 0777 && Read(game / "GInput.asi") == "mod-plugin");
  host.Play(220);
  const auto played = WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(220); }, 30);
  if (played.play_refusals.count(220)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(220).c_str());
  CHECK(played.handoff_ready);
  host.Shutdown();
}

// The startup republication runs before the Steam account is known: the emulator's files keep
// the account Play wrote, and Play rewrites them.
void MovedGameStartupKeepsSteamAccount() {
  Fixture fixture;
  GamesMove move;
  const auto kit = SyntheticKit(fixture.root / "kit");
  unsigned uuids = 0;
  auto config = MoveConfig(fixture, kit, &uuids, move);
  config.settings_record = [](const playden::GameId&) -> std::optional<GameSettingsRecord> {
    GameSettingsRecord saved; saved.revision = 1; return saved;
  };
  const auto old_games = fixture.root / "data/homebrew/FAKE77031/games";
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(old_games / "4242/Bin/Game.exe", pe, 0644);
  Write(old_games / "4242/Bin/steam_api64.dll", pe + std::string("\0SteamUser021\0", 14), 0644);
  RuntimePrepareRequest request{4242, std::string(kOldGames) + "/4242", "internal", "Example Game"};
  request.launches = {{"", "", "bin\\game.exe", "", "-windowed"}};
  {
    RuntimeHost host(config);
    host.SetSteamAccount("player", 76561198000000001ull);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(request);
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(4242) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (done.refusals.count(4242)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(4242).c_str());
    CHECK(!done.refusals.count(4242) && done.installs[0].state == PreparationState::kReady);
    host.Shutdown();
  }
  const auto user_ini = [&] { return Read(fixture.root / "data/playden-games/4242/Bin/steam_settings/configs.user.ini"); };
  fs::rename(old_games, fixture.root / "data/playden-games");
  CHECK(user_ini().find("account_name=player\n") != std::string::npos);
  {
    std::lock_guard<std::mutex> lock(move.mutex);
    move.journal = std::make_pair(std::string(kOldGames), std::string(kNewGames));
  }
  RuntimeHost host(config);
  CHECK(host.Start());
  WaitFor(host, Started);
  CHECK(move.Logged("startup moved app=4242 republished") && move.Done() == 1);
  CHECK(user_ini().find("account_name=player\n") != std::string::npos);
  CHECK(user_ini().find("account_steamid=76561198000000001\n") != std::string::npos);
  CHECK(move.Logged("steamworks app=4242 mode=emulate waits"));
  host.Shutdown();
}

// Settings applied before the Steam account is known (#1383; here the startup pass for settings saved while Playden
// was closed) leave the emulator's files waiting. Once the account is known they are written, without waiting for
// Play, so a start from the PS5 Home screen runs the emulator: only the waiting game's Steam step runs, and a game
// that is busy keeps waiting until it can be tried again. Both modes that name the account wait this way.
void EmulatorWaitingForAccountCatchesUp(const std::string& mode) {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-0000000000") + (uuids < 10 ? "0" : "") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.session_data_root = fixture.root / "data";
  config.steamworks_dir = (fs::path(g_runtime_dir) / "steamworks").string();
  std::mutex mutex;
  std::map<std::uint32_t, GameSettingsRecord> saved;
  config.settings_record = [&](const playden::GameId& game) -> std::optional<GameSettingsRecord> {
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto& [app, record] : saved)
      if (game == playden::GameId::Steam(app)) return record;
    return std::nullopt;
  };
  const auto save = [&](std::uint32_t app, std::uint64_t revision, const std::string& features) {
    std::lock_guard<std::mutex> lock(mutex);
    saved[app].revision = revision;
    saved[app].overrides["steam_features"] = features;
  };
  std::vector<std::string> lines;
  config.log = [&](const std::string& line) { std::lock_guard<std::mutex> lock(mutex); lines.push_back(line); };
  const auto logged = [&](const std::string& prefix) {
    std::lock_guard<std::mutex> lock(mutex);
    return std::any_of(lines.begin(), lines.end(), [&](const std::string& line) { return line.rfind(prefix, 0) == 0; });
  };
  const auto wait_logged = [&](const std::string& prefix) {
    for (int i = 0; i < 3000 && !logged(prefix); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return logged(prefix);
  };
  // The busy game: its title runs while every other title is stopped.
  std::mutex busy_mutex;
  std::string busy_title;
  config.native.activity = [&](const std::string& title) {
    std::lock_guard<std::mutex> lock(busy_mutex);
    return !busy_title.empty() && title == busy_title ? NativeActivity::kActive : NativeActivity::kStopped;
  };
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  const std::string own_api = pe + std::string("\0SteamUser021\0", 14);
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/4242";
  Write(game / "Bin/Game.exe", pe, 0644);
  Write(game / "Bin/steam_api64.dll", own_api, 0644);
  const auto emulator = Read(fs::path(g_runtime_dir) / "steamworks/steam_api64.dll");
  const auto bottle = fixture.root / "data/playden/games/steam-4242/library/prefixes/game";
  const auto client = bottle / "drive_c/playden/steamclient";
  const bool emulate = mode == "emulate";
  // The emulator's files in place for the account, as Play would write them.
  const auto emulated = [&](const char* account) {
    const auto user = emulate ? Read(game / "Bin/steam_settings/configs.user.ini")
                              : Read(client / "steam_settings/configs.user.ini");
    const bool named = user.find(std::string("account_name=") + account + "\n") != std::string::npos;
    if (emulate) return named && Read(game / "Bin/steam_api64.dll") == emulator;
    return named && Read(game / "Bin/steam_api64.dll") == own_api && fs::exists(client / "steamclient64.dll") &&
           Read(bottle / "user.reg").find("\"SteamClientDll64\"") != std::string::npos;
  };
  // The game's own files, with no emulator.
  const auto own = [&] {
    return Read(game / "Bin/steam_api64.dll") == own_api && Read(bottle / "user.reg").find("steamclient") == std::string::npos;
  };
  const auto clear_log = [&] {
    std::lock_guard<std::mutex> lock(mutex);
    lines.clear();
  };

  // The game plays with its own files.
  save(4242, 1, "game");
  {
    RuntimeHost host(config);
    host.SetSteamAccount("player", 76561198000000001ull);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    RuntimePrepareRequest request{4242, "/data/homebrew/FAKE77031/games/4242", "internal", "Example Game"};
    request.launches = {{"", "", "Bin\\Game.exe", "", ""}};
    host.Prepare(request);
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(4242) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (done.refusals.count(4242)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(4242).c_str());
    CHECK(!done.refusals.count(4242));
    host.Shutdown();
  }
  CHECK(own());
  // A game whose Steam files didn't wait is left alone at sign-in: no Steam step of it runs.
  clear_log();
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.SetSteamAccount("player", 76561198000000001ull);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    CHECK(!logged("steamworks") && own());
    host.Shutdown();
  }
  // Switched back while Playden was closed: the next start publishes it before the account is known.
  save(4242, 2, mode);
  clear_log();
  RuntimeHost host(config);
  CHECK(host.Start());
  const auto started = WaitFor(host, Started);
  CHECK(started.kit_available);
  CHECK(logged("startup settings app=4242 applied"));
  CHECK(logged("steamworks app=4242 mode=" + mode + " waits: the Steam account is not known yet"));
  CHECK(own());

  // A busy game keeps waiting at sign-in, and nothing of it changes.
  {
    std::lock_guard<std::mutex> lock(busy_mutex);
    for (const auto& install : started.installs)
      if (install.runtime_number == 4242) busy_title = install.title_id;
  }
  CHECK(!busy_title.empty());
  host.SetSteamAccount("player", 76561198000000001ull);
  CHECK(wait_logged("steamworks catch-up app=4242 waits: Close the game first."));
  CHECK(own());
  // Stopped, the next sign-in gives it the emulator for the account.
  {
    std::lock_guard<std::mutex> lock(busy_mutex);
    busy_title.clear();
  }
  host.SetSteamAccount("player", 76561198000000001ull);
  CHECK(wait_logged("steamworks catch-up app=4242 applied"));
  CHECK(emulated("player"));

  // A game whose emulator waits while the account is already known (here a startup pass after a kit reload) gets its
  // files without another sign-in.
  save(4242, 3, "game");
  host.ReloadKit();
  CHECK(wait_logged("steamworks app=4242 mode=game"));
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.status == RuntimeHostStatus::kReady; });
  CHECK(own());
  clear_log();
  save(4242, 4, mode);
  host.ReloadKit();
  CHECK(wait_logged("steamworks catch-up app=4242 applied"));
  CHECK(logged("steamworks app=4242 mode=" + mode + " waits: the Steam account is not known yet"));
  CHECK(emulated("player"));
  host.Shutdown();
}

// A moved game whose publication can't be redone (here its saved settings are older than its
// title's) is not prepared again behind the player's back: Play and Update refuse, name the
// confirmed way out (Recreate bottle), and change nothing.
void StuckMovedGameOffersRecreateBottle() {
  Fixture fixture;
  GamesMove move;
  const auto kit = SyntheticKit(fixture.root / "kit");
  unsigned uuids = 0;
  auto config = MoveConfig(fixture, kit, &uuids, move);
  auto revision = std::make_shared<std::atomic<std::uint64_t>>(1);
  config.settings_record = [revision](const playden::GameId&) -> std::optional<GameSettingsRecord> {
    GameSettingsRecord saved; saved.revision = revision->load(); saved.overrides = {{"resolution", "1280x720"}};
    return saved;
  };
  bool unregistered = false;
  config.unregister_title = [&unregistered](const std::string&, const std::string&) {
    unregistered = true;
    return TitleRemoverResult{true, 0, "answered"};
  };
  PrepareThenMoveGames(fixture, config, move);
  const auto save = fixture.root / "data/playden/games/steam-220/library/prefixes/game/drive_c/users/steamuser/save.dat";
  Write(save, "player-save", 0600);
  revision->store(0);

  RuntimeHost host(config);
  CHECK(host.Start());
  WaitFor(host, Started);
  CHECK(move.Logged("startup moved app=220 failed: ") && move.Done() == 0);
  const auto records_before = Read(fixture.root / "data/runtime-state/installs.json");
  CHECK(records_before.find("moved_from") != std::string::npos);
  const auto title = host.Snapshot().installs.at(0).title_id;
  host.Play(220);
  const auto played = WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(220); }, 30);
  CHECK(played.play_refusals.count(220) &&
        played.play_refusals.at(220).find("Use Maintenance > Recreate bottle on the game page") != std::string::npos);
  const auto before = host.Snapshot().prepares_handled;
  host.Prepare({220, std::string(kNewGames) + "/220", "internal", "Half-Life \"2\""});
  const auto done = WaitFor(host, [before](const RuntimeSnapshot& s) { return s.prepares_handled > before; }, 60);
  CHECK(done.refusals.count(220) &&
        done.refusals.at(220).find("Use Maintenance > Recreate bottle on the game page") != std::string::npos);
  CHECK(done.installs.size() == 1 && done.installs[0].state == PreparationState::kReady && done.installs[0].title_id == title);
  CHECK(!move.Logged("prepare again app=220") && move.Done() == 0 && !unregistered);
  CHECK(Read(fixture.root / "data/runtime-state/installs.json") == records_before);
  CHECK(Read(save) == "player-save" && !fs::exists(fixture.root / "data/playden/games/steam-220.kept"));
  host.Shutdown();
}

// The console mounts a USB drive somewhere else: the record follows the game's folder, its old publication is
// replaced at startup, and the title stays. Back on its first mount, nothing is left to publish.
// A kit whose title finds a USB game's drive: the game is published naming no mount, so nothing needs publishing
// when drives change places, a copy on another drive pins it, and an older title never gets the form it would refuse.
void UsbGameNamesNoMount() {
  Fixture fixture;
  GamesMove move;
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities.push_back("game-root-usb-search");
  std::sort(kit.capabilities.begin(), kit.capabilities.end());
  unsigned uuids = 0;
  auto config = MoveConfig(fixture, kit, &uuids, move);
  int unregistered = 0;
  config.unregister_title = [&unregistered](const std::string&, const std::string&) {
    ++unregistered;
    return TitleRemoverResult{true, 0, "answered"};
  };
  const auto usb0 = fixture.root / "mnt/usb0/playden/games/220";
  Write(usb0 / "hl2.exe", "existing-game", 0644);
  for (const auto& folder : {fixture.root / "mnt", fixture.root / "mnt/usb0", fixture.root / "mnt/usb0/playden",
                             fixture.root / "mnt/usb0/playden/games", usb0})
    CHECK(chmod(folder.c_str(), 0755) == 0);
  fs::create_directories(fixture.root / "mnt/usb1");
  CHECK(chmod((fixture.root / "mnt/usb1").c_str(), 0755) == 0);
  auto game = Hl2();
  game.install_path = "/mnt/usb0/playden/games/220";
  game.volume_id = "usb0";
  std::string title;
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(game);
    const auto ready = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(220) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (ready.refusals.count(220)) std::fprintf(stderr, "Prepare refused: %s\n", ready.refusals.at(220).c_str());
    CHECK(!ready.refusals.count(220));
    title = ready.installs[0].title_id;
    CHECK(ready.installs[0].admission == "ok");
    host.Shutdown();
  }
  const auto descriptor = fixture.root / "data/homebrew" / title / "game-launch.json";
  const auto profile = fixture.root / "data/playden/games/steam-220/library/profiles/playden-steam-220.profile";
  const auto published = Read(descriptor);
  CHECK(published.find("\"schema_version\":3") != std::string::npos);
  CHECK(published.find("\"game_root\":\"/mnt/usb/playden/games/220\"") != std::string::npos);
  CHECK(Read(profile).find("Z:\\mnt\\usb\\playden\\games\\220\\hl2.exe") != std::string::npos);
  const auto receipt = fixture.root / "data/playden/games/steam-220/.playden-control/publication-state.v1";
  const auto receipt_before = Read(receipt);

  // Drives change places: only the record follows.
  fs::rename(fixture.root / "mnt/usb0/playden", fixture.root / "mnt/usb1/playden");
  game.install_path = "/mnt/usb1/playden/games/220";
  game.volume_id = "usb1";
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    const auto started = WaitFor(host, Started);
    CHECK(started.installs.size() == 1 && started.installs[0].install_path == "/mnt/usb1/playden/games/220");
    CHECK(started.installs[0].title_id == title && !started.installs[0].republish_pending);
    CHECK(started.drive_updates_total == 0);
    CHECK(Read(descriptor) == published && Read(receipt) == receipt_before);
    host.Shutdown();
  }
  CHECK(unregistered == 0);

  // A copy on the other drive: the title would refuse, so the game is published naming this one. This publication
  // also starts from the journal the old mount left.
  Write(usb0 / "hl2.exe", "a-copy", 0644);
  for (const auto& folder : {fixture.root / "mnt/usb0", fixture.root / "mnt/usb0/playden", fixture.root / "mnt/usb0/playden/games", usb0})
    CHECK(chmod(folder.c_str(), 0755) == 0);
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    const auto started = WaitFor(host, Started);
    CHECK(started.drive_updates_total == 1);
    const auto pinned = WaitFor(host, [](const RuntimeSnapshot& s) { return s.drive_updates_done == 1; }, 30);
    CHECK(pinned.installs[0].install_path == "/mnt/usb1/playden/games/220" && !pinned.installs[0].republish_pending);
    const auto named = Read(descriptor);
    CHECK(named.find("\"schema_version\":2") != std::string::npos);
    CHECK(named.find("\"game_root\":\"/mnt/usb1/playden/games/220\"") != std::string::npos);
    CHECK(Read(profile).find("Z:\\mnt\\usb1\\playden\\games\\220\\hl2.exe") != std::string::npos);
    host.Shutdown();
  }
  // The copy goes: back to naming no mount.
  fs::remove_all(fixture.root / "mnt/usb0/playden");
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).drive_updates_total == 1);
    WaitFor(host, [](const RuntimeSnapshot& s) { return s.drive_updates_done == 1; }, 30);
    CHECK(Read(descriptor).find("\"game_root\":\"/mnt/usb/playden/games/220\"") != std::string::npos);
    host.Shutdown();
  }
  // Unplugged: nothing is published, and it doesn't read as needing a repair.
  const auto away = fixture.root / "unplugged";
  fs::rename(fixture.root / "mnt/usb1/playden", away);
  const auto before_unplug = Read(descriptor);
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    const auto started = WaitFor(host, Started);
    CHECK(started.installs[0].install_path == "/mnt/usb1/playden/games/220" && started.drive_updates_total == 0);
    CHECK(!playden::runtime::AdmissionNeedsRepair(started.installs[0].admission));
    CHECK(Read(descriptor) == before_unplug);
    host.Shutdown();
  }
  CHECK(playden::runtime::AdmissionNeedsRepair("admission status=-1: x") && !playden::runtime::AdmissionNeedsRepair(playden::runtime::kAdmissionDriveMissing) &&
        !playden::runtime::AdmissionNeedsRepair(playden::runtime::kAdmissionDriveAmbiguous) && !playden::runtime::AdmissionNeedsRepair("ok"));
  fs::rename(away, fixture.root / "mnt/usb1/playden");
  CHECK(unregistered == 0);
}

// A title on an older runtime refuses the search form: it stays with its mount until Update runtime, which brings both.
void OlderTitleKeepsItsMount() {
  Fixture fixture;
  GamesMove move;
  auto kit = SyntheticKit(fixture.root / "kit");
  unsigned uuids = 0;
  auto config = MoveConfig(fixture, kit, &uuids, move);
  const auto usb0 = fixture.root / "mnt/usb0/playden/games/220";
  Write(usb0 / "hl2.exe", "existing-game", 0644);
  for (const auto& folder : {fixture.root / "mnt", fixture.root / "mnt/usb0", fixture.root / "mnt/usb0/playden",
                             fixture.root / "mnt/usb0/playden/games", usb0})
    CHECK(chmod(folder.c_str(), 0755) == 0);
  auto game = Hl2();
  game.install_path = "/mnt/usb0/playden/games/220";
  game.volume_id = "usb0";
  std::string title;
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(game);
    const auto ready = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && !s.installs.empty() && s.installs[0].state == PreparationState::kReady;
    }, 60);
    title = ready.installs[0].title_id;
    host.Shutdown();
  }
  const auto descriptor = fixture.root / "data/homebrew" / title / "game-launch.json";
  CHECK(Read(descriptor).find("\"game_root\":\"/mnt/usb0/playden/games/220\"") != std::string::npos);
  // The new kit arrives: the title is on the old runtime, so starting Playden publishes nothing.
  auto newer = SyntheticKit(fixture.root / "kit-newer", "native-2", "kit-1", 'c');
  newer.capabilities.push_back("game-root-usb-search");
  std::sort(newer.capabilities.begin(), newer.capabilities.end());
  config.admit_kit = [newer](std::string*) { return std::optional<RuntimeKit>(newer); };
  RuntimeHost host(config);
  CHECK(host.Start());
  const auto started = WaitFor(host, Started);
  CHECK(!started.installs[0].title_current && started.drive_updates_total == 0);
  CHECK(Read(descriptor).find("\"game_root\":\"/mnt/usb0/playden/games/220\"") != std::string::npos);
  // Update runtime brings the runtime, then the form the title can now read.
  host.Prepare(game);
  const auto updated = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && (s.installs[0].title_current || s.refusals.count(220));
  }, 60);
  if (updated.refusals.count(220)) std::fprintf(stderr, "Update refused: %s\n", updated.refusals.at(220).c_str());
  CHECK(!updated.refusals.count(220) && updated.installs[0].admission == "ok");
  const auto after = Read(descriptor);
  CHECK(after.find("\"schema_version\":3") != std::string::npos && after.find("\"game_root\":\"/mnt/usb/playden/games/220\"") != std::string::npos);
  host.Shutdown();
  // The next kit makes this title older too, but it already reads the form: it isn't pinned to a mount again.
  auto next = SyntheticKit(fixture.root / "kit-next", "native-3", "kit-1", 'd');
  next.capabilities.push_back("game-root-usb-search");
  std::sort(next.capabilities.begin(), next.capabilities.end());
  config.admit_kit = [next](std::string*) { return std::optional<RuntimeKit>(next); };
  RuntimeHost later(config);
  CHECK(later.Start());
  const auto restarted = WaitFor(later, Started);
  CHECK(!restarted.installs[0].title_current && restarted.drive_updates_total == 0);
  CHECK(Read(descriptor) == after);
  later.Shutdown();
}

// A game that is running holds only itself back: the others are updated for the drive change meanwhile.
void DriveUpdateSkipsABusyGame() {
  Fixture fixture;
  GamesMove move;
  const auto kit = AnyTitleKit(fixture.root / "kit");
  unsigned uuids = 0;
  auto config = MoveConfig(fixture, kit, &uuids, move);
  config.write_title_allow_list = [](const std::string&, std::string*) { return true; };
  // Two titles, so the registry knows each by the ID in its request.
  auto registered = std::make_shared<std::set<std::string>>();
  config.native.database = [registered](const std::string& title) {
    if (!registered->count(title)) return TitleDatabaseObservation{TitleAvailability::kFree, {}};
    return TitleDatabaseObservation{TitleAvailability::kOccupied,
        InstalledTitleIdentity{title, "UP9000-" + title + "_00-PROSPEROWIN00001", "/user/app/" + title + "/sce_sys"}};
  };
  config.registry_transport = [registered](const std::string& route, const std::string& body) -> std::optional<std::string> {
    if (route == "/api/v1/games/fakelib") return R"({"status":22,"error":"fakelib settings are only available for PS5 games"})";
    if (route != "/api/v1/games") {
      const auto at = body.find("FAKE78");
      if (at != std::string::npos) registered->insert(body.substr(at, 9));
      return R"({"status":0})";
    }
    std::string games;
    for (const auto& title : *registered)
      games += (games.empty() ? "" : ",") + std::string(R"({"title_id":")") + title +
               R"(","installed":true,"managed":true,"source_available":true,"source_type":"folder","path":"/data/homebrew/)" + title + R"("})";
    return R"({"status":0,"games":[)" + games + "]}";
  };
  std::vector<std::string> titles;
  auto busy = std::make_shared<std::string>();
  config.native.activity = [busy](const std::string& title) { return title == *busy ? NativeActivity::kActive : NativeActivity::kStopped; };
  auto game = [](std::uint32_t app, int mount) {
    auto request = Hl2();
    request.runtime_number = app;
    request.install_path = "/mnt/usb" + std::to_string(mount) + "/playden/games/" + std::to_string(app);
    request.volume_id = "usb" + std::to_string(mount);
    if (app != 220) request.launches = {{"", "", "bin\\game.exe", "", ""}};
    return request;
  };
  CHECK(chmod(fixture.root.c_str(), 0755) == 0);
  for (const std::uint32_t app : {220u, 221u}) {
    const auto folder = fixture.root / "mnt/usb0/playden/games" / std::to_string(app);
    if (app == 220) Write(folder / "hl2.exe", "existing-game", 0644);
    else {
      // A 64-bit PE header is all the generator reads.
      std::string pe(0x80 + 26, '\0');
      pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
      pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
      Write(folder / "Bin/Game.exe", pe, 0644);
      CHECK(chmod((folder / "Bin").c_str(), 0755) == 0);
    }
    for (const auto& part : {fixture.root / "mnt", fixture.root / "mnt/usb0", fixture.root / "mnt/usb0/playden",
                             fixture.root / "mnt/usb0/playden/games", folder})
      CHECK(chmod(part.c_str(), 0755) == 0);
  }
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    for (const std::uint32_t app : {220u, 221u}) {
      host.Prepare(game(app, 0));
      const auto ready = WaitFor(host, [app](const RuntimeSnapshot& s) {
        if (s.preparing_app || s.refusals.count(app)) return !s.preparing_app;
        return std::any_of(s.installs.begin(), s.installs.end(), [app](const auto& install) {
          return install.runtime_number == app && install.state == PreparationState::kReady; });
      }, 60);
      if (ready.refusals.count(app)) std::fprintf(stderr, "Prepare refused: %s\n", ready.refusals.at(app).c_str());
      CHECK(!ready.refusals.count(app));
    }
    const auto installed = host.Snapshot();
    for (const auto& install : installed.installs) titles.push_back(install.title_id);
    host.Shutdown();
  }
  CHECK(titles.size() == 2);
  // The drive comes back on another mount with the first game's title running.
  fs::rename(fixture.root / "mnt/usb0", fixture.root / "mnt/usb1");
  fs::create_directories(fixture.root / "mnt/usb0");
  *busy = titles[0];
  RuntimeHost host(config);
  CHECK(host.Start());
  const auto started = WaitFor(host, Started);
  CHECK(started.drive_updates_total == 2);
  const auto partly = WaitFor(host, [](const RuntimeSnapshot& s) { return s.drive_updates_done >= 1; }, 10);
  CHECK(partly.drive_updates_done == 1);
  busy->clear();
  const auto all = WaitFor(host, [](const RuntimeSnapshot& s) { return s.drive_updates_done == 2; }, 30);
  CHECK(all.drive_updates_done == 2 && all.drive_updates_failed == 0);
  host.Shutdown();
}

void UsbDriveChangesPlaces() {
  Fixture fixture;
  GamesMove move;
  const auto kit = SyntheticKit(fixture.root / "kit");
  unsigned uuids = 0;
  auto config = MoveConfig(fixture, kit, &uuids, move);
  config.cloud_saves_root = "/data/playden-games/.playden-saves";
  int unregistered = 0;
  config.unregister_title = [&unregistered](const std::string&, const std::string&) {
    ++unregistered;
    return TitleRemoverResult{true, 0, "answered"};
  };
  const auto usb0 = fixture.root / "mnt/usb0/playden/games/220";
  const auto usb1 = fixture.root / "mnt/usb1/playden/games/220";
  Write(usb0 / "hl2.exe", "existing-game", 0644);
  for (const auto& folder : {fixture.root / "mnt", fixture.root / "mnt/usb0", fixture.root / "mnt/usb0/playden",
                             fixture.root / "mnt/usb0/playden/games", usb0})
    CHECK(chmod(folder.c_str(), 0755) == 0);
  auto game = Hl2();
  game.install_path = "/mnt/usb0/playden/games/220";
  game.volume_id = "usb0";
  std::string title;
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(game);
    const auto ready = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(220) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (ready.refusals.count(220)) std::fprintf(stderr, "Prepare refused: %s\n", ready.refusals.at(220).c_str());
    CHECK(!ready.refusals.count(220));
    title = ready.installs[0].title_id;
    host.Shutdown();
  }
  const auto descriptor = fixture.root / "data/homebrew" / title / "game-launch.json";
  CHECK(Read(descriptor).find("/mnt/usb0/playden/games/220") != std::string::npos);
  Write(fixture.root / "data/playden-games/.playden-saves/220/cloud-index.txt",
        "version=1\naccount=a\nchange=7\ngame_root=/mnt/usb0/playden/games/220\nprefix_root=/data/x\n", 0644);
  fs::create_directories(fixture.root / "mnt/usb1");
  CHECK(chmod((fixture.root / "mnt/usb1").c_str(), 0755) == 0);
  fs::rename(fixture.root / "mnt/usb0/playden", fixture.root / "mnt/usb1/playden");
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    // Playden is ready with the old publication: it goes in the background, and the job counts it.
    const auto started = WaitFor(host, Started);
    CHECK(started.installs.size() == 1 && started.installs[0].install_path == "/mnt/usb1/playden/games/220");
    CHECK(started.installs[0].title_id == title && started.installs[0].state == PreparationState::kReady);
    CHECK(started.drive_updates_total == 1);
    CHECK(!move.Logged("startup moved app=220"));
    const auto updated = WaitFor(host, [](const RuntimeSnapshot& s) { return s.drive_updates_done == 1; }, 30);
    CHECK(updated.drive_updates_total == 1 && !updated.installs[0].republish_pending);
    CHECK(move.Logged("drive update app=220 republished"));
    CHECK(Read(descriptor).find("/mnt/usb1/playden/games/220") != std::string::npos);
    CHECK(Read(fixture.root / "data/playden-games/.playden-saves/220/cloud-index.txt").find("game_root=/mnt/usb1/") != std::string::npos);
    // A Prepare naming the other mount (the drive moved while Playden was open) never removes the title.
    host.Shutdown();
  }
  CHECK(unregistered == 0);
  // Moved back with the title busy, as after a Play Playden hasn't closed yet: the job waits instead of giving up,
  // and carries on when the title stops.
  fs::rename(fixture.root / "mnt/usb1/playden", fixture.root / "mnt/usb0/playden");
  fixture.activity->store(static_cast<int>(NativeActivity::kActive));
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    const auto started = WaitFor(host, Started);
    CHECK(started.installs[0].install_path == "/mnt/usb0/playden/games/220" && started.installs[0].title_id == title);
    CHECK(started.drive_updates_total == 1 && started.drive_updates_done == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    CHECK(host.Snapshot().drive_updates_done == 0 && host.Snapshot().installs[0].republish_pending);
    fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
    const auto caught_up = WaitFor(host, [](const RuntimeSnapshot& s) { return s.drive_updates_done == 1; }, 30);
    CHECK(!caught_up.installs[0].republish_pending);
    CHECK(Read(descriptor).find("/mnt/usb0/playden/games/220") != std::string::npos);
    // Prepare with the record on one mount and the request on another: the record only follows.
    fs::rename(fixture.root / "mnt/usb0/playden", fixture.root / "mnt/usb1/playden");
    auto other = game;
    other.install_path = "/mnt/usb1/playden/games/220";
    other.volume_id = "usb1";
    host.Prepare(other);
    const auto followed = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && !s.installs.empty() && s.installs[0].install_path == "/mnt/usb1/playden/games/220";
    }, 60);
    CHECK(followed.installs[0].title_id == title && !move.Logged("moved install app=220"));
    host.Shutdown();
  }
  CHECK(unregistered == 0);
}

// A moved game whose title was busy at startup is republished by Play first, which says so.
void PlayBeforeRepublishRepublishesFirst() {
  Fixture fixture;
  GamesMove move;
  const auto kit = SyntheticKit(fixture.root / "kit");
  unsigned uuids = 0;
  auto config = MoveConfig(fixture, kit, &uuids, move);
  std::vector<std::string> progress;
  std::shared_ptr<RuntimeHost*> current = std::make_shared<RuntimeHost*>(nullptr);
  const auto log = config.log;
  config.log = [log, current, &progress](const std::string& line) {
    log(line);
    // Settings update requests run inside Play's republication; its progress text is up meanwhile.
    if (line.rfind("settings update request app=220", 0) == 0 && *current) {
      const auto shared = (*current)->Shared();
      if (const auto found = shared->play_progress.find(220); found != shared->play_progress.end())
        progress.push_back(found->second);
    }
  };
  PrepareThenMoveGames(fixture, config, move);
  fixture.activity->store(static_cast<int>(NativeActivity::kActive));
  RuntimeHost host(config);
  *current = &host;
  CHECK(host.Start());
  const auto started = WaitFor(host, Started);
  CHECK(move.Logged("startup moved app=220 waits: Close the game first.") && move.Done() == 0);
  // The mark is durable; the published descriptor still names the old folder.
  CHECK(Read(fixture.root / "data/runtime-state/installs.json").find(R"("moved_from":"/data/homebrew/FAKE77031/games/220")") !=
        std::string::npos);
  CHECK(started.installs[0].state == PreparationState::kReady);
  CHECK(Read(fixture.root / "data/homebrew/FAKE78001/game-launch.json").find(kOldGames) != std::string::npos);
  // While it runs, Play says why it can't update the game.
  host.Play(220);
  const auto refused = WaitFor(host, [](const RuntimeSnapshot& s) { return s.play_refusals.count(220) != 0; });
  CHECK(refused.play_refusals.at(220) == "This game needs an update for Playden 0.6 first: Close the game first.");
  fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
  host.Play(220);
  const auto played = WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  CHECK(played.play_progress.empty() && !played.play_refusals.count(220));
  CHECK(progress == std::vector<std::string>{kPlayUpdatingForLayout});
  CHECK(move.Logged("play moved app=220 republished") && move.Done() == 1);
  CheckRepublishedAtNewRoot(fixture);
  CHECK(host.Handoff());
  *current = nullptr;
  host.Shutdown();
}

// USB and M.2 installs, and folders that only share the old root's spelling, keep their paths.
void MigrationSkipsRecordsOutsideOldPrefix() {
  Fixture fixture;
  auto config = fixture.Config();  // no kit: the records are rewritten all the same
  // The real layout journal on state_root (no injected callbacks).
  fs::create_directories(config.state_root); CHECK(chmod(config.state_root.c_str(), 0700) == 0);
  const std::vector<std::pair<std::uint32_t, std::string>> games = {
      {400, "/mnt/usb1/playden-games/400"}, {500, "/mnt/ext1/playden-games/500"},
      {600, "/data/homebrew/FAKE77031/games-old/600"}, {700, "/data/homebrew/FAKE77031/games"},
      {220, "/data/homebrew/FAKE77031/games/220"}};
  {
    auto storage = playden::Storage(config.state_root.string()).OpenTree();
    RuntimeInstallRepository repository(storage, "installs.json", [](const std::string&) {
      return NativeTitleAvailability{TitleAvailability::kFree, TitleAvailability::kFree};
    });
    CHECK(repository.Load().ok());
    int title = 1;
    for (const auto& [app, path] : games) {
      auto record = Record();
      ReserveRequest request;
      request.install_id = "steam-" + std::to_string(app); request.runtime_number = app;
      request.default_profile_id = record.default_profile_id; request.runtime_bundle_id = record.runtime_bundle_id;
      request.recipe_id = record.recipe_id; request.recipe_version = record.recipe_version;
      request.launch_entry_id = record.launch_entry_id; request.launch_path = record.launch_path;
      request.install_path = path; request.volume_id = record.volume_id;
      char id[10]; std::snprintf(id, sizeof(id), "FAKE78%03d", title++);
      request.kit_title_variants = {id};
      CHECK(repository.Reserve(request).ok());
    }
  }
  {
    // A trailing slash on the old root is ignored.
    const std::string journal = std::string(R"({"step":"games-moved","from":")") + kOldGames + R"(/","to":")" + kNewGames +
                                R"(","postponed":0})";
    CHECK(playden::Storage(config.state_root.string()).OpenTree().WriteDurable(kLayoutJournal, playden::Bytes(journal.begin(), journal.end())).ok());
  }
  RuntimeHost host(config);
  CHECK(host.Start());
  WaitFor(host, Started);
  host.Shutdown();
  auto storage = playden::Storage(config.state_root.string()).OpenTree();
  RuntimeInstallRepository repository(storage, "installs.json", {});
  CHECK(repository.Load().ok());
  std::map<std::uint32_t, RuntimeInstall> records;
  for (const auto& record : repository.Snapshot()) records[record.runtime_number] = record;
  CHECK(records.size() == 5);
  for (const std::uint32_t app : {400u, 500u, 600u}) {
    CHECK(records[app].moved_from.empty());
    CHECK(records[app].install_path == std::find_if(games.begin(), games.end(), [app](const auto& g) { return g.first == app; })->second);
  }
  CHECK(records[700].install_path == kNewGames && records[700].moved_from == "/data/homebrew/FAKE77031/games");
  CHECK(records[220].install_path == "/data/playden-games/220" && records[220].moved_from == "/data/homebrew/FAKE77031/games/220");
  // None was Ready, so nothing waits for a republication; the marks stay for their preparation.
  const auto finished = LoadLayoutJournal(config.state_root);
  CHECK(finished && finished->step == "done");
}

// The mark survives restarts: a start that can't republish (busy title) and one interrupted in
// the middle of the republication both leave the move to the next one, which finishes it.
void RestartDuringRepublishResumes() {
  Fixture fixture;
  GamesMove move;
  const auto kit = SyntheticKit(fixture.root / "kit");
  unsigned uuids = 0;
  auto config = MoveConfig(fixture, kit, &uuids, move);
  PrepareThenMoveGames(fixture, config, move);
  fixture.activity->store(static_cast<int>(NativeActivity::kActive));
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    WaitFor(host, Started);
    CHECK(move.Logged("startup moved app=220 waits:") && move.Done() == 0);
    host.Shutdown();
  }
  CHECK(Read(fixture.root / "data/runtime-state/installs.json").find("moved_from") != std::string::npos);
  // The next start's republication is cut off after its request is saved: the console stops
  // answering whether the title runs.
  fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
  auto interrupted = config;
  const auto log = config.log;
  auto activity = fixture.activity;
  interrupted.log = [log, activity](const std::string& line) {
    log(line);
    if (line.rfind("settings update request app=220", 0) == 0) activity->store(static_cast<int>(NativeActivity::kUnknown));
  };
  {
    RuntimeHost host(interrupted);
    CHECK(host.Start());
    const auto started = WaitFor(host, Started);
    CHECK(move.Logged("startup moved app=220 failed:") && move.Done() == 0);
    CHECK(started.installs[0].recovery_pending);
    host.Shutdown();
  }
  CHECK(Read(fixture.root / "data/runtime-state/installs.json").find("moved_from") != std::string::npos);
  // Restarted: the saved request is recovery, which Update resumes; Play says what is missing.
  fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
  RuntimeHost host(config);
  CHECK(host.Start());
  WaitFor(host, Started);
  CHECK(move.Done() == 0);
  host.Play(220);
  const auto refused = WaitFor(host, [](const RuntimeSnapshot& s) { return s.play_refusals.count(220) != 0; });
  CHECK(refused.play_refusals.at(220).rfind("This game needs an update for Playden 0.6 first: ", 0) == 0);
  host.Prepare({220, "/data/playden-games/220", "internal", "Half-Life \"2\""});
  const auto resumed = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && s.prepares_handled > 0 && !s.installs.empty() && !s.installs[0].recovery_pending;
  }, 60);
  if (resumed.refusals.count(220)) std::fprintf(stderr, "Resume refused: %s\n", resumed.refusals.at(220).c_str());
  CHECK(!resumed.refusals.count(220) && resumed.installs[0].state == PreparationState::kReady);
  CHECK(move.Done() == 1);
  CheckRepublishedAtNewRoot(fixture);
  host.Play(220);
  CHECK(WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30).handoff_ready);
  CHECK(host.Handoff());
  host.Shutdown();
}

// A moved game whose folder is gone from the new place is not published over: it keeps its mark
// and the move stays unfinished.
// A schema-2 (owned) game whose folder is gone (a stale record, an unplugged drive) is not
// republished unowned: nothing is armed, so no journal waits on the record.
void UnownedUpgradeSkippedWhenFolderMissing() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities = {"dxvk", "offline_bottle", "per_game_title", kKitDxvkConfig, "wow64_i386"};
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    char id[37]; std::snprintf(id, sizeof(id), "00000000-0000-4000-8000-%012u", ++uuids);
    return std::string(id);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.session_data_root = fixture.root / "data";
  config.launch_title = [](const std::string&, const std::vector<std::string>&) { return TitleResult{true, 0, "launch"}; };
  GameSettingsRecord saved;
  config.settings_record = [&saved](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
  std::vector<std::string> lines;
  std::mutex lines_mutex;
  config.log = [&](const std::string& line) { std::lock_guard<std::mutex> lock(lines_mutex); lines.push_back(line); };
  const auto logged = [&](const std::string& prefix) {
    std::lock_guard<std::mutex> lock(lines_mutex);
    return std::any_of(lines.begin(), lines.end(), [&](const std::string& line) { return line.find(prefix) != std::string::npos; });
  };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  Write(game / "hl2.exe", "existing-game", 0644);
  CHECK(chmod(game.c_str(), 0777) == 0);
  const auto metadata = fixture.root / "data/playden/games/steam-220/library/profiles/.playden-publication";
  const auto installs = fixture.root / "data/runtime-state/installs.json";
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(Hl2());
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(220) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    CHECK(!done.refusals.count(220) && done.installs[0].state == PreparationState::kReady);
    host.Shutdown();
  }
  CHECK(Read(metadata).find("schema=2\n") != std::string::npos);
  CHECK(Read(installs).find("\"journal\":{") == std::string::npos);
  const auto published = Read(metadata);
  const auto records = Read(installs);
  fs::remove_all(game);
  kit.capabilities = {"dxvk", "game-root-unowned", "offline_bottle", "per_game_title", kKitDxvkConfig, "wow64_i386"};
  RuntimeHost host(config);
  CHECK(host.Start());
  WaitFor(host, Started);
  CHECK(logged("unowned upgrade skipped: game folder missing ("));
  CHECK(logged("startup unowned app=220 deferred: "));
  CHECK(!logged("settings update request"));
  CHECK(Read(installs).find("\"journal\":{") == std::string::npos && Read(installs) == records);
  CHECK(Read(metadata) == published);
  host.Play(220);
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(220); }, 30);
  CHECK(done.play_refusals.count(220) && done.play_refusals.at(220).find("installation volume is unavailable") != std::string::npos);
  CHECK(!done.handoff_ready);
  CHECK(!logged("settings update request"));
  CHECK(Read(installs).find("\"journal\":{") == std::string::npos);
  CHECK(Read(metadata) == published);
  host.Shutdown();
}

// A moved Ready record whose folder is gone (the game was installed again elsewhere) can't be
// republished: it keeps its mark (Uninstall or Recreate bottle clear it), and the move still finishes.
void MovedGameMissingAtNewRootLetsTheMoveFinish() {
  Fixture fixture;
  GamesMove move;
  const auto kit = SyntheticKit(fixture.root / "kit");
  unsigned uuids = 0;
  const auto config = MoveConfig(fixture, kit, &uuids, move);
  PrepareThenMoveGames(fixture, config, move);
  fs::remove_all(fixture.root / "data/playden-games/220");
  RuntimeHost host(config);
  CHECK(host.Start());
  WaitFor(host, Started);
  CHECK(move.Logged("startup moved app=220 failed:") && move.Logged("layout move done") && move.Done() == 1);
  CHECK(Read(fixture.root / "data/runtime-state/installs.json").find(R"("moved_from":"/data/homebrew/FAKE77031/games/220")") !=
        std::string::npos);
  CHECK(Read(fixture.root / "data/homebrew/FAKE78001/game-launch.json").find(kOldGames) != std::string::npos);
  host.Shutdown();
}

// publication-open-modes: the title admits its bottle at any mode, and Playden keeps the bottle open to FTP (#868).
RuntimeKit OpenModesKit(const fs::path& kit) {
  auto admitted = SyntheticKit(kit);
  admitted.capabilities.push_back(kKitPublicationOpenModes);
  std::sort(admitted.capabilities.begin(), admitted.capabilities.end());
  return admitted;
}
unsigned ModeOf(const fs::path& path) {
  struct stat info{};
  CHECK(lstat(path.c_str(), &info) == 0);
  return static_cast<unsigned>(info.st_mode & 07777);
}
// The six folders on the way from the data root to the profile.
std::vector<fs::path> ProfileWay(const fs::path& data) {
  const auto bottle = data / "library/prefixes/game";
  return {data, data / "library", data / "library/prefixes", bottle, bottle / "drive_c", bottle / "drive_c/users"};
}

// A prepared HL2 title with a kit that the test can swap, Play from Playden and a working remover.
struct ProfileRun {
  Fixture fixture;
  RuntimeKit kit;
  unsigned uuids = 0;
  std::vector<std::vector<std::string>> launches;
  RuntimeHostConfig config;
  const fs::path data = fixture.root / "data/playden/games/steam-220";
  const fs::path profile = data / "library/prefixes/game/drive_c/users/prospero";
  GameSettingsRecord saved;  // the game's saved settings; a test bumps its revision to publish new ones
  bool use_saved = false;
  explicit ProfileRun(bool open) {
    kit = open ? OpenModesKit(fixture.root / "kit") : SyntheticKit(fixture.root / "kit");
    config = fixture.Config();
    config.host_namespace_prefix = fixture.root;
    config.session_data_root = fixture.root / "data";
    config.package_paths.console_data_root = "/data";
    config.package_paths.host_data_root = fixture.root / "data";
    config.package_operations.hash_file = HashArtifactFile;
    config.package_operations.hash_bytes = HashArtifactBytes;
    config.package_operations.free_space_unverifiable = true;
    config.package_operations.validate_bottle = [](const fs::path& bottle) {
      return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
    };
    config.admit_kit = [this](std::string*) { return std::optional<RuntimeKit>(kit); };
    config.uuid = [this]() -> std::optional<std::string> {
      ++uuids;
      char id[37];
      std::snprintf(id, sizeof(id), "00000000-0000-4000-8000-%012u", uuids);
      return std::string(id);
    };
    config.unix_time = [] { return std::int64_t{1760000000}; };
    config.settings_record = [this](const playden::GameId&) -> std::optional<GameSettingsRecord> {
      if (!use_saved) return std::nullopt;
      return saved;
    };
    config.launch_title = [this](const std::string&, const std::vector<std::string>& arguments) {
      launches.push_back(arguments);
      return TitleResult{true, 0, "launch"};
    };
    config.removal_confirm_polls = 3;
    config.removal_poll_interval = std::chrono::milliseconds(1);
    config.unregister_title = [this](const std::string&, const std::string&) {
      fixture.registered = false; fixture.submitted = false;
      return TitleRemoverResult{true, 0, "answered"};
    };
    Write(fixture.root / "data/homebrew/FAKE77031/games/220/hl2.exe", "existing-game", 0644);
  }
  RuntimeSnapshot Prepare(RuntimeHost& host) {
    host.Prepare(Hl2());
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(220) ||
          (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (done.refusals.count(220)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(220).c_str());
    CHECK(!done.refusals.count(220) && done.installs.size() == 1);
    return done;
  }
  RuntimeSnapshot Maintain(RuntimeHost& host, RuntimeMaintenance action) {
    const auto before = host.Snapshot().maintenance_handled;
    host.Maintain(220, action);
    return WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60);
  }
  // Play from Playden up to the handoff; returns the session it starts.
  std::string Play(RuntimeHost& host) {
    const auto handled = host.Snapshot().plays_handled;
    host.Play(220);
    const auto played = WaitFor(host, [handled](const RuntimeSnapshot& s) {
      return s.handoff_ready || s.plays_handled > handled;
    }, 30);
    if (!played.handoff_ready && played.play_refusals.count(220))
      std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(220).c_str());
    WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
    CHECK(host.Handoff());
    return launches.back().at(0).substr(std::string("session=").size());
  }
  // The title's wrapper records the session in the private data root.
  void Session(const std::string& id, const std::string& phase) {
    const auto sessions = data / "logs/sessions";
    fs::create_directories(sessions);
    CHECK(chmod((data / "logs").c_str(), 0700) == 0 && chmod(sessions.c_str(), 0700) == 0);
    Write(sessions / (id + ".json"),
          R"({"schema_version":1,"session_id":")" + id +
              R"(","install_id":"steam-220","title_id":"FAKE78001","origin":"playden","settings_revision":0,)"
              R"("runtime_bundle_id":"wine-wow64","phase":")" + phase + "\"}\n", 0600);
  }
};

// Whether a bottle is open to FTP: every folder 0777 (deleting needs write permission on the folder), and the
// files where Windows programs keep saves and settings (the profile, ProgramData) readable, launcher sign-ins
// excepted. Other files (Playden's publication files, the registry hives, the kit's copy) may stay 0600.
std::vector<std::string> ClosedInBottle(const fs::path& root) {
  return playden::test::OpenModesProblems(root, {{}, [](const fs::path& relative) {
    const auto text = relative.generic_string();
    const bool saves = text.rfind("library/prefixes/game/drive_c/users/", 0) == 0 ||
                       text.rfind("library/prefixes/game/drive_c/ProgramData/", 0) == 0;
    return !saves || text.find("/AppData/Local/Steam/") != std::string::npos;
  }});
}
void CheckBottleOpen(const fs::path& root) {
  const auto closed = ClosedInBottle(root);
  for (const auto& entry : closed) std::fprintf(stderr, "closed: %s\n", entry.c_str());
  CHECK(closed.empty());
}

// A kit with publication-open-modes keeps the bottle open (#868): every folder 0777 so the console owner can delete
// it over FTP, saves 0666. Saves and folders Wine makes (0600/0700, umask 077) are opened again at Play and when the
// session ends; Repair keeps the modes and the start check passes, backups are open, and saves kept across an
// uninstall come back open.
void OpenModesKitOpensBottle() {
  ProfileRun run(true);
  RuntimeHost host(run.config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  auto ready = run.Prepare(host);
  CHECK(ready.installs[0].admission == "ok");
  CheckBottleOpen(run.data);
  for (const auto& folder : ProfileWay(run.data)) CHECK(ModeOf(folder) == 0777);
  for (const auto* folder : {".playden-control", "library/profiles", "library/input"}) CHECK(ModeOf(run.data / folder) == 0777);
  CHECK(ModeOf(run.data / "library/prefixes/game/user.reg") == 0600);

  // Between sessions (from Home, or over FTP) Wine left a private save: Play opens it first.
  const auto game = run.profile / "AppData/Roaming/Game";
  Write(game / "save.dat", "first", 0600);
  CHECK(chmod(game.c_str(), 0700) == 0);
  CHECK(chmod(run.data.c_str(), 0700) == 0);
  const auto session = run.Play(host);
  CHECK(ModeOf(game) == 0777 && ModeOf(game / "save.dat") == 0666 && ModeOf(run.data) == 0777);
  // The game saves while it runs; once its session ends the new save and folder are opened too.
  run.Session(session, "running");
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.launch && s.launch->state == LaunchState::kRunning; }, 30);
  Write(game / "later.dat", "second", 0600);
  Write(game / "New/deeper.dat", "third", 0600);
  CHECK(chmod((game / "New").c_str(), 0700) == 0);
  run.Session(session, "exited");
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.launch && s.launch->state == LaunchState::kExited; }, 30);
  CHECK(ModeOf(game / "later.dat") == 0666 && ModeOf(game / "New") == 0777 && ModeOf(game / "New/deeper.dat") == 0666);
  CHECK(ModeOf(run.data / "logs/sessions") == 0777 && ModeOf(run.data / "library/prefixes/game/user.reg") == 0600);
  CheckBottleOpen(run.data);

  // Repair keeps the modes and the start check passes.
  auto result = run.Maintain(host, RuntimeMaintenance::kRepair);
  CHECK(result.maintenance.at(220).ok && result.installs[0].admission == "ok");
  CheckBottleOpen(run.data);
  // Backups live in Playden's backup folder, open to FTP.
  result = run.Maintain(host, RuntimeMaintenance::kBackupSaves);
  CHECK(result.maintenance.at(220).ok);
  const auto backups = run.fixture.root / "data/playden/games/steam-220.saves";
  CHECK(ModeOf(backups) == 0777 && ModeOf(backups / "1760000000/users/prospero/AppData/Roaming/Game/save.dat") == 0666);

  // Uninstalled keeping saves, prepared again: the saves come back open.
  const auto removals = host.Snapshot().removals_handled;
  host.Remove(220, false);
  auto removed = WaitFor(host, [removals](const RuntimeSnapshot& s) { return s.removals_handled > removals; }, 30);
  CHECK(removed.installs.empty() && removed.kept_bottles.size() == 1);
  const auto kept = run.fixture.root / "data/playden/games/steam-220.kept";
  CHECK(ModeOf(kept / "library/prefixes/game/drive_c/users/prospero/AppData/Roaming/Game/save.dat") == 0666);
  ready = run.Prepare(host);
  CHECK(ready.kept_bottles.empty() && Read(game / "save.dat") == "first");
  CHECK(ModeOf(game) == 0777 && ModeOf(game / "save.dat") == 0666 && ModeOf(game / "later.dat") == 0666);
  CHECK(ModeOf(run.data / ".playden-saves-restored") == 0666);
  CheckBottleOpen(run.data);
  host.Shutdown();
}

// A game whose registration waits for Playden to quit (ShadowMountPlus) ends Prepare with nothing else run after its
// publication: its bottle is open already (#868).
void OpenBottleWhileAwaitingRegistration() {
  Fixture fixture;
  fixture.registers = false;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = OpenModesKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  Write(fixture.root / "data/homebrew/FAKE77031/games/220/hl2.exe", "existing-game", 0644);
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(Hl2());
  const auto waiting = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && (s.refusals.count(220) || s.installs[0].awaiting_registration);
  }, 60);
  CHECK(!waiting.refusals.count(220) && waiting.installs[0].awaiting_registration);
  CheckBottleOpen(fixture.root / "data/playden/games/steam-220");
  host.Shutdown();
}

// The next runtime kit release: an open bottle whose title is now an older version's. Until Update the title's shell
// is checked with its own (strict) modes, so the library shows it as needing an update, not a repair; Update puts the
// bottle back for that check, refreshes the title and opens it again, and the game starts.
void OpenBottleWithStaleTitle() {
  ProfileRun run(true);
  {
    RuntimeHost host(run.config);
    CHECK(host.Start());
    run.Prepare(host);
    host.Shutdown();
  }
  CheckBottleOpen(run.data);
  run.kit = AnyTitleKit(run.fixture.root / "kit", "72");
  run.kit.capabilities.push_back(kKitPublicationOpenModes);
  std::sort(run.kit.capabilities.begin(), run.kit.capabilities.end());
  run.config.write_title_allow_list = [](const std::string&, std::string*) { return true; };
  RuntimeHost host(run.config);
  CHECK(host.Start());
  const auto started = WaitFor(host, Started);
  CHECK(started.kit_available && started.installs.size() == 1);
  CHECK(!started.installs[0].title_current && started.installs[0].state == PreparationState::kReady);
  CHECK(started.installs[0].failure.empty() && started.installs[0].admission == "ok");
  // Update: refreshed from this kit, open again, and the start check passes.
  host.Prepare(Hl2());
  const auto updated = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && (s.installs[0].title_current || s.refusals.count(220));
  }, 60);
  if (updated.refusals.count(220)) std::fprintf(stderr, "Update refused: %s\n", updated.refusals.at(220).c_str());
  CHECK(!updated.refusals.count(220) && updated.installs[0].title_current && updated.installs[0].admission == "ok");
  CheckBottleOpen(run.data);
  run.Play(host);
  CheckBottleOpen(run.data);
  host.Shutdown();
}

// A bottle made before the kit had publication-open-modes (all 0700) is opened when Playden starts with the new kit
// (here a respin: the title's files are the same, so the title is current), and again by Repair and by the first
// Play if it was tightened since. Settings still apply to it, and a recursive chmod over FTP (Playden's files 0666
// too) is put right before the next Play.
void ExistingBottleOpensWithOpenModesKit() {
  ProfileRun run(false);
  {
    RuntimeHost host(run.config);
    CHECK(host.Start());
    run.Prepare(host);
    host.Shutdown();
  }
  for (const auto& folder : ProfileWay(run.data)) CHECK(ModeOf(folder) == 0700);
  Write(run.profile / "Documents/My Games/settings.ini", "[video]\n", 0600);
  run.kit = OpenModesKit(run.fixture.root / "kit");
  const auto tighten = [&run] {
    for (const auto& folder : ProfileWay(run.data)) CHECK(chmod(folder.c_str(), 0700) == 0);
    CHECK(chmod((run.profile / "Documents/My Games/settings.ini").c_str(), 0600) == 0);
  };
  RuntimeHost host(run.config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  // The startup walk runs after the first frame.
  for (int tries = 0; tries < 200 && !ClosedInBottle(run.data).empty(); ++tries)
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  CheckBottleOpen(run.data);
  CHECK(ModeOf(run.profile / "Documents/My Games") == 0777 && ModeOf(run.profile / "Documents/My Games/settings.ini") == 0666);
  tighten();
  CHECK(run.Maintain(host, RuntimeMaintenance::kRepair).maintenance.at(220).ok);
  CheckBottleOpen(run.data);
  tighten();
  const auto session = run.Play(host);
  CheckBottleOpen(run.data);
  run.Session(session, "exited");
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.launch && s.launch->state == LaunchState::kExited; }, 30);
  // New settings are published into the open bottle (its control folder holds earlier operations and registry
  // backups), and again after everything was opened over FTP, Playden's files too.
  const auto apply = [&run, &host](std::uint64_t revision, const std::string& resolution) {
    run.use_saved = true;
    run.saved.revision = revision;
    run.saved.overrides = {{"resolution", resolution}};
    const auto result = run.Maintain(host, RuntimeMaintenance::kApplySettings);
    const auto& outcome = result.maintenance.at(220);
    if (!outcome.ok || outcome.message != "Settings applied.") std::fprintf(stderr, "Apply: %s\n", outcome.message.c_str());
    CHECK(outcome.ok && outcome.message == "Settings applied." && result.installs[0].settings_revision == revision);
    CHECK(result.installs[0].admission == "ok");
  };
  apply(1, "1280x720");
  CheckBottleOpen(run.data);
  for (auto it = fs::recursive_directory_iterator(run.data); it != fs::recursive_directory_iterator(); ++it)
    if (!it->is_symlink()) CHECK(chmod(it->path().c_str(), it->is_directory() ? 0777 : 0666) == 0);
  apply(2, "1920x1080");
  CHECK(ModeOf(run.data / ".playden-control/publication.lock") == 0600);
  run.Play(host);
  CheckBottleOpen(run.data);
  host.Shutdown();
}

// Without publication-open-modes nothing opens: Wine's saves stay as they are after Play and after a
// session. A bottle a capable kit opened (then a kit downgrade) fails the strict start check
// until Repair, or the next Play, puts its way back to 0700; the profile keeps its modes.
void KitWithoutOpenModesKeepsBottlePrivate() {
  ProfileRun run(false);
  RuntimeHost host(run.config);
  CHECK(host.Start());
  run.Prepare(host);
  const auto save = run.profile / "Saved Games/Game/save.dat";
  Write(save, "save", 0600);
  CHECK(chmod(save.parent_path().c_str(), 0700) == 0);
  const auto session = run.Play(host);
  run.Session(session, "exited");
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.launch && s.launch->state == LaunchState::kExited; }, 30);
  CHECK(ModeOf(save) == 0600 && ModeOf(save.parent_path()) == 0700 && ModeOf(run.profile) == 0700);
  for (const auto& folder : ProfileWay(run.data)) CHECK(ModeOf(folder) == 0700);

  const auto open_up = [&run, &save] {
    for (const auto& folder : ProfileWay(run.data)) CHECK(chmod(folder.c_str(), 0711) == 0);
    CHECK(chmod(run.profile.c_str(), 0777) == 0 && chmod(save.c_str(), 0666) == 0);
  };
  open_up();
  auto result = run.Maintain(host, RuntimeMaintenance::kRepair);
  if (!result.maintenance.at(220).ok) std::fprintf(stderr, "Repair: %s\n", result.maintenance.at(220).message.c_str());
  CHECK(result.maintenance.at(220).ok && result.installs[0].admission == "ok");
  for (const auto& folder : ProfileWay(run.data)) CHECK(ModeOf(folder) == 0700);
  CHECK(ModeOf(run.profile) == 0777 && ModeOf(save) == 0666);
  open_up();
  run.Play(host);
  for (const auto& folder : ProfileWay(run.data)) CHECK(ModeOf(folder) == 0700);
  CHECK(ModeOf(save) == 0666);
  host.Shutdown();
}

// A game published owned (schema 2) that then had settings updates committed under the same
// kit (revision bumps, with registry edits that leave a registry backup and archived
// operations in its control folder). A capable kit's startup unowned upgrade republishes it at
// the same revision, after those committed operations (scenario 0).
// When the control folder's last operation can't be read nor set aside (1: a link in its place),
// the upgrade's capture is refused with the loader's reason, its request is dropped at once and
// the game keeps playing under its owned publication: no recovery is needed. A last operation
// that is gone (2) is not needed: the receipt and the publication prove the previous state.
// A capture cut off while its request was armed (the lock held, as a game running from Home
// holds it) leaves that request on the record (what an earlier build left on a console).
// The next start drops it and tries the upgrade again (3; with the unreadable operation, 6: the
// upgrade is deferred again and the game plays owned); Update resumes it (5), or, with the
// unreadable operation, drops it and goes on as for any Ready game (4).
// A last operation that no longer loads (7: another build's codec, trailing bytes; 9: its registry
// backup lost its private mode) is set aside under its own name once the committed receipt and the
// published metadata prove the previous publication, and the upgrade goes through; with a receipt
// that doesn't (8), it stays, the upgrade is deferred and its request kept for Resume.
void UnownedUpgradeAfterCommittedSettingsUpdates(int scenario) {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities = {"dxvk", "offline_bottle", "per_game_title", kKitDxvkConfig, "wow64_i386"};
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    char id[37]; std::snprintf(id, sizeof(id), "00000000-0000-4000-8000-%012u", ++uuids);
    return std::string(id);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.session_data_root = fixture.root / "data";
  config.launch_title = [](const std::string&, const std::vector<std::string>&) { return TitleResult{true, 0, "launch"}; };
  GameSettingsRecord saved;
  config.settings_record = [&saved](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
  std::vector<std::string> lines;
  std::mutex lines_mutex;
  config.log = [&](const std::string& line) { std::lock_guard<std::mutex> lock(lines_mutex); lines.push_back(line); };
  const auto logged = [&](const std::string& text) {
    std::lock_guard<std::mutex> lock(lines_mutex);
    return std::any_of(lines.begin(), lines.end(), [&](const std::string& line) { return line.find(text) != std::string::npos; });
  };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  Write(game / "hl2.exe", "existing-game", 0644);
  const auto metadata = fixture.root / "data/playden/games/steam-220/library/profiles/.playden-publication";
  const auto control = fixture.root / "data/playden/games/steam-220/.playden-control";
  const auto installs = fixture.root / "data/runtime-state/installs.json";
  const auto requests = fixture.root / "data/runtime-state/requests";
  const auto play = [&](RuntimeHost& host) {
    host.Play(220);
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(220); }, 30);
    if (done.play_refusals.count(220)) std::fprintf(stderr, "Play refused: %s\n", done.play_refusals.at(220).c_str());
    CHECK(done.handoff_ready && host.Handoff());
  };
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(Hl2());
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(220) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (done.refusals.count(220)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(220).c_str());
    CHECK(!done.refusals.count(220) && done.installs[0].state == PreparationState::kReady);
    const auto maintain = [&host](RuntimeMaintenance action) {
      const auto before = host.Snapshot().maintenance_handled;
      host.Maintain(220, action);
      return WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60).maintenance.at(220);
    };
    // Several committed updates: a registry edit (Windows version) and a DXVK setting.
    saved.revision = 2; saved.overrides = {{"windows_version", "win7"}};
    auto result = maintain(RuntimeMaintenance::kApplySettings);
    if (!result.ok) std::fprintf(stderr, "update 2: %s\n", result.message.c_str());
    CHECK(result.ok && result.message == "Settings applied.");
    saved.revision = 3; saved.overrides = {{"windows_version", "winxp"}, {"frame_limit", "30"}};
    result = maintain(RuntimeMaintenance::kApplySettings);
    if (!result.ok) std::fprintf(stderr, "update 3: %s\n", result.message.c_str());
    CHECK(result.ok && result.message == "Settings applied.");
    saved.revision = 4; saved.overrides = {{"windows_version", "winxp"}, {"frame_limit", "60"}};
    result = maintain(RuntimeMaintenance::kApplySettings);
    if (!result.ok) std::fprintf(stderr, "update 4: %s\n", result.message.c_str());
    CHECK(result.ok && result.message == "Settings applied.");
    CHECK(host.Snapshot().installs[0].settings_revision == 4);
    host.Shutdown();
  }
  const auto owned = Read(metadata);
  CHECK(owned.find("schema=2\n") != std::string::npos);
  CHECK(Read(installs).find("\"journal\":{") == std::string::npos);
  const auto backup = control / "registry-backup-00000000-0000-4000-8000-000000000004.v1";
  CHECK(fs::is_regular_file(control / "settings-operation.v1") && fs::is_regular_file(backup));
  CHECK(fs::is_regular_file(control / "settings-operation-00000000-0000-4000-8000-000000000003.v1"));
  const bool unreadable = scenario == 1 || scenario == 4 || scenario == 6;
  const auto operation = Read(control / "settings-operation.v1");
  if (unreadable) {
    fs::rename(control / "settings-operation.v1", control / "settings-operation.saved.v1");
    fs::create_symlink("settings-operation.saved.v1", control / "settings-operation.v1");
  }
  if (scenario == 2) fs::remove(control / "settings-operation.v1");
  if (scenario == 9) CHECK(chmod(backup.c_str(), 0644) == 0);
  const auto aside = control / "settings-operation.unreadable-1760000000.v1";
  if (scenario == 7 || scenario == 8) Write(control / "settings-operation.v1", operation + "trailing", 0600);
  const auto kept_unreadable = [&] {
    const bool kept = logged("Existing frozen operation is corrupt or unavailable: Operation journal could not be inspected") &&
           logged("(not set aside: ") && !logged("settings operation set aside") && !fs::exists(aside) &&
           fs::is_symlink(control / "settings-operation.v1");
    if (!kept) {
      std::lock_guard<std::mutex> guard(lines_mutex);
      for (const auto& line : lines) if (line.find("220") != std::string::npos) std::fprintf(stderr, "log: %s\n", line.c_str());
      std::fprintf(stderr, "scenario %d: aside=%d symlink=%d\n", scenario, int(fs::exists(aside)), int(fs::is_symlink(control / "settings-operation.v1")));
    }
    return kept;
  };
  const auto receipt = Read(control / "publication-state.v1");
  if (scenario == 8) Write(control / "publication-state.v1", "not a receipt", 0600);
  kit.capabilities = {"dxvk", "game-root-unowned", "offline_bottle", "per_game_title", kKitDxvkConfig, "wow64_i386"};
  const auto request = requests / "settings-request-00000000-0000-4000-8000-000000000005.v1";
  const auto journaled = [&] { return Read(installs).find("\"journal\":{") != std::string::npos; };
  const auto unowned_published = [&] {
    const auto published = Read(metadata);
    return published.find("schema=3\n") != std::string::npos && published.find("game_root.unowned=1\n") != std::string::npos;
  };
  if (scenario >= 3 && scenario <= 6) {
    // The capture finds the lock held: its request stays armed on the record, nothing changed.
    const int lock = open((control / "publication.lock").c_str(), O_RDONLY);
    CHECK(lock >= 0 && flock(lock, LOCK_SH) == 0);
    RuntimeHost host(config);
    CHECK(host.Start());
    const auto started = WaitFor(host, Started);
    CHECK(logged("startup unowned app=220 deferred: "));
    CHECK(logged("unowned upgrade request 00000000-0000-4000-8000-000000000005 kept: "));
    CHECK(started.installs[0].recovery_pending);
    CHECK(journaled() && Read(installs).find("\"step\":\"capture-update\"") != std::string::npos);
    CHECK(fs::is_regular_file(request) && Read(metadata) == owned);
    if (scenario == 3 || scenario == 6) {
      host.Shutdown();
      CHECK(close(lock) == 0);
      { std::lock_guard<std::mutex> guard(lines_mutex); lines.clear(); }
      RuntimeHost restarted(config);
      CHECK(restarted.Start());
      WaitFor(restarted, Started);
      CHECK(logged("unowned upgrade request 00000000-0000-4000-8000-000000000005 dropped: left by an earlier start"));
      CHECK(!fs::exists(request));
      if (scenario == 6) {
        // The upgrade tried again is deferred again, with its reason, and its request dropped.
        CHECK(kept_unreadable());
        CHECK(logged("unowned upgrade request 00000000-0000-4000-8000-000000000006 dropped: "));
        CHECK(logged("startup unowned app=220 deferred: "));
        CHECK(!journaled() && Read(metadata) == owned);
        CHECK(restarted.Snapshot().leftover_requests == 0);
      } else {
        CHECK(logged("startup unowned app=220 republished"));
        CHECK(!journaled() && unowned_published());
      }
      CHECK(restarted.Snapshot().installs[0].settings_revision == 4 && !restarted.Snapshot().installs[0].recovery_pending);
      play(restarted);
      CHECK(!journaled() && (scenario == 6 ? Read(metadata) == owned : unowned_published()));
      restarted.Shutdown();
      return;
    }
    CHECK(close(lock) == 0);
    // Update (Resume on the game page) takes the request up.
    const auto before = host.Snapshot().prepares_handled;
    host.Prepare(Hl2());
    const auto updated = WaitFor(host, [before](const RuntimeSnapshot& s) { return s.prepares_handled > before && !s.preparing_app; }, 60);
    if (updated.refusals.count(220)) std::fprintf(stderr, "Update: %s\n", updated.refusals.at(220).c_str());
    if (scenario == 5) {
      // Resumed: the saved request completes as unowned.
      CHECK(!updated.refusals.count(220));
      CHECK(logged("publication resume journal=settings-request/capture-update state=0"));
      CHECK(unowned_published());
    } else {
      // Its capture refused again, the request is dropped and the update goes on: the game is as
      // before the upgrade existed.
      CHECK(kept_unreadable());
      CHECK(logged("unowned upgrade request 00000000-0000-4000-8000-000000000005 dropped: "));
      CHECK(updated.refusals.count(220) && updated.refusals.at(220) == "This game is already prepared.");
      CHECK(Read(metadata) == owned && !fs::exists(request));
    }
    CHECK(!journaled() && !updated.installs[0].recovery_pending && updated.installs[0].settings_revision == 4);
    play(host);
    host.Shutdown();
    return;
  }
  RuntimeHost host(config);
  CHECK(host.Start());
  WaitFor(host, Started);
  if (scenario == 8) {
    CHECK(logged("Existing frozen operation is corrupt or unavailable: Operation is truncated, malformed, altered or has trailing bytes. (kept: "));
    CHECK(!logged("settings operation set aside"));
    // Without a receipt that proves the committed publication nothing is touched, not even the
    // request: the title can't pass its start check either way, and Resume keeps the evidence.
    CHECK(logged("unowned upgrade request 00000000-0000-4000-8000-000000000005 kept: ") && logged("code=publication-discard-receipt"));
    CHECK(logged("startup unowned app=220 deferred: "));
    CHECK(journaled() && fs::exists(request) && Read(metadata) == owned);
    CHECK(Read(control / "settings-operation.v1") == operation + "trailing" && !fs::exists(aside));
    CHECK(host.Snapshot().installs[0].recovery_pending);
    host.Shutdown();
    return;
  }
  if (scenario == 7 || scenario == 9) {
    CHECK(logged(std::string("settings operation set aside install=steam-220 as settings-operation.unreadable-1760000000.v1: ") +
                 (scenario == 7 ? "Operation is truncated" : "Referenced registry backup is not valid")));
    CHECK(Read(aside) == (scenario == 7 ? operation + "trailing" : operation));
    CHECK(fs::is_regular_file(control / "settings-operation.v1") && Read(control / "settings-operation.v1") != Read(aside));
    CHECK(Read(control / "publication-state.v1") != receipt);
  }
  if (scenario == 1) {
    CHECK(kept_unreadable());
    CHECK(logged("unowned upgrade request 00000000-0000-4000-8000-000000000005 dropped: "));
    CHECK(logged("startup unowned app=220 deferred: "));
    CHECK(!journaled() && !fs::exists(request) && Read(metadata) == owned);
    // Finished publications leave no requests, and the dropped one is gone.
    CHECK(host.Snapshot().leftover_requests == 0 && !host.Snapshot().installs[0].recovery_pending);
    // Play tries the upgrade again, drops its request again, and starts the game as before.
    play(host);
    CHECK(logged("unowned upgrade request 00000000-0000-4000-8000-000000000006 dropped: "));
    CHECK(!journaled() && Read(metadata) == owned);
    host.Shutdown();
    return;
  }
  if (!logged("startup unowned app=220 republished")) {
    std::lock_guard<std::mutex> guard(lines_mutex);
    for (const auto& line : lines) if (line.find("app=220") != std::string::npos) std::fprintf(stderr, "log: %s\n", line.c_str());
  }
  CHECK(logged("startup unowned app=220 republished"));
  CHECK(!journaled() && unowned_published());
  CHECK(host.Snapshot().installs[0].settings_revision == 4 && !host.Snapshot().installs[0].recovery_pending);
  play(host);
  host.Shutdown();
}

// A moved game whose last operation no longer decodes (written by another build): the move's
// republish sets it aside, since the committed receipt and the published metadata prove the
// previous publication, and names the new folder.
void MovedGameWithUnreadableOperationRepublishes() {
  Fixture fixture;
  GamesMove move;
  const auto kit = SyntheticKit(fixture.root / "kit");
  unsigned uuids = 0;
  const auto config = MoveConfig(fixture, kit, &uuids, move);
  PrepareThenMoveGames(fixture, config, move);
  const auto control = fixture.root / "data/playden/games/steam-220/.playden-control";
  const auto operation = Read(control / "settings-operation.v1");
  CHECK(!operation.empty());
  Write(control / "settings-operation.v1", operation + "trailing", 0600);
  RuntimeHost host(config);
  CHECK(host.Start());
  const auto started = WaitFor(host, Started);
  CHECK(started.installs.size() == 1 && started.installs[0].state == PreparationState::kReady);
  CHECK(move.Logged("settings operation set aside install=steam-220 as settings-operation.unreadable-1760000000.v1: Operation is truncated"));
  CHECK(move.Logged("startup moved app=220 republished") && move.Done() == 1);
  CHECK(Read(control / "settings-operation.unreadable-1760000000.v1") == operation + "trailing");
  CHECK(fs::is_regular_file(control / "settings-operation.v1") && Read(control / "settings-operation.v1") != operation + "trailing");
  CheckRepublishedAtNewRoot(fixture);
  host.Play(220);
  const auto played = WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(220); }, 30);
  if (played.play_refusals.count(220)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(220).c_str());
  CHECK(played.handoff_ready);
  host.Shutdown();
}

// "Copy into Playden" and "Move into Playden" of an imported game already prepared to play from its
// folder (import-games 4.3, 4.4): RuntimeHost::Relocate.
constexpr const char* kImportedId = "0f8fad5b-d9cb-469f-a165-70867728950e";
constexpr const char* kImportedRoot = "/data/playden-games/local-0f8fad5b-d9cb-469f-a165-70867728950e";
constexpr const char* kImportedSave = "data/playden/games/local-0f8fad5b-d9cb-469f-a165-70867728950e/library/prefixes/game/drive_c/users/steamuser/save.dat";

struct Imported {
  std::uint32_t number = 0;
  std::string title_id;
};

void WriteImportedGame(const fs::path& folder) {
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(folder / "Bin/Game.exe", pe, 0644);
  Write(folder / "Data/game.pak", "pak", 0644);
  CHECK(chmod(folder.c_str(), 0777) == 0);
}

RuntimePrepareRequest ImportedRequest(std::uint32_t number, const std::string& folder) {
  RuntimePrepareRequest request{number, folder, folder.rfind("/data/", 0) == 0 ? "internal" : "usb0", "Imported"};
  request.launches = {{"", "", "Bin/Game.exe", "", ""}};
  request.game = playden::GameId::Local(kImportedId);
  return request;
}

// Prepares the imported game at `folder` (a console path) and leaves a save in its bottle.
Imported PrepareImported(Fixture& fixture, const RuntimeHostConfig& config, const std::string& folder) {
  WriteImportedGame(fixture.root / fs::path(folder).relative_path());
  Imported imported;
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  imported.number = *host.RuntimeNumberFor(playden::GameId::Local(kImportedId));
  host.Prepare(ImportedRequest(imported.number, folder));
  const auto number = imported.number;
  const auto ready = WaitFor(host, [number](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(number) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (ready.refusals.count(number)) std::fprintf(stderr, "Prepare refused: %s\n", ready.refusals.at(number).c_str());
  CHECK(!ready.refusals.count(number) && ready.installs.size() == 1 && ready.installs[0].install_path == folder);
  imported.title_id = ready.installs[0].title_id;
  host.Shutdown();
  Write(fixture.root / kImportedSave, "player-save", 0600);
  return imported;
}

// The relocated game: same title, number and bottle; its record and publication name the new folder.
void CheckRelocated(Fixture& fixture, RuntimeHost& host, const Imported& imported, const std::string& volume) {
  const auto snapshot = host.Snapshot();
  CHECK(snapshot.installs.size() == 1);
  const auto& view = snapshot.installs[0];
  CHECK(view.title_id == imported.title_id && view.runtime_number == imported.number && view.state == PreparationState::kReady);
  CHECK(view.install_path == kImportedRoot && view.admission == "ok" && view.settings_revision == 1);
  const auto records = Read(fixture.root / "data/runtime-state/installs.json");
  CHECK(records.find(std::string("\"install_path\":\"") + kImportedRoot + "\"") != std::string::npos);
  CHECK(records.find("\"volume_id\":\"" + volume + "\"") != std::string::npos && records.find("moved_from") == std::string::npos);
  const auto descriptor = Read(fixture.root / "data/homebrew" / imported.title_id / "game-launch.json");
  CHECK(descriptor.find(std::string("\"game_root\":\"") + kImportedRoot + "\"") != std::string::npos);
  CHECK(Read(fixture.root / kImportedSave) == "player-save");
  // Play passes the title's whole start check.
  host.Play(imported.number);
  const auto number = imported.number;
  const auto played = WaitFor(host, [number](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(number); }, 30);
  if (played.play_refusals.count(number)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(number).c_str());
  CHECK(played.handoff_ready && host.Handoff());
}

RuntimeRelocationResult RelocateNow(RuntimeHost& host, std::uint32_t number, std::function<std::string()> move_files = {}) {
  RuntimeRelocation request;
  request.runtime_number = number;
  request.to = kImportedRoot;
  request.volume_id = "internal";
  request.move_files = std::move(move_files);
  return host.Relocate(std::move(request), std::chrono::seconds(60));
}

// Published naming no mount, the drive changes places, and then the game moves off it: the journal still names the
// mount it was published on, and the record another one.
void MoveAfterUsbSwap() {
  Fixture fixture;
  GamesMove move;
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities.push_back("game-root-usb-search");
  std::sort(kit.capabilities.begin(), kit.capabilities.end());
  unsigned uuids = 0;
  const auto config = MoveConfig(fixture, kit, &uuids, move);
  const auto imported = PrepareImported(fixture, config, "/mnt/usb0/playden/import/Imported");
  const auto descriptor = fixture.root / "data/homebrew" / imported.title_id / "game-launch.json";
  CHECK(Read(descriptor).find("\"game_root\":\"/mnt/usb/playden/import/Imported\"") != std::string::npos);
  fs::create_directories(fixture.root / "mnt/usb1");
  CHECK(chmod((fixture.root / "mnt/usb1").c_str(), 0755) == 0);
  fs::rename(fixture.root / "mnt/usb0/playden", fixture.root / "mnt/usb1/playden");
  fs::create_directories(fixture.root / "data/playden-games");
  fs::copy(fixture.root / "mnt/usb1/playden/import/Imported", fixture.root / fs::path(kImportedRoot).relative_path(),
           fs::copy_options::recursive);
  RuntimeHost host(config);
  CHECK(host.Start());
  const auto started = WaitFor(host, Started);
  CHECK(started.installs[0].install_path == "/mnt/usb1/playden/import/Imported" && started.drive_updates_total == 0);
  const auto result = RelocateNow(host, imported.number);
  if (!result.message.empty()) std::fprintf(stderr, "Relocate: %s\n", result.message.c_str());
  CHECK(result.outcome == RuntimeRelocationResult::Outcome::kDone && !result.prepare_again && result.message.empty());
  const auto moved = WaitFor(host, [](const RuntimeSnapshot& s) { return !s.installs.empty() && !s.installs[0].republish_pending; }, 30);
  CHECK(moved.installs[0].install_path == kImportedRoot && moved.installs[0].title_id == imported.title_id);
  const auto published = Read(descriptor);
  CHECK(published.find(std::string("\"game_root\":\"") + kImportedRoot + "\"") != std::string::npos);
  CHECK(published.find("\"schema_version\":2") != std::string::npos);
  host.Shutdown();
}

// Copy later: a game prepared on a USB drive, copied into Playden. Its title follows the copy;
// the drive folder stays as it was.
void CopiedGameKeepsItsTitle() {
  Fixture fixture;
  GamesMove move;
  const auto kit = SyntheticKit(fixture.root / "kit");
  unsigned uuids = 0;
  const auto config = MoveConfig(fixture, kit, &uuids, move);
  const std::string drive = "/mnt/usb0/playden/import/Imported";
  const auto imported = PrepareImported(fixture, config, drive);
  const auto registrations = fixture.registry_mutations;
  fs::create_directories(fixture.root / "data/playden-games");
  fs::copy(fixture.root / fs::path(drive).relative_path(), fixture.root / fs::path(kImportedRoot).relative_path(),
           fs::copy_options::recursive);
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    WaitFor(host, Started);
    const auto result = RelocateNow(host, imported.number);
    if (!result.message.empty()) std::fprintf(stderr, "Relocate: %s\n", result.message.c_str());
    CHECK(result.outcome == RuntimeRelocationResult::Outcome::kDone && !result.prepare_again && result.message.empty());
    CHECK(move.Logged("relocate app=" + std::to_string(imported.number) + " republished"));
    CheckRelocated(fixture, host, imported, "internal");
    CHECK(fixture.registry_mutations == registrations);  // the same title: nothing registered again
    CHECK(fs::is_regular_file(fixture.root / fs::path(drive).relative_path() / "Bin/Game.exe"));
    host.Shutdown();
  }
  // After a restart (the copy runner asks again when it stopped before its install record): done.
  RuntimeHost host(config);
  CHECK(host.Start());
  WaitFor(host, Started);
  const auto again = RelocateNow(host, imported.number);
  CHECK(again.outcome == RuntimeRelocationResult::Outcome::kDone && again.message.empty());
  CHECK(host.Snapshot().installs[0].install_path == kImportedRoot);
  host.Shutdown();
}

// A preparation queued for the game names its old folder (it would move the game back there):
// the relocation waits for it, and goes once it's withdrawn.
void RelocationWaitsForQueuedPreparation() {
  Fixture fixture;
  GamesMove move;
  const auto kit = SyntheticKit(fixture.root / "kit");
  unsigned uuids = 0;
  const auto config = MoveConfig(fixture, kit, &uuids, move);
  const std::string drive = "/mnt/usb0/playden/import/Imported";
  const auto imported = PrepareImported(fixture, config, drive);
  fs::create_directories(fixture.root / "data/playden-games");
  fs::copy(fixture.root / fs::path(drive).relative_path(), fixture.root / fs::path(kImportedRoot).relative_path(),
           fs::copy_options::recursive);
  RuntimeHost host(config);
  CHECK(host.Start());
  WaitFor(host, Started);
  host.HoldPreparations(true);
  host.Prepare(ImportedRequest(imported.number, drive));
  unsigned copies = 0;
  const auto refused = RelocateNow(host, imported.number, [&]() -> std::string { ++copies; return {}; });
  CHECK(refused.outcome == RuntimeRelocationResult::Outcome::kBusy &&
        refused.message == "Finish setting up the game first.");
  CHECK(copies == 0 && host.Snapshot().installs[0].install_path == drive);
  CHECK(host.WithdrawPrepare(imported.number));
  host.HoldPreparations(false);
  const auto result = RelocateNow(host, imported.number, [&]() -> std::string { ++copies; return {}; });
  if (!result.message.empty()) std::fprintf(stderr, "Relocate: %s\n", result.message.c_str());
  CHECK(result.outcome == RuntimeRelocationResult::Outcome::kDone && copies == 1);
  CheckRelocated(fixture, host, imported, "internal");
  host.Shutdown();
}

// An imported game's first title gets the art from its folder (#444): the icon and both backgrounds are in the title,
// which reads as current, and the folder is not read again once the title exists.
void ImportedGameGetsFolderArt() {
  Fixture fixture;
  GamesMove move;
  const auto kit = SyntheticKit(fixture.root / "kit");
  unsigned uuids = 0;
  auto config = MoveConfig(fixture, kit, &uuids, move);
  int calls = 0;
  fs::path asked;
  config.folder_title_art = [&](const playden::GameId& game, const fs::path& root) -> std::optional<playden::runtime::TitleArtSeed> {
    ++calls;
    asked = root;
    CHECK(game == playden::GameId::Local(kImportedId));
    playden::runtime::TitleArtSeed art;
    art.icon_png = "folder-icon";
    art.sce_sys_files = {{"pic0.dds", "folder-background"}, {"pic1.dds", "folder-background"}};
    return art;
  };
  const std::string drop = "/data/playden-import/Imported";
  const auto imported = PrepareImported(fixture, config, drop);
  CHECK(calls == 1 && asked == fixture.root / fs::path(drop).relative_path());
  const auto title = fixture.root / "data/homebrew" / imported.title_id / "sce_sys";
  CHECK(Read(title / "icon0.png") == "folder-icon");
  CHECK(Read(title / "pic0.dds") == "folder-background" && Read(title / "pic1.dds") == "folder-background");
  RuntimeHost host(config);
  CHECK(host.Start());
  const auto started = WaitFor(host, Started);
  CHECK(started.installs.size() == 1 && started.installs[0].title_current);
  host.Play(imported.number);
  const auto number = imported.number;
  const auto played = WaitFor(host, [number](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(number); }, 30);
  if (played.play_refusals.count(number)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(number).c_str());
  CHECK(played.handoff_ready && calls == 1);
  CHECK(Read(title / "icon0.png") == "folder-icon");
  host.Shutdown();
}

// A store game's first title gets its Home background (pic0.dds and pic1.dds) from its store hero artwork, kept as
// the player's art (#213), while folder_title_art is not called and the store hero is not fetched again once the
// title exists.
void StoreGameGetsHeroBackground() {
  Fixture fixture;
  GamesMove move;
  const auto kit = SyntheticKit(fixture.root / "kit");
  unsigned uuids = 0;
  auto config = MoveConfig(fixture, kit, &uuids, move);
  int folder_calls = 0;
  int store_calls = 0;
  std::string asked_hero;
  config.folder_title_art = [&](const playden::GameId&, const fs::path&) -> std::optional<playden::runtime::TitleArtSeed> {
    ++folder_calls;
    return std::nullopt;
  };
  config.store_title_art = [&](const playden::GameId& game,
                               const std::string& hero_url) -> std::optional<playden::runtime::TitleArtSeed> {
    ++store_calls;
    asked_hero = hero_url;
    CHECK(game == playden::GameId::Steam(220));
    playden::runtime::TitleArtSeed art;
    art.sce_sys_files = {{"pic0.dds", "store-background"}, {"pic1.dds", "store-background"}};
    return art;
  };
  Write(fixture.root / "data/homebrew/FAKE77031/games/220/hl2.exe", "exe", 0600);
  RuntimeHost host(config);
  CHECK(host.Start());
  WaitFor(host, Started);
  auto request = Hl2();
  request.hero_url = "https://cdn.cloudflare.steamstatic.com/steam/apps/220/library_hero.jpg";
  host.Prepare(request);
  const auto prepared = WaitFor(host, [](const RuntimeSnapshot& s) {
    return s.installs.size() == 1 && s.installs[0].state == playden::runtime::PreparationState::kReady;
  }, 30);
  CHECK(folder_calls == 0 && store_calls == 1 && asked_hero == request.hero_url);
  CHECK(prepared.installs[0].title_current);
  const auto title = fixture.root / "data/homebrew" / prepared.installs[0].title_id / "sce_sys";
  CHECK(Read(title / "pic0.dds") == "store-background" && Read(title / "pic1.dds") == "store-background");
  host.Play(220);
  const auto played = WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(220); }, 30);
  if (played.play_refusals.count(220)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(220).c_str());
  CHECK(played.handoff_ready && folder_calls == 0 && store_calls == 1);
  CHECK(Read(title / "pic0.dds") == "store-background" && Read(title / "pic1.dds") == "store-background");
  host.Shutdown();
}

// Move: the drop folder renamed under the title's publication lease; refused while the title runs.
void MovedGameKeepsItsTitle() {
  Fixture fixture;
  GamesMove move;
  const auto kit = SyntheticKit(fixture.root / "kit");
  unsigned uuids = 0;
  const auto config = MoveConfig(fixture, kit, &uuids, move);
  const std::string drop = "/data/playden-import/Imported";
  const auto imported = PrepareImported(fixture, config, drop);
  fs::create_directories(fixture.root / "data/playden-games");
  const auto from = fixture.root / fs::path(drop).relative_path();
  const auto to = fixture.root / fs::path(kImportedRoot).relative_path();
  const auto lock_path = fixture.root / "data/playden/games" / ("local-" + std::string(kImportedId)) / ".playden-control/publication.lock";
  const auto held = [&] {
    const int fd = ::open(lock_path.c_str(), O_RDONLY);
    CHECK(fd >= 0);
    const bool busy = ::flock(fd, LOCK_SH | LOCK_NB) != 0;
    ::close(fd);
    return busy;
  };
  unsigned renames = 0;
  const auto rename = [&]() -> std::string {
    ++renames;
    CHECK(held());  // the lease is held through the rename
    if (!fs::exists(from) && fs::is_directory(to)) return {};
    return ::rename(from.c_str(), to.c_str()) == 0 ? std::string() : std::string("rename failed");
  };
  RuntimeHost host(config);
  CHECK(host.Start());
  WaitFor(host, Started);
  // Its title runs (or is suspended): nothing moves.
  fixture.activity->store(static_cast<int>(NativeActivity::kActive));
  auto refused = RelocateNow(host, imported.number, rename);
  CHECK(refused.outcome == RuntimeRelocationResult::Outcome::kBusy && refused.message == "Close the game first." && renames == 0);
  fixture.activity->store(static_cast<int>(NativeActivity::kUnknown));
  refused = RelocateNow(host, imported.number, rename);
  CHECK(refused.outcome == RuntimeRelocationResult::Outcome::kBusy && renames == 0);
  // A Home launch's reader lease refuses it too, whatever the activity says.
  fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
  const int reader = ::open(lock_path.c_str(), O_RDONLY);
  CHECK(reader >= 0 && ::flock(reader, LOCK_SH | LOCK_NB) == 0);
  refused = RelocateNow(host, imported.number, rename);
  CHECK(refused.outcome == RuntimeRelocationResult::Outcome::kBusy && renames == 0);
  ::close(reader);
  CHECK(fs::exists(from / "Bin/Game.exe") && host.Snapshot().installs[0].install_path == drop);
  // Stopped: renamed, then republished.
  const auto result = RelocateNow(host, imported.number, rename);
  if (!result.message.empty()) std::fprintf(stderr, "Relocate: %s\n", result.message.c_str());
  CHECK(result.outcome == RuntimeRelocationResult::Outcome::kDone && !result.prepare_again && renames == 1);
  CHECK(!fs::exists(from) && fs::is_regular_file(to / "Bin/Game.exe") && !held());
  CheckRelocated(fixture, host, imported, "internal");
  // A game without a PS5 title: the files move at once.
  const auto other = fixture.root / "data/playden-import/Other";
  WriteImportedGame(other);
  unsigned plain = 0;
  RuntimeRelocation unprepared;
  unprepared.to = "/data/playden-games/local-other";
  unprepared.move_files = [&]() -> std::string {
    ++plain;
    return ::rename(other.c_str(), (fixture.root / "data/playden-games/local-other").c_str()) == 0 ? std::string() : "failed";
  };
  const auto moved = host.Relocate(std::move(unprepared), std::chrono::seconds(30));
  CHECK(moved.outcome == RuntimeRelocationResult::Outcome::kDone && plain == 1);
  CHECK(fs::is_regular_file(fixture.root / "data/playden-games/local-other/Bin/Game.exe"));
  host.Shutdown();
}

// Restarts: after the rename (record not written), after the record (republish not done), after
// the republish. Each start leaves the game consistent and the next Relocate finishes it.
void RelocationResumesAfterRestart() {
  const std::string drop = "/data/playden-import/Imported";
  for (const int step : {1, 2}) {
    Fixture fixture;
    GamesMove move;
    const auto kit = SyntheticKit(fixture.root / "kit");
    unsigned uuids = 0;
    const auto config = MoveConfig(fixture, kit, &uuids, move);
    const auto imported = PrepareImported(fixture, config, drop);
    fs::create_directories(fixture.root / "data/playden-games");
    const auto from = fixture.root / fs::path(drop).relative_path();
    const auto to = fixture.root / fs::path(kImportedRoot).relative_path();
    unsigned renames = 0;
    const auto rename = [&]() -> std::string {
      ++renames;
      if (!fs::exists(from) && fs::is_directory(to)) return {};
      return ::rename(from.c_str(), to.c_str()) == 0 ? std::string() : std::string("rename failed");
    };
    if (step == 2) {
      // The record written (moved_from), then Playden stopped before the republish.
      auto storage = playden::Storage(config.state_root.string()).OpenTree();
      RuntimeInstallRepository repository(storage, "installs.json", {});
      CHECK(repository.Load().ok());
      auto record = repository.Snapshot().front();
      record.moved_from = record.install_path;
      record.install_path = kImportedRoot;
      CHECK(repository.UpdateAll({record}).ok());
    }
    // Step 1: renamed, then Playden stopped; the record still names the drop folder.
    CHECK(::rename(from.c_str(), to.c_str()) == 0);
    {
      RuntimeHost host(config);
      CHECK(host.Start());
      WaitFor(host, Started);
      const auto logged = move.Logged("startup moved app=" + std::to_string(imported.number) + " republished");
      if (step == 1) {
        // Nothing moves the record by itself: Relocate (the copy runner's resume) finishes it.
        CHECK(!logged && host.Snapshot().installs[0].install_path == drop);
      } else {
        // The next start republishes it like a game the 0.6 move left marked.
        CHECK(logged && host.Snapshot().installs[0].install_path == kImportedRoot);
      }
      const auto result = RelocateNow(host, imported.number, rename);
      if (!result.message.empty()) std::fprintf(stderr, "Relocate: %s\n", result.message.c_str());
      CHECK(result.outcome == RuntimeRelocationResult::Outcome::kDone && !result.prepare_again);
      CHECK(renames == (step == 1 ? 1u : 0u));  // after its record, nothing renames again
      CheckRelocated(fixture, host, imported, "internal");
      host.Shutdown();
    }
    // After the republish: a start changes nothing.
    std::size_t before = 0;
    {
      std::lock_guard<std::mutex> lock(move.mutex);
      before = move.lines.size();
    }
    RuntimeHost host(config);
    CHECK(host.Start());
    WaitFor(host, Started);
    {
      std::lock_guard<std::mutex> lock(move.mutex);
      for (std::size_t index = before; index < move.lines.size(); ++index)
        CHECK(move.lines[index].rfind("startup moved app=", 0) != 0);
    }
    CHECK(host.Snapshot().installs[0].install_path == kImportedRoot);
    host.Shutdown();
  }
}

// The moved publication can't be verified (its descriptor changed): the old title goes, keeping its
// saves, and the game is prepared again at its new folder with them.
void RelocationFallsBackToANewTitle() {
  Fixture fixture;
  GamesMove move;
  const auto kit = SyntheticKit(fixture.root / "kit");
  unsigned uuids = 0;
  auto config = MoveConfig(fixture, kit, &uuids, move);
  config.removal_confirm_polls = 3;
  config.removal_poll_interval = std::chrono::milliseconds(1);
  config.unregister_title = [&fixture](const std::string&, const std::string&) {
    fixture.registered = false; fixture.submitted = false;
    return TitleRemoverResult{true, 0, "answered"};
  };
  const std::string drop = "/data/playden-import/Imported";
  const auto imported = PrepareImported(fixture, config, drop);
  fs::create_directories(fixture.root / "data/playden-games");
  const auto from = fixture.root / fs::path(drop).relative_path();
  const auto to = fixture.root / fs::path(kImportedRoot).relative_path();
  RuntimeHost host(config);
  CHECK(host.Start());
  WaitFor(host, Started);
  const auto descriptor = fixture.root / "data/homebrew" / imported.title_id / "game-launch.json";
  const auto bytes = Read(descriptor);
  CHECK(!bytes.empty());
  fs::permissions(descriptor, fs::perms::owner_read | fs::perms::owner_write);
  std::ofstream(descriptor, std::ios::binary | std::ios::trunc) << bytes << " ";
  const auto result = RelocateNow(host, imported.number, [&]() -> std::string {
    return ::rename(from.c_str(), to.c_str()) == 0 ? std::string() : std::string("rename failed");
  });
  if (!result.message.empty()) std::fprintf(stderr, "Relocate: %s\n", result.message.c_str());
  CHECK(result.outcome == RuntimeRelocationResult::Outcome::kDone && result.prepare_again && result.message.empty());
  const auto removed = host.Snapshot();
  CHECK(removed.installs.empty() && fs::is_regular_file(to / "Bin/Game.exe"));
  const auto kept = std::find_if(removed.kept_bottles.begin(), removed.kept_bottles.end(),
                                 [](const KeptBottleView& view) { return view.game == playden::GameId::Local(kImportedId); });
  CHECK(kept != removed.kept_bottles.end() && kept->runtime_number == imported.number);
  // Play prepares it again where it is now; the saves come back.
  host.Prepare(ImportedRequest(imported.number, kImportedRoot));
  const auto number = imported.number;
  const auto ready = WaitFor(host, [number](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(number) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (ready.refusals.count(number)) std::fprintf(stderr, "Prepare refused: %s\n", ready.refusals.at(number).c_str());
  CHECK(!ready.refusals.count(number) && ready.installs[0].install_path == kImportedRoot);
  CHECK(ready.installs[0].runtime_number == imported.number);
  CHECK(Read(fixture.root / kImportedSave) == "player-save");
  host.Shutdown();
}

// A republish refused for a reason that isn't the moved publication failing its check (here the
// saved settings, which a restart or Play gets past): the old title stays, its record marked moved,
// and the next start publishes it at the new folder, as after the 0.6 games move.
void RelocationKeepsTheTitleWhenTheRepublishWaits() {
  Fixture fixture;
  GamesMove move;
  const auto kit = SyntheticKit(fixture.root / "kit");
  unsigned uuids = 0;
  auto config = MoveConfig(fixture, kit, &uuids, move);
  const std::string drop = "/data/playden-import/Imported";
  const auto imported = PrepareImported(fixture, config, drop);
  fs::create_directories(fixture.root / "data/playden-games");
  const auto from = fixture.root / fs::path(drop).relative_path();
  const auto to = fixture.root / fs::path(kImportedRoot).relative_path();
  auto stale = std::make_shared<std::atomic<bool>>(true);
  const auto saved = config.settings_record;
  config.settings_record = [stale, saved](const playden::GameId& game) -> std::optional<GameSettingsRecord> {
    auto record = saved(game);
    if (record && stale->load()) record->revision = 0;
    return record;
  };
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    WaitFor(host, Started);
    const auto result = RelocateNow(host, imported.number, [&]() -> std::string {
      return ::rename(from.c_str(), to.c_str()) == 0 ? std::string() : std::string("rename failed");
    });
    CHECK(result.outcome == RuntimeRelocationResult::Outcome::kDone && !result.prepare_again && !result.message.empty());
    CHECK(move.Logged("relocate app=" + std::to_string(imported.number) + " republish waits"));
    CHECK(!move.Logged("relocate app=" + std::to_string(imported.number) + " republish failed"));
    const auto snapshot = host.Snapshot();
    CHECK(snapshot.installs.size() == 1 && snapshot.installs[0].title_id == imported.title_id);
    CHECK(snapshot.installs[0].install_path == kImportedRoot);
    CHECK(Read(fixture.root / "data/runtime-state/installs.json").find("moved_from") != std::string::npos);
    host.Shutdown();
  }
  // The next start republishes it like a game the 0.6 move left marked.
  stale->store(false);
  RuntimeHost host(config);
  CHECK(host.Start());
  WaitFor(host, Started);
  CHECK(move.Logged("startup moved app=" + std::to_string(imported.number) + " republished"));
  CheckRelocated(fixture, host, imported, "internal");
  host.Shutdown();
}

// Quitting while a relocation waits for the worker: the caller stops waiting at once ("Playden is
// closing"), the relocation never runs, and later ones are refused the same way.
void RelocationStopsWaitingWhenPlaydenCloses() {
  Fixture fixture;
  GamesMove move;
  const auto kit = SyntheticKit(fixture.root / "kit");
  unsigned uuids = 0;
  const auto config = MoveConfig(fixture, kit, &uuids, move);
  const std::string drive = "/mnt/usb0/playden/import/Imported";
  const auto imported = PrepareImported(fixture, config, drive);
  RuntimeHost host(config);
  CHECK(host.Start());
  WaitFor(host, Started);
  // A handoff waiting holds relocations back on the worker.
  host.Play(imported.number);
  const auto number = imported.number;
  const auto played = WaitFor(host, [number](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(number); }, 30);
  CHECK(played.handoff_ready);
  std::atomic<bool> moved{false};
  RuntimeRelocationResult result;
  std::atomic<bool> answered{false};
  std::thread waiting([&] {
    result = RelocateNow(host, imported.number, [&]() -> std::string { moved = true; return {}; });
    answered = true;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  CHECK(!answered.load());
  const auto closing = std::chrono::steady_clock::now();
  host.BeginClosing();
  waiting.join();
  CHECK(std::chrono::steady_clock::now() - closing < std::chrono::seconds(5));
  CHECK(result.outcome == RuntimeRelocationResult::Outcome::kBusy && result.message == kRelocationClosing);
  const auto again = RelocateNow(host, imported.number);
  CHECK(again.outcome == RuntimeRelocationResult::Outcome::kBusy && again.message == kRelocationClosing);
  // The handoff goes on; the abandoned relocation never runs.
  CHECK(host.Handoff());
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  CHECK(!moved.load() && host.Snapshot().installs[0].install_path == drive);
  CHECK(!move.Logged("relocate result app="));
  host.Shutdown();
}

namespace {
constexpr const char* kLeftoverOperation = "00000000-0000-4000-8000-000000000001";

RuntimeHostConfig LeftoverConfig(Fixture& fixture) {
  auto config = fixture.Config();
  // Bottles live under the fixture, where Playden looks for them.
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.uuid = [] { return std::optional<std::string>(kLeftoverOperation); };
  config.removal_confirm_polls = 1;
  config.removal_poll_interval = std::chrono::milliseconds(1);
  // Removing a manual source does not itself register the title.
  config.registry_transport = [&fixture](const std::string& route, const std::string&) -> std::optional<std::string> {
    if (route == "/api/v1/games/fakelib") return R"({"status":22,"error":"fakelib settings are only available for PS5 games"})";
    if (route != "/api/v1/games") { ++fixture.registry_mutations; return R"({"status":0})"; }
    if (!fixture.registered) return R"({"status":0,"games":[]})";
    return R"({"status":0,"games":[{"title_id":"FAKE78001","installed":true,"managed":true,)"
           R"("source_available":true,"source_type":"folder","path":"/data/homebrew/FAKE78001"}]})";
  };
  return config;
}

fs::path MakeLeftover(Fixture& fixture) {
  const auto title = fixture.root / "data/homebrew/FAKE78001";
  Write(title / "sce_sys/param.json", R"({"localizedParameters":{"en-US":{"titleName":"Left Behind"}}})", 0644);
  Write(title / "eboot.bin", "title-files", 0755);
  // The title shell's descriptor names the game's bottle (see pw_title_launch.c).
  Write(title / "game-launch.json",
        R"({"schema_version":1,"app_id":220,"title_id":"FAKE78001","install_id":"steam-220",)"
        R"("data_root":"/data/playden/games/steam-220"})", 0644);
  CHECK(chmod(title.c_str(), 0755) == 0);
  return title;
}
}  // namespace

void DeletesLeftoverTitleAndResumesFailures() {
  // Listed, already absent, unavailable build, unavailable remover, refused and silent remover.
  for (int scenario = 0; scenario < 6; ++scenario) {
    Fixture fixture;
    auto config = LeftoverConfig(fixture);
    const auto title = MakeLeftover(fixture);
    fixture.registered = scenario != 1;
    unsigned calls = 0;
    if (scenario != 1 && scenario != 2)
      config.unregister_title = [&fixture, &calls, scenario](const std::string& id, const std::string& nonce) {
        CHECK(id == "FAKE78001" && nonce == kLeftoverOperation);
        ++calls;
        if (scenario == 3) return TitleRemoverResult{false, std::nullopt, "unavailable"};
        if (scenario == 4) return TitleRemoverResult{true, -1, "refused"};
        if (scenario == 5) return TitleRemoverResult{true, std::nullopt, "silent"};
        fixture.registered = false;
        return TitleRemoverResult{true, 0, "removed"};
      };
    const auto bottle = fixture.root / "data/playden/games/steam-220/save.dat";
    const auto files = fixture.root / "data/playden-games/steam-220/game.exe";
    Write(bottle, "saved-game", 0600);
    Write(files, "downloaded-game", 0644);
    {
      RuntimeHost host(config);
      CHECK(host.Start());
      const auto started = WaitFor(host, Started);
      CHECK(started.leftover_titles.size() == 1);
      CHECK(started.leftover_titles[0].title_id == "FAKE78001" && started.leftover_titles[0].name == "Left Behind");
      CHECK(started.leftover_titles[0].bytes > 11 && started.installs.empty());
      CHECK(host.DeleteLeftoverTitle("FAKE78001"));
      const auto done = WaitFor(host, [](const RuntimeSnapshot& s) { return s.leftover_deletes_handled == 1; });
      CHECK(!done.deleting_leftover_title && done.queued_leftover_deletes.empty());
      if (scenario <= 1) {
        CHECK(done.leftover_titles.empty() && done.leftover_delete_failures.empty());
        CHECK(!fs::exists(title));
        CHECK(!fs::exists(config.state_root / "leftover-FAKE78001.json"));
        CHECK(calls == (scenario == 0 ? 1 : 0));
      } else {
        CHECK(done.leftover_delete_failures.count("FAKE78001") == 1);
        CHECK(done.leftover_titles.size() == 1);  // retry remains available after retire
        if (scenario == 2) {
          CHECK(fs::is_directory(title));
          CHECK(!fs::exists(config.state_root / "leftover-FAKE78001.json"));
        } else {
          CHECK(!fs::exists(title));
          const auto journal = config.state_root / "leftover-FAKE78001.json";
          struct stat info{};
          CHECK(lstat(journal.c_str(), &info) == 0 && (info.st_mode & 07777) == 0666);
          CHECK(Read(journal).find("\"step\":\"unregister\"") != std::string::npos);
          CHECK(fs::is_directory(config.state_root / "trash" / (std::string("FAKE78001-") + kLeftoverOperation)));
          if (scenario == 3) CHECK(done.leftover_delete_failures.at("FAKE78001").find("could not start") != std::string::npos);
          if (scenario == 4) CHECK(done.leftover_delete_failures.at("FAKE78001").find("console refused") != std::string::npos);
          if (scenario == 5) CHECK(done.leftover_delete_failures.at("FAKE78001").find("has not confirmed") != std::string::npos);
        }
      }
      if (scenario <= 1) {
        // The title that named the bottle is gone: its saves are kept, as Uninstall keeps them.
        const auto kept = fixture.root / "data/playden/games/steam-220.kept";
        CHECK(!fs::exists(bottle) && Read(kept / "save.dat") == "saved-game");
        CHECK(done.kept_bottles.size() == 1 && done.kept_bottles[0].install_id == "steam-220");
      } else {
        CHECK(Read(bottle) == "saved-game" && done.kept_bottles.empty());
      }
      CHECK(Read(files) == "downloaded-game");
      host.Shutdown();
    }
    if (scenario < 3) continue;
    config.unregister_title = [&fixture, &calls](const std::string&, const std::string&) {
      ++calls;
      fixture.registered = false;
      return TitleRemoverResult{true, 0, "removed"};
    };
    RuntimeHost restarted(config);
    CHECK(restarted.Start());
    const auto done = WaitFor(restarted, Started);
    CHECK(done.leftover_deletes_handled == 1 && done.leftover_titles.empty() && done.leftover_delete_failures.empty());
    CHECK(calls == 2 && !fixture.registered);
    CHECK(!fs::exists(config.state_root / "leftover-FAKE78001.json"));
    CHECK(fs::is_empty(config.state_root / "trash"));
    CHECK(!fs::exists(bottle) && Read(fixture.root / "data/playden/games/steam-220.kept/save.dat") == "saved-game");
    CHECK(done.kept_bottles.size() == 1 && Read(files) == "downloaded-game");
    restarted.Shutdown();
  }
}

void LeftoverRemovalRevalidatesBeforeEffects() {
  for (int scenario = 0; scenario < 4; ++scenario) {
    Fixture fixture;
    auto config = LeftoverConfig(fixture);
    const auto title = MakeLeftover(fixture);
    unsigned calls = 0;
    config.unregister_title = [&calls](const std::string&, const std::string&) { ++calls; return TitleRemoverResult{}; };
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).leftover_titles.size() == 1);
    const auto original = title.parent_path() / "original";
    if (scenario == 0) {
      // Preserve the old inode so the new directory cannot accidentally reuse it.
      fs::rename(title, original);
      Write(title / "replacement", "another-title", 0644);
    } else if (scenario == 1) {
      fs::rename(title, original);
      CHECK(symlink(original.c_str(), title.c_str()) == 0);
    } else {
      fixture.activity->store(static_cast<int>(scenario == 2 ? NativeActivity::kActive : NativeActivity::kUnknown));
    }
    CHECK(host.DeleteLeftoverTitle("FAKE78001"));
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) { return s.leftover_deletes_handled == 1; });
    CHECK(done.leftover_delete_failures.count("FAKE78001") == 1 && calls == 0 && fixture.registry_mutations == 0);
    CHECK(fs::exists(title));
    CHECK(!fs::exists(config.state_root / "leftover-FAKE78001.json"));
    host.Shutdown();
  }
}

void LeftoverRemovalRecoversRetireWriteGap(int scenario) {
  Fixture fixture;
  auto config = LeftoverConfig(fixture);
  const auto title = MakeLeftover(fixture);
  fixture.registered = true;
  {
    RuntimeHost first(config);
    CHECK(first.Start());
    CHECK(WaitFor(first, Started).leftover_titles.size() == 1);
    first.Shutdown();
  }
  struct stat info{};
  CHECK(lstat(title.c_str(), &info) == 0);
  const auto text = std::string("{\"schema\":1,\"title\":\"FAKE78001\",\"operation_id\":\"") + kLeftoverOperation +
      "\",\"step\":\"retire\",\"device\":" + std::to_string(info.st_dev) + ",\"inode\":" +
      std::to_string(info.st_ino) + ",\"name\":\"Left Behind\",\"bytes\":11}\n";
  auto storage = playden::Storage(config.state_root.string()).OpenTree();
  CHECK(storage.WriteDurable("leftover-FAKE78001.json", playden::Bytes(text.begin(), text.end())).ok());
  const auto trash = config.state_root / "trash";
  fs::create_directory(trash);
  CHECK(chmod(trash.c_str(), 0700) == 0);
  const auto retired = trash / (std::string("FAKE78001-") + kLeftoverOperation);
  fs::rename(title, retired);
  if (scenario == 1) {
    fs::rename(retired, config.state_root / "protected-original");
    Write(retired / "replacement", "another-title", 0644);
  } else if (scenario == 2) {
    // A journal that is a link (any mode of Playden's own is read, #868) is never followed.
    const auto journal = config.state_root / "leftover-FAKE78001.json";
    fs::rename(journal, config.state_root / "elsewhere.json");
    fs::create_symlink(config.state_root / "elsewhere.json", journal);
  } else if (scenario == 3) {
    // The console still resolves the old name, to the moved folder (#1473): the move is not tried again.
    config.lstat_title_source = [title, retired](const fs::path& path, struct stat* info) {
      if (path == title && lstat(path.c_str(), info) != 0) return lstat(retired.c_str(), info);
      return lstat(path.c_str(), info);
    };
  }
  unsigned calls = 0;
  config.unregister_title = [&fixture, &calls](const std::string&, const std::string&) {
    ++calls;
    fixture.registered = false;
    return TitleRemoverResult{true, 0, "removed"};
  };
  RuntimeHost restarted(config);
  CHECK(restarted.Start());
  const auto done = WaitFor(restarted, Started);
  if (scenario == 0 || scenario == 3) {
    CHECK(done.leftover_deletes_handled == 1 && done.leftover_titles.empty() && calls == 1);
    CHECK(!fs::exists(config.state_root / "leftover-FAKE78001.json") && fs::is_empty(trash));
  } else {
    CHECK(calls == 0 && fixture.registered && fixture.registry_mutations == 0);
    CHECK(fs::exists(config.state_root / "leftover-FAKE78001.json") && fs::is_directory(retired));
    if (scenario == 1) {
      CHECK(done.leftover_deletes_handled == 1);
      CHECK(done.leftover_delete_failures.at("FAKE78001").find("folder changed") != std::string::npos);
      CHECK(Read(retired / "replacement") == "another-title");
      CHECK(Read(config.state_root / "protected-original/eboot.bin") == "title-files");
    } else {
      CHECK(done.leftover_deletes_handled == 0);
      CHECK(Read(retired / "eboot.bin") == "title-files");
    }
  }
  restarted.Shutdown();
}

// A game a later build prepared, from a store this build can't read ("itch" stands for one): the runtime stays
// available, the game is not listed, and its title is neither a leftover nor dropped from the allow-list. Its
// pending request and its bottle stay for that build, and so do the community recipes it was published with.
void ForeignRecordKeepsItsTitleAtStartup() {
  Fixture fixture;
  auto config = LeftoverConfig(fixture);
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  const auto kit = AnyTitleKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  std::vector<std::string> lists;
  config.write_title_allow_list = [&lists](const std::string& contents, std::string*) {
    lists.push_back(contents);
    return true;
  };
  const std::string id = "itch-0f8fad5bd9cb469fa16570867728950e";
  fs::create_directories(config.state_root);
  CHECK(chmod(config.state_root.c_str(), 0700) == 0);
  Write(config.state_root / "installs.json",
        R"({"schema_version":1,"reservations":[{"install_id":")" + id + R"(","title_id":"FAKE78007"}],"installs":[)"
        R"({"schema_version":1,"install_id":")" + id + R"(","title_id":"FAKE78007","app_id":4026531845,"store":"itch",)"
        R"("game":"0f8fad5bd9cb469fa16570867728950e","build_id":"123","data_root":"/data/playden/games/)" + id +
        R"(","state":"ready","recipe_id":"community-itch-0f8fad5bd9cb469fa16570867728950e-fast",)"
        R"("recipe_version":")" + std::string(32, 'a') +
        R"(","journal":{"operation_id":"op-itch","operation":"settings-request","step":"capture"}}]})",
        0600);
  // The registry values its community recipe left in its bottle.
  const auto registry_revision = std::string(64, 'b');
  Write(config.state_root / ("recipe-registry-" + id + ".json"),
        R"({"recipe_id":"community-itch-0f8fad5bd9cb469fa16570867728950e-fast","revision":")" + registry_revision +
        R"(","values":[]})", 0600);
  const auto requests = config.state_root / "requests";
  Write(requests / "settings-request-op-itch.v1", "later-build", 0600);
  Write(requests / "settings-request-op-gone.v1", "nobody's", 0600);
  CHECK(chmod(requests.c_str(), 0700) == 0);
  // Its title folder, as a leftover would look, and its bottle.
  const auto title = fixture.root / "data/homebrew/FAKE78007";
  Write(title / "sce_sys/param.json", R"({"localizedParameters":{"en-US":{"titleName":"Later Game"}}})", 0644);
  Write(title / "eboot.bin", "title-files", 0755);
  Write(title / "game-launch.json",
        R"({"schema_version":1,"app_id":4026531845,"title_id":"FAKE78007","install_id":")" + id +
        R"(","data_root":"/data/playden/games/)" + id + "\"}", 0644);
  CHECK(chmod(title.c_str(), 0755) == 0);
  const auto bottle = fixture.root / "data/playden/games" / id;
  Write(bottle / "save.dat", "saved-game", 0600);
  const auto installs_before = Read(config.state_root / "installs.json");

  RuntimeHost host(config);
  CHECK(host.Start());
  const auto started = WaitFor(host, Started);
  CHECK(started.status == RuntimeHostStatus::kReady && started.kit_available);
  CHECK(started.reason.find("Runtime install records are unavailable") == std::string::npos);
  CHECK(started.installs.empty() && started.leftover_titles.empty());
  CHECK(!started.runtime_games.count(0xF0000005u));
  CHECK((started.community_references == std::vector<std::string>{std::string(32, 'a'), registry_revision}));
  CHECK(!lists.empty() && lists.back() == "FAKE78007\n");
  CHECK(fs::exists(title / "eboot.bin") && Read(bottle / "save.dat") == "saved-game");
  CHECK(fs::exists(requests / "settings-request-op-itch.v1") && !fs::exists(requests / "settings-request-op-gone.v1"));
  CHECK(!host.DeleteLeftoverTitle("FAKE78007"));
  host.Shutdown();
  CHECK(Read(config.state_root / "installs.json") == installs_before);

  // A removal journal for its title (an older scan's) is not resumed over it.
  Write(config.state_root / "leftover-FAKE78007.json",
        R"({"schema":1,"title":"FAKE78007","operation_id":")" + std::string(kLeftoverOperation) +
        R"(","step":"retire","device":1,"inode":1,"name":"Later Game","bytes":11})", 0600);
  RuntimeHost restarted(config);
  CHECK(restarted.Start());
  const auto resumed = WaitFor(restarted, [](const RuntimeSnapshot& s) { return Started(s) && s.leftover_deletes_handled == 1; });
  CHECK(resumed.status == RuntimeHostStatus::kReady && resumed.leftover_titles.empty());
  CHECK(resumed.leftover_delete_failures.count("FAKE78007") &&
        resumed.leftover_delete_failures.at("FAKE78007") ==
            "This PS5 title now belongs to an installed game; it was left as it is.");
  CHECK(fs::exists(title / "eboot.bin") && fixture.registry_mutations == 0);
  restarted.Shutdown();
  CHECK(Read(config.state_root / "installs.json") == installs_before);
}

void LeftoverScanRequiresLoadedRecordsAndRepeatsAfterUninstall() {
  for (bool readable : {false, true}) {
    Fixture fixture;
    auto config = LeftoverConfig(fixture);
    if (!readable) {
      Write(config.state_root / "installs.json", "broken", 0600);
      CHECK(chmod(config.state_root.c_str(), 0700) == 0);
      MakeLeftover(fixture);
    }
    RuntimeHost host(config);
    CHECK(host.Start());
    const auto started = WaitFor(host, Started);
    if (!readable) {
      CHECK(started.status == RuntimeHostStatus::kUnavailable && started.leftover_titles.empty());
      CHECK(started.reason.find("Runtime install records are unavailable") != std::string::npos);
    } else {
      CHECK(started.leftover_titles.empty());
      MakeLeftover(fixture);
      host.Remove(999, false);  // every completed uninstall refreshes the scan, including an absent title
      const auto refreshed = WaitFor(host, [](const RuntimeSnapshot& s) { return s.removals_handled == 1; });
      CHECK(refreshed.leftover_titles.size() == 1 && refreshed.leftover_titles[0].title_id == "FAKE78001");
    }
    host.Shutdown();
  }
}

void LeftoverDeletionSharesThePreparationAndUninstallQueue() {
  for (int scenario = 0; scenario < 3; ++scenario) {
    Fixture fixture;
    auto config = LeftoverConfig(fixture);
    MakeLeftover(fixture);
    std::promise<void> scanned, released;
    auto release = released.get_future().share();
    std::mutex order_mutex;
    std::vector<std::string> order;
    config.log = [&](const std::string& line) {
      if (line == "startup trash emptied") { scanned.set_value(); release.wait(); }
      std::lock_guard<std::mutex> lock(order_mutex);
      if (line.rfind("prepare result app=220", 0) == 0) order.push_back("prepare");
      if (line.rfind("remove result app=999", 0) == 0) order.push_back("uninstall");
      if (line == "leftover delete complete title=FAKE78001") order.push_back("leftover");
    };
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(scanned.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    CHECK(host.Snapshot().leftover_titles.size() == 1);
    const auto prepare = [&] { host.Prepare(Hl2()); };
    const auto remove = [&] { host.Remove(999, false); };
    const auto leftover = [&] { CHECK(host.DeleteLeftoverTitle("FAKE78001")); };
    std::vector<std::string> expected;
    if (scenario == 0) { prepare(); leftover(); remove(); expected = {"prepare", "leftover", "uninstall"}; }
    if (scenario == 1) { leftover(); remove(); prepare(); expected = {"leftover", "uninstall", "prepare"}; }
    if (scenario == 2) { remove(); prepare(); leftover(); expected = {"uninstall", "prepare", "leftover"}; }
    CHECK(host.Snapshot().queued_leftover_deletes == std::vector<std::string>{"FAKE78001"});
    released.set_value();
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
      return s.prepares_handled == 1 && s.removals_handled == 1 && s.leftover_deletes_handled == 1;
    });
    CHECK(done.leftover_delete_failures.empty() && done.leftover_titles.empty());
    host.Shutdown();
    CHECK(order == expected);
  }
}

void LeftoverDeletionRefusesANewInstallUsingTheId() {
  Fixture fixture;
  auto config = LeftoverConfig(fixture);
  const auto title = MakeLeftover(fixture);
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned calls = 0;
  config.unregister_title = [&calls](const std::string&, const std::string&) { ++calls; return TitleRemoverResult{}; };
  // Preparation needs the fixture's registration hook; its source-removal mutation must never run.
  config.registry_transport = fixture.Config().registry_transport;
  Write(fixture.root / "data/homebrew/FAKE77031/games/220/hl2.exe", "existing-game", 0644);
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).leftover_titles.size() == 1);
  fs::rename(title, title.parent_path() / "original");
  host.Prepare(Hl2());
  const auto prepared = WaitFor(host, [](const RuntimeSnapshot& s) { return s.prepares_handled == 1; });
  CHECK(prepared.refusals.empty() && prepared.installs.size() == 1 && prepared.installs[0].title_id == "FAKE78001");
  const auto mutations = fixture.registry_mutations;
  // The scan is deliberately stale: the worker must recheck its authoritative records.
  CHECK(host.DeleteLeftoverTitle("FAKE78001"));
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) { return s.leftover_deletes_handled == 1; });
  CHECK(done.leftover_delete_failures.at("FAKE78001").find("now belongs to an installed game") != std::string::npos);
  CHECK(done.installs.size() == 1 && fs::is_regular_file(title / "eboot.bin"));
  CHECK(fixture.registry_mutations == mutations && calls == 0);
  CHECK(!fs::exists(config.state_root / "leftover-FAKE78001.json"));
  host.Shutdown();
}

// A game whose files are gone keeps its record, and with it its PS5 title (#1167). Once Playden knows the files are
// gone, the title is listed with the leftovers, and deleting it uninstalls the game: the title is removed and
// unregistered, the record erased, and the bottle kept as Kept game data.
void LeftoverListsTitleOfGameWhoseFilesAreGone() {
  Fixture fixture;
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  const auto kit = SyntheticKit(fixture.root / "kit");
  config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  unsigned uuids = 0;
  config.uuid = [&uuids]() -> std::optional<std::string> {
    ++uuids; return std::string("00000000-0000-4000-8000-0000000000") + (uuids < 10 ? "0" : "") + std::to_string(uuids);
  };
  config.unix_time = [] { return std::int64_t{1760000000}; };
  config.removal_confirm_polls = 1;
  config.removal_poll_interval = std::chrono::milliseconds(1);
  unsigned removed = 0;
  config.unregister_title = [&fixture, &removed](const std::string& title, const std::string&) {
    CHECK(title == "FAKE78001");
    ++removed;
    fixture.registered = false; fixture.submitted = false;
    return TitleRemoverResult{true, 0, "answered"};
  };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  Write(game / "hl2.exe", "existing-game", 0644);
  const auto bottle = fixture.root / "data/playden/games/steam-220";
  const auto kept = fixture.root / "data/playden/games/steam-220.kept";
  const auto save = fs::path("library/prefixes/game/drive_c/users/steamuser/AppData/Roaming/Game/save.dat");
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(Hl2());
  const auto prepared = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(220) ||
        (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  CHECK(!prepared.refusals.count(220) && prepared.installs.size() == 1 && prepared.installs[0].title_id == "FAKE78001");
  Write(bottle / save, "player-save", 0600);
  const auto install_id = prepared.installs[0].install_id;
  // The record holds its title while its files are there, and while Playden doesn't know they are gone.
  CHECK(prepared.leftover_titles.empty());
  fs::remove_all(game);
  host.SetGoneInstalls({"steam-999"});  // another game's: this one's title stays held
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  CHECK(host.Snapshot().leftover_titles.empty());
  host.SetGoneInstalls({install_id});
  const auto listed = WaitFor(host, [](const RuntimeSnapshot& s) { return !s.leftover_titles.empty(); });
  CHECK(listed.leftover_titles.size() == 1 && listed.leftover_titles[0].title_id == "FAKE78001");
  CHECK(listed.leftover_titles[0].bytes > 0 && listed.installs.size() == 1);
  // Deleting it uninstalls the game, keeping its saves.
  CHECK(host.DeleteLeftoverTitle("FAKE78001"));
  const auto done = WaitFor(host, [](const RuntimeSnapshot& s) { return s.leftover_deletes_handled == 1; }, 30);
  if (!done.leftover_delete_failures.empty())
    std::fprintf(stderr, "Leftover delete failed: %s\n", done.leftover_delete_failures.begin()->second.c_str());
  CHECK(done.leftover_delete_failures.empty() && done.leftover_titles.empty() && done.installs.empty());
  CHECK(removed == 1 && !fs::exists(fixture.root / "data/homebrew/FAKE78001"));
  CHECK(Read(kept / save) == "player-save" && !fs::exists(bottle));
  CHECK(done.kept_bottles.size() == 1 && done.kept_bottles[0].runtime_number == 220);
  CHECK(!fs::exists(config.state_root / "leftover-FAKE78001.json"));
  host.Shutdown();
}

// What the list showed changed before the deletion runs, while Playden still counts the files as gone: the files
// are back (put back over FTP), or another folder took the title's place. The worker looks again and leaves both.
void LeftoverOfGoneGameRechecksBeforeRemoving() {
  for (int scenario = 0; scenario < 2; ++scenario) {
    Fixture fixture;
    auto config = fixture.Config();
    config.host_namespace_prefix = fixture.root;
    config.package_paths.console_data_root = "/data";
    config.package_paths.host_data_root = fixture.root / "data";
    config.package_operations.hash_file = HashArtifactFile;
    config.package_operations.hash_bytes = HashArtifactBytes;
    config.package_operations.free_space_unverifiable = true;
    config.package_operations.validate_bottle = [](const fs::path& bottle) {
      return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
    };
    const auto kit = SyntheticKit(fixture.root / "kit");
    config.admit_kit = [&kit](std::string*) { return std::optional<RuntimeKit>(kit); };
    unsigned calls = 0;
    config.unregister_title = [&calls](const std::string&, const std::string&) { ++calls; return TitleRemoverResult{}; };
    // The worker waits inside an uninstall batch while the test asks for the deletion and changes things.
    std::promise<void> paused, resumed;
    auto resume = resumed.get_future().share();
    config.log = [&](const std::string& line) {
      if (line.rfind("remove result app=999", 0) == 0) { paused.set_value(); resume.wait(); }
    };
    const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
    const auto title = fixture.root / "data/homebrew/FAKE78001";
    Write(game / "hl2.exe", "existing-game", 0644);
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(Hl2());
    const auto prepared = WaitFor(host, [](const RuntimeSnapshot& s) { return s.prepares_handled == 1; }, 60);
    CHECK(prepared.installs.size() == 1);
    fs::rename(game, fixture.root / "away");
    host.SetGoneInstalls({prepared.installs[0].install_id});
    CHECK(WaitFor(host, [](const RuntimeSnapshot& s) { return !s.leftover_titles.empty(); }).leftover_titles.size() == 1);
    host.Remove(999, false);
    CHECK(paused.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    CHECK(host.DeleteLeftoverTitle("FAKE78001"));
    if (scenario == 0) fs::rename(fixture.root / "away", game);
    else { fs::rename(title, fixture.root / "original-title"); fs::create_directories(title); }
    resumed.set_value();
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) { return s.leftover_deletes_handled == 1; }, 30);
    const auto failure = done.leftover_delete_failures.count("FAKE78001") ? done.leftover_delete_failures.at("FAKE78001") : "";
    CHECK(failure.find(scenario == 0 ? "now belongs to an installed game" : "changed since it was found") != std::string::npos);
    CHECK(done.installs.size() == 1 && calls == 0 && fs::exists(title));
    host.Shutdown();
  }
}

// Bottles with no install record are kept as saves (as Uninstall keeps them) once no unrecorded
// PS5 title names them. Any doubt (unreadable records or descriptor) keeps every bottle as it is.
void KeepsUnrecordedBottlesAsKeptSaves() {
  for (int scenario = 0; scenario < 6; ++scenario) {
    Fixture fixture;
    auto config = LeftoverConfig(fixture);
    config.unix_time = [] { return std::int64_t{1760000000}; };
    const auto games = fixture.root / "data/playden/games";
    Write(games / "steam-221/save.dat", "lost-record", 0600);
    Write(games / "steam-221/title-metadata/sce_sys/param.json",
          R"({"localizedParameters":{"en-US":{"titleName":"Old Save"}}})", 0600);
    Write(games / "steam-220/save.dat", "named-by-title", 0600);
    MakeLeftover(fixture);  // FAKE78001's game-launch.json names steam-220
    Write(games / "steam-225/save.dat", "newer", 0600);
    Write(games / "steam-225/.playden-saves-restored", "", 0600);
    Write(games / "steam-225.kept/save.dat", "older", 0600);
    Write(games / "steam-225.kept/playden-kept.json",
          R"({"schema":1,"install_id":"steam-225","app_id":225,"name":"Older","kept_at":1,"bytes":5})", 0600);
    Write(games / "steam-226.saves/1/users/save.dat", "backup", 0600);
    // A title names its bottle by data_root even when its install_id says otherwise; one with no
    // descriptor names none.
    Write(games / "steam-228/save.dat", "named-by-root", 0600);
    Write(fixture.root / "data/homebrew/FAKE78005/game-launch.json",
          R"({"schema_version":1,"app_id":229,"title_id":"FAKE78005","install_id":"steam-229",)"
          R"("data_root":"/data/playden/games/steam-228"})", 0644);
    Write(fixture.root / "data/homebrew/FAKE78006/eboot.bin", "title-files", 0755);
    Write(fixture.root / "elsewhere/save.dat", "linked", 0600);
    fs::create_symlink(fixture.root / "elsewhere", games / "steam-227");
    if (scenario == 1) {
      Write(fixture.root / "data/homebrew/FAKE78003/game-launch.json", "{broken", 0644);
    } else if (scenario == 2) {
      Write(config.state_root / "installs.json", "broken", 0600);
      CHECK(chmod(config.state_root.c_str(), 0700) == 0);
    } else if (scenario == 3) {
      // An unreadable leftover deletion journal: its retired title may still name a bottle.
      Write(config.state_root / "leftover-FAKE78004.json", "{broken", 0600);
      CHECK(chmod(config.state_root.c_str(), 0700) == 0);
    } else if (scenario == 4) {
      // A journal entry that is not even a file still reserves its title.
      fs::create_directories(config.state_root / "leftover-FAKE78004.json");
      CHECK(chmod(config.state_root.c_str(), 0700) == 0);
    } else if (scenario == 5) {
      // A title folder that cannot be inspected might name any bottle (listable, not searchable).
      CHECK(chmod((fixture.root / "data/homebrew").c_str(), 0644) == 0);
    }
    RuntimeHost host(config);
    CHECK(host.Start());
    const auto started = WaitFor(host, Started);
    CHECK(Read(games / "steam-220/save.dat") == "named-by-title");
    CHECK(Read(games / "steam-228/save.dat") == "named-by-root" && !fs::exists(games / "steam-228.kept"));
    CHECK(Read(games / "steam-226.saves/1/users/save.dat") == "backup");
    CHECK(fs::is_symlink(games / "steam-227") && Read(fixture.root / "elsewhere/save.dat") == "linked");
    if (scenario == 0) {
      CHECK(!fs::exists(games / "steam-221") && Read(games / "steam-221.kept/save.dat") == "lost-record");
      const auto marker = Read(games / "steam-221.kept/playden-kept.json");
      CHECK(marker.find("\"install_id\":\"steam-221\",\"app_id\":221") != std::string::npos);
      CHECK(marker.find("\"name\":\"Old Save\"") != std::string::npos);
      // This bottle already has the older kept copy's saves: it replaces that copy.
      CHECK(!fs::exists(games / "steam-225") && Read(games / "steam-225.kept/save.dat") == "newer");
      std::set<std::string> kept;
      for (const auto& view : started.kept_bottles) kept.insert(view.install_id + "=" + view.name);
      CHECK((kept == std::set<std::string>{"steam-221=Old Save", "steam-225="}));  // steam-225 has no title metadata
    } else {
      CHECK(Read(games / "steam-221/save.dat") == "lost-record" && !fs::exists(games / "steam-221.kept"));
      CHECK(Read(games / "steam-225/save.dat") == "newer" && Read(games / "steam-225.kept/save.dat") == "older");
    }
    host.Shutdown();
    if (scenario == 5) CHECK(chmod((fixture.root / "data/homebrew").c_str(), 0755) == 0);
  }
}

// --- Community recipes (docs/community-recipes.md): wanted vs applied, switches, registry tracking ---

// A fake recipes cache: objects by their full revision, found by revision or 32-hex prefix.
struct RecipeCache {
  std::map<std::string, std::string> objects;
  std::string Add(const std::string& text) {
    const auto revision = *HashArtifactBytes(text);
    objects[revision] = text;
    return revision;
  }
  void Wire(RuntimeHostConfig& config) {
    config.community_recipe_bytes = [this](std::string_view key) -> std::optional<std::string> {
      for (const auto& [revision, text] : objects)
        if (revision == key || (key.size() == 32 && revision.compare(0, 32, key) == 0)) return text;
      return std::nullopt;
    };
  }
};

// Half-Life 2's shipped recipe as a community recipe with its own registry values.
std::string CommunityHl2(const std::string& slug, std::vector<RegistryValue> registry, const std::string& min_kit = {}) {
  GameRecipe recipe;
  std::string reason;
  CHECK(ParseGameRecipe(Read(fs::path(g_runtime_dir) / "recipes/steam-220-hl2-v1.json"), &recipe, &reason));
  recipe.id = "community-steam-220-" + slug;
  recipe.locked.clear();
  recipe.requirements.clear();
  recipe.registry = std::move(registry);
  CommunityRecipe community;
  community.recipe = recipe;
  community.game = playden::GameRef::Steam(220);
  community.game_name = "Half-Life 2";
  community.executable = "hl2.exe";
  community.title = "Fast " + slug;
  community.status = "works";
  community.tested_kit = "0.12";
  community.min_kit = min_kit;
  community.author = "Ana";
  return SerializeCommunityRecipe(community);
}

RuntimeHostConfig CommunityConfig(Fixture& fixture, const RuntimeKit& kit, unsigned* uuids, std::int64_t* now) {
  auto config = fixture.Config();
  config.host_namespace_prefix = fixture.root;
  config.session_data_root = fixture.root / "data";
  config.package_paths.console_data_root = "/data";
  config.package_paths.host_data_root = fixture.root / "data";
  config.package_operations.hash_file = HashArtifactFile;
  config.package_operations.hash_bytes = HashArtifactBytes;
  config.package_operations.free_space_unverifiable = true;
  config.package_operations.validate_bottle = [](const fs::path& bottle) {
    return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
  };
  config.admit_kit = [kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  config.uuid = [uuids]() -> std::optional<std::string> {
    ++*uuids; return std::string("00000000-0000-4000-8000-0000000000") + (*uuids < 10 ? "0" : "") + std::to_string(*uuids);
  };
  config.unix_time = [now] { return *now; };
  return config;
}

// A community recipe chosen at Install prepares the game (community > shipped); the choice is pinned to
// its revision across a cache refresh and a restart; choosing another revision, or Playden's own recipe
// again, is a publication that changes the record only when it commits, with the earlier recipe's
// registry values removed and the game's own kept; an interrupted switch finishes later.
void CommunityRecipeSwitches() {
  Fixture fixture;
  auto kit = SyntheticKit(fixture.root / "kit", "native", "kit-1", 'a', "runtime", "f729534-kit-0.12");
  kit.view.template_audio_ps5 = true;
  unsigned uuids = 0;
  std::int64_t now = 1760000000;
  auto config = CommunityConfig(fixture, kit, &uuids, &now);
  RecipeCache cache;
  cache.Wire(config);
  const std::string id = "community-steam-220-fast";
  const auto text_a = CommunityHl2("fast", {{"Software\\Wine\\AppDefaults\\hl2.exe\\Direct3D", "VideoMemorySize", "\"4096\""},
                                            {"Software\\Valve\\Test", "A", "\"1\""}});
  const auto text_b = CommunityHl2("fast", {{"Software\\Wine\\AppDefaults\\hl2.exe\\Direct3D", "VideoMemorySize", "\"2048\""},
                                            {"Software\\Valve\\Test", "B", "\"2\""}});
  const auto rev_a = cache.Add(text_a);
  const auto tag_a = rev_a.substr(0, 32);
  const auto rev_b = *HashArtifactBytes(text_b);  // not in the cache yet
  const auto tag_b = rev_b.substr(0, 32);
  // Two more revisions of the same recipe, for the choices that fall back first and apply later.
  const auto text_c = CommunityHl2("fast", {{"Software\\Wine\\AppDefaults\\hl2.exe\\Direct3D", "VideoMemorySize", "\"1024\""},
                                            {"Software\\Valve\\Test", "C", "\"3\""}});
  const auto text_d = CommunityHl2("fast", {{"Software\\Wine\\AppDefaults\\hl2.exe\\Direct3D", "VideoMemorySize", "\"512\""},
                                            {"Software\\Valve\\Test", "D", "\"4\""}});
  const auto rev_c = *HashArtifactBytes(text_c), rev_d = *HashArtifactBytes(text_d);
  const auto tag_c = rev_c.substr(0, 32), tag_d = rev_d.substr(0, 32);
  GameSettingsRecord saved;
  config.settings_record = [&saved](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
  std::vector<std::pair<std::string, std::vector<std::string>>> launches;
  config.launch_title = [&launches](const std::string& title, const std::vector<std::string>& arguments) {
    launches.emplace_back(title, arguments);
    return TitleResult{true, 0, "launch"};
  };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  const auto staged = fixture.root / "data/homebrew/FAKE78001";
  const auto data = fixture.root / "data/playden/games/steam-220";
  const auto bottle = data / "library/prefixes/game";
  const auto user_reg = bottle / "user.reg";
  const auto state_file = fixture.root / "data/runtime-state/recipe-registry-steam-220.json";
  bool loosen_next = false, break_after_commit = false;
  std::vector<std::string> lines;
  std::mutex lines_mutex;
  config.log = [&](const std::string& line) {
    { std::lock_guard<std::mutex> lock(lines_mutex); lines.push_back(line); }
    if (loosen_next && line.rfind("settings update request", 0) == 0 && line.find(" state=0 ") != std::string::npos) {
      loosen_next = false;
      CHECK(chmod(staged.c_str(), 0775) == 0);  // a mode Playden never gives a title: the capture refuses it
    }
    if (break_after_commit && line.rfind("settings update resume app=220", 0) == 0 && line.find(" state=0 ") != std::string::npos) {
      break_after_commit = false;
      CHECK(chmod(bottle.c_str(), 0500) == 0);
    }
  };
  const auto logged = [&](const std::string& prefix) {
    std::lock_guard<std::mutex> lock(lines_mutex);
    return std::any_of(lines.begin(), lines.end(), [&](const std::string& line) { return line.rfind(prefix, 0) == 0; });
  };
  Write(game / "hl2.exe", "existing-game", 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  const auto has = [](const std::string& text, const std::string& needle) { return text.find(needle) != std::string::npos; };
  const auto references = [](const RuntimeSnapshot& s, const std::string& value) {
    return std::find(s.community_references.begin(), s.community_references.end(), value) != s.community_references.end();
  };
  // Plays the game through Handoff and ends the session the way the title shell reports it.
  const auto play = [&](RuntimeHost& h) {
    launches.clear();
    h.Play(220);
    WaitFor(h, [](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(220); }, 30);
    if (h.Snapshot().play_refusals.count(220)) std::fprintf(stderr, "Play refused: %s\n", h.Snapshot().play_refusals.at(220).c_str());
    CHECK(h.Handoff() && launches.size() == 1 && launches[0].first == "FAKE78001");
    const auto session = launches[0].second[0].substr(std::strlen("session="));
    const auto sessions = data / "logs/sessions";
    fs::create_directories(sessions);
    CHECK(chmod((data / "logs").c_str(), 0700) == 0 && chmod(sessions.c_str(), 0700) == 0);
    const auto revision = h.Snapshot().installs[0].settings_revision;
    const auto record = [&](const std::string& phase) {
      return R"({"schema_version":1,"session_id":")" + session + R"(","install_id":"steam-220","title_id":"FAKE78001",)" +
             R"("origin":"playden","settings_revision":)" + std::to_string(revision) +
             R"(,"runtime_bundle_id":"wine-wow64","phase":")" + phase + "\"}\n";
    };
    Write(sessions / (session + ".json"), record("running"), 0600);
    WaitFor(h, [](const RuntimeSnapshot& s) { return s.launch && s.launch->state == LaunchState::kRunning; }, 30);
    Write(sessions / (session + ".json"), record("exited"), 0600);
    WaitFor(h, [](const RuntimeSnapshot& s) {
      return s.launch && s.launch->state != LaunchState::kRunning && s.launch->state != LaunchState::kLaunching;
    }, 30);
  };

  // Chosen at Install: the community recipe wins over the shipped one.
  ChooseCommunityRecipe(&saved, id, rev_a);
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(Hl2());
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(220) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (done.refusals.count(220)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(220).c_str());
    CHECK(!done.refusals.count(220) && done.installs.size() == 1 && done.installs[0].state == PreparationState::kReady);
    if (done.recipe_fallbacks.count(220)) std::fprintf(stderr, "Recipe fallback: %s\n", done.recipe_fallbacks.at(220).c_str());
    if (done.installs[0].recipe_id != id) {
      std::lock_guard<std::mutex> lock(lines_mutex);
      for (const auto& line : lines)
        if (line.rfind("community recipe", 0) == 0 || line.rfind("recipe selection", 0) == 0) std::fprintf(stderr, "%s\n", line.c_str());
    }
    CHECK(done.installs[0].recipe_id == id && done.installs[0].recipe_version == tag_a);
    CHECK(!done.recipe_fallbacks.count(220) && !done.recipe_switch_failures.count(220));
    CHECK(has(Read(staged / "game-launch.json"), "\"recipe_version\":\"" + tag_a + "\"") ||
          has(Read(staged / "game-launch.json"), tag_a));
    CHECK(has(Read(user_reg), "\"VideoMemorySize\"=\"4096\"") && has(Read(user_reg), "\"A\"=\"1\""));
    CHECK(has(Read(state_file), rev_a) && references(done, tag_a) && references(done, rev_a));
    CHECK(has(Read(staged / ".playden-title-owner"), "\nrecipe_id=" + id + "\nrecipe_version=" + tag_a + "\n"));
    // The game writes a value of its own: the recipe steps never touch it.
    std::string reason;
    CHECK(ApplyBottleRegistryValues({{"Software\\Valve\\Own", "Mine", "\"yes\""}}, bottle.string(), now, "user.reg", &reason));
    host.Shutdown();
  }
  // A restart finds the applied recipe by its revision prefix, and the game plays.
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    const auto started = WaitFor(host, Started);
    CHECK(started.installs.size() == 1 && started.installs[0].state == PreparationState::kReady && started.installs[0].title_current);
    fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
    play(host);
    host.Shutdown();
  }
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  const auto maintain = [&host](RuntimeMaintenance action) {
    const auto before = host.Snapshot().maintenance_handled;
    host.Maintain(220, action);
    return WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60);
  };
  // The player chooses the updated recipe before the cache has it: the settings publish at the new
  // revision with the applied recipe, and the sheet learns why. Nothing is switched.
  ChooseCommunityRecipe(&saved, id, rev_b);
  auto result = maintain(RuntimeMaintenance::kApplySettings);
  if (!result.maintenance.at(220).ok) std::fprintf(stderr, "fallback apply: %s\n", result.maintenance.at(220).message.c_str());
  CHECK(result.maintenance.at(220).ok && result.installs[0].recipe_version == tag_a && result.installs[0].settings_revision == saved.revision);
  CHECK(result.recipe_fallbacks.count(220) && result.recipe_fallbacks.at(220) == kCommunityRecipeRemoved);
  CHECK(!result.recipe_switch_failures.count(220) && has(Read(user_reg), "\"VideoMemorySize\"=\"4096\""));
  // The cache gets it: the next Apply settings switches, at the same settings revision, although B only
  // changes registry values (the profile reads the same). A's value B doesn't set goes, B's come, the
  // game's own stays.
  cache.Add(text_b);
  result = maintain(RuntimeMaintenance::kApplySettings);
  if (!result.maintenance.at(220).ok) std::fprintf(stderr, "switch to B: %s\n", result.maintenance.at(220).message.c_str());
  CHECK(!result.recipe_fallbacks.count(220));
  CHECK(result.maintenance.at(220).ok && result.installs[0].recipe_id == id && result.installs[0].recipe_version == tag_b);
  CHECK(result.installs[0].title_current && !result.installs[0].recovery_pending && !result.recipe_switch_failures.count(220));
  {
    const auto reg = Read(user_reg);
    CHECK(has(reg, "\"VideoMemorySize\"=\"2048\"") && has(reg, "\"B\"=\"2\"") && !has(reg, "\"A\"=\"1\"") && has(reg, "\"Mine\"=\"yes\""));
  }
  CHECK(has(Read(state_file), rev_b) && !has(Read(state_file), rev_a));
  CHECK(has(Read(staged / ".playden-title-owner"), "\nrecipe_version=" + tag_b + "\n") &&
        has(Read(bottle / ".playden-template-owner"), "\nrecipe_version=" + tag_b + "\n"));
  CHECK(has(Read(staged / "game-launch.json"), tag_b) && references(result, tag_b) && !references(result, tag_a));
  CHECK(logged("recipe switch app=220 from=" + id + ":" + tag_a + " to=" + id + ":" + tag_b));
  // A choice that fell back is switched to by Play once its object is cached.
  ChooseCommunityRecipe(&saved, id, rev_c);
  result = maintain(RuntimeMaintenance::kApplySettings);
  CHECK(result.maintenance.at(220).ok && result.installs[0].recipe_version == tag_b && result.recipe_fallbacks.count(220));
  cache.Add(text_c);
  play(host);
  result = host.Snapshot();
  CHECK(result.installs[0].recipe_version == tag_c && !result.recipe_fallbacks.count(220) && !result.recipe_switch_failures.count(220));
  CHECK(has(Read(user_reg), "\"VideoMemorySize\"=\"1024\"") && has(Read(user_reg), "\"C\"=\"3\"") && !has(Read(user_reg), "\"B\"=\"2\""));
  CHECK(has(Read(staged / ".playden-title-owner"), "\nrecipe_version=" + tag_c + "\n") && result.installs[0].title_current);
  // ... and by Update.
  ChooseCommunityRecipe(&saved, id, rev_d);
  result = maintain(RuntimeMaintenance::kApplySettings);
  CHECK(result.maintenance.at(220).ok && result.installs[0].recipe_version == tag_c && result.recipe_fallbacks.count(220));
  cache.Add(text_d);
  const auto prepares = host.Snapshot().prepares_handled;
  host.Prepare(Hl2());
  result = WaitFor(host, [prepares](const RuntimeSnapshot& s) {
    return s.prepares_handled > prepares;
  }, 60);
  if (result.refusals.count(220)) std::fprintf(stderr, "Update after fallback: %s\n", result.refusals.at(220).c_str());
  CHECK(!result.refusals.count(220) && result.installs[0].recipe_version == tag_d && !result.recipe_fallbacks.count(220));
  CHECK(has(Read(user_reg), "\"VideoMemorySize\"=\"512\"") && has(Read(user_reg), "\"D\"=\"4\"") && !has(Read(user_reg), "\"C\"=\"3\""));
  CHECK(has(Read(staged / ".playden-title-owner"), "\nrecipe_version=" + tag_d + "\n") && result.installs[0].title_current);
  // Back to Playden's own recipe: every value the community recipes wrote goes, the game's own stays.
  ChoosePreset(&saved, "");
  result = maintain(RuntimeMaintenance::kApplySettings);
  if (!result.maintenance.at(220).ok) std::fprintf(stderr, "switch to default: %s\n", result.maintenance.at(220).message.c_str());
  CHECK(result.maintenance.at(220).ok && result.installs[0].recipe_id == "steam-220-hl2-v1" && result.installs[0].recipe_version == "1");
  {
    const auto reg = Read(user_reg);
    CHECK(!has(reg, "\"VideoMemorySize\"=") && !has(reg, "\"B\"=\"2\"") && !has(reg, "\"D\"=\"4\"") && has(reg, "\"Mine\"=\"yes\""));
  }
  CHECK(!fs::exists(state_file) && result.community_references.empty() && result.installs[0].title_current);
  CHECK(has(Read(staged / ".playden-title-owner"), "\nrecipe_id=steam-220-hl2-v1\nrecipe_version=1\n"));
  // A switch interrupted before its publication commits: the record keeps the applied recipe, the sheet
  // says the switch didn't finish, and Resume (Prepare) finishes it from the saved request.
  ChooseCommunityRecipe(&saved, id, rev_a);
  loosen_next = true;
  result = maintain(RuntimeMaintenance::kApplySettings);
  CHECK(!result.maintenance.at(220).ok && result.installs[0].recovery_pending);
  CHECK(result.installs[0].recipe_id == "steam-220-hl2-v1" && result.installs[0].recipe_version == "1");
  CHECK(result.recipe_switch_failures.count(220) && has(result.recipe_switch_failures.at(220), "The switch didn't finish"));
  CHECK(!has(Read(user_reg), "\"VideoMemorySize\"=") && references(result, tag_a));  // the unfinished transaction keeps A alive
  CHECK(chmod(staged.c_str(), 0755) == 0);
  host.Prepare(Hl2());
  result = WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && (!s.installs[0].recovery_pending || s.refusals.count(220));
  }, 60);
  if (result.refusals.count(220)) std::fprintf(stderr, "Resume refused: %s\n", result.refusals.at(220).c_str());
  CHECK(!result.refusals.count(220) && !result.installs[0].recovery_pending && result.installs[0].recipe_version == tag_a);
  CHECK(!result.recipe_switch_failures.count(220) && result.installs[0].title_current);
  CHECK(has(Read(user_reg), "\"VideoMemorySize\"=\"4096\"") && has(Read(user_reg), "\"A\"=\"1\"") && has(Read(state_file), rev_a));
  CHECK(has(Read(staged / ".playden-title-owner"), "\nrecipe_version=" + tag_a + "\n"));
  // A switch interrupted after its publication committed (the bottle can't be written): the record already
  // names the new recipe, the sheet says the switch didn't finish, and the next Play finishes it.
  ChooseCommunityRecipe(&saved, id, rev_b);
  break_after_commit = true;
  result = maintain(RuntimeMaintenance::kApplySettings);
  CHECK(chmod(bottle.c_str(), 0700) == 0);
  CHECK(!result.maintenance.at(220).ok && result.installs[0].recipe_version == tag_b && !result.installs[0].recovery_pending);
  CHECK(result.recipe_switch_failures.count(220) && has(result.recipe_switch_failures.at(220), "The switch didn't finish"));
  CHECK(has(Read(user_reg), "\"VideoMemorySize\"=\"4096\""));  // B's values are not in yet
  play(host);
  result = host.Snapshot();
  if (result.recipe_switch_failures.count(220)) std::fprintf(stderr, "after Play: %s\n", result.recipe_switch_failures.at(220).c_str());
  CHECK(!result.recipe_switch_failures.count(220));
  CHECK(result.installs[0].title_current);
  {
    const auto reg = Read(user_reg);
    CHECK(has(reg, "\"VideoMemorySize\"=\"2048\"") && has(reg, "\"B\"=\"2\"") && !has(reg, "\"A\"=\"1\"") && has(reg, "\"Mine\"=\"yes\""));
  }
  CHECK(has(Read(staged / ".playden-title-owner"), "\nrecipe_version=" + tag_b + "\n") && has(Read(state_file), rev_b));
  host.Shutdown();
  // A switch cut off between its commit and its markers (here: the markers put back by hand) is finished
  // at startup, before anything reads them: the title reads as current from the first installs view.
  for (const auto& marker : {staged / ".playden-title-owner", bottle / ".playden-template-owner"}) {
    auto text = Read(marker);
    const auto at = text.find("recipe_version=" + tag_b);
    CHECK(at != std::string::npos);
    text.replace(at + std::strlen("recipe_version="), 32, tag_a);
    Write(marker, text, 0600);
  }
  {
    RuntimeHost restarted(config);
    CHECK(restarted.Start());
    const auto started = WaitFor(restarted, Started);
    CHECK(started.installs.size() == 1 && started.installs[0].title_current && started.installs[0].recipe_version == tag_b);
    CHECK(has(Read(staged / ".playden-title-owner"), "\nrecipe_version=" + tag_b + "\n") &&
          has(Read(bottle / ".playden-template-owner"), "\nrecipe_version=" + tag_b + "\n"));
    restarted.Shutdown();
  }
  // The recipe's object gone from the cache (removed upstream, then collected): the game still plays with
  // its applied recipe; a settings change needs the object, and says so.
  cache.objects.clear();
  {
    RuntimeHost restarted(config);
    CHECK(restarted.Start());
    CHECK(WaitFor(restarted, Started).installs[0].state == PreparationState::kReady);
    play(restarted);
    saved.overrides["resolution"] = "1280x720";
    ++saved.revision;
    const auto before = restarted.Snapshot().maintenance_handled;
    restarted.Maintain(220, RuntimeMaintenance::kApplySettings);
    const auto refused = WaitFor(restarted, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60);
    CHECK(!refused.maintenance.at(220).ok && has(refused.maintenance.at(220).message, "no longer knows how to start this game"));
    CHECK(refused.installs[0].recipe_version == tag_b);
    restarted.Shutdown();
  }
}

// A community recipe with a min_kit the kit met when the game was prepared stays applied after a kit
// swap: the title still runs the runtime that met it (its marker says which), so Apply settings and
// Play are not refused for the recipe; only the title's own update is pending.
void AppliedCommunityRecipeSurvivesKitSwap() {
  Fixture fixture;
  auto kit = SyntheticKit(fixture.root / "kit", "native", "kit-1", 'a', "runtime", "f729534-kit-0.12");
  kit.view.template_audio_ps5 = true;
  unsigned uuids = 0;
  std::int64_t now = 1760000000;
  auto config = CommunityConfig(fixture, kit, &uuids, &now);
  RecipeCache cache;
  cache.Wire(config);
  const auto revision = cache.Add(CommunityHl2("fast", {{"Software\\Valve\\Test", "A", "\"1\""}}, "0.12"));
  GameSettingsRecord saved;
  ChooseCommunityRecipe(&saved, "community-steam-220-fast", revision);
  config.settings_record = [&saved](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
  Write(game / "hl2.exe", "existing-game", 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(Hl2());
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(220) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (done.refusals.count(220)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(220).c_str());
    CHECK(!done.refusals.count(220) && done.installs[0].recipe_id == "community-steam-220-fast" && !done.recipe_fallbacks.count(220));
    host.Shutdown();
  }
  // Another build of the same kit version: the title is not current, but runs a 0.12 runtime.
  auto swapped = SyntheticKit(fixture.root / "kit-2", "native-2", "kit-1", 'c', "runtime", "a1b2c3d-kit-0.12");
  swapped.view.template_audio_ps5 = true;
  config.admit_kit = [swapped](std::string*) { return std::optional<RuntimeKit>(swapped); };
  RuntimeHost host(config);
  CHECK(host.Start());
  const auto started = WaitFor(host, Started);
  CHECK(started.kit_available && started.installs.size() == 1 && !started.installs[0].title_current);
  // The view names the kit the title was made with, so Game settings keeps what that kit already had.
  CHECK(!started.installs[0].runtime_current && started.installs[0].title_kit_version &&
        (*started.installs[0].title_kit_version == playden::runtime::KitVersion{0, 12}));
  fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
  const auto before = host.Snapshot().maintenance_handled;
  host.Maintain(220, RuntimeMaintenance::kApplySettings);
  const auto result = WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60);
  if (!result.maintenance.at(220).ok) std::fprintf(stderr, "after kit swap: %s\n", result.maintenance.at(220).message.c_str());
  CHECK(result.maintenance.at(220).ok && result.maintenance.at(220).message == "Settings are up to date.");
  CHECK(result.installs[0].recipe_id == "community-steam-220-fast" && !result.recipe_fallbacks.count(220));
  host.Shutdown();
}

// Without a shipped recipe: the chosen community recipe wins over the generated one, which is kept beside
// it so Playden's own recipe is there to switch back to (offline). A recipe the kit can't run (min_kit newer
// than the kit), or whose object is missing, falls back to the generated one with the reason for the sheet.
void CommunityRecipeOverGeneratedAndKitFallback() {
  Fixture fixture;
  auto kit = SyntheticKit(fixture.root / "kit", "native", "kit-1", 'a', "runtime", "f729534-kit-0.12");
  unsigned uuids = 0;
  std::int64_t now = 1760000000;
  auto config = CommunityConfig(fixture, kit, &uuids, &now);
  config.steamworks_dir = (fs::path(g_runtime_dir) / "steamworks").string();
  // Removal between preparations: the one-shot remover answers, and the console drops the title.
  config.removal_confirm_polls = 3;
  config.removal_poll_interval = std::chrono::milliseconds(1);
  config.unregister_title = [&fixture](const std::string&, const std::string&) {
    fixture.registered = false;
    fixture.submitted = false;
    return TitleRemoverResult{true, 0, "answered"};
  };
  RecipeCache cache;
  cache.Wire(config);
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/4242";
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(game / "Bin/Game.exe", pe, 0644);
  Write(game / "Bin/Fast.exe", pe, 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  const auto community = [&](const std::string& min_kit) {
    GameRecipe recipe;
    recipe.id = "community-steam-4242-fast";
    recipe.version = 1;
    recipe.name = "Example Game";
    recipe.launch_entries = {{"game", "Fast", "Bin/Fast.exe", ""}};
    recipe.architecture = "pe64";
    recipe.graphics = "dxvk";
    recipe.defaults["steam_features"] = "emulate";
    recipe.registry = {{"Software\\Wine\\AppDefaults\\Fast.exe\\Direct3D", "VideoMemorySize", "\"4096\""}};
    CommunityRecipe out;
    out.recipe = recipe;
    out.game = playden::GameRef::Steam(4242);
    out.game_name = "Example Game";
    out.executable = "Bin/Fast.exe";
    out.title = "Fast";
    out.status = "works";
    out.tested_kit = "0.12";
    out.min_kit = min_kit;
    out.author = "Ana";
    return SerializeCommunityRecipe(out);
  };
  const auto rev_new = cache.Add(community("0.13"));
  const auto rev_fit = cache.Add(community(""));
  const std::string rev_gone(64, 'd');
  GameSettingsRecord saved;
  config.settings_record = [&saved](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
  RuntimePrepareRequest request{4242, "/data/homebrew/FAKE77031/games/4242", "internal", "Example Game"};
  request.launches = {{"", "", "Bin\\Game.exe", "", ""}};
  const auto profile = fixture.root / "data/playden/games/steam-4242/library/profiles/playden-steam-4242.profile";
  const auto generated_file = fixture.root / "data/runtime-state/recipe-steam-4242-auto.json";
  const auto has = [](const std::string& text, const std::string& needle) { return text.find(needle) != std::string::npos; };
  RuntimeHost host(config);
  host.SetSteamAccount("player", 76561198000000001ull);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  const auto prepare = [&] {
    host.Prepare(request);
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(4242) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (done.refusals.count(4242)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(4242).c_str());
    CHECK(!done.refusals.count(4242) && done.installs.size() == 1);
    return done;
  };
  const auto remove = [&] {
    fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
    const auto before = host.Snapshot().removals_handled;
    host.Remove(4242, true);
    const auto removed = WaitFor(host, [before](const RuntimeSnapshot& s) { return s.removals_handled > before; }, 60);
    if (removed.removal_failures.count(4242)) std::fprintf(stderr, "Remove: %s\n", removed.removal_failures.at(4242).c_str());
    CHECK(removed.installs.empty());
  };
  // The recipe needs a newer kit: the generated recipe prepares the game, and the sheet learns why.
  ChooseCommunityRecipe(&saved, "community-steam-4242-fast", rev_new);
  auto done = prepare();
  CHECK(done.installs[0].recipe_id == "steam-4242-auto" && done.recipe_fallbacks.at(4242) == "The recipe needs runtime kit version 0.13 or newer.");
  CHECK(has(Read(profile), "Game.exe"));
  remove();
  // Its object is missing from the cache: the same, with that reason.
  ChooseCommunityRecipe(&saved, "community-steam-4242-fast", rev_gone);
  done = prepare();
  CHECK(done.installs[0].recipe_id == "steam-4242-auto" && done.recipe_fallbacks.at(4242) == kCommunityRecipeRemoved);
  remove();
  // A recipe the kit runs: it wins over the generated one, which is kept beside it.
  ChooseCommunityRecipe(&saved, "community-steam-4242-fast", rev_fit);
  done = prepare();
  CHECK(done.installs[0].recipe_id == "community-steam-4242-fast" && done.installs[0].recipe_version == rev_fit.substr(0, 32));
  CHECK(!done.recipe_fallbacks.count(4242) && has(Read(profile), "Fast.exe") && done.installs[0].launch_path == "Bin/Fast.exe");
  CHECK(fs::is_regular_file(generated_file) && done.generated_recipes.size() == 1 && done.generated_recipes[0].id == "steam-4242-auto");
  const auto user_reg = fixture.root / "data/playden/games/steam-4242/library/prefixes/game/user.reg";
  CHECK(has(Read(user_reg), "\"VideoMemorySize\"=\"4096\""));
  // Back to Playden's own recipe without Steam: the kept generated recipe, its program, no registry value.
  ChoosePreset(&saved, "");
  fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
  const auto before = host.Snapshot().maintenance_handled;
  host.Maintain(4242, RuntimeMaintenance::kApplySettings);
  const auto switched = WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60);
  if (!switched.maintenance.at(4242).ok) std::fprintf(stderr, "switch to generated: %s\n", switched.maintenance.at(4242).message.c_str());
  CHECK(switched.maintenance.at(4242).ok && switched.installs[0].recipe_id == "steam-4242-auto" && switched.installs[0].launch_path == "Bin/Game.exe");
  CHECK(has(Read(profile), "Game.exe") && !has(Read(user_reg), "\"VideoMemorySize\"=\"4096\""));
  host.Shutdown();
  // After a restart the kept generated recipe is still there for the game.
  RuntimeHost restarted(config);
  CHECK(restarted.Start());
  const auto reloaded = WaitFor(restarted, [](const RuntimeSnapshot& s) { return Started(s) && !s.generated_recipes.empty(); });
  CHECK(reloaded.generated_recipes[0].id == "steam-4242-auto" && reloaded.installs[0].state == PreparationState::kReady);
  restarted.Shutdown();
}

// Steam names a working folder as Windows sees it: Unreal Tournament (13240) starts system\UnrealTournament.exe in
// "system", which is System/ on disk. The console's disk tells the two apart, so Prepare stopped at "Before DXVK
// snapshot cannot be verified." (#844). The record, the profile and the folder dxvk.conf goes in use the disk's
// spelling; so does a community recipe that names the folder in another case. This host's disk may ignore case, so
// the spelling is what is checked.
void WorkingFolderTakesTheDiskSpelling() {
  Fixture fixture;
  auto kit = SyntheticKit(fixture.root / "kit", "native", "kit-1", 'a', "runtime", "f729534-kit-0.12");
  unsigned uuids = 0;
  std::int64_t now = 1760000000;
  auto config = CommunityConfig(fixture, kit, &uuids, &now);
  config.steamworks_dir = (fs::path(g_runtime_dir) / "steamworks").string();
  config.removal_confirm_polls = 3;
  config.removal_poll_interval = std::chrono::milliseconds(1);
  config.unregister_title = [&fixture](const std::string&, const std::string&) {
    fixture.registered = false;
    fixture.submitted = false;
    return TitleRemoverResult{true, 0, "answered"};
  };
  RecipeCache cache;
  cache.Wire(config);
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/13240";
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(game / "System/UnrealTournament.exe", pe, 0644);
  Write(game / "Bin/Fast.exe", pe, 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  GameRecipe recipe;
  recipe.id = "community-steam-13240-fast";
  recipe.version = 1;
  recipe.name = "Unreal Tournament";
  recipe.launch_entries = {{"game", "Fast", "Bin/Fast.exe", "bin"}};
  recipe.architecture = "pe64";
  recipe.graphics = "dxvk";
  recipe.defaults["steam_features"] = "emulate";
  CommunityRecipe shared;
  shared.recipe = recipe;
  shared.game = playden::GameRef::Steam(13240);
  shared.game_name = "Unreal Tournament";
  shared.executable = "Bin/Fast.exe";
  shared.title = "Fast";
  shared.status = "works";
  shared.tested_kit = "0.12";
  shared.author = "Ana";
  const auto revision = cache.Add(SerializeCommunityRecipe(shared));
  GameSettingsRecord saved;
  config.settings_record = [&saved](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
  RuntimePrepareRequest request{13240, "/data/homebrew/FAKE77031/games/13240", "internal", "Unreal Tournament"};
  request.launches = {{"", "", "system\\UnrealTournament.exe", "system", ""}};
  const auto profile = fixture.root / "data/playden/games/steam-13240/library/profiles/playden-steam-13240.profile";
  const auto has = [](const std::string& text, const std::string& needle) { return text.find(needle) != std::string::npos; };
  RuntimeHost host(config);
  host.SetSteamAccount("player", 76561198000000001ull);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  const auto prepare = [&] {
    host.Prepare(request);
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(13240) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (done.refusals.count(13240)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(13240).c_str());
    CHECK(!done.refusals.count(13240) && done.installs.size() == 1);
    return done;
  };
  // Steam's folder: the generated recipe, the record and the profile say System.
  auto done = prepare();
  CHECK(done.installs[0].recipe_id == "steam-13240-auto" && done.installs[0].launch_path == "System/UnrealTournament.exe");
  CHECK(done.installs[0].launch_working_directory == "System");
  CHECK(done.generated_recipes.size() == 1 && done.generated_recipes[0].launch_entries[0].working_directory == "System");
  CHECK(has(Read(profile), "\\games\\13240\\System\n"));
  fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
  const auto before = host.Snapshot().removals_handled;
  host.Remove(13240, true);
  const auto removed = WaitFor(host, [before](const RuntimeSnapshot& s) { return s.removals_handled > before; }, 60);
  CHECK(removed.installs.empty());
  // A community recipe that names Bin/ as "bin": the same.
  ChooseCommunityRecipe(&saved, "community-steam-13240-fast", revision);
  done = prepare();
  CHECK(done.installs[0].recipe_id == "community-steam-13240-fast" && done.installs[0].launch_path == "Bin/Fast.exe");
  CHECK(done.installs[0].launch_working_directory == "Bin");
  CHECK(has(Read(profile), "\\games\\13240\\Bin\n") && !has(Read(profile), "\\bin\n"));
  host.Shutdown();
}

// A settings-only recipe (community.format_version 2) starts the program Playden finds: the generated recipe is made
// first and lends its program, the recipe's settings apply on top. A "program" default the copy has starts instead,
// one it hasn't is dropped.
void SettingsOnlyRecipeStartsPlaydensProgram() {
  Fixture fixture;
  auto kit = SyntheticKit(fixture.root / "kit", "native", "kit-1", 'a', "runtime", "f729534-kit-0.12");
  unsigned uuids = 0;
  std::int64_t now = 1760000000;
  auto config = CommunityConfig(fixture, kit, &uuids, &now);
  config.steamworks_dir = (fs::path(g_runtime_dir) / "steamworks").string();
  config.removal_confirm_polls = 3;
  config.removal_poll_interval = std::chrono::milliseconds(1);
  config.unregister_title = [&fixture](const std::string&, const std::string&) {
    fixture.registered = false;
    fixture.submitted = false;
    return TitleRemoverResult{true, 0, "answered"};
  };
  RecipeCache cache;
  cache.Wire(config);
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/4242";
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(game / "Bin/Game.exe", pe, 0644);
  Write(game / "Bin/Fast.exe", pe, 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  const auto settings_only = [](const std::string& defaults) {
    return "{\"recipe_id\": \"community-steam-4242-emulate\", \"recipe_version\": 1,"
           " \"game\": {\"store\": \"steam\", \"key\": \"4242\", \"name\": \"Example Game\"},"
           " \"name\": \"Example Game\", \"defaults\": {\"steam_features\": \"emulate\"" + defaults + "},"
           " \"community\": {\"format_version\": 2, \"title\": \"Emulated Steam\", \"status\": \"works\", \"author\": \"Ana\"}}";
  };
  const auto rev_plain = cache.Add(settings_only(""));
  const auto rev_fast = cache.Add(settings_only(", \"program\": \"Bin/Fast.exe\""));
  const auto rev_gone = cache.Add(settings_only(", \"program\": \"Bin/Gone.exe\""));
  GameSettingsRecord saved;
  config.settings_record = [&saved](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
  RuntimePrepareRequest request{4242, "/data/homebrew/FAKE77031/games/4242", "internal", "Example Game"};
  request.launches = {{"", "", "Bin\\Game.exe", "", ""}};
  const auto profile = fixture.root / "data/playden/games/steam-4242/library/profiles/playden-steam-4242.profile";
  const auto has = [](const std::string& text, const std::string& needle) { return text.find(needle) != std::string::npos; };
  RuntimeHost host(config);
  host.SetSteamAccount("player", 76561198000000001ull);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  const auto prepare = [&] {
    host.Prepare(request);
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(4242) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (done.refusals.count(4242)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(4242).c_str());
    if (done.recipe_fallbacks.count(4242)) std::fprintf(stderr, "Recipe fallback: %s\n", done.recipe_fallbacks.at(4242).c_str());
    CHECK(!done.refusals.count(4242) && done.installs.size() == 1);
    return done;
  };
  const auto remove = [&] {
    fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
    const auto before = host.Snapshot().removals_handled;
    host.Remove(4242, true);
    const auto removed = WaitFor(host, [before](const RuntimeSnapshot& s) { return s.removals_handled > before; }, 60);
    CHECK(removed.installs.empty());
  };
  // No program of its own: the game's own program from its generated recipe, made before the recipe is bound.
  ChooseCommunityRecipe(&saved, "community-steam-4242-emulate", rev_plain);
  auto done = prepare();
  CHECK(done.installs[0].recipe_id == "community-steam-4242-emulate" && done.installs[0].recipe_version == rev_plain.substr(0, 32));
  CHECK(!done.recipe_fallbacks.count(4242) && done.installs[0].launch_path == "Bin/Game.exe" && has(Read(profile), "Game.exe"));
  CHECK(done.generated_recipes.size() == 1 && done.generated_recipes[0].id == "steam-4242-auto");
  {
    // An update renamed the program: Playden's recipe is made again from the new files, and the recipe follows it.
    const auto marker = game / playden::installs::kFilesChangedName;
    fs::remove(game / "Bin/Game.exe");
    Write(game / "Bin/Game2.exe", pe, 0644);
    Write(marker, "v1\n", 0644);
    host.RecheckInstalls();
    WaitFor(host, [](const RuntimeSnapshot& s) { return !s.installs.empty() && s.installs[0].files_changed; });
    request.launches = {{"", "", "Bin\\Game2.exe", "", ""}};
    const auto before = host.Snapshot().prepares_handled;
    host.Prepare(request);
    const auto updated = WaitFor(host, [before](const RuntimeSnapshot& s) { return s.prepares_handled > before && !s.preparing_app; }, 60);
    if (updated.refusals.count(4242)) std::fprintf(stderr, "Refresh refused: %s\n", updated.refusals.at(4242).c_str());
    CHECK(!updated.refusals.count(4242) && updated.installs[0].recipe_version == rev_plain.substr(0, 32));
    CHECK(updated.installs[0].launch_path == "Bin/Game2.exe" && !updated.installs[0].files_changed && !fs::exists(marker));
    CHECK(has(Read(profile), "Game2.exe"));
    fs::remove(game / "Bin/Game2.exe");
    Write(game / "Bin/Game.exe", pe, 0644);
    request.launches = {{"", "", "Bin\\Game.exe", "", ""}};
  }
  remove();
  // A program the copy has starts.
  ChooseCommunityRecipe(&saved, "community-steam-4242-emulate", rev_fast);
  done = prepare();
  CHECK(done.installs[0].recipe_version == rev_fast.substr(0, 32) && !done.recipe_fallbacks.count(4242) &&
        done.installs[0].launch_path == "Bin/Fast.exe" && has(Read(profile), "Fast.exe"));
  remove();
  // One it hasn't: Playden's program, and the recipe still applies.
  ChooseCommunityRecipe(&saved, "community-steam-4242-emulate", rev_gone);
  done = prepare();
  CHECK(done.installs[0].recipe_version == rev_gone.substr(0, 32) && !done.recipe_fallbacks.count(4242) &&
        done.installs[0].launch_path == "Bin/Game.exe");
  host.Shutdown();
}

// The same move with a publication that stops halfway: Play is refused and leaves the bottle's registry as recovery
// needs it, Resume finishes it, and the next Play starts the game on its own Steam library.
void QuantumBreakMoveInterrupted() {
  Fixture fixture;
  auto kit = SyntheticKit(fixture.root / "kit", "native", "kit-1", 'a', "runtime", "f729534-kit-0.12");
  unsigned uuids = 0;
  std::int64_t now = 1760000000;
  auto config = CommunityConfig(fixture, kit, &uuids, &now);
  config.steamworks_dir = (fs::path(g_runtime_dir) / "steamworks").string();
  config.launch_title = [](const std::string&, const std::vector<std::string>&) { return TitleResult{true, 0, "launch"}; };
  const auto bottle = fixture.root / "data/playden/games/steam-474960";
  const auto profiles = bottle / "library/profiles";
  bool stop_next = false;  // the next armed update can't write its profile
  config.log = [&](const std::string& line) {
    if (!stop_next || line.rfind("settings update request", 0) != 0) return;
    stop_next = false;
    CHECK(chmod(profiles.c_str(), 0500) == 0);
  };
  GameSettingsRecord saved;
  saved.revision = 1;
  saved.overrides = {{"steam_features", "emulate"}};
  config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  const std::string own_api = pe + std::string("\0SteamUser021\0", 14);
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/474960";
  Write(game / "dx11/QuantumBreak.exe", pe, 0644);
  Write(game / "dx11/steam_api64.dll", own_api, 0644);
  CHECK(chmod(game.c_str(), 0777) == 0);
  RuntimePrepareRequest request{474960, "/data/homebrew/FAKE77031/games/474960", "internal", "Quantum Break"};
  request.launches = {{"", "", "dx11\\QuantumBreak.exe", "", ""}};
  const auto prepare = [&](RuntimeHost& host) {
    const auto before = host.Snapshot().prepares_handled;
    host.Prepare(request);
    const auto done = WaitFor(host, [before](const RuntimeSnapshot& s) { return s.prepares_handled > before && !s.preparing_app; }, 60);
    if (done.refusals.count(474960)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(474960).c_str());
    CHECK(!done.refusals.count(474960) && done.installs.size() == 1 && done.installs[0].state == PreparationState::kReady);
  };
  const auto start = [&](RuntimeHost& host) {
    host.SetSteamAccount("player", 76561198000000001ull);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
  };
  {
    RuntimeHost host(config);
    start(host);
    prepare(host);
    host.Shutdown();
  }
  const auto recipe_file = fixture.root / "data/runtime-state/recipe-steam-474960-auto.json";
  auto text = Read(recipe_file);
  const std::string wanted = R"("steam_features":"steamclient")";
  CHECK(text.find(wanted) != std::string::npos);
  text.replace(text.find(wanted), wanted.size(), R"("steam_features":"emulate")");
  Write(recipe_file, text, 0600);
  saved.overrides = {{"resolution", "1280x720"}};  // at the same revision: the refresh has a profile to publish
  RuntimeHost host(config);
  start(host);
  const auto named = [&] { return Read(bottle / "library/prefixes/game/user.reg").find("SteamClientDll64") != std::string::npos; };
  const auto play = [&] {
    const auto before = host.Snapshot().plays_handled;
    host.Play(474960);
    return WaitFor(host, [before](const RuntimeSnapshot& s) { return s.plays_handled > before; }, 30);
  };
  CHECK(!named());
  stop_next = true;
  const auto refused = play();
  CHECK(!stop_next && refused.play_refusals.count(474960) && refused.installs[0].recovery_pending);
  CHECK(named() && Read(game / "dx11/steam_api64.dll") == own_api);
  CHECK(refused.play_refusals.at(474960).find("Resume") != std::string::npos);
  CHECK(chmod(profiles.c_str(), 0700) == 0);
  prepare(host);
  CHECK(!host.Snapshot().installs[0].recovery_pending);
  const auto played = play();
  CHECK(!played.play_refusals.count(474960));
  CHECK(named() && Read(game / "dx11/steam_api64.dll") == own_api && Read(recipe_file).find(wanted) != std::string::npos);
  host.Shutdown();
}

// Under a settings-only community recipe that says nothing about Steam features, a copy from before moves too; one
// that names them keeps its value.
void QuantumBreakMovesUnderSettingsOnlyRecipe() {
  for (const bool names_features : {false, true}) {
    Fixture fixture;
    auto kit = SyntheticKit(fixture.root / "kit", "native", "kit-1", 'a', "runtime", "f729534-kit-0.12");
    unsigned uuids = 0;
    std::int64_t now = 1760000000;
    auto config = CommunityConfig(fixture, kit, &uuids, &now);
    config.steamworks_dir = (fs::path(g_runtime_dir) / "steamworks").string();
    config.launch_title = [](const std::string&, const std::vector<std::string>&) { return TitleResult{true, 0, "launch"}; };
    RecipeCache cache;
    cache.Wire(config);
    const auto revision = cache.Add(
        std::string("{\"recipe_id\": \"community-steam-474960-fast\", \"recipe_version\": 1,"
                    " \"game\": {\"store\": \"steam\", \"key\": \"474960\", \"name\": \"Quantum Break\"},"
                    " \"name\": \"Quantum Break\", \"defaults\": {\"resolution\": \"1280x720\"") +
        (names_features ? ", \"steam_features\": \"emulate\"" : "") +
        "}, \"community\": {\"format_version\": 2, \"title\": \"Fast\", \"status\": \"works\", \"author\": \"Ana\"}}");
    GameSettingsRecord saved;
    ChooseCommunityRecipe(&saved, "community-steam-474960-fast", revision);
    saved.overrides["steam_features"] = "emulate";
    config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
    std::string pe(0x80 + 26, '\0');
    pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
    pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
    const std::string own_api = pe + std::string("\0SteamUser021\0", 14);
    const auto emulator = Read(fs::path(g_runtime_dir) / "steamworks/steam_api64.dll");
    const auto game = fixture.root / "data/homebrew/FAKE77031/games/474960";
    Write(game / "dx11/QuantumBreak.exe", pe, 0644);
    Write(game / "dx11/steam_api64.dll", own_api, 0644);
    CHECK(chmod(game.c_str(), 0777) == 0);
    RuntimePrepareRequest request{474960, "/data/homebrew/FAKE77031/games/474960", "internal", "Quantum Break"};
    request.launches = {{"", "", "dx11\\QuantumBreak.exe", "", ""}};
    const auto start = [&](RuntimeHost& host) {
      host.SetSteamAccount("player", 76561198000000001ull);
      CHECK(host.Start());
      CHECK(WaitFor(host, Started).kit_available);
    };
    {
      RuntimeHost host(config);
      start(host);
      host.Prepare(request);
      const auto done = WaitFor(host, [](const RuntimeSnapshot& s) { return s.prepares_handled == 1 && !s.preparing_app; }, 60);
      if (done.refusals.count(474960)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(474960).c_str());
      CHECK(!done.refusals.count(474960) && done.installs[0].recipe_id == "community-steam-474960-fast");
      CHECK(Read(game / "dx11/steam_api64.dll") == emulator);
      host.Shutdown();
    }
    const auto recipe_file = fixture.root / "data/runtime-state/recipe-steam-474960-auto.json";
    auto text = Read(recipe_file);
    const std::string now_says = R"("steam_features":"steamclient")";
    CHECK(text.find(now_says) != std::string::npos);
    text.replace(text.find(now_says), now_says.size(), R"("steam_features":"emulate")");
    Write(recipe_file, text, 0600);
    saved.overrides.erase("steam_features");
    RuntimeHost host(config);
    start(host);
    host.Play(474960);
    const auto played = WaitFor(host, [](const RuntimeSnapshot& s) { return s.plays_handled == 1; }, 30);
    if (played.play_refusals.count(474960)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(474960).c_str());
    CHECK(!played.play_refusals.count(474960));
    CHECK(Read(game / "dx11/steam_api64.dll") == (names_features ? emulator : own_api));
    host.Shutdown();
  }
}

// Drunken Goddess Reflux under a settings-only community recipe that says nothing about its videos, published by an
// earlier Playden: the profile follows Playden's new default at the next Play, as the bottle's Direct3D 12 files do
// (#1560), beside Environment variables the recipe sets.
void DrunkenGoddessVideosUnderSettingsOnlyRecipe() {
  for (const bool names_environment : {false, true}) {
    Fixture fixture;
    auto kit = SyntheticKit(fixture.root / "kit", "native", "kit-1", 'a', "runtime", "f729534-kit-0.12");
    kit.capabilities.push_back(playden::runtime::kKitUsbHid);  // from after Video decoding
    kit.capabilities.push_back(playden::runtime::kKitOpenGLZink);
    kit.capabilities.push_back(playden::runtime::kKitVkd3dProton);
    std::sort(kit.capabilities.begin(), kit.capabilities.end());
    unsigned uuids = 0;
    std::int64_t now = 1760000000;
    auto config = CommunityConfig(fixture, kit, &uuids, &now);
    config.launch_title = [](const std::string&, const std::vector<std::string>&) { return TitleResult{true, 0, "launch"}; };
    RecipeCache cache;
    cache.Wire(config);
    const auto revision = cache.Add(
        std::string("{\"recipe_id\": \"community-steam-4150720-fast\", \"recipe_version\": 1,"
                    " \"game\": {\"store\": \"steam\", \"key\": \"4150720\", \"name\": \"Drunken Goddess Reflux\"},"
                    " \"name\": \"Drunken Goddess Reflux\", \"defaults\": {\"resolution\": \"1280x720\"") +
        (names_environment ? ", \"environment\": \"RADV_DEBUG=nofastclears\"" : "") +
        "}, \"community\": {\"format_version\": 2, \"title\": \"Fast\", \"status\": \"works\", \"author\": \"Ana\"}}");
    GameSettingsRecord saved;
    ChooseCommunityRecipe(&saved, "community-steam-4150720-fast", revision);
    // The profile of the earlier Playden: vkd3d-proton, and no variable unless the recipe has one.
    saved.overrides["video_decoding"] = "kit";
    saved.overrides["d3d12"] = "vkd3d-proton";
    config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
    std::string pe(0x80 + 26, '\0');
    pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
    pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
    const auto game = fixture.root / "data/homebrew/FAKE77031/games/4150720";
    Write(game / "Goddess.exe", pe, 0644);
    CHECK(chmod(game.c_str(), 0777) == 0);
    RuntimePrepareRequest request{4150720, "/data/homebrew/FAKE77031/games/4150720", "internal", "Drunken Goddess Reflux"};
    request.launches = {{"", "", "Goddess.exe", "", ""}};
    const auto start = [&](RuntimeHost& host) {
      CHECK(host.Start());
      CHECK(WaitFor(host, Started).kit_available);
    };
    {
      RuntimeHost host(config);
      start(host);
      host.Prepare(request);
      const auto done = WaitFor(host, [](const RuntimeSnapshot& s) { return s.prepares_handled == 1 && !s.preparing_app; }, 60);
      if (done.refusals.count(4150720)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(4150720).c_str());
      CHECK(!done.refusals.count(4150720) && done.installs[0].recipe_id == "community-steam-4150720-fast");
      host.Shutdown();
    }
    const auto profile = fixture.root / "data/playden/games/steam-4150720/library/profiles/playden-steam-4150720.profile";
    CHECK(Read(profile).find("PW_MEDIA_NO_D3D11") == std::string::npos && Read(profile).find("d3d12core=n") != std::string::npos);
    saved.overrides.erase("video_decoding");
    saved.overrides.erase("d3d12");
    const auto recipe_file = fixture.root / "data/runtime-state/recipe-steam-4150720-auto.json";
    GameRecipe earlier;
    std::string reason;
    CHECK(ParseGameRecipe(Read(recipe_file), &earlier, &reason));
    earlier.detected = "unreal5,dx11-12 graphics=dxvk";
    earlier.defaults_revision = DefaultsRevision(earlier.detected);
    earlier.defaults["d3d12"] = "vkd3d-proton";
    earlier.defaults.erase("video_decoding");
    Write(recipe_file, SerializeGameRecipe(earlier), 0600);
    RuntimeHost host(config);
    start(host);
    for (std::uint64_t play = 1; play <= 2; ++play) {
      host.Play(4150720);
      const auto played = WaitFor(host, [&](const RuntimeSnapshot& s) { return s.plays_handled == play; }, 30);
      if (play == 1 && played.play_refusals.count(4150720))
        std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(4150720).c_str());
      CHECK(play != 1 || !played.play_refusals.count(4150720));
      const auto text = Read(profile);
      CHECK((text.find("\nenv = PW_MEDIA_NO_D3D11=1\n") != std::string::npos));
      CHECK((text.find("\nenv = RADV_DEBUG=nofastclears\n") != std::string::npos) == names_environment);
      CHECK(text.find("d3d12core") == std::string::npos);
      CHECK(host.Snapshot().installs[0].recipe_id == "community-steam-4150720-fast");
    }
    host.Shutdown();
  }
}

// A playden/recipe.json from an imported game's folder, used when the game was added (#1034): Playden takes the player's
// program out when the recipe names its own, and the game has no launch options, so Playden's recipe for it is made
// from the program it was added with. The recipe's program starts (with its arguments), the added one when the copy
// hasn't the recipe's.
void ImportedFolderRecipeStartsItsProgram() {
  const auto local = playden::GameId::Local("0f8fad5b-d9cb-469f-a165-70867728950e");
  struct Case {
    std::string program;   // the recipe's program default
    std::string expected;  // the program that starts
    bool added_gone = false;  // the program the game was added with is gone since
  };
  for (const auto& [program, expected, added_gone] : std::vector<Case>{{"audio_capture_lab.exe", "audio_capture_lab.exe"},
                                                                       {"Bin/Game.exe", "Bin/Game.exe"},
                                                                       {"Gone.exe", "audio_capture_lab.exe"},
                                                                       {"Bin/Game.exe", "Bin/Game.exe", true}}) {
    Fixture fixture;
    auto kit = SyntheticKit(fixture.root / "kit", "native", "kit-1", 'a', "runtime", "f729534-kit-0.12");
    unsigned uuids = 0;
    std::int64_t now = 1760000000;
    auto config = CommunityConfig(fixture, kit, &uuids, &now);
    RecipeCache cache;
    cache.Wire(config);
    const auto game = fixture.root / "data/playden-import/Microphone lab";
    std::string pe(0x80 + 26, '\0');
    pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
    pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
    if (!added_gone) Write(game / "audio_capture_lab.exe", pe, 0644);
    Write(game / "Bin/Game.exe", pe, 0644);
    CHECK(chmod(game.c_str(), 0777) == 0);
    // As the console's playden/recipe.json: an imported game's settings-only recipe with its program.
    const auto text = "{\"recipe_id\": \"community-imported-microphone-lab-test\", \"recipe_version\": 1,"
                      " \"game\": {\"store\": \"imported\", \"key\": \"microphone-lab\", \"name\": \"Microphone lab\"},"
                      " \"name\": \"Microphone lab\", \"defaults\": {\"controller_preset\": \"gamepad\", \"program\": \"" +
                      program + "\", \"program_arguments\": \"-mic\"}, \"locked\": [],"
                      " \"community\": {\"format_version\": 2, \"title\": \"Test\", \"status\": \"works\", \"author\": \"Ana\"}}";
    CommunityRecipe parsed;
    std::string reason;
    CHECK(ParseCommunityRecipe(text, &parsed, &reason));
    const auto revision = cache.Add(text);
    // What Use leaves: the recipe chosen for the game it names, and no program of the player's.
    GameSettingsRecord saved;
    saved.revision = 2;
    ChooseCommunityRecipe(&saved, parsed.recipe.id, revision, parsed.game);
    config.settings_record = [&saved](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    const auto number = *host.RuntimeNumberFor(local);
    // As Controller::SubmitPrepare asks for an imported game: no launch options, the program it was added with.
    RuntimePrepareRequest request{number, "/data/playden-import/Microphone lab", "internal", "Microphone lab"};
    request.game = local;
    request.launch_reason = "Choose the program that starts this game in Game settings.";
    request.added_program = "audio_capture_lab.exe";
    host.Prepare(request);
    const auto done = WaitFor(host, [number](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(number) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (done.refusals.count(number)) std::fprintf(stderr, "Prepare refused (%s): %s\n", program.c_str(), done.refusals.at(number).c_str());
    if (done.recipe_fallbacks.count(number))
      std::fprintf(stderr, "Recipe fallback (%s): %s\n", program.c_str(), done.recipe_fallbacks.at(number).c_str());
    CHECK(!done.refusals.count(number) && !done.recipe_fallbacks.count(number) && done.installs.size() == 1);
    if (done.installs.size() != 1) { host.Shutdown(); continue; }
    CHECK(done.installs[0].recipe_id == parsed.recipe.id && done.installs[0].recipe_version == revision.substr(0, 32));
    CHECK(done.installs[0].launch_path == expected);
    if (done.installs[0].launch_path != expected) std::fprintf(stderr, "starts %s\n", done.installs[0].launch_path.c_str());
    // The recipe's arguments go with its program; the added program starts as it was added.
    std::string profile;
    for (const auto& entry : fs::recursive_directory_iterator(fixture.root / "data/playden/games"))
      if (entry.path().extension() == ".profile") profile = Read(entry.path());
    CHECK((profile.find("\narguments = -mic\n") != std::string::npos) == (expected == program));
    host.Shutdown();
  }
}

// An imported game takes the community recipes of its Steam app ID (Game settings here, or its steam_appid.txt): the
// chosen recipe is bound to the imported game's own runtime number and game. A recipe of another game reads as
// unreadable, and without a Steam app ID nothing matches (searching by name comes later).
void ImportedGameTakesItsSteamAppIdsRecipe() {
  const auto local = playden::GameId::Local("0f8fad5b-d9cb-469f-a165-70867728950e");
  Fixture fixture;
  auto kit = SyntheticKit(fixture.root / "kit", "native", "kit-1", 'a', "runtime", "f729534-kit-0.12");
  unsigned uuids = 0;
  std::int64_t now = 1760000000;
  auto config = CommunityConfig(fixture, kit, &uuids, &now);
  RecipeCache cache;
  cache.Wire(config);
  const auto game = fixture.root / "data/playden-import/Imported";
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(game / "Bin/Game.exe", pe, 0644);
  Write(game / "Bin/Fast.exe", pe, 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  const auto recipe_for = [](std::uint32_t app) {
    CommunityRecipe out;
    out.recipe.id = CommunityRecipeIdFor(playden::GameRef::Steam(app), "fast");
    out.recipe.version = 1;
    out.recipe.name = "Imported";
    out.recipe.launch_entries = {{"game", "Fast", "Bin/Fast.exe", ""}};
    out.recipe.architecture = "pe64";
    out.recipe.graphics = "dxvk";
    out.game = playden::GameRef::Steam(app);
    out.game_name = "Imported";
    out.executable = "Bin/Fast.exe";
    out.title = "Fast";
    out.status = "works";
    out.tested_kit = "0.12";
    out.author = "Ana";
    return SerializeCommunityRecipe(out);
  };
  const auto rev_own = cache.Add(recipe_for(4000));
  const auto rev_other = cache.Add(recipe_for(4001));
  std::mutex settings_mutex;
  GameSettingsRecord saved;
  config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> {
    std::lock_guard<std::mutex> lock(settings_mutex);
    return saved;
  };
  const auto set = [&](std::uint32_t app, const std::string& revision) {
    std::lock_guard<std::mutex> lock(settings_mutex);
    saved.steam_app_id = app;
    ChooseCommunityRecipe(&saved, CommunityRecipeIdFor(playden::GameRef::Steam(revision == rev_own ? 4000 : 4001), "fast"),
                          revision);
  };
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  const auto number = *host.RuntimeNumberFor(local);
  RuntimePrepareRequest request{number, "/data/playden-import/Imported", "internal", "Imported"};
  request.launches = {{"", "", "Bin/Game.exe", "", ""}};
  request.game = local;
  const auto prepare = [&] {
    host.Prepare(request);
    const auto done = WaitFor(host, [number](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(number) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (done.refusals.count(number)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(number).c_str());
    CHECK(!done.refusals.count(number) && done.installs.size() == 1);
    return done;
  };
  const auto apply = [&] {
    fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
    const auto before = host.Snapshot().maintenance_handled;
    host.Maintain(number, RuntimeMaintenance::kApplySettings);
    return WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60);
  };
  // No Steam app ID: its own generated recipe, and the chosen one reads as another game's.
  set(0, rev_own);
  auto done = prepare();
  CHECK(done.installs[0].recipe_id == playden::GeneratedRecipeId(local) &&
        done.recipe_fallbacks.at(number) == kCommunityRecipeUnreadable);
  // Its Steam app ID in Game settings: steam/4000's recipe applies, bound to the imported game.
  set(4000, rev_own);
  done = apply();
  if (!done.maintenance.at(number).ok) std::fprintf(stderr, "apply: %s\n", done.maintenance.at(number).message.c_str());
  CHECK(done.maintenance.at(number).ok && done.installs[0].recipe_id == "community-steam-4000-fast" &&
        done.installs[0].recipe_version == rev_own.substr(0, 32) && done.installs[0].launch_path == "Bin/Fast.exe" &&
        done.installs[0].game == local && !done.recipe_fallbacks.count(number));
  // A Steam app ID the settings gave at the last preparation does not outlive them: changed, the new one decides.
  set(4001, rev_other);
  done = apply();
  CHECK(done.maintenance.at(number).ok && done.installs[0].recipe_id == "community-steam-4001-fast" &&
        !done.recipe_fallbacks.count(number));
  set(4000, rev_own);
  done = apply();
  CHECK(done.maintenance.at(number).ok && done.installs[0].recipe_id == "community-steam-4000-fast");
  // Another Steam game's recipe is not this game's: Playden keeps the applied one and says why.
  set(4000, rev_other);
  done = apply();
  CHECK(done.installs[0].recipe_id == "community-steam-4000-fast" &&
        done.recipe_fallbacks.at(number) == kCommunityRecipeUnreadable);
  host.Shutdown();
  // After a restart the applied recipe resolves again for the imported game.
  RuntimeHost restarted(config);
  CHECK(restarted.Start());
  const auto reloaded = WaitFor(restarted, [](const RuntimeSnapshot& s) { return Started(s) && !s.installs.empty(); });
  CHECK(reloaded.installs[0].recipe_id == "community-steam-4000-fast" && reloaded.installs[0].state == PreparationState::kReady);
  restarted.Shutdown();
}

// Another game's recipe chosen from a search (CommunityRecipeChoice::game): it applies to this game, a 100-byte id goes
// to the record and the title as its alias and maps back after a restart, a recipe whose program isn't in this copy
// starts Playden's own program, and an unrelated recipe (no game recorded for it) is still refused.
void LinkedRecipeAppliesUnderItsAlias() {
  const auto local = playden::GameId::Local("6a0c1c9e-3b57-4d0e-9f53-3c5b2f7a9d41");
  Fixture fixture;
  auto kit = SyntheticKit(fixture.root / "kit", "native", "kit-1", 'a', "runtime", "f729534-kit-0.12");
  unsigned uuids = 0;
  std::int64_t now = 1760000000;
  auto config = CommunityConfig(fixture, kit, &uuids, &now);
  RecipeCache cache;
  cache.Wire(config);
  const auto game = fixture.root / "data/playden-import/Linked";
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(game / "Bin/Game.exe", pe, 0644);
  Write(game / "Bin/Fast.exe", pe, 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  const playden::GameRef long_game{"imported", std::string(48, 'a')};
  const playden::GameRef gog_game{"gog", "1207658924"};
  const playden::GameRef unrelated{"imported", "another-game"};
  const auto recipe_for = [](const playden::GameRef& ref, const std::string& slug, const std::string& program,
                              const std::string& architecture = "pe64") {
    CommunityRecipe out;
    out.recipe.id = CommunityRecipeIdFor(ref, slug);
    out.recipe.version = 1;
    out.recipe.name = "Linked";
    out.recipe.launch_entries = {{"game", "Fast", program, ""}};
    out.recipe.architecture = architecture;
    out.recipe.graphics = "dxvk";
    out.game = ref;
    out.game_name = "Linked";
    out.executable = program;
    out.title = "Fast";
    out.status = "works";
    out.tested_kit = "0.12";
    out.author = "Ana";
    return SerializeCommunityRecipe(out);
  };
  const auto long_id = CommunityRecipeIdFor(long_game, std::string(32, 'z'));
  CHECK(long_id.size() == 100);
  const auto alias = InstalledRecipeId(long_id);
  CHECK(alias == "community-h-f924d923ba7c01f94c0a2b65");
  const auto rev_long = cache.Add(recipe_for(long_game, std::string(32, 'z'), "Bin/Fast.exe"));
  const auto rev_gog = cache.Add(recipe_for(gog_game, "pad", "GOG/Launcher.exe"));
  const auto rev_unrelated = cache.Add(recipe_for(unrelated, "fast", "Bin/Fast.exe"));
  // Made on a copy whose Bin/Game.exe is 32-bit; this copy's is 64-bit.
  const auto rev_pe32 = cache.Add(recipe_for(gog_game, "pe32", "Bin/Game.exe", "pe32"));
  std::mutex settings_mutex;
  GameSettingsRecord saved;
  config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> {
    std::lock_guard<std::mutex> lock(settings_mutex);
    return saved;
  };
  const auto choose = [&](const std::string& id, const std::string& revision, const playden::GameRef& for_game) {
    std::lock_guard<std::mutex> lock(settings_mutex);
    ChooseCommunityRecipe(&saved, id, revision, for_game);
  };
  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  const auto number = *host.RuntimeNumberFor(local);
  RuntimePrepareRequest request{number, "/data/playden-import/Linked", "internal", "Linked"};
  request.launches = {{"", "", "Bin/Game.exe", "", ""}};
  request.game = local;
  // Chosen from a search for the game (no Steam app ID: no recipes of its own): the 100-byte id applies, as its alias.
  choose(long_id, rev_long, long_game);
  CHECK(saved.linked_game == long_game);
  host.Prepare(request);
  auto done = WaitFor(host, [number](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(number) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (done.refusals.count(number)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(number).c_str());
  CHECK(!done.refusals.count(number) && done.installs.size() == 1);
  CHECK(done.installs[0].recipe_id == alias && done.installs[0].recipe_version == rev_long.substr(0, 32) &&
        done.installs[0].launch_path == "Bin/Fast.exe" && !done.recipe_fallbacks.count(number));
  const auto apply = [&] {
    fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
    const auto before = host.Snapshot().maintenance_handled;
    host.Maintain(number, RuntimeMaintenance::kApplySettings);
    return WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60);
  };
  // Applying settings again finds the alias's recipe: no switch, nothing falls back.
  {
    std::lock_guard<std::mutex> lock(settings_mutex);
    saved.overrides["volume"] = "80";
    ++saved.revision;
  }
  done = apply();
  if (!done.maintenance.at(number).ok) std::fprintf(stderr, "apply: %s\n", done.maintenance.at(number).message.c_str());
  CHECK(done.maintenance.at(number).ok && done.installs[0].recipe_id == alias && !done.recipe_fallbacks.count(number));
  // Another store's game's recipe whose program isn't in this copy: Playden's own program starts.
  choose(CommunityRecipeIdFor(gog_game, "pad"), rev_gog, gog_game);
  done = apply();
  if (!done.maintenance.at(number).ok) std::fprintf(stderr, "apply: %s\n", done.maintenance.at(number).message.c_str());
  CHECK(done.maintenance.at(number).ok && done.installs[0].recipe_id == "community-gog-1207658924-pad" &&
        done.installs[0].recipe_version == rev_gog.substr(0, 32) && done.installs[0].launch_path == "Bin/Game.exe" &&
        !done.recipe_fallbacks.count(number));
  // A stale record: the game's settings no longer name the game the applied recipe is for (no choice or link records
  // it). The record's recipe is never bound to this game: nothing is published from it.
  {
    std::lock_guard<std::mutex> lock(settings_mutex);
    saved.community_recipe.game = {};
    saved.linked_game = {};
    ++saved.revision;
  }
  done = apply();
  CHECK(!done.maintenance.at(number).ok && done.installs[0].recipe_id == "community-gog-1207658924-pad" &&
        done.installs[0].settings_revision < saved.revision);
  // Choosing a recipe again switches away from it.
  choose(long_id, rev_long, long_game);
  done = apply();
  CHECK(done.maintenance.at(number).ok && done.installs[0].recipe_id == alias);
  // Another game's recipe whose program this copy has, built for the other architecture: the copy's file decides.
  choose(CommunityRecipeIdFor(gog_game, "pe32"), rev_pe32, gog_game);
  done = apply();
  if (!done.maintenance.at(number).ok) std::fprintf(stderr, "apply: %s\n", done.maintenance.at(number).message.c_str());
  CHECK(done.maintenance.at(number).ok && done.installs[0].recipe_id == "community-gog-1207658924-pe32" &&
        done.installs[0].launch_path == "Bin/Game.exe");
  {
    std::string profile_text;
    for (const auto& entry : fs::recursive_directory_iterator(fixture.root / "data/playden/games"))
      if (entry.path().extension() == ".profile" && entry.path().parent_path().filename() == "profiles")
        profile_text = Read(entry.path());
    CHECK(profile_text.find("\narchitecture = pe64\n") != std::string::npos);
  }
  // Back to the long one.
  choose(long_id, rev_long, long_game);
  done = apply();
  CHECK(done.maintenance.at(number).ok && done.installs[0].recipe_id == alias && done.installs[0].launch_path == "Bin/Fast.exe");
  // An unrelated recipe: no game recorded for it, and it isn't the game's own. Refused; the applied one stays.
  choose(CommunityRecipeIdFor(unrelated, "fast"), rev_unrelated, {});
  done = apply();
  CHECK(done.installs[0].recipe_id == alias && done.recipe_fallbacks.at(number) == kCommunityRecipeUnreadable);
  // Recorded for one game, the object another's: refused too.
  choose(CommunityRecipeIdFor(unrelated, "fast"), rev_unrelated, long_game);
  done = apply();
  CHECK(done.installs[0].recipe_id == alias && done.recipe_fallbacks.at(number) == kCommunityRecipeUnreadable);
  choose(long_id, rev_long, long_game);
  done = apply();
  CHECK(done.installs[0].recipe_id == alias && !done.recipe_fallbacks.count(number));
  host.Shutdown();
  // After a restart the alias in the record resolves to the long id's recipe again.
  RuntimeHost restarted(config);
  CHECK(restarted.Start());
  const auto reloaded = WaitFor(restarted, [](const RuntimeSnapshot& s) { return Started(s) && !s.installs.empty(); });
  CHECK(reloaded.installs[0].recipe_id == alias && reloaded.installs[0].state == PreparationState::kReady);
  CHECK(std::find(reloaded.community_references.begin(), reloaded.community_references.end(), rev_long.substr(0, 32)) !=
        reloaded.community_references.end());
  restarted.Shutdown();
}

// A GOG game prepares to Ready from the programs its install record names (what the controller sends), and before each
// start its goggame-<id>.script's setIni steps run again with `{app}` as the folder's console path, as Wine sees it:
// moved to a USB drive, the value follows. The script's supportData copy ran at install and is never run again.
void GogScriptSetsIniAtEachStart() {
  using playden::GameId;
  const auto gog = GameId::Gog(1900000001);
  Fixture fixture;
  GamesMove move;
  const auto kit = SyntheticKit(fixture.root / "kit");
  unsigned uuids = 0;
  const auto config = MoveConfig(fixture, kit, &uuids, move);
  const std::string console_root = "/data/playden-games/gog-1900000001";
  const auto root = fixture.root / fs::path(console_root).relative_path();
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(root / "SYNTHETIC.EXE", pe, 0644);
  playden::installs::GogRecord record;
  record.build_id = "1000000000000000101";
  record.products = {1900000001};
  record.language = "en-US";
  record.meta_id = std::string(32, 'a');
  Write(root / playden::installs::kInstallRecordName,
        playden::installs::FormatGogInstallRecord(gog, 4096, 2, "english", record,
                                                  {{"synthetic.exe", "-windowed", "", "Synthetic"}}),
        0644);
  // The script as GOG writes it (Beneath a Steel Sky's ScummVM path, Arena's save copy), spelled in capitals on disk.
  Write(root / "GOGGAME-1900000001.SCRIPT", R"({"actions":[
 {"install":{"action":"setIni","arguments":{"filename":"{app}\\synthetic.cfg","keyName":"path","keyType":"string","keyValue":"{app}\\data","section":"system","utf8":false}},"languages":["*"],"name":"ini"},
 {"install":{"action":"supportData","arguments":{"overwrite":true,"source":"{supportDir}/save","target":"{app}/save","type":"folder"}},"languages":["*"],"name":"copySave"}
],"productId":"1900000001"})", 0644);
  // What the install's copy left in the support folder; the player has since deleted the game's own copy.
  Write(root / ".playden-gog/support/1900000001/save/slot.sav", "install-time-save", 0644);
  Write(root / "synthetic.cfg", "[system]\r\npath=C:\\GOG Games\\Synthetic\\data\r\nvolume=7\r\n", 0644);
  CHECK(chmod(root.c_str(), 0777) == 0);

  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  const auto number = *host.RuntimeNumberFor(gog);
  RuntimePrepareRequest request{number, console_root, "internal", "Synthetic GOG game (GOG)"};
  request.game = gog;
  request.launches = {{"", "Synthetic", "synthetic.exe", "", "-windowed"}};
  host.Prepare(request);
  const auto ready = WaitFor(host, [number](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(number) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (ready.refusals.count(number)) std::fprintf(stderr, "Prepare refused: %s\n", ready.refusals.at(number).c_str());
  CHECK(!ready.refusals.count(number) && ready.installs.size() == 1);
  CHECK(ready.installs[0].recipe_id == "gog-1900000001-auto" && ready.installs[0].launch_path == "SYNTHETIC.EXE");
  const auto ini = [&](const fs::path& folder) { return Read(folder / "synthetic.cfg"); };
  // Only the key changes; the other lines and the CRLF line ends stay.
  CHECK(ini(root) == "[system]\r\npath=Z:\\data\\playden-games\\gog-1900000001\\data\r\nvolume=7\r\n");
  CHECK(!fs::exists(root / "save"));
  CHECK(move.Logged("gog script app=" + std::to_string(number) + " ini=1 changed=1 skipped=0"));

  // Moved to a USB drive: the next start names the new folder.
  const std::string usb_root = "/mnt/usb0/playden/games/gog-1900000001";
  const auto usb = fixture.root / fs::path(usb_root).relative_path();
  for (const auto& folder : {fixture.root / "mnt", fixture.root / "mnt/usb0", fixture.root / "mnt/usb0/playden",
                             fixture.root / "mnt/usb0/playden/games"}) {
    fs::create_directories(folder);
    CHECK(chmod(folder.c_str(), 0755) == 0);
  }
  RuntimeRelocation relocation;
  relocation.runtime_number = number;
  relocation.to = usb_root;
  relocation.volume_id = "usb0";
  relocation.move_files = [&]() -> std::string {
    std::error_code error;
    if (!fs::exists(usb)) fs::rename(root, usb, error);
    return error ? error.message() : std::string();
  };
  const auto moved = host.Relocate(std::move(relocation), std::chrono::seconds(60));
  if (!moved.message.empty()) std::fprintf(stderr, "Relocate: %s\n", moved.message.c_str());
  CHECK(moved.outcome == RuntimeRelocationResult::Outcome::kDone);
  WaitFor(host, [](const RuntimeSnapshot& s) { return !s.installs.empty() && !s.installs[0].republish_pending; }, 30);
  CHECK(host.Snapshot().installs[0].install_path == usb_root);
  // Play sets it before the title starts, whatever the file says by then.
  Write(usb / "synthetic.cfg", "[system]\r\npath=C:\\elsewhere\r\nvolume=7\r\n", 0644);
  host.Play(number);
  const auto played = WaitFor(host, [number](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(number); }, 30);
  if (played.play_refusals.count(number)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(number).c_str());
  CHECK(played.handoff_ready && host.Handoff());
  CHECK(ini(usb) == "[system]\r\npath=Z:\\mnt\\usb0\\playden\\games\\gog-1900000001\\data\r\nvolume=7\r\n");
  CHECK(!fs::exists(usb / "save") && Read(usb / ".playden-gog/support/1900000001/save/slot.sav") == "install-time-save");
  host.Shutdown();
}

// An Epic game's start config (C:\playden\epic-launch.txt, which epic-launch.exe reads on a Home start) and its program's
// Windows Version follow the publication that names the program: a refused publication leaves both as they were, so
// Home never starts a program the install record doesn't name; a committed one has the new ones.
void EpicLaunchConfigFollowsThePublication() {
  using playden::GameId;
  const auto epic = GameId::Epic("0f8fad5bd9cb469fa16570867728950e");
  Fixture fixture;
  GamesMove move;
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities.push_back(playden::runtime::kKitLauncherMode);
  unsigned uuids = 0;
  auto config = MoveConfig(fixture, kit, &uuids, move);
  GameSettingsRecord saved;
  saved.revision = 1;
  saved.overrides = {{"resolution", "1280x720"}, {"windows_version", "win7"}};
  std::mutex saved_mutex;
  config.settings_record = [&](const GameId&) -> std::optional<GameSettingsRecord> {
    std::lock_guard<std::mutex> lock(saved_mutex);
    return saved;
  };
  // Armed: once the next settings update is requested, its PS5 title folder gets a mode Playden never gives one, so
  // the publication's capture refuses it.
  std::atomic<bool> refuse_next{false};
  std::vector<fs::path> title_folders;
  const auto wired_log = config.log;
  config.log = [&, wired_log](const std::string& line) {
    wired_log(line);
    if (refuse_next && line.rfind("settings update request", 0) == 0 && line.find(" state=0 ") != std::string::npos) {
      refuse_next = false;
      for (const auto& entry : fs::directory_iterator(fixture.root / "data/homebrew"))
        if (entry.path().filename().string().rfind("FAKE78", 0) == 0) CHECK(chmod(entry.path().c_str(), 0775) == 0);
    }
  };
  const std::string console_root = "/data/playden-games/epic-0f8fad5bd9cb469fa16570867728950e";
  const auto root = fixture.root / fs::path(console_root).relative_path();
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(root / "Game.exe", pe, 0644);
  Write(root / "Tools/Editor.exe", pe, 0644);
  playden::installs::EpicRecord record;
  record.build_version = "1.0";
  record.manifest_sha1 = std::string(40, 'a');
  record.namespace_id = "tulip";
  record.catalog_item_id = "0f8fad5bd9cb469fa16570867728950e";
  record.app_name = "Delores";
  Write(root / playden::installs::kInstallRecordName,
        playden::installs::FormatEpicInstallRecord(epic, 4096, 2, "english", record,
                                                   {{"Game.exe", "", "", "Delores"}, {"Tools/Editor.exe", "", "", "Editor"}}),
        0644);
  CHECK(chmod(root.c_str(), 0777) == 0);

  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  const auto number = *host.RuntimeNumberFor(epic);
  RuntimePrepareRequest request{number, console_root, "internal", "Delores (Epic)"};
  request.game = epic;
  request.launches = {{"", "Delores", "Game.exe", "", ""}, {"", "Editor", "Tools/Editor.exe", "", ""}};
  host.Prepare(request);
  const auto ready = WaitFor(host, [number](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(number) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (ready.refusals.count(number)) std::fprintf(stderr, "Prepare refused: %s\n", ready.refusals.at(number).c_str());
  CHECK(!ready.refusals.count(number) && ready.installs.size() == 1);
  const auto prefix = fixture.root / "data/playden/games" / ready.installs[0].install_id / "library/prefixes/game";
  const auto launch_config = prefix / "drive_c/playden/epic-launch.txt";
  const auto staged = prefix / "drive_c/playden/epic-launch.txt.next";
  const auto program = [&] {
    const auto text = Read(launch_config);
    const std::string key = "\nexecutable_rel=";
    const auto at = text.find(key);
    if (at == std::string::npos) return std::string();
    const auto from = at + key.size();
    return text.substr(from, text.find('\n', from) - from);
  };
  CHECK(program() == "Game.exe" && !fs::exists(staged));
  CHECK(Read(prefix / "user.reg").find("[Software\\\\Wine\\\\AppDefaults\\\\Game.exe]") != std::string::npos);

  const auto apply = [&] {
    const auto before = host.Snapshot().maintenance_handled;
    host.Maintain(number, RuntimeMaintenance::kApplySettings);
    return WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60);
  };
  // The player picks the editor; its publication is refused: Home still starts the game as the record names it.
  {
    std::lock_guard<std::mutex> lock(saved_mutex);
    saved.revision = 2;
    saved.overrides["launch_option"] = "launch-2";
  }
  refuse_next = true;
  auto result = apply();
  // The update keeps its journal (recovery_pending): the record still names the game until it is finished.
  CHECK(!result.maintenance.at(number).ok && result.installs[0].recovery_pending);
  CHECK(result.installs[0].launch_entry_id == "launch-1");
  CHECK(program() == "Game.exe" && !fs::exists(staged));
  CHECK(Read(prefix / "user.reg").find("[Software\\\\Wine\\\\AppDefaults\\\\Editor.exe]") == std::string::npos);
  CHECK(move.Logged("epic launch app=" + std::to_string(number) + " staged=dropped"));

  // With the folder as Playden made it, preparing again finishes the interrupted publication: it commits, and both
  // follow it.
  for (const auto& entry : fs::directory_iterator(fixture.root / "data/homebrew"))
    if (entry.path().filename().string().rfind("FAKE78", 0) == 0) CHECK(chmod(entry.path().c_str(), 0755) == 0);
  host.Prepare(request);
  const auto resumed = WaitFor(host, [number](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(number) || (!s.installs.empty() && !s.installs[0].recovery_pending &&
                                                              s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (resumed.refusals.count(number)) std::fprintf(stderr, "Prepare refused: %s\n", resumed.refusals.at(number).c_str());
  CHECK(!resumed.refusals.count(number) && resumed.installs[0].launch_entry_id == "launch-2");
  CHECK(program() == "Tools\\Editor.exe" || program() == "Tools/Editor.exe");
  CHECK(!fs::exists(staged));
  CHECK(Read(prefix / "user.reg").find("[Software\\\\Wine\\\\AppDefaults\\\\Editor.exe]") != std::string::npos);

  // Back to the game, published at once: what was staged for the publication takes effect when it commits.
  {
    std::lock_guard<std::mutex> lock(saved_mutex);
    saved.revision = 3;
    saved.overrides["launch_option"] = "launch-1";
    saved.overrides["windows_version"] = "win81";
  }
  result = apply();
  if (!result.maintenance.at(number).ok) std::fprintf(stderr, "Apply: %s\n", result.maintenance.at(number).message.c_str());
  CHECK(result.maintenance.at(number).ok && result.installs[0].launch_entry_id == "launch-1");
  CHECK(program() == "Game.exe" && !fs::exists(staged));
  CHECK(move.Logged("epic launch app=" + std::to_string(number) + " staged=1"));
  CHECK(move.Logged("epic launch app=" + std::to_string(number) + " committed=1"));
  const auto hive = Read(prefix / "user.reg");
  const auto key = hive.find("[Software\\\\Wine\\\\AppDefaults\\\\Game.exe]");
  CHECK(key != std::string::npos && hive.find("\"Version\"=\"win81\"", key) != std::string::npos);

  // Playden stopped after the publication committed and before its staged config went in place: the record names the
  // game, the live config still the editor. The next preparation puts the game's in place and leaves nothing staged.
  {
    const auto committed = Read(launch_config);
    auto old_text = committed;
    const auto at = old_text.find("\nexecutable_rel=Game.exe\n");
    CHECK(at != std::string::npos);
    old_text.replace(at, 25, "\nexecutable_rel=Tools/Editor.exe\n");
    Write(launch_config, old_text, 0600);
    Write(staged, committed, 0600);
    CHECK(program() == "Tools/Editor.exe");
  }
  host.Prepare(request);
  // Nothing else changed, so the preparation ends as "already prepared"; the config is put right on the way.
  const auto repaired = WaitFor(host, [&](const RuntimeSnapshot& s) {
    return !s.preparing_app && s.refusals.count(number) && program() == "Game.exe";
  }, 60);
  CHECK(repaired.installs[0].launch_entry_id == "launch-1");
  CHECK(program() == "Game.exe" && !fs::exists(staged));
  host.Shutdown();
}

// The game program Playden starts in place of the program Epic lists (launch entry "game": here the one Epic's batch file
// starts, #1442) was never meant to get Epic's sign-in: it starts on its own when the game runs offline, needs no
// ownership token and shows no sign of Epic's online services (Fallout Tactics' BOS.exe stops at "Command Line Options"
// with them, #1451). Epic's own program keeps them, and the Epic sign-in row decides either way.
void EpicGameProgramStartsWithoutSignIn() {
  using playden::GameId;
  struct Case {
    const char* name;
    const char* listed;      // the program Epic lists
    std::string game_extra;  // appended to Game.exe
    bool eos_library;        // the SDK's library in the game folder
    bool ownership_token;
    const char* sign_in;  // the Epic sign-in row, or null for Automatic
    bool given;
    const char* entry;
    bool picked = false;  // the player picked Game.exe in the Program row
  };
  const std::string wide_password = std::string("A\0U\0T\0H\0_\0P\0A\0S\0S\0W\0O\0R\0D\0", 26);
  const std::vector<Case> cases = {
      {"game program, nothing of Epic", "start.cmd", "", false, false, nullptr, false, "game"},
      {"game program naming -epicapp", "start.cmd", "-epicapp=", false, false, nullptr, true, "game"},
      {"game program naming AUTH_PASSWORD as UTF-16", "start.cmd", wide_password, false, false, nullptr, true, "game"},
      {"EOS SDK in the game folder", "start.cmd", "", true, false, nullptr, true, "game"},
      {"ownership token needed", "start.cmd", "", false, true, nullptr, true, "game"},
      {"game program set to Given", "start.cmd", "", false, false, "on", true, "game"},
      {"Epic's own program", "Game.exe", "", false, false, nullptr, true, "launch-1"},
      {"Epic's own program set to Not given", "Game.exe", "", false, false, "off", false, "launch-1"},
      {"a picked program", "start.cmd", "", false, false, nullptr, false, "program", true},
      {"a picked program set to Given", "start.cmd", "", false, false, "on", true, "program", true},
      // A recipe may call an entry "game": the program Epic lists is still Epic's own.
      {"Epic's own program, the only one", "Game.exe", "", false, false, nullptr, true, "launch-1"},
  };
  for (const auto& test : cases) {
    const auto epic = GameId::Epic("025bf6c6f8f54e9ba1853e2a81dfd896");
    Fixture fixture;
    GamesMove move;
    auto kit = SyntheticKit(fixture.root / "kit");
    kit.capabilities.push_back(playden::runtime::kKitLauncherMode);
    unsigned uuids = 0;
    auto config = MoveConfig(fixture, kit, &uuids, move);
    auto saved = std::make_shared<GameSettingsRecord>();
    auto saved_mutex = std::make_shared<std::mutex>();
    saved->revision = 1;
    if (test.sign_in) saved->overrides["epic_sign_in"] = test.sign_in;
    if (test.picked) saved->overrides["launch_option"] = "program", saved->overrides["program"] = "Game.exe";
    config.settings_record = [saved, saved_mutex](const GameId&) -> std::optional<GameSettingsRecord> {
      std::lock_guard<std::mutex> lock(*saved_mutex);
      return *saved;
    };
    const std::string console_root = "/data/playden-games/epic-025bf6c6f8f54e9ba1853e2a81dfd896";
    const auto root = fixture.root / fs::path(console_root).relative_path();
    std::string pe(0x80 + 26, '\0');
    pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
    pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
    Write(root / "Game.exe", pe + test.game_extra, 0644);
    Write(root / "start.cmd", "@echo off\r\nstart \"\" Game.exe\r\n", 0644);
    if (test.eos_library) Write(root / "Engine/Binaries/ThirdParty/EOSSDK/Win32/EOSSDK-Win32-Shipping.dll", "MZ", 0644);
    playden::installs::EpicRecord record;
    record.build_version = "1.0";
    record.manifest_sha1 = std::string(40, 'a');
    record.namespace_id = "tulip";
    record.catalog_item_id = "025bf6c6f8f54e9ba1853e2a81dfd896";
    record.app_name = "Tactics";
    record.can_run_offline = true;
    record.ownership_token = test.ownership_token;
    Write(root / playden::installs::kInstallRecordName,
          playden::installs::FormatEpicInstallRecord(epic, 4096, 2, "english", record, {{test.listed, "", "", "Tactics"}}),
          0644);
    CHECK(chmod(root.c_str(), 0777) == 0);

    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    const auto number = *host.RuntimeNumberFor(epic);
    RuntimePrepareRequest request{number, console_root, "internal", "Tactics (Epic)"};
    request.game = epic;
    request.launches = {{"", "Tactics", test.listed, "", ""}};
    host.Prepare(request);
    const auto ready = WaitFor(host, [number](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(number) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (ready.refusals.count(number)) std::fprintf(stderr, "%s: Prepare refused: %s\n", test.name, ready.refusals.at(number).c_str());
    CHECK(!ready.refusals.count(number) && ready.installs.size() == 1);
    if (ready.installs.empty()) continue;
    const auto data = fixture.root / "data/playden/games" / ready.installs[0].install_id;
    std::string profile;
    for (const auto& entry : fs::directory_iterator(data / "library/profiles"))
      if (entry.path().extension() == ".profile") profile = Read(entry.path());
    const bool names_launcher = profile.find("\\.playden-epic\\epic-launch.exe\n") != std::string::npos;
    const bool names_game = profile.find("\\Game.exe\n") != std::string::npos;
    const bool config_written = fs::exists(data / "library/prefixes/game/drive_c/playden/epic-launch.txt");
    if (ready.installs[0].launch_entry_id != test.entry || names_launcher != test.given || names_game == test.given ||
        config_written != test.given)
      std::fprintf(stderr, "%s: entry=%s launcher=%d game=%d config=%d\n", test.name,
                   ready.installs[0].launch_entry_id.c_str(), names_launcher, names_game, config_written);
    CHECK(ready.installs[0].launch_entry_id == test.entry);
    CHECK(names_launcher == test.given && names_game != test.given);
    CHECK(config_written == test.given);
    if (!test.given) CHECK(move.Logged("epic launch app=" + std::to_string(number) + " entry=" + test.entry + " sign_in=0"));
    const auto prefix = data / "library/prefixes/game";
    if (test.given) {
      // epic-launch.exe starts the program the player or Playden chose.
      const auto text = Read(prefix / "drive_c/playden/epic-launch.txt");
      CHECK(text.find("\nexecutable_rel=Game.exe\n") != std::string::npos);
    }
    if (std::string(test.name) == "game program set to Given") {
      // A title published before Playden told the game program from Epic's: the same settings revision, its profile
      // naming epic-launch.exe. Apply settings publishes it again on its own, and the ownership token left from a run
      // goes.
      {
        std::lock_guard<std::mutex> lock(*saved_mutex);
        saved->overrides.erase("epic_sign_in");
      }
      Write(prefix / "drive_c/playden/epic.ovt", "token", 0600);
      const auto before = host.Snapshot().maintenance_handled;
      host.Maintain(number, RuntimeMaintenance::kApplySettings);
      const auto applied = WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60);
      if (!applied.maintenance.at(number).ok)
        std::fprintf(stderr, "Apply: %s\n", applied.maintenance.at(number).message.c_str());
      CHECK(applied.maintenance.at(number).ok);
      std::string republished;
      for (const auto& entry : fs::directory_iterator(data / "library/profiles"))
        if (entry.path().extension() == ".profile") republished = Read(entry.path());
      CHECK(republished.find("\\.playden-epic\\epic-launch.exe\n") == std::string::npos &&
            republished.find("\\Game.exe\n") != std::string::npos);
      CHECK(move.Logged("settings refresh app=" + std::to_string(number) + " publishes again: the profile from recipe " +
                        ready.installs[0].recipe_id + " differs from the published one (Epic sign-in)"));
      CHECK(!fs::exists(prefix / "drive_c/playden/epic.ovt"));
    }
    host.Shutdown();
  }
}

// An Epic game updated while Ready (its install record names a new build, and the update left its files-changed
// marker) is set up again before it next starts: the next preparation rewrites C:\playden\epic-launch.txt from the
// new record (its deployment ID, and the program a new build names), and the marker goes.
void EpicUpdateRewritesLaunchConfig() {
  using playden::GameId;
  const auto epic = GameId::Epic("0f8fad5bd9cb469fa16570867728950e");
  Fixture fixture;
  GamesMove move;
  auto kit = SyntheticKit(fixture.root / "kit");
  kit.capabilities.push_back(playden::runtime::kKitLauncherMode);
  unsigned uuids = 0;
  auto config = MoveConfig(fixture, kit, &uuids, move);
  const std::string console_root = "/data/playden-games/epic-0f8fad5bd9cb469fa16570867728950e";
  const auto root = fixture.root / fs::path(console_root).relative_path();
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(root / "Game.exe", pe, 0644);
  playden::installs::EpicRecord record;
  record.build_version = "1.0";
  record.manifest_sha1 = std::string(40, 'a');
  record.namespace_id = "tulip";
  record.catalog_item_id = "0f8fad5bd9cb469fa16570867728950e";
  record.app_name = "Delores";
  record.deployment_id = "dep_one";
  Write(root / playden::installs::kInstallRecordName,
        playden::installs::FormatEpicInstallRecord(epic, 4096, 1, "english", record, {{"Game.exe", "", "", "Delores"}}),
        0644);
  CHECK(chmod(root.c_str(), 0777) == 0);

  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  const auto number = *host.RuntimeNumberFor(epic);
  RuntimePrepareRequest request{number, console_root, "internal", "Delores (Epic)"};
  request.game = epic;
  request.launches = {{"", "Delores", "Game.exe", "", ""}};
  const auto prepare = [&] {
    host.Prepare(request);
    const auto done = WaitFor(host, [number](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(number) ||
                                  (!s.installs.empty() && s.installs[0].state == PreparationState::kReady &&
                                   !s.installs[0].files_changed));
    }, 60);
    if (done.refusals.count(number)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(number).c_str());
    CHECK(!done.refusals.count(number) && done.installs.size() == 1);
    return done;
  };
  const auto ready = prepare();
  const auto prefix = fixture.root / "data/playden/games" / ready.installs[0].install_id / "library/prefixes/game";
  const auto launch_config = prefix / "drive_c/playden/epic-launch.txt";
  CHECK(Read(launch_config).find("deployment_id=dep_one\n") != std::string::npos);

  // The update: a new build with a new deployment, the same program, and the marker the apply leaves.
  record.build_version = "2.0";
  record.manifest_sha1 = std::string(40, 'b');
  record.deployment_id = "dep_two";
  Write(root / playden::installs::kInstallRecordName,
        playden::installs::FormatEpicInstallRecord(epic, 4096, 1, "english", record, {{"Game.exe", "", "", "Delores"}}),
        0644);
  Write(root / playden::installs::kFilesChangedName, "v1\n", 0666);
  host.RecheckInstalls();
  CHECK(WaitFor(host, [](const RuntimeSnapshot& s) { return !s.installs.empty() && s.installs[0].files_changed; }, 30)
            .installs[0].files_changed);
  prepare();
  CHECK(Read(launch_config).find("deployment_id=dep_two\n") != std::string::npos);
  CHECK(!fs::exists(root / playden::installs::kFilesChangedName));
  CHECK(move.Logged("files changed app=" + std::to_string(number)));

  // A build whose program moved: the record names the new one, which the next preparation starts.
  Write(root / "Bin/Game2.exe", pe, 0644);
  record.build_version = "3.0";
  record.manifest_sha1 = std::string(40, 'c');
  Write(root / playden::installs::kInstallRecordName,
        playden::installs::FormatEpicInstallRecord(epic, 4096, 2, "english", record,
                                                   {{"Bin/Game2.exe", "Bin", "", "Delores"}}),
        0644);
  Write(root / playden::installs::kFilesChangedName, "v1\n", 0666);
  host.RecheckInstalls();
  CHECK(WaitFor(host, [](const RuntimeSnapshot& s) { return !s.installs.empty() && s.installs[0].files_changed; }, 30)
            .installs[0].files_changed);
  request.launches = {{"", "Delores", "Bin/Game2.exe", "Bin", ""}};
  prepare();
  {
    const auto text = Read(launch_config);
    CHECK(text.find("executable_rel=Bin\\Game2.exe\n") != std::string::npos ||
          text.find("executable_rel=Bin/Game2.exe\n") != std::string::npos);
  }
  host.Shutdown();
}

// Pause all in Queue (#880) holds a GOG game too: a finished GOG install asked to prepare while paused waits in the
// queue without running a GOG step (its goggame-<id>.script's setIni) or writing a record, and Resume all prepares it
// to Ready from its install record's programs.
void PausedQueueHoldsGogPreparation() {
  using playden::GameId;
  const auto gog = GameId::Gog(1900000003);
  Fixture fixture;
  GamesMove move;
  const auto kit = SyntheticKit(fixture.root / "kit");
  unsigned uuids = 0;
  const auto config = MoveConfig(fixture, kit, &uuids, move);
  const std::string console_root = "/data/playden-games/gog-1900000003";
  const auto root = fixture.root / fs::path(console_root).relative_path();
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(root / "game.exe", pe, 0644);
  playden::installs::GogRecord record;
  record.build_id = "1000000000000000301";
  record.products = {1900000003};
  record.language = "en-US";
  record.meta_id = std::string(32, 'c');
  Write(root / playden::installs::kInstallRecordName,
        playden::installs::FormatGogInstallRecord(gog, 4096, 2, "english", record, {{"game.exe", "", "", "Game"}}), 0644);
  Write(root / "goggame-1900000003.script", R"({"actions":[
 {"install":{"action":"setIni","arguments":{"filename":"{app}\\game.cfg","keyName":"path","keyType":"string","keyValue":"{app}","section":"system","utf8":false}},"languages":["*"],"name":"ini"}
],"productId":"1900000003"})", 0644);
  Write(root / "game.cfg", "[system]\r\npath=C:\\GOG Games\\Game\r\n", 0644);
  CHECK(chmod(root.c_str(), 0777) == 0);

  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  const auto number = *host.RuntimeNumberFor(gog);
  host.PausePreparations(true);
  RuntimePrepareRequest request{number, console_root, "internal", "Paused GOG game (GOG)"};
  request.game = gog;
  request.launches = {{"", "Game", "game.exe", "", ""}};
  host.Prepare(request);
  usleep(300000);
  const auto paused = host.Snapshot();
  CHECK(paused.prepares_handled == 0 && !paused.preparing_app && paused.installs.empty());
  CHECK((paused.queued_prepares == std::vector<std::uint32_t>{number}));
  CHECK(!move.Logged("gog script app="));
  CHECK(Read(root / "game.cfg") == "[system]\r\npath=C:\\GOG Games\\Game\r\n");

  host.PausePreparations(false);
  const auto ready = WaitFor(host, [number](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(number) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (ready.refusals.count(number)) std::fprintf(stderr, "Prepare refused: %s\n", ready.refusals.at(number).c_str());
  CHECK(!ready.refusals.count(number) && ready.installs.size() == 1 && ready.queued_prepares.empty());
  CHECK(ready.installs[0].recipe_id == "gog-1900000003-auto" && ready.installs[0].launch_path == "game.exe");
  CHECK(move.Logged("gog script app=" + std::to_string(number) + " ini=1 changed=1"));
  CHECK(Read(root / "game.cfg") == "[system]\r\npath=Z:\\data\\playden-games\\gog-1900000003\r\n");
  host.Shutdown();
}

// A GOG game's setRegistry values go into its bottle as it prepares, with no installscript.vdf: HKLM in system.reg in
// both registry views with `{app}` as the folder's console path, HKCU in user.reg. A recipe's value for the same key
// and name wins; a later action's value replaces an earlier one's; a key with no value and a name Wine's file can't
// hold are skipped and never refuse the start. An unchanged hive is not written again. Back on Playden's own recipe, the
// script's value replaces the one the community recipe wrote on that same start. After a move to a USB drive the next
// start names the new folder.
void GogScriptSetsRegistryAtEachStart() {
  using playden::GameId;
  const auto gog = GameId::Gog(1900000001);
  Fixture fixture;
  GamesMove move;
  const auto kit = SyntheticKit(fixture.root / "kit");
  unsigned uuids = 0;
  auto config = MoveConfig(fixture, kit, &uuids, move);
  RecipeCache cache;
  cache.Wire(config);
  const playden::GameRef game_ref{"gog", "1900000001"};
  CommunityRecipe community;
  community.recipe.id = CommunityRecipeIdFor(game_ref, "reg");
  community.recipe.version = 1;
  community.recipe.name = "Synthetic";
  community.recipe.launch_entries = {{"game", "Synthetic", "SYNTHETIC.EXE", ""}};
  community.recipe.architecture = "pe64";
  community.recipe.graphics = "dxvk";
  community.recipe.registry = {{"Software\\Synthetic Games\\Synthetic", "Language", "\"Recipe\""}};
  community.game = game_ref;
  community.game_name = "Synthetic";
  community.executable = "SYNTHETIC.EXE";
  community.title = "Registry";
  community.status = "works";
  community.tested_kit = "0.12";
  community.author = "Ana";
  const auto revision = cache.Add(SerializeCommunityRecipe(community));
  GameSettingsRecord saved;
  saved.revision = 1;
  ChooseCommunityRecipe(&saved, community.recipe.id, revision, game_ref);
  config.settings_record = [&saved](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
  const std::string console_root = "/data/playden-games/gog-1900000001";
  const auto root = fixture.root / fs::path(console_root).relative_path();
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(root / "SYNTHETIC.EXE", pe, 0644);
  playden::installs::GogRecord record;
  record.build_id = "1000000000000000103";
  record.products = {1900000001};
  record.language = "en-US";
  record.meta_id = std::string(32, 'c');
  Write(root / playden::installs::kInstallRecordName,
        playden::installs::FormatGogInstallRecord(gog, 4096, 2, "english", record, {{"synthetic.exe", "", "", "Synthetic"}}),
        0644);
  // As the DOSBox games' scripts write them, with the HKCU values made up.
  Write(root / "goggame-1900000001.script", R"({"actions":[
 {"install":{"action":"setRegistry","arguments":{"root":"HKEY_LOCAL_MACHINE","subkey":"Software\\GOG.com\\Games\\{productID}","valueData":"{app}\\DOSBox","valueName":"DOSBOXFOLDER","valueType":"String"}},"languages":["*"],"name":"DOSBoxConfigLegacy1"},
 {"install":{"action":"setRegistry","arguments":{"root":"HKEY_LOCAL_MACHINE","subkey":"Software\\GOG.com\\Games\\{productID}","valueData":"first","valueName":"DOSBOXCONF","valueType":"String"}},"languages":["*"],"name":"DOSBoxConfigLegacy2"},
 {"install":{"action":"setRegistry","arguments":{"root":"HKEY_LOCAL_MACHINE","subkey":"SOFTWARE\\GOG.com\\Games\\1900000001","valueData":"dosboxsynthetic","valueName":"dosboxconf","valueType":"string"}},"languages":["*"],"name":"again"},
 {"install":{"action":"setRegistry","arguments":{"root":"HKEY_CURRENT_USER","subkey":"Software\\Synthetic Games\\Synthetic","valueData":"0x10","valueName":"Volume","valueType":"dword"}},"languages":["*"],"name":"volume"},
 {"install":{"action":"setRegistry","arguments":{"root":"HKEY_CURRENT_USER","subkey":"Software\\Synthetic Games\\Synthetic","valueData":"English","valueName":"Language","valueType":"string"}},"languages":["*"],"name":"language"},
 {"install":{"action":"setRegistry","arguments":{"root":"HKEY_CURRENT_USER","subkey":"Software\\Synthetic Games\\Synthetic","valueData":"v","valueName":"a\"b","valueType":"string"}},"languages":["*"],"name":"quote"},
 {"install":{"action":"setRegistry","arguments":{"root":"HKEY_LOCAL_MACHINE","subkey":"Software\\Synthetic Games\\Synthetic Editor"}},"languages":["*"],"name":"keyOnly"}
],"productId":"1900000001"})", 0644);
  CHECK(chmod(root.c_str(), 0777) == 0);

  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  const auto number = *host.RuntimeNumberFor(gog);
  const auto app = std::to_string(number);
  RuntimePrepareRequest request{number, console_root, "internal", "Synthetic GOG game (GOG)"};
  request.game = gog;
  request.launches = {{"", "Synthetic", "synthetic.exe", "", ""}};
  host.Prepare(request);
  const auto ready = WaitFor(host, [number](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(number) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (ready.refusals.count(number)) std::fprintf(stderr, "Prepare refused: %s\n", ready.refusals.at(number).c_str());
  CHECK(!ready.refusals.count(number) && ready.installs.size() == 1);
  CHECK(ready.installs[0].recipe_id == community.recipe.id);
  fs::path prefix;
  for (const auto& entry : fs::directory_iterator(fixture.root / "data/playden/games"))
    if (fs::is_regular_file(entry.path() / "library/prefixes/game/system.reg")) prefix = entry.path() / "library/prefixes/game";
  CHECK(!prefix.empty());
  const auto count = [](const std::string& text, const std::string& part) {
    std::size_t found = 0;
    for (auto at = text.find(part); at != std::string::npos; at = text.find(part, at + 1)) ++found;
    return found;
  };
  // The value under its key's header, in Wine's text form.
  const auto holds = [](const std::string& text, const std::string& key, const std::string& line) {
    const auto header = text.find("\n[" + key + "] ");
    if (header == std::string::npos) return false;
    const auto end = text.find("\n[", header + 1);
    const auto at = text.find("\n" + line + "\n", header);
    return at != std::string::npos && (end == std::string::npos || at < end);
  };
  const auto lines = [&](const std::string& part) {
    std::lock_guard<std::mutex> lock(move.mutex);
    return static_cast<std::size_t>(std::count_if(move.lines.begin(), move.lines.end(), [&](const std::string& line) {
      return line.find(part) != std::string::npos;
    }));
  };
  auto system = Read(prefix / "system.reg");
  auto user = Read(prefix / "user.reg");
  for (const auto* key : {"Software\\\\GOG.com\\\\Games\\\\1900000001", "Software\\\\Wow6432Node\\\\GOG.com\\\\Games\\\\1900000001"}) {
    CHECK(holds(system, key, R"("DOSBOXFOLDER"="Z:\\data\\playden-games\\gog-1900000001\\DOSBox")"));
    CHECK(holds(system, key, R"("dosboxconf"="dosboxsynthetic")"));
  }
  CHECK(count(system, "DOSBOXFOLDER") == 2 && count(system, "first") == 0 && count(system, "Synthetic Editor") == 0);
  CHECK(count(user, "Wow6432Node\\\\Synthetic") == 0);
  CHECK(holds(user, "Software\\\\Synthetic Games\\\\Synthetic", R"("Volume"=dword:00000010)"));
  CHECK(holds(user, "Software\\\\Synthetic Games\\\\Synthetic", R"("Language"="Recipe")"));
  CHECK(count(user, "English") == 0 && count(user, "a\"b") == 0);
  CHECK(move.Logged("gog registry app=" + app + " values=4 skipped=2 recipe=1"));
  // The script step counts no setRegistry.
  CHECK(move.Logged("gog script app=" + app + " ini=0 changed=0 skipped=0"));

  // Prepared again with nothing changed: the hives are left alone.
  struct stat before {};
  CHECK(::stat((prefix / "system.reg").c_str(), &before) == 0);
  struct stat user_before {};
  CHECK(::stat((prefix / "user.reg").c_str(), &user_before) == 0);
  const auto runs = lines("gog registry app=" + app + " ");
  fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
  const auto handled = host.Snapshot().maintenance_handled;
  host.Maintain(number, RuntimeMaintenance::kApplySettings);
  const auto applied = WaitFor(host, [handled](const RuntimeSnapshot& s) { return s.maintenance_handled > handled; }, 60);
  if (!applied.maintenance.at(number).ok) std::fprintf(stderr, "apply: %s\n", applied.maintenance.at(number).message.c_str());
  CHECK(applied.maintenance.at(number).ok);
  CHECK(lines("gog registry app=" + app + " ") > runs);
  struct stat after {};
  CHECK(::stat((prefix / "system.reg").c_str(), &after) == 0);
  CHECK(after.st_ino == before.st_ino && after.st_mtime == before.st_mtime);
  // The recipe's value is left to the recipe: user.reg isn't written back and forth either.
  struct stat user_after {};
  CHECK(::stat((prefix / "user.reg").c_str(), &user_after) == 0);
  CHECK(user_after.st_ino == user_before.st_ino && user_after.st_mtime == user_before.st_mtime);
  CHECK(Read(prefix / "system.reg") == system && Read(prefix / "user.reg") == user);

  // Back to Playden's own recipe, which sets no registry value: the recipe step removes the value the community recipe
  // wrote, and the script's value is in its place on that same start, not only on the next one.
  ChoosePreset(&saved, "");
  ++saved.revision;
  const auto switched_handled = host.Snapshot().maintenance_handled;
  host.Maintain(number, RuntimeMaintenance::kApplySettings);
  const auto switched =
      WaitFor(host, [switched_handled](const RuntimeSnapshot& s) { return s.maintenance_handled > switched_handled; }, 60);
  if (!switched.maintenance.at(number).ok) std::fprintf(stderr, "apply: %s\n", switched.maintenance.at(number).message.c_str());
  CHECK(switched.maintenance.at(number).ok && switched.installs[0].recipe_id == "gog-1900000001-auto");
  CHECK(lines("recipe registry app=" + app + " recipe=gog-1900000001-auto values=0 removed=1") == 1);
  user = Read(prefix / "user.reg");
  CHECK(holds(user, "Software\\\\Synthetic Games\\\\Synthetic", R"("Language"="English")"));
  CHECK(count(user, "Recipe") == 0 && holds(user, "Software\\\\Synthetic Games\\\\Synthetic", R"("Volume"=dword:00000010)"));
  CHECK(move.Logged("gog registry app=" + app + " values=5 skipped=2"));

  // Moved to a USB drive: the next start names the new folder.
  const std::string usb_root = "/mnt/usb0/playden/games/gog-1900000001";
  const auto usb = fixture.root / fs::path(usb_root).relative_path();
  for (const auto& folder : {fixture.root / "mnt", fixture.root / "mnt/usb0", fixture.root / "mnt/usb0/playden",
                             fixture.root / "mnt/usb0/playden/games"}) {
    fs::create_directories(folder);
    CHECK(chmod(folder.c_str(), 0755) == 0);
  }
  RuntimeRelocation relocation;
  relocation.runtime_number = number;
  relocation.to = usb_root;
  relocation.volume_id = "usb0";
  relocation.move_files = [&]() -> std::string {
    std::error_code error;
    if (!fs::exists(usb)) fs::rename(root, usb, error);
    return error ? error.message() : std::string();
  };
  const auto moved = host.Relocate(std::move(relocation), std::chrono::seconds(60));
  if (!moved.message.empty()) std::fprintf(stderr, "Relocate: %s\n", moved.message.c_str());
  CHECK(moved.outcome == RuntimeRelocationResult::Outcome::kDone);
  WaitFor(host, [](const RuntimeSnapshot& s) { return !s.installs.empty() && !s.installs[0].republish_pending; }, 30);
  host.Play(number);
  const auto played = WaitFor(host, [number](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(number); }, 30);
  if (played.play_refusals.count(number)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(number).c_str());
  CHECK(played.handoff_ready && host.Handoff());
  system = Read(prefix / "system.reg");
  for (const auto* key : {"Software\\\\GOG.com\\\\Games\\\\1900000001", "Software\\\\Wow6432Node\\\\GOG.com\\\\Games\\\\1900000001"})
    CHECK(holds(system, key, R"("DOSBOXFOLDER"="Z:\\mnt\\usb0\\playden\\games\\gog-1900000001\\DOSBox")"));
  CHECK(count(system, "playden-games") == 0);
  CHECK(holds(Read(prefix / "user.reg"), "Software\\\\Synthetic Games\\\\Synthetic", R"("Language"="English")"));

  // No redist.list (no redistributables): the redist step says nothing.
  CHECK(lines("gog redist app=") == 0);
  host.Shutdown();
}

// An EA game Playden installed gets what EA's installer (Touchup) writes, as it prepares: its installerdata.xml's key in
// both registry views, with the folder as Wine sees it (a trailing backslash) and the install record's language. A
// language change (the record's locale) is written at the next start. The EA pack's ini gets the same language
// (${locale}), so the pack's answers to the game name it too (#1502).
void EaInstallWritesTouchupRegistry() {
  using playden::GameId;
  const auto ea_game = GameId::Ea("1039093");
  Fixture fixture;
  GamesMove move;
  const auto kit = SyntheticKit(fixture.root / "kit");
  unsigned uuids = 0;
  auto config = MoveConfig(fixture, kit, &uuids, move);
  const auto pack = fixture.root / "ea-pack";
  Write(pack / "stage.json", R"({ "version": 1,
  "titles": { "1237970": { "arch": "x64", "args": "", "program": "Game.exe",
                           "vars": { "content_ids": "1002001,1039093", "title": "Titanfall 2" } } },
  "files": [ { "source": "wintrust.dll", "target": "wintrust.dll" } ],
  "ini": { "target": "pdea.ini", "lines": ["content_ids=${title.content_ids}", "locale=${locale}"] }
})", 0644);
  Write(pack / "wintrust.dll", "stand-in", 0644);
  config.publisher_release = [pack](Publisher publisher) {
    if (publisher != Publisher::kEA) return PublisherReleaseResult{false, {}, "no pack"};
    return PublisherReleaseResult{true, pack.string(), {}};
  };
  const std::string console_root = "/data/playden-games/ea-1039093";
  const auto root = fixture.root / fs::path(console_root).relative_path();
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(root / "Game.exe", pe, 0644);
  fs::create_directories(root / "__installer");  // found without case
  Write(root / "__installer/InstallerData.xml", R"(<?xml version="1.0" encoding="utf-8"?>
<DiPManifest version="4.0">
  <contentIDs><contentID>1002001</contentID><contentID>1039093</contentID></contentIDs>
  <runtime><launcher><filePath>[HKEY_LOCAL_MACHINE\SOFTWARE\Synthetic\Game\Install Dir]Game.exe</filePath></launcher></runtime>
  <locales>en_US,fr_FR</locales>
</DiPManifest>
)", 0644);
  // A Touchup.dat naming another key: the manifest's key wins.
  Write(root / "__installer/Touchup.dat", playden::ea::test::TouchupData("Other", "Game"), 0644);
  const auto write_record = [&](const std::string& locale, const std::string& language) {
    playden::installs::EaRecord record;
    record.offer_id = "Origin.OFR.50.0001452";
    record.build_id = "build-1";
    record.version = "1.0";
    record.locale = locale;
    record.content_ids = {"1039093"};
    Write(root / playden::installs::kInstallRecordName,
          playden::installs::FormatEaInstallRecord(ea_game, 4096, 2, language, record, {{"Game.exe", "", "", "Game"}}),
          0644);
  };
  write_record("fr_FR", "french");
  CHECK(chmod(root.c_str(), 0777) == 0);

  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  const auto number = *host.RuntimeNumberFor(ea_game);
  const auto app = std::to_string(number);
  RuntimePrepareRequest request{number, console_root, "internal", "Synthetic EA game (EA)"};
  request.game = ea_game;
  request.launches = {{"", "Game", "Game.exe", "", ""}};
  host.Prepare(request);
  const auto ready = WaitFor(host, [number](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(number) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (ready.refusals.count(number)) std::fprintf(stderr, "Prepare refused: %s\n", ready.refusals.at(number).c_str());
  CHECK(!ready.refusals.count(number) && ready.installs.size() == 1);
  fs::path prefix;
  for (const auto& entry : fs::directory_iterator(fixture.root / "data/playden/games"))
    if (fs::is_regular_file(entry.path() / "library/prefixes/game/system.reg")) prefix = entry.path() / "library/prefixes/game";
  CHECK(!prefix.empty());
  const auto holds = [](const std::string& text, const std::string& key, const std::string& line) {
    const auto header = text.find("\n[" + key + "] ");
    if (header == std::string::npos) return false;
    const auto end = text.find("\n[", header + 1);
    const auto at = text.find("\n" + line + "\n", header);
    return at != std::string::npos && (end == std::string::npos || at < end);
  };
  auto system = Read(prefix / "system.reg");
  for (const auto* key : {"SOFTWARE\\\\Synthetic\\\\Game", "Software\\\\Wow6432Node\\\\Synthetic\\\\Game"}) {
    CHECK(holds(system, key, R"("Install Dir"="Z:\\data\\playden-games\\ea-1039093\\")"));
    CHECK(holds(system, key, R"("Locale"="fr_FR")"));
  }
  CHECK(system.find("Other") == std::string::npos);
  CHECK(move.Logged("ea registry app=" + app + " values=2 locale=fr_FR"));
  // The ID the player owns goes before the pack's first one.
  CHECK(Read(root / "pdea.ini") == "content_ids=1039093,1002001\r\nlocale=fr_FR\r\n");
  CHECK(move.Logged("publisher stage app=" + app + " publisher=ea locale=fr_FR changed="));

  // The language changed to English: the next start says so.
  write_record("en_US", "english");
  fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
  const auto handled = host.Snapshot().maintenance_handled;
  host.Maintain(number, RuntimeMaintenance::kApplySettings);
  const auto applied = WaitFor(host, [handled](const RuntimeSnapshot& s) { return s.maintenance_handled > handled; }, 60);
  if (!applied.maintenance.at(number).ok) std::fprintf(stderr, "apply: %s\n", applied.maintenance.at(number).message.c_str());
  CHECK(applied.maintenance.at(number).ok);
  system = Read(prefix / "system.reg");
  for (const auto* key : {"SOFTWARE\\\\Synthetic\\\\Game", "Software\\\\Wow6432Node\\\\Synthetic\\\\Game"})
    CHECK(holds(system, key, R"("Locale"="en_US")"));
  CHECK(system.find("fr_FR") == std::string::npos);
  CHECK(Read(root / "pdea.ini") == "content_ids=1039093,1002001\r\nlocale=en_US\r\n");

  // A record without a language (or one that isn't a language code) leaves ${locale} empty: the pack keeps English.
  write_record("fr FR\"", "french");
  const auto again = host.Snapshot().maintenance_handled;
  host.Maintain(number, RuntimeMaintenance::kApplySettings);
  const auto blank = WaitFor(host, [again](const RuntimeSnapshot& s) { return s.maintenance_handled > again; }, 60);
  CHECK(blank.maintenance.at(number).ok);
  CHECK(Read(root / "pdea.ini") == "content_ids=1039093,1002001\r\nlocale=\r\n");
  host.Shutdown();
}

// An older EA game whose installerdata.xml names no registry key (Dead Space 2, Bejeweled 3) gets the key its
// __Installer/Touchup.dat names, found without case, with the same values in both registry views. Without one,
// nothing is written.
void EaOlderInstallWritesTouchupDataRegistry() {
  using playden::GameId;
  const auto ea_game = GameId::Ea("1002974");
  Fixture fixture;
  GamesMove move;
  const auto kit = SyntheticKit(fixture.root / "kit");
  unsigned uuids = 0;
  auto config = MoveConfig(fixture, kit, &uuids, move);
  const auto pack = fixture.root / "ea-pack";
  Write(pack / "stage.json", R"({ "version": 1, "titles": {},
  "files": [ { "source": "wintrust.dll", "target": "wintrust.dll" } ] })", 0644);
  Write(pack / "wintrust.dll", "stand-in", 0644);
  config.publisher_release = [pack](Publisher publisher) {
    if (publisher != Publisher::kEA) return PublisherReleaseResult{false, {}, "no pack"};
    return PublisherReleaseResult{true, pack.string(), {}};
  };
  const std::string console_root = "/data/playden-games/ea-1002974";
  const auto root = fixture.root / fs::path(console_root).relative_path();
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(root / "Game.exe", pe, 0644);
  fs::create_directories(root / "__Installer");
  Write(root / "__Installer/installerdata.xml", R"(<?xml version="1.0" encoding="utf-8"?>
<game gameVersion="1.0.941.0" manifestVersion="2.1">
  <contentIDs><contentID>1002974</contentID></contentIDs>
  <metadata>
    <localeInfo locale="en_US"><title>Synthetic Game</title></localeInfo>
    <localeInfo locale="fr_FR"><title>Synthetic Game</title></localeInfo>
  </metadata>
  <executable><filePath>/__Installer/touchup.exe</filePath></executable>
</game>
)", 0644);
  Write(root / "__Installer/TOUCHUP.DAT", playden::ea::test::TouchupData("EA Games", "Synthetic Game",
        {playden::ea::test::FolderFunction("SOFTWARE\\EA Games\\Synthetic Game", "Path", {"en_US", "fr_FR"})}), 0644);
  playden::installs::EaRecord record;
  record.offer_id = "OFB-EAST:55619";
  record.build_id = "build-1";
  record.version = "1.0.941.0";
  record.locale = "fr_FR";
  record.content_ids = {"1002974"};
  Write(root / playden::installs::kInstallRecordName,
        playden::installs::FormatEaInstallRecord(ea_game, 4096, 2, "french", record, {{"Game.exe", "", "", "Game"}}),
        0644);
  CHECK(chmod(root.c_str(), 0777) == 0);

  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  const auto number = *host.RuntimeNumberFor(ea_game);
  const auto app = std::to_string(number);
  RuntimePrepareRequest request{number, console_root, "internal", "Synthetic Game (EA)"};
  request.game = ea_game;
  request.launches = {{"", "Game", "Game.exe", "", ""}};
  host.Prepare(request);
  const auto ready = WaitFor(host, [number](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(number) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (ready.refusals.count(number)) std::fprintf(stderr, "Prepare refused: %s\n", ready.refusals.at(number).c_str());
  CHECK(!ready.refusals.count(number) && ready.installs.size() == 1);
  fs::path prefix;
  for (const auto& entry : fs::directory_iterator(fixture.root / "data/playden/games"))
    if (fs::is_regular_file(entry.path() / "library/prefixes/game/system.reg")) prefix = entry.path() / "library/prefixes/game";
  CHECK(!prefix.empty());
  const auto holds = [](const std::string& text, const std::string& key, const std::string& line) {
    const auto header = text.find("\n[" + key + "] ");
    if (header == std::string::npos) return false;
    const auto end = text.find("\n[", header + 1);
    const auto at = text.find("\n" + line + "\n", header);
    return at != std::string::npos && (end == std::string::npos || at < end);
  };
  const auto system = Read(prefix / "system.reg");
  for (const auto* key : {"SOFTWARE\\\\EA Games\\\\Synthetic Game", "Software\\\\Wow6432Node\\\\EA Games\\\\Synthetic Game"}) {
    CHECK(holds(system, key, R"("Install Dir"="Z:\\data\\playden-games\\ea-1002974\\")"));
    CHECK(holds(system, key, R"("Path"="Z:\\data\\playden-games\\ea-1002974\\")"));
    CHECK(holds(system, key, R"("Locale"="fr_FR")"));
  }
  CHECK(move.Logged("ea registry app=" + app + " key=touchup values=3 locale=fr_FR"));

  // No Touchup.dat: no key, as before.
  fs::remove(root / "__Installer/TOUCHUP.DAT");
  fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
  const auto handled = host.Snapshot().maintenance_handled;
  host.Maintain(number, RuntimeMaintenance::kApplySettings);
  const auto applied = WaitFor(host, [handled](const RuntimeSnapshot& s) { return s.maintenance_handled > handled; }, 60);
  CHECK(applied.maintenance.at(number).ok);
  CHECK(move.Logged("ea registry app=" + app + " key=none"));
  host.Shutdown();
}

// A GOG game's redistributables install into its bottle as it prepares, from its redist.list and the packages
// downloaded into .playden-gog/redist/, with no installscript.vdf, no GOG session and no network: a Windows Installer
// package and a Burn bundle's package install once; DirectX's setup, which Wine provides, is skipped without a log line
// (Steam's filter); a dependency the list says Play can't run gets one not-run line. Its script's setRegistry values
// go in on the same start, after the packages, so a package's own value for the same name doesn't stay.
void GogRedistInstallsAtPlay() {
  using playden::GameId;
  namespace msi = playden::test::msi;
  const auto gog = GameId::Gog(1900000002);
  Fixture fixture;
  GamesMove move;
  const auto kit = SyntheticKit(fixture.root / "kit");
  unsigned uuids = 0;
  const auto config = MoveConfig(fixture, kit, &uuids, move);
  const std::string console_root = "/data/playden-games/gog-1900000002";
  const auto root = fixture.root / fs::path(console_root).relative_path();
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(root / "Game.exe", pe, 0644);
  playden::installs::GogRecord record;
  record.build_id = "1000000000000000102";
  record.products = {1900000002};
  record.language = "en-US";
  record.meta_id = std::string(32, 'b');
  Write(root / playden::installs::kInstallRecordName,
        playden::installs::FormatGogInstallRecord(gog, 4096, 2, "english", record, {{"game.exe", "", "", "Game"}}), 0644);
  Write(root / ".playden-gog/redist/XNA/xnafx40_redist.msi", msi::RuntimePackage("XNA Runtime", {{"xna.dll", "XNA-DLL"}}), 0644);
  // Compressed as real bundles are: only the Burn path finds its package.
  const auto bundle = msi::RuntimeBundle({{"DesktopRuntime", msi::RuntimePackage("dotnet", {{"hostfxr.dll", "FXR"}})}}, true);
  Write(root / ".playden-gog/redist/DOTNET8/windowsdesktop-runtime-8.0-win-x64.exe", bundle, 0644);
  Write(root / ".playden-gog/redist/DirectX/DXSETUP.exe", "MZ-not-a-real-setup", 0644);
  Write(root / "goggame-1900000002.script", R"({"actions":[
 {"install":{"action":"setRegistry","arguments":{"root":"HKEY_LOCAL_MACHINE","subkey":"Software\\GOG.com\\Games\\{productID}","valueData":"{app}","valueName":"PATH","valueType":"string"}},"languages":["*"],"name":"path"},
 {"install":{"action":"setRegistry","arguments":{"root":"HKEY_CURRENT_USER","subkey":"Software\\Redist Games\\Game","valueData":"3","valueName":"Runs","valueType":"dword"}},"languages":["*"],"name":"runs"}
],"productId":"1900000002"})", 0644);
  const auto package = [](const char* id, const char* program, const char* arguments) {
    playden::gog::RedistEntry entry;
    entry.id = id;
    entry.package = true;
    entry.program = program;
    entry.arguments = arguments;
    return entry;
  };
  playden::gog::RedistEntry physx;
  physx.id = "PhysX";
  physx.skip = playden::gog::RedistSkip::kNoProgram;
  CHECK(playden::gog::WriteRedistList(root.string(),
                                      {package("XNA40", ".playden-gog/redist/XNA/xnafx40_redist.msi", "/quiet"),
                                       package("DOTNET8", ".playden-gog/redist/DOTNET8/windowsdesktop-runtime-8.0-win-x64.exe",
                                               "/install /quiet /norestart"),
                                       package("DirectX", ".playden-gog/redist/DirectX/DXSETUP.exe", "/silent"), physx}) == 0);
  CHECK(chmod(root.c_str(), 0777) == 0);

  RuntimeHost host(config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  const auto number = *host.RuntimeNumberFor(gog);
  const auto app = std::to_string(number);
  RuntimePrepareRequest request{number, console_root, "internal", "Redist GOG game (GOG)"};
  request.game = gog;
  request.launches = {{"", "Game", "game.exe", "", ""}};
  host.Prepare(request);
  const auto ready = WaitFor(host, [number](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(number) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (ready.refusals.count(number)) std::fprintf(stderr, "Prepare refused: %s\n", ready.refusals.at(number).c_str());
  CHECK(!ready.refusals.count(number) && ready.installs.size() == 1);
  fs::path prefix;
  for (const auto& entry : fs::directory_iterator(fixture.root / "data/playden/games"))
    if (fs::is_regular_file(entry.path() / "library/prefixes/game/system.reg")) prefix = entry.path() / "library/prefixes/game";
  CHECK(!prefix.empty());
  CHECK(Read(prefix / "drive_c/Program Files (x86)/XNA Runtime/xna.dll") == "XNA-DLL");
  CHECK(Read(prefix / "drive_c/Program Files (x86)/dotnet/hostfxr.dll") == "FXR");
  const auto recorded = Read(prefix / ".playden-redist");
  CHECK(recorded.find(" .playden-gog/redist/XNA/xnafx40_redist.msi\n") != std::string::npos);
  CHECK(recorded.find(" .playden-gog/redist/DOTNET8/windowsdesktop-runtime-8.0-win-x64.exe\n") != std::string::npos);
  const auto lines = [&](const std::string& part) {
    std::lock_guard<std::mutex> lock(move.mutex);
    return static_cast<std::size_t>(std::count_if(move.lines.begin(), move.lines.end(), [&](const std::string& line) {
      return line.find(part) != std::string::npos;
    }));
  };
  CHECK(move.Logged("redist app=" + app + " script=gog name=XNA40 result=installed detail=.playden-gog/redist/XNA/xnafx40_redist.msi files=1"));
  CHECK(move.Logged("redist app=" + app + " script=gog name=DOTNET8 result=installed detail=.playden-gog/redist/DOTNET8/"
                    "windowsdesktop-runtime-8.0-win-x64.exe (DesktopRuntime) files=1"));
  CHECK(move.Logged("redist app=" + app + " script=gog name=PhysX result=not-run detail=no_program"));
  CHECK(lines("name=DirectX") == 0 && lines("DXSETUP") == 0 && lines("result=failed") == 0);
  CHECK(lines("gog redist app=") == 0);
  CHECK(lines("result=installed") == 2);
  const auto skipped = lines("name=PhysX result=not-run");
  // The script's values, in the same start: both registry views for HKLM, `{app}` as Wine sees the folder.
  const auto system = Read(prefix / "system.reg");
  for (const auto* key : {"[Software\\\\GOG.com\\\\Games\\\\1900000002]", "[Software\\\\Wow6432Node\\\\GOG.com\\\\Games\\\\1900000002]"}) {
    const auto header = system.find(key);
    CHECK(header != std::string::npos &&
          system.find(R"("PATH"="Z:\\data\\playden-games\\gog-1900000002")", header) != std::string::npos);
  }
  CHECK(Read(prefix / "user.reg").find(R"("Runs"=dword:00000003)") != std::string::npos);
  CHECK(move.Logged("gog registry app=" + app + " values=2 skipped=0"));
  {
    // The packages first, then the script's values.
    std::lock_guard<std::mutex> lock(move.mutex);
    const auto at = [&](const std::string& prefix) {
      return std::find_if(move.lines.begin(), move.lines.end(), [&](const std::string& line) { return line.rfind(prefix, 0) == 0; });
    };
    const auto registry = at("gog registry app=" + app + " ");
    CHECK(registry != move.lines.end() && at("redist app=" + app + " script=gog name=DOTNET8 result=installed") < registry);
  }

  // The next start installs nothing again.
  host.Play(number);
  const auto played = WaitFor(host, [number](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(number); }, 30);
  if (played.play_refusals.count(number)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(number).c_str());
  CHECK(played.handoff_ready && host.Handoff());
  // The step ran again (the list's not-run line once more), and found both packages installed.
  CHECK(lines("name=PhysX result=not-run") > skipped);
  CHECK(lines("result=installed") == 2 && Read(prefix / ".playden-redist") == recorded && lines("result=failed") == 0);
  host.Shutdown();
}

namespace {
// A made-up publisher pack release for a game detected as Rockstar's: its stage manifest lists
// the HL2 fixture's app id (or not), with a helper, a proxy that keeps the game's original, an
// ini using the runtime and a status file.
std::string PublisherManifest(const std::string& app, const std::string& title_keys = "") {
  return R"({
  "version": 1,
  "account": {
    "name": "Example Publisher",
    "display_fields": ["name"],
    "stage_fields": ["token"],
    "stage_pattern": { "charset": "base64", "min": 8, "max": 64 },
    "max_bytes": 4096
  },
  "signin": { "page": "page/index.html" },
  "runtime": {
    "label": "Example Runtime",
    "installers": ["Redist/Example-Setup.exe"],
    "version_file": "x86/runtime.dll",
    "folders": { "x86": "x86" }
  },
  "titles": { ")" + app + R"(": { "arch": "x86", "args": "-example")" + title_keys + R"( } },
  "files": [
    { "source": "proxy32.dll", "target": "proxy.dll", "keep_original": "proxy_real.dll", "arch": "x86" },
    { "source": "helper.dll", "target": "helper.dll" }
  ],
  "ini": { "target": "helper.ini", "lines": ["args=${title.args}", "root=${runtime}\\x86"] },
  "credential_file": "credential.txt",
  "status": { "file": ".examplepub/status", "expired": "state=stale", "missing": "state=none" }
})";
}

struct PublisherFixture {
  Fixture fixture;
  RuntimeHostConfig config;
  RuntimeKit kit;
  fs::path pack, title, accounts;
  std::shared_ptr<std::vector<std::string>> log = std::make_shared<std::vector<std::string>>();
  std::shared_ptr<std::mutex> log_mutex = std::make_shared<std::mutex>();
  std::shared_ptr<std::vector<std::string>> notices = std::make_shared<std::vector<std::string>>();
  std::shared_ptr<int> releases = std::make_shared<int>(0);
  std::vector<std::pair<std::string, std::vector<std::string>>> launches;
  unsigned uuids = 0;
  RuntimeHost* host = nullptr;  // set once the test made it, for the runtime hook
  std::string seen_step;
  std::string runtime_pack;  // the pack the runtime hook was last asked for

  explicit PublisherFixture(const std::string& listed_app = "220", bool rockstar = true) {
    config = fixture.Config();
    config.host_namespace_prefix = fixture.root;
    config.session_data_root = fixture.root / "data";
    config.package_paths.console_data_root = "/data";
    config.package_paths.host_data_root = fixture.root / "data";
    config.package_operations.hash_file = HashArtifactFile;
    config.package_operations.hash_bytes = HashArtifactBytes;
    config.package_operations.free_space_unverifiable = true;
    config.package_operations.validate_bottle = [](const fs::path& bottle) {
      return fs::is_regular_file(bottle / "system.reg") && fs::is_regular_file(bottle / "user.reg");
    };
    kit = SyntheticKit(fixture.root / "kit");
    config.admit_kit = [kit = kit](std::string*) { return std::optional<RuntimeKit>(kit); };
    config.uuid = [this]() -> std::optional<std::string> {
      ++uuids; return std::string("00000000-0000-4000-8000-00000000000") + std::to_string(uuids);
    };
    config.unix_time = [] { return std::int64_t{1760000000}; };
    config.launch_title = [this](const std::string& title, const std::vector<std::string>& arguments) {
      launches.emplace_back(title, arguments);
      return TitleResult{true, 0, "launch"};
    };
    config.log = [log = log, mutex = log_mutex](const std::string& line) {
      std::lock_guard<std::mutex> lock(*mutex);
      log->push_back(line);
    };
    config.system_notification = [notices = notices, mutex = log_mutex](const std::string& text) {
      std::lock_guard<std::mutex> lock(*mutex);
      notices->push_back(text);
    };
    const auto game = fixture.root / "data/homebrew/FAKE77031/games/220";
    Write(game / "hl2.exe", "existing-game", 0644);
    title = game / "Title";
    if (rockstar) Write(title / "title.rgl", "RGLM-example", 0644);
    else Write(game / "steam_api.dll", "MZ", 0644);  // no publisher launcher
    Write(title / "proxy.dll", "game-proxy", 0644);
    pack = fixture.root / "pack";
    Write(pack / "stage.json", PublisherManifest(listed_app), 0644);
    Write(pack / "proxy32.dll", "proxy-32", 0644);
    Write(pack / "helper.dll", "helper", 0644);
    Write(pack / "page/index.html", "<html></html>", 0644);
    config.publisher_release = [pack = pack, releases = releases](Publisher publisher) {
      // Startup looks for every publisher's pack: this fixture has Rockstar's only.
      if (publisher != Publisher::kRockstar) return PublisherReleaseResult{false, {}, "no pack"};
      ++*releases;
      return PublisherReleaseResult{true, pack.string(), {}};
    };
    config.ensure_publisher_runtime = [this, root = fixture.root](const PublisherRuntimeSpec& spec,
                                                                  const std::string& install, Publisher,
                                                                  const PublisherRuntimeHolder& holder) {
      CHECK(spec.label == "Example Runtime");
      // The game keeps its version while the pack it starts with stays the same.
      CHECK(holder.game == "220" && !holder.pack.empty());
      runtime_pack = holder.pack;
      CHECK(install == (root / "data/homebrew/FAKE77031/games/220").string());
      // The game page names this step while it runs.
      if (host) {
        const auto now = host->Snapshot();
        seen_step = now.work_step + "/" + (now.work_app ? std::to_string(*now.work_app) : std::string("-"));
      }
      return playden::homebrew::PublisherRuntimeResult{true, (root / "data/playden/publisher-work/runtime/rockstar/1.0").string(), {}};
    };
    accounts = fixture.root / "data/steam-state";
    config.publisher_account_root = accounts;
  }
  std::vector<std::string> Notices() const {
    std::lock_guard<std::mutex> lock(*log_mutex);
    return *notices;
  }
  bool Logged(const std::string& text) const {
    std::lock_guard<std::mutex> lock(*log_mutex);
    return std::any_of(log->begin(), log->end(), [&](const std::string& line) { return line.find(text) != std::string::npos; });
  }
  void PrepareReady(RuntimeHost& host) {
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(Hl2());
    WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && !s.installs.empty() && s.installs[0].state == PreparationState::kReady;
    }, 60);
  }
  RuntimeSnapshot PlayHandled(RuntimeHost& host, bool untested_seen = false) {
    const auto handled = host.Snapshot().plays_handled;
    host.Play(220, {}, {}, untested_seen);
    return WaitFor(host, [handled](const RuntimeSnapshot& s) { return s.plays_handled > handled; }, 30);
  }
};

unsigned FileMode(const fs::path& path) {
  struct stat info{};
  CHECK(lstat(path.c_str(), &info) == 0);
  return info.st_mode & 07777;
}
}  // namespace

// A pack with a refresh recipe: Play renews a sign-in older than before_launch_minutes and places the renewed
// credential; a check (a game's details page) that the server refuses marks the account expired and takes the
// credential out of the game's folder; the worker renews on its own once every_hours have passed.
struct RenewalServer {
  std::mutex mutex;
  int calls = 0;
  std::string cookie;  // the last Cookie header sent
  long status = 200;
  std::string token = "bmV3dG9rZW4xMjM=";
  std::string access = "access-2";
};

void PlaceRenewalRecipe(PublisherFixture& f, std::shared_ptr<RenewalServer> server,
                        std::shared_ptr<std::atomic<std::int64_t>> clock) {
  auto manifest = PublisherManifest("220");
  const std::string signin = R"("signin": { "page": "page/index.html" },)";
  const auto at = manifest.find(signin);
  CHECK(at != std::string::npos);
  manifest.insert(at + signin.size(), R"(
  "refresh": { "url": "https://accounts.example.test/renew", "headers": { "X-Kind": "renew" },
               "cookies": { "Access": "Session.Access" }, "fields": ["token"], "ok_field": "ok",
               "expired_statuses": [401], "every_hours": 20, "before_launch_minutes": 30 },)");
  Write(f.pack / "stage.json", manifest, 0644);
  f.config.unix_time = [clock] { return clock->load(); };
  f.config.publisher_refresh = [server](const PublisherRefreshRequest& request) {
    std::lock_guard<std::mutex> lock(server->mutex);
    ++server->calls;
    CHECK(request.url == "https://accounts.example.test/renew");
    for (const auto& [name, value] : request.headers)
      if (name == "Cookie") server->cookie = value;
    PublisherRefreshAnswer answer;
    answer.reached = true;
    answer.status = server->status;
    answer.headers = {{"Set-Cookie", "Access=" + server->access + "; secure"}};
    answer.body = R"({"ok":true,"token":")" + server->token + R"("})";
    return answer;
  };
}

const char* kRenewableSignIn = R"({"token":"c2VjcmV0dG9rZW4=","name":"Player","Session":{"Access":"access-1"}})";

// A status file as a launcher writes it an hour after a sign-in made now: a sign-in that old, refused, is expired.
void AgeStatusAnHour(const fs::path& status) {
  const struct timeval times[2] = {{::time(nullptr) + 3600, 0}, {::time(nullptr) + 3600, 0}};
  CHECK(::utimes(status.c_str(), times) == 0);
}

// A pack with a sign-in exchange: a token pasted from the publisher's page becomes a sign-in on the console. A paste
// the exchange refuses is never stored as it is, even when it holds a stage field; a sign-in copied from Playden for
// Mac (holding the long-lived field) skips the exchange.
void ExchangesPastedPublisherTokenAtSignIn() {
  PublisherFixture f;
  auto manifest = PublisherManifest("220");
  manifest = [&] {
    auto text = manifest;
    const std::string stage = R"("stage_fields": ["token"],)";
    text.insert(text.find(stage) + stage.size(), R"( "stage_extra_fields": ["renew"],)");
    const std::string signin = R"("signin": { "page": "page/index.html" },)";
    text.replace(text.find(signin), signin.size(), R"("signin": { "page": "page/index.html", "exchange": {
      "token_field": "token", "auth_url": "https://accounts.example.test/auth",
      "auth_form": { "client_id": "desktop" }, "token_url": "https://accounts.example.test/token",
      "token_form": { "grant_type": "authorization_code", "client_secret": "pack-secret" },
      "fields": ["token", "renew"],
      "display": { "url": "https://accounts.example.test/me", "list": "people", "field": "name" } } },)");
    return text;
  }();
  Write(f.pack / "stage.json", manifest, 0644);
  struct Server {
    std::mutex mutex;
    std::vector<std::string> urls;
    long auth_status = 302;
  };
  auto server = std::make_shared<Server>();
  f.config.publisher_refresh = [server](const PublisherRefreshRequest& request) {
    std::lock_guard<std::mutex> lock(server->mutex);
    server->urls.push_back(request.url);
    PublisherRefreshAnswer answer;
    answer.reached = true;
    if (request.url == "https://accounts.example.test/auth") {
      CHECK(request.body == "client_id=desktop&token=QnJvd3NlclRva2VuMTIzNDU2");
      answer.status = server->auth_status;
      answer.headers = {{"Location", "app:///done?code=one-time-code"}};
    } else if (request.url == "https://accounts.example.test/token") {
      CHECK(request.body.find("&code=one-time-code") != std::string::npos);
      answer.status = 200;
      answer.body = R"({"token":"bmV3dG9rZW4xMjM=","renew":"long-lived-renewal","other":"x"})";
    } else {
      answer.status = 200;
      answer.body = R"({"people":[{"name":"Pilot"}]})";
    }
    return answer;
  };
  RuntimeHost host(f.config);
  f.host = &host;
  f.PrepareReady(host);
  const std::string pasted = "Pretty-print\n{\"token\":\"QnJvd3NlclRva2VuMTIzNDU2\",\"expires_in\":14399}";

  // Refused at step A: the paste holds a usable stage field, but nothing is stored.
  server->auth_status = 400;
  auto outcome = host.SubmitPublisherSignInNow(Publisher::kRockstar, R"({"token":"QnJvd3NlclRva2VuMTIzNDU2"})",
                                               std::chrono::seconds(30));
  CHECK(!outcome.ok && outcome.message.find("It may be old") != std::string::npos);
  CHECK(!fs::exists(f.accounts / "publisher-account-rockstar.v1"));
  CHECK(f.Logged("publisher sign-in publisher=rockstar exchange step=code status=400 reason=no_code"));

  // Exchanged: the answer's fields and the name are kept.
  server->auth_status = 302;
  outcome = host.SubmitPublisherSignInNow(Publisher::kRockstar, pasted, std::chrono::seconds(30));
  CHECK(outcome.ok && outcome.display == "Pilot");
  {
    std::lock_guard<std::mutex> lock(server->mutex);
    CHECK(server->urls.size() == 4);
  }
  const auto stored = Read(f.accounts / "publisher-account-rockstar.v1");
  CHECK(stored.find(R"("blob":{"token":"bmV3dG9rZW4xMjM=","renew":"long-lived-renewal","name":"Pilot"})") !=
        std::string::npos);
  CHECK(f.Logged("publisher sign-in publisher=rockstar exchange ok display=1"));
  CHECK(!f.Logged("QnJvd3NlclRva2VuMTIzNDU2") && !f.Logged("one-time-code") && !f.Logged("bmV3dG9rZW4xMjM=") &&
        !f.Logged("long-lived-renewal") && !f.Logged("pack-secret") && !f.Logged("example.test"));

  // A sign-in copied from Playden for Mac: stored as it is, no call.
  outcome = host.SubmitPublisherSignInNow(
      Publisher::kRockstar, R"({"token":"bWFjdG9rZW4xMjM=","renew":"mac-renewal","name":"Mac"})",
      std::chrono::seconds(30));
  CHECK(outcome.ok && outcome.display == "Mac");
  {
    std::lock_guard<std::mutex> lock(server->mutex);
    CHECK(server->urls.size() == 4);
  }
  host.Shutdown();
}

void RenewsPublisherSignInBeforePlayAndOnCheck() {
  PublisherFixture f;
  auto server = std::make_shared<RenewalServer>();
  auto clock = std::make_shared<std::atomic<std::int64_t>>(1760000000);
  PlaceRenewalRecipe(f, server, clock);
  f.config.publisher_renew_first_check = std::chrono::hours(1);  // no scheduled check in this test
  RuntimeHost host(f.config);
  f.host = &host;
  f.PrepareReady(host);
  CHECK(host.SubmitPublisherSignInNow(Publisher::kRockstar, kRenewableSignIn, std::chrono::seconds(30)).ok);

  // Signed in 31 minutes ago: Play renews first and places the renewed credential.
  clock->store(1760000000 + 31 * 60);
  host.Play(220);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  CHECK(Read(f.title / "credential.txt") == "bmV3dG9rZW4xMjM=\n");
  {
    std::lock_guard<std::mutex> lock(server->mutex);
    CHECK(server->calls == 1 && server->cookie == "Access=access-1");
  }
  CHECK(f.Logged("publisher refresh publisher=rockstar before=launch age_s=1860 result=refreshed status=200"));
  CHECK(!f.Logged("access-1") && !f.Logged("access-2") && !f.Logged("bmV3dG9rZW4xMjM="));
  CHECK(host.Handoff());

  // A check soon after does nothing; the account stays signed in.
  host.CheckPublisher(Publisher::kRockstar);
  clock->store(1760000000 + 3 * 3600);
  // Hours later the server no longer takes the sign-in: the check marks it expired and takes the
  // credential out of the game's folder.
  {
    std::lock_guard<std::mutex> lock(server->mutex);
    server->status = 401;
  }
  host.CheckPublisher(Publisher::kRockstar);
  auto snapshot = WaitFor(host, [](const RuntimeSnapshot& s) {
    return s.publishers.count(Publisher::kRockstar) &&
           s.publishers.at(Publisher::kRockstar).account == PublisherAccountState::kExpired;
  }, 30);
  CHECK(snapshot.publishers.at(Publisher::kRockstar).display == "Player");
  CHECK(!fs::exists(f.title / "credential.txt"));
  CHECK(f.Logged("publisher refresh publisher=rockstar before=launch") && f.Logged("result=expired status=401"));
  {
    std::lock_guard<std::mutex> lock(server->mutex);
    CHECK(server->calls == 2 && server->cookie == "Access=access-2");  // the renewed cookie was sent
  }
  host.Shutdown();
}

// A store that reads the account's library (EA's) gets the access token from the worker: none when signed out; the
// stage field and the sign-in's time when signed in; renewed first when the store refused it, through the same
// renewal as Play's; and none once the renewal finds the account expired. The token never enters the log.
void GivesPublisherAccessTokenToAStore() {
  PublisherFixture f;
  auto server = std::make_shared<RenewalServer>();
  auto clock = std::make_shared<std::atomic<std::int64_t>>(1760000000);
  PlaceRenewalRecipe(f, server, clock);
  f.config.publisher_renew_first_check = std::chrono::hours(1);  // no scheduled check in this test
  RuntimeHost host(f.config);
  f.host = &host;
  f.PrepareReady(host);
  using Status = RuntimePublisherToken::Status;
  CHECK(host.PublisherAccessToken(Publisher::kRockstar, false, std::chrono::seconds(30)).status == Status::kSignedOut);

  CHECK(host.SubmitPublisherSignInNow(Publisher::kRockstar, kRenewableSignIn, std::chrono::seconds(30)).ok);
  {
    const auto token = host.PublisherAccessToken(Publisher::kRockstar, false, std::chrono::seconds(30));
    CHECK(token.status == Status::kOk && token.token == "c2VjcmV0dG9rZW4=" && token.obtained_at == 1760000000 &&
          token.display == "Player");
    std::lock_guard<std::mutex> lock(server->mutex);
    CHECK(server->calls == 0);
  }
  // Refused by the store: renewed right away, whatever its age.
  clock->store(1760000000 + 60);
  {
    const auto token = host.PublisherAccessToken(Publisher::kRockstar, true, std::chrono::seconds(30));
    CHECK(token.status == Status::kOk && token.token == "bmV3dG9rZW4xMjM=" && token.obtained_at == 1760000000);
    std::lock_guard<std::mutex> lock(server->mutex);
    CHECK(server->calls == 1 && server->cookie == "Access=access-1");
  }
  CHECK(f.Logged("publisher refresh publisher=rockstar before=store age_s=60 result=refreshed status=200"));
  // The renewal doesn't reach the server: no token, and the account stays signed in.
  {
    std::lock_guard<std::mutex> lock(server->mutex);
    server->status = 503;
  }
  CHECK(host.PublisherAccessToken(Publisher::kRockstar, true, std::chrono::seconds(30)).status == Status::kFailed);
  CHECK(host.PublisherAccessToken(Publisher::kRockstar, false, std::chrono::seconds(30)).status == Status::kOk);
  // The server refuses the renewal: the account is expired, and the token is not given.
  {
    std::lock_guard<std::mutex> lock(server->mutex);
    server->status = 401;
  }
  {
    const auto token = host.PublisherAccessToken(Publisher::kRockstar, true, std::chrono::seconds(30));
    CHECK(token.status == Status::kExpired && token.token.empty() && token.display == "Player");
  }
  CHECK(host.PublisherAccessToken(Publisher::kRockstar, false, std::chrono::seconds(30)).status == Status::kExpired);
  CHECK(!f.Logged("c2VjcmV0dG9rZW4=") && !f.Logged("bmV3dG9rZW4xMjM=") && !f.Logged("access-1") && !f.Logged("access-2"));
  host.Shutdown();
  // Closed: answered busy at once.
  CHECK(host.PublisherAccessToken(Publisher::kRockstar, false, std::chrono::seconds(30)).status == Status::kBusy);
}

// A store that stops (Playden closing) while its token request waits behind the worker gets its answer at once, not
// at the timeout; the request is withdrawn.
void CanceledPublisherAccessTokenReturnsAtOnce() {
  PublisherFixture f;
  auto server = std::make_shared<RenewalServer>();
  auto clock = std::make_shared<std::atomic<std::int64_t>>(1760000000);
  PlaceRenewalRecipe(f, server, clock);
  f.config.publisher_renew_first_check = std::chrono::hours(1);
  // The renewal holds the worker until released.
  auto release = std::make_shared<std::atomic<bool>>(false);
  auto entered = std::make_shared<std::atomic<bool>>(false);
  auto renew = f.config.publisher_refresh;
  f.config.publisher_refresh = [renew, release, entered](const PublisherRefreshRequest& request) {
    entered->store(true);
    while (!release->load()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    return renew(request);
  };
  RuntimeHost host(f.config);
  f.host = &host;
  f.PrepareReady(host);
  using Status = RuntimePublisherToken::Status;
  CHECK(host.SubmitPublisherSignInNow(Publisher::kRockstar, kRenewableSignIn, std::chrono::seconds(30)).ok);
  std::thread renewing([&] { host.PublisherAccessToken(Publisher::kRockstar, true, std::chrono::seconds(30)); });
  for (int i = 0; i < 5000 && !entered->load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
  CHECK(entered->load());
  std::atomic<bool> cancel{false};
  std::thread stopper([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    cancel.store(true);
  });
  const auto started = std::chrono::steady_clock::now();
  const auto token = host.PublisherAccessToken(Publisher::kRockstar, false, std::chrono::seconds(30), &cancel);
  CHECK(token.status == Status::kBusy && token.token.empty());
  CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(5));
  stopper.join();
  release->store(true);
  renewing.join();
  // Withdrawn: the next request is answered on its own.
  CHECK(host.PublisherAccessToken(Publisher::kRockstar, false, std::chrono::seconds(30)).status == Status::kOk);
  host.Shutdown();
}

void RenewsPublisherSignInOnSchedule() {
  PublisherFixture f;
  auto server = std::make_shared<RenewalServer>();
  auto clock = std::make_shared<std::atomic<std::int64_t>>(1760000000);
  PlaceRenewalRecipe(f, server, clock);
  f.config.publisher_renew_first_check = std::chrono::milliseconds(20);
  f.config.publisher_renew_interval = std::chrono::milliseconds(20);
  RuntimeHost host(f.config);
  f.host = &host;
  f.PrepareReady(host);
  CHECK(host.SubmitPublisherSignInNow(Publisher::kRockstar, kRenewableSignIn, std::chrono::seconds(30)).ok);
  // Not due yet: the checks send nothing.
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  {
    std::lock_guard<std::mutex> lock(server->mutex);
    CHECK(server->calls == 0);
  }
  // Twenty hours later the next check renews it.
  clock->store(1760000000 + 20 * 3600);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (!f.Logged("before=schedule age_s=72000 result=refreshed status=200") && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  CHECK(f.Logged("publisher refresh publisher=rockstar before=schedule age_s=72000 result=refreshed status=200"));
  // Renewed now: the next checks don't send again.
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  {
    std::lock_guard<std::mutex> lock(server->mutex);
    CHECK(server->calls == 1);
  }
  host.Shutdown();
}

// A settings change on a title one runtime kit behind keeps the pack's launcher [helper] when the title's own kit
// had it (Red Dead Redemption 2, 2026-11-25: the profile lost [helper] and the game stopped at "Invalid handle").
// identity = launcher needs a title from kit 0.33 on; an older one gets no [helper] rather than a key it refuses.
void PublisherHelperKeptOnTitleBehind() {
  for (const bool old_title : {false, true}) {
    PublisherFixture f;
    const auto with_helper = [](RuntimeKit kit) {
      kit.capabilities.push_back(kKitHelperProcess);
      std::sort(kit.capabilities.begin(), kit.capabilities.end());
      return kit;
    };
    const auto first = with_helper(SyntheticKit(f.fixture.root / "kit-a", "native", "kit-1", 'a', "runtime",
                                                old_title ? "aaaaaaa-kit-0.23" : "aaaaaaa-kit-0.33"));
    f.config.admit_kit = [first](std::string*) { return std::optional<RuntimeKit>(first); };
    auto manifest = PublisherManifest("220");
    const std::string tail = "\n}";
    manifest.replace(manifest.rfind(tail), tail.size(),
                     ",\n  \"helper\": { \"program\": \".examplepub/Launcher.exe\", \"ready\": "
                     "\"playden/examplepub.ready\", \"wait\": 30, \"identity\": \"launcher\" }\n}");
    Write(f.pack / "stage.json", manifest, 0644);
    std::map<std::string, std::string> overrides;
    unsigned revision = 0;
    std::mutex settings_mutex;
    f.config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> {
      std::lock_guard<std::mutex> lock(settings_mutex);
      GameSettingsRecord record;
      record.overrides = overrides;
      record.revision = revision;
      return record;
    };
    const auto profile = f.fixture.root / "data/playden/games/steam-220/library/profiles/playden-steam-220.profile";
    const std::string helper_line =
        "\n[helper]\nprogram = Z:\\data\\homebrew\\FAKE77031\\games\\220\\Title\\.examplepub\\Launcher.exe\n";
    {
      RuntimeHost host(f.config);
      f.host = &host;
      f.PrepareReady(host);
      CHECK(host.Snapshot().installs.size() == 1 && host.Snapshot().installs[0].state == PreparationState::kReady);
      host.Shutdown();
      f.host = nullptr;
    }
    // Made with its own kit, the title has the helper, as the launcher's parent.
    CHECK(Read(profile).find(helper_line) != std::string::npos);
    CHECK(Read(profile).find("identity = launcher\n") != std::string::npos);
    // The next kit: the title is one behind and still runs its own.
    const auto next = with_helper(SyntheticKit(f.fixture.root / "kit-b", "native-2", "kit-1", 'c', "runtime",
                                               old_title ? "bbbbbbb-kit-0.24" : "bbbbbbb-kit-0.34"));
    f.config.admit_kit = [next](std::string*) { return std::optional<RuntimeKit>(next); };
    RuntimeHost host(f.config);
    f.host = &host;
    CHECK(host.Start());
    const auto started = WaitFor(host, Started);
    CHECK(started.installs.size() == 1 && !started.installs[0].title_current);
    {
      std::lock_guard<std::mutex> lock(settings_mutex);
      overrides["extra_arguments"] = "-windowed";
      revision = 1;
    }
    f.fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
    const auto before = host.Snapshot().maintenance_handled;
    host.Maintain(220, RuntimeMaintenance::kApplySettings);
    const auto result = WaitFor(host, [before](const RuntimeSnapshot& s) { return s.maintenance_handled > before; }, 60);
    if (!result.maintenance.at(220).ok) std::fprintf(stderr, "helper on a title behind: %s\n", result.maintenance.at(220).message.c_str());
    CHECK(result.maintenance.at(220).ok);
    const auto text = Read(profile);
    CHECK(text.find("-windowed") != std::string::npos);  // the change was published
    if (old_title) {
      CHECK(text.find("[helper]") == std::string::npos);
    } else {
      CHECK(text.find(helper_line) != std::string::npos);
      CHECK(text.find("identity = launcher\n") != std::string::npos);
    }
    host.Shutdown();
    f.host = nullptr;
  }
}

// #1252: the pack's launcher says the sign-in was refused. A sign-in that was never renewed is renewed once
// and stays signed in (the renewed one goes to the game's folder); one renewed just before the start, or whose
// renewal keeps it, is the publisher refusing the account's sign-in and stays too; only a renewal the server
// refuses expires it. The pack's "refused" verdict (this game, not the sign-in) leaves the account as it is.
// The detail file naming the refused call is logged and removed with the status.
void RefusedPublisherSignInIsRenewedOnce() {
  PublisherFixture f;
  auto server = std::make_shared<RenewalServer>();
  auto clock = std::make_shared<std::atomic<std::int64_t>>(1760000000);
  PlaceRenewalRecipe(f, server, clock);
  {
    auto manifest = Read(f.pack / "stage.json");
    const std::string missing = R"("missing": "state=none" })";
    const auto at = manifest.find(missing);
    CHECK(at != std::string::npos);
    manifest.replace(at, missing.size(),
                     R"("missing": "state=none", "refused": "state=denied", "detail": ".examplepub/detail" })");
    Write(f.pack / "stage.json", manifest, 0644);
  }
  f.config.publisher_renew_first_check = std::chrono::hours(1);  // no scheduled check in this test
  RuntimeHost host(f.config);
  f.host = &host;
  f.PrepareReady(host);
  const auto sessions = f.fixture.root / "data/playden/games/steam-220/logs/sessions";
  fs::create_directories(sessions);
  CHECK(chmod((f.fixture.root / "data/playden/games/steam-220/logs").c_str(), 0700) == 0);
  CHECK(chmod(sessions.c_str(), 0700) == 0);
  // Plays, then ends the session with the status (and detail) the launcher left.
  const auto play_and_end = [&](const std::string& status, const std::string& detail, const std::string& logged,
                                std::int64_t written_at = 0) {
    const auto launched = f.launches.size();
    host.Play(220);
    WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
    CHECK(host.Handoff() && f.launches.size() == launched + 1);
    const std::string session = f.launches.back().second[0].substr(std::string("session=").size());
    Write(f.title / ".examplepub/status", status, 0644);
    if (!detail.empty()) Write(f.title / ".examplepub/detail", detail, 0644);
    // Written now on Playden's clock, unless the step says when.
    const std::int64_t at = written_at ? written_at : clock->load();
    const struct timeval times[2] = {{at, 0}, {at, 0}};
    CHECK(::utimes((f.title / ".examplepub/status").c_str(), times) == 0);
    Write(sessions / (session + ".json"),
          R"({"schema_version":1,"session_id":")" + session +
              R"(","install_id":"steam-220","title_id":"FAKE78001","origin":"playden","settings_revision":0,)"
              R"("runtime_bundle_id":"wine-wow64","phase":"exited"})" "\n", 0600);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!f.Logged(logged) && std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(f.Logged(logged));
    WaitFor(host, [](const RuntimeSnapshot& s) { return s.launch && s.launch->state == LaunchState::kExited; }, 30);
    CHECK(!fs::exists(f.title / ".examplepub/status") && !fs::exists(f.title / ".examplepub/detail"));
  };
  const auto calls = [&] {
    std::lock_guard<std::mutex> lock(server->mutex);
    return server->calls;
  };

  // Straight from the sign-in page, a minute old: Play doesn't renew it, the launcher's sign-in is refused, and
  // Playden renews it once instead of marking it expired.
  CHECK(host.SubmitPublisherSignInNow(Publisher::kRockstar, kRenewableSignIn, std::chrono::seconds(30)).ok);
  clock->store(1760000000 + 60);
  play_and_end("state=stale\n", "call=CreateTicketScAuthToken2 http=200 code=AuthenticationFailed.<b>\n",
               "publisher status app=220 expired=0 missing=0 renewed=1 "
               "detail=\"call=CreateTicketScAuthToken2 http=200 error=AuthenticationFailed.b\"");
  CHECK(f.Logged("publisher refresh publisher=rockstar before=refused age_s=60 result=refreshed status=200"));
  CHECK(calls() == 1);
  CHECK(host.Snapshot().publishers.at(Publisher::kRockstar).account == PublisherAccountState::kSignedIn);
  CHECK(Read(f.title / "credential.txt") == "bmV3dG9rZW4xMjM=\n");
  CHECK(f.Notices().size() == 1 && f.Notices()[0].find("Playden renewed it. Start the game again.") != std::string::npos);

  // A status written before that renewal (another game's, or one read but not removed) was about the old
  // credential: it changes nothing.
  clock->store(1760000000 + 90);
  play_and_end("state=stale\n", "", "publisher status app=220 expired=0 missing=0 earlier-credential=1", 1760000030);
  CHECK(calls() == 1);
  CHECK(host.Snapshot().publishers.at(Publisher::kRockstar).account == PublisherAccountState::kSignedIn);

  // The renewed sign-in is refused too, a minute later: renewing again wouldn't help, and a sign-in that new
  // hasn't expired. Rockstar refuses this account's sign-in: the account and its credential stay.
  clock->store(1760000000 + 120);
  play_and_end("state=stale\n", "", "publisher status app=220 expired=0 missing=0 signin-refused=1");
  CHECK(calls() == 1);
  CHECK(host.Snapshot().publishers.at(Publisher::kRockstar).account == PublisherAccountState::kSignedIn);
  CHECK(Read(f.title / "credential.txt") == "bmV3dG9rZW4xMjM=\n");
  CHECK(f.Notices().size() == 2 &&
        f.Notices()[1].find("refused your account's sign-in for this game. You're still signed in") != std::string::npos);

  // Signed in again and refused; the renewal gets no usable answer (a server error): that says nothing about the
  // sign-in, so it stays for the next start.
  CHECK(host.SubmitPublisherSignInNow(Publisher::kRockstar, kRenewableSignIn, std::chrono::seconds(30)).ok);
  {
    std::lock_guard<std::mutex> lock(server->mutex);
    server->status = 500;
  }
  clock->store(1760000000 + 180);
  play_and_end("state=stale\n", "", "publisher status app=220 expired=0 missing=0 renewal-failed=1");
  CHECK(calls() == 2);
  CHECK(host.Snapshot().publishers.at(Publisher::kRockstar).account == PublisherAccountState::kSignedIn);
  CHECK(f.Notices().size() == 3 && f.Notices()[2].find("couldn't reach") != std::string::npos);

  // Refused again; the renewal's answer keeps the refused credential: nothing was renewed, but the server
  // accepted the account, so it stays.
  {
    std::lock_guard<std::mutex> lock(server->mutex);
    server->status = 200;
    server->token = "c2VjcmV0dG9rZW4=";
  }
  clock->store(1760000000 + 240);
  play_and_end("state=stale\n", "", "publisher status app=220 expired=0 missing=0 signin-refused=1");
  CHECK(calls() == 3);
  CHECK(host.Snapshot().publishers.at(Publisher::kRockstar).account == PublisherAccountState::kSignedIn);
  CHECK(f.Notices().size() == 4);

  // A session that ran an hour on that sign-in is refused, and so is its renewal: that one expired.
  {
    std::lock_guard<std::mutex> lock(server->mutex);
    server->status = 401;
  }
  clock->store(1760000000 + 300);
  play_and_end("state=stale\n", "", "publisher status app=220 expired=1 missing=0", 1760000000 + 240 + 3600);
  CHECK(calls() == 4);
  CHECK(host.Snapshot().publishers.at(Publisher::kRockstar).account == PublisherAccountState::kExpired);
  for (int i = 0; i < 300 && fs::exists(f.title / "credential.txt"); ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  CHECK(!fs::exists(f.title / "credential.txt"));

  // Signed in again; the launcher says Rockstar refused this game for the account: the account stays signed in.
  {
    std::lock_guard<std::mutex> lock(server->mutex);
    server->status = 200;
  }
  CHECK(host.SubmitPublisherSignInNow(Publisher::kRockstar, kRenewableSignIn, std::chrono::seconds(30)).ok);
  play_and_end("state=denied\n", "call=GetTitleAccessToken2 http=200 code=NotAllowed\n",
               "publisher status app=220 expired=0 missing=0 refused=1 "
               "detail=\"call=GetTitleAccessToken2 http=200 error=NotAllowed\"");
  CHECK(calls() == 4);
  CHECK(host.Snapshot().publishers.at(Publisher::kRockstar).account == PublisherAccountState::kSignedIn);
  CHECK(fs::exists(f.title / "credential.txt"));
  CHECK(f.Notices().size() == 5 &&
        f.Notices()[4].find("refused to start this game for your account") != std::string::npos);
  host.Shutdown();
}

// #1252, the tester's loop: a sign-in minutes old, then each Play ends with the pack's expired status (a pack
// with no renewal recipe and no refused verdict). The sign-in is minutes old, so it hasn't expired: the
// publisher refused it. The account and its credential stay, the next Play starts the game instead of asking
// for a sign-in, and the player is told. A status with no usable time (mtime 0), read two hours later, can't
// show the sign-in was old and is kept the same way.
void RefusedFreshSignInKeepsTheAccount() {
  PublisherFixture f;
  auto clock = std::make_shared<std::atomic<std::int64_t>>(1760000000);
  f.config.unix_time = [clock] { return clock->load(); };
  RuntimeHost host(f.config);
  f.host = &host;
  f.PrepareReady(host);
  CHECK(host.SubmitPublisherSignInNow(Publisher::kRockstar, R"({"token":"c2VjcmV0dG9rZW4=","name":"Player"})",
                                      std::chrono::seconds(30)).ok);
  const auto sessions = f.fixture.root / "data/playden/games/steam-220/logs/sessions";
  fs::create_directories(sessions);
  CHECK(chmod((f.fixture.root / "data/playden/games/steam-220/logs").c_str(), 0700) == 0);
  CHECK(chmod(sessions.c_str(), 0700) == 0);
  for (int run = 1; run <= 3; ++run) {
    if (run == 3) clock->store(1760000000 + 7200);
    const auto launched = f.launches.size();
    host.Play(220);
    const auto ready = WaitFor(host, [](const RuntimeSnapshot& s) {
      return s.handoff_ready || s.play_refusal_codes.count(220);
    }, 30);
    CHECK(!ready.play_refusal_codes.count(220));
    CHECK(host.Handoff() && f.launches.size() == launched + 1);
    CHECK(Read(f.title / "credential.txt") == "c2VjcmV0dG9rZW4=\n");
    const std::string session = f.launches.back().second[0].substr(std::string("session=").size());
    Write(f.title / ".examplepub/status", "state=stale\n", 0644);
    // Written a few minutes after the sign-in, on Playden's clock; the third with no time.
    const std::int64_t written = run == 3 ? 0 : 1760000000 + 120 * run;
    const struct timeval times[2] = {{written, 0}, {written, 0}};
    CHECK(::utimes((f.title / ".examplepub/status").c_str(), times) == 0);
    Write(sessions / (session + ".json"),
          R"({"schema_version":1,"session_id":")" + session +
              R"(","install_id":"steam-220","title_id":"FAKE78001","origin":"playden","settings_revision":0,)"
              R"("runtime_bundle_id":"wine-wow64","phase":"exited"})" "\n", 0600);
    WaitFor(host, [](const RuntimeSnapshot& s) { return s.launch && s.launch->state == LaunchState::kExited; }, 30);
    for (int i = 0; i < 300 && fs::exists(f.title / ".examplepub/status"); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(!fs::exists(f.title / ".examplepub/status"));
    CHECK(f.Logged("publisher status app=220 expired=0 missing=0 signin-refused=1"));
    CHECK(host.Snapshot().publishers.at(Publisher::kRockstar).account == PublisherAccountState::kSignedIn);
    const auto notices = f.Notices();
    CHECK(notices.size() == static_cast<std::size_t>(run) &&
          notices.back().find("Rockstar Games refused your account's sign-in for this game") != std::string::npos);
  }
  CHECK(!f.Logged("expired=1"));
  host.Shutdown();
}

// #1252: Rockstar refuses an account with two-factor authentication unless the game also sends the sign-in's
// RememberedMachineToken. The pack's account.stage_extra_fields names it: the credential file carries it on its second
// line, so it is written, renewed and removed with the credential. A sign-in without it (or with a value that isn't a
// token) gets a one-line file, and nothing of an earlier sign-in's value is left.
void CredentialCarriesTheSignInsExtraValue() {
  PublisherFixture f;
  {
    auto manifest = Read(f.pack / "stage.json");
    const std::string fields = R"("stage_fields": ["token"],)";
    const auto at = manifest.find(fields);
    CHECK(at != std::string::npos);
    manifest.insert(at + fields.size(), R"( "stage_extra_fields": ["Machine", "machine"],)");
    Write(f.pack / "stage.json", manifest, 0644);
  }
  RuntimeHost host(f.config);
  f.host = &host;
  f.PrepareReady(host);
  const auto sessions = f.fixture.root / "data/playden/games/steam-220/logs/sessions";
  fs::create_directories(sessions);
  CHECK(chmod((f.fixture.root / "data/playden/games/steam-220/logs").c_str(), 0700) == 0);
  CHECK(chmod(sessions.c_str(), 0700) == 0);
  const auto play_and_end = [&](const char* sign_in) {
    CHECK(host.SubmitPublisherSignInNow(Publisher::kRockstar, sign_in, std::chrono::seconds(30)).ok);
    const auto launched = f.launches.size();
    host.Play(220);
    WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
    CHECK(host.Handoff() && f.launches.size() == launched + 1);
    const auto credential = Read(f.title / "credential.txt");
    CHECK(FileMode(f.title / "credential.txt") == 0600);
    const std::string session = f.launches.back().second[0].substr(std::string("session=").size());
    Write(sessions / (session + ".json"),
          R"({"schema_version":1,"session_id":")" + session +
              R"(","install_id":"steam-220","title_id":"FAKE78001","origin":"playden","settings_revision":0,)"
              R"("runtime_bundle_id":"wine-wow64","phase":"exited"})" "\n", 0600);
    WaitFor(host, [](const RuntimeSnapshot& s) { return s.launch && s.launch->state == LaunchState::kExited; }, 30);
    return credential;
  };
  CHECK(play_and_end(R"({"token":"c2VjcmV0dG9rZW4=","name":"Player","Machine":"m4ch1ne+/=Tok"})") ==
        "c2VjcmV0dG9rZW4=\nm4ch1ne+/=Tok\n");
  // Two-factor authentication turned off: the field is empty, and the file has one line again.
  CHECK(play_and_end(R"({"token":"c2VjcmV0dG9rZW4=","name":"Player","Machine":""})") == "c2VjcmV0dG9rZW4=\n");
  CHECK(play_and_end(R"({"token":"c2VjcmV0dG9rZW4=","name":"Player","machine":"m4ch1ne"})") ==
        "c2VjcmV0dG9rZW4=\nm4ch1ne\n");
  // A value that isn't a token is left out; Play goes on.
  CHECK(play_and_end(R"({"token":"c2VjcmV0dG9rZW4=","name":"Player","Machine":"a b"})") == "c2VjcmV0dG9rZW4=\n");
  host.Shutdown();
}

// A Rockstar game gets the pack's files when it is prepared; Play asks for the publisher's account
// and places the credential last; a session that ends with the expired status asks again; the
// maintenance action takes the files out and puts them back.
void StagesPublisherGameAndPlaysWithAccount() {
  PublisherFixture f;
  RuntimeHost host(f.config);
  f.host = &host;
  f.PrepareReady(host);
  // The runtime step is named while it runs and gone afterwards.
  CHECK(f.seen_step == "Preparing Example Runtime/220");
  CHECK(host.Snapshot().work_step.empty() && !host.Snapshot().work_app);
  // Staged during preparation, without a credential (a start from Home finds the files).
  CHECK(Read(f.title / "proxy.dll") == "proxy-32" && Read(f.title / "proxy_real.dll") == "game-proxy");
  CHECK(Read(f.title / "helper.dll") == "helper");
  CHECK(Read(f.title / "helper.ini") == "args=-example\r\nroot=Z:\\data\\playden\\publisher-work\\runtime\\rockstar\\1.0\\x86\r\n");
  CHECK(!fs::exists(f.title / "credential.txt"));
  CHECK(f.Logged("publisher stage app=220 publisher=rockstar changed=proxy_real.dll,proxy.dll,helper.dll,helper.ini"));
  auto snapshot = WaitFor(host, [](const RuntimeSnapshot& s) {
    return s.publishers.count(Publisher::kRockstar) && s.publishers.at(Publisher::kRockstar).pack_checked;
  });
  CHECK(snapshot.installs[0].publisher == Publisher::kRockstar);
  const auto& view = snapshot.publishers.at(Publisher::kRockstar);
  CHECK(view.name == "Rockstar Games" && view.pack_ready && view.pack_message.empty());
  CHECK(view.account == PublisherAccountState::kSignedOut && view.runtime_label == "Example Runtime");
  CHECK(view.signin_page == (f.pack / "page/index.html").string());

  // Signed out: Play is refused with the sign-in code and no credential is written.
  auto refused = f.PlayHandled(host);
  CHECK(refused.play_refusal_codes.at(220) == kPlayRefusalPublisherSignIn);
  CHECK(refused.play_refusals.at(220).find("needs a Rockstar Games account.") != std::string::npos);
  // The sign-in Play asks for is the message: no "Can't play" besides it.
  CHECK(PlayRefusalFor(refused, 220).detail.empty() && PlayRefusalFor(refused, 220).for_player.empty());
  CHECK(!refused.handoff_ready && !fs::exists(f.title / "credential.txt"));

  // A sign-in that holds no usable credential is refused; a good one is kept.
  const auto bad = host.SubmitPublisherSignInNow(Publisher::kRockstar, R"({"token":"{\"no\":1}"})", std::chrono::seconds(30));
  CHECK(!bad.ok && !bad.message.empty() && bad.serial != 0);
  const auto good = host.SubmitPublisherSignInNow(Publisher::kRockstar, R"({"token":"c2VjcmV0dG9rZW4=","name":"Player"})",
                                                  std::chrono::seconds(30));
  CHECK(good.ok && good.display == "Player" && good.serial > bad.serial);
  snapshot = host.Snapshot();
  CHECK(snapshot.publishers.at(Publisher::kRockstar).account == PublisherAccountState::kSignedIn);
  CHECK(snapshot.publishers.at(Publisher::kRockstar).display == "Player");
  CHECK(fs::exists(f.accounts / "publisher-account-rockstar.v1"));

  // A refused request (the console no longer lists the title) takes the credential away again.
  f.fixture.registered = false;
  refused = f.PlayHandled(host);
  CHECK(refused.play_refusals.count(220) && !refused.play_refusal_codes.count(220));
  CHECK(!fs::exists(f.title / "credential.txt"));
  CHECK(f.Logged("publisher credential app=220 removed"));
  f.fixture.registered = true;

  // Signed in: the credential is written last, private, and Play goes on.
  host.Play(220);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  CHECK(Read(f.title / "credential.txt") == "c2VjcmV0dG9rZW4=\n" && FileMode(f.title / "credential.txt") == 0600);
  CHECK(!host.Snapshot().play_refusal_codes.count(220));
  // A pending handoff holds sign-ins back: one whose answer times out ("busy") is withdrawn, and
  // the account stays the one the phone was last told about.
  const auto late = host.SubmitPublisherSignInNow(Publisher::kRockstar, R"({"token":"b3RoZXJ0b2tlbg==","name":"Other"})",
                                                  std::chrono::milliseconds(200));
  CHECK(!late.ok && late.message == "Playden is busy. Try again in a moment." && late.serial > good.serial);
  CHECK(host.Handoff() && f.launches.size() == 1);
  const auto after = host.SubmitPublisherSignInNow(Publisher::kRockstar, R"({"token":"{\"no\":1}"})", std::chrono::seconds(30));
  CHECK(!after.ok && after.serial > late.serial && !after.message.empty() && after.message.find("busy") == std::string::npos);
  CHECK(host.Snapshot().publishers.at(Publisher::kRockstar).display == "Player");
  CHECK(!f.Logged("publisher sign-in publisher=rockstar withdrawn"));  // it never reached the worker

  // The session ends with the expired status, written an hour after the sign-in (a fresh one refused is
  // RefusedFreshSignInKeepsTheAccount): the account becomes Expired, the file is read once.
  const std::string session = f.launches[0].second[0].substr(std::string("session=").size());
  const auto sessions = f.fixture.root / "data/playden/games/steam-220/logs/sessions";
  fs::create_directories(sessions);
  CHECK(chmod((f.fixture.root / "data/playden/games/steam-220/logs").c_str(), 0700) == 0);
  CHECK(chmod(sessions.c_str(), 0700) == 0);
  Write(f.title / ".examplepub/status", "state=stale\n", 0644);
  AgeStatusAnHour(f.title / ".examplepub/status");
  Write(sessions / (session + ".json"),
        R"({"schema_version":1,"session_id":")" + session +
            R"(","install_id":"steam-220","title_id":"FAKE78001","origin":"playden","settings_revision":0,)"
            R"("runtime_bundle_id":"wine-wow64","phase":"exited"})" "\n", 0600);
  snapshot = WaitFor(host, [](const RuntimeSnapshot& s) {
    return s.publishers.count(Publisher::kRockstar) &&
           s.publishers.at(Publisher::kRockstar).account == PublisherAccountState::kExpired;
  }, 30);
  CHECK(snapshot.publishers.at(Publisher::kRockstar).display == "Player");
  CHECK(!fs::exists(f.title / ".examplepub/status"));
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.launch && s.launch->state == LaunchState::kExited; }, 30);
  // The credential leaves the folder as soon as the account expires, not only at the next Play.
  for (int i = 0; i < 300 && fs::exists(f.title / "credential.txt"); ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  CHECK(!fs::exists(f.title / "credential.txt"));
  // Expired: Play asks for a new sign-in, and the old credential leaves the folder.
  refused = f.PlayHandled(host);
  CHECK(refused.play_refusal_codes.at(220) == kPlayRefusalPublisherSignIn && !fs::exists(f.title / "credential.txt"));

  // Repair: the files go (the original comes back) and are placed again.
  Write(f.title / "helper.ini", "edited", 0644);
  host.Maintain(220, RuntimeMaintenance::kRepairPublisher);
  const auto repaired = WaitFor(host, [](const RuntimeSnapshot& s) {
    return s.maintenance.count(220) && !s.maintenance.at(220).running;
  }, 30);
  CHECK(repaired.maintenance.at(220).ok);
  CHECK(repaired.maintenance.at(220).message == "The Rockstar Games files are in place again.");
  CHECK(f.Logged("publisher restore app=220 changed=helper.dll,proxy.dll,helper.ini"));
  CHECK(Read(f.title / "proxy.dll") == "proxy-32" && Read(f.title / "proxy_real.dll") == "game-proxy");
  CHECK(Read(f.title / "helper.ini").rfind("args=-example\r\n", 0) == 0);

  // Signing out deletes the account and any credential left in a game's folder.
  Write(f.title / "credential.txt", "left-behind\n", 0600);
  host.SignOutPublisher(Publisher::kRockstar);
  WaitFor(host, [](const RuntimeSnapshot& s) {
    return s.publishers.at(Publisher::kRockstar).account == PublisherAccountState::kSignedOut;
  }, 30);
  CHECK(!fs::exists(f.accounts / "publisher-account-rockstar.v1"));
  CHECK(!fs::exists(f.title / "credential.txt"));
  // The pack is unpacked once and kept (the startup check, then this run's uses).
  CHECK(*f.releases <= 2);
  host.Shutdown();
}

// Without a hook the runtime comes from the game's own installer: a missing installer says so,
// and once it is there preparation extracts it below <publisher_work_root>/runtime/<slug>/ and the
// staged files point at its version folder.
void ExtractsPublisherRuntimeFromTheGamesInstaller() {
  PublisherFixture f;
  f.config.ensure_publisher_runtime = nullptr;
  RuntimeHost host(f.config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(Hl2());
  auto refused = WaitFor(host, [](const RuntimeSnapshot& s) { return s.prepares_handled > 0; }, 60);
  CHECK(refused.refusals.count(220) &&
        refused.refusals.at(220) == "The game's Example Runtime installer is missing. Verify the game's files.");
  CHECK(!fs::exists(f.fixture.root / "data/playden/publisher-work/runtime/rockstar"));

  // A self-extractor: some head bytes, then the 7z archive (tests/fixtures/publisher-runtime).
  const auto fixtures = fs::path(g_runtime_dir) / "../tests/fixtures/publisher-runtime";
  std::string installer = "MZ";
  installer.resize(4096, '\0');
  Write(f.fixture.root / "data/homebrew/FAKE77031/games/220/Redist/Example-Setup.exe",
        installer + Read(fixtures / "plain.7z"), 0644);
  host.Prepare(Hl2());
  const auto ready = WaitFor(host, [](const RuntimeSnapshot& s) {
    return s.prepares_handled > 1 && !s.preparing_app;
  }, 60);
  CHECK(!ready.refusals.count(220));
  CHECK(ready.work_step.empty() && !ready.work_app && !ready.work_progress);
  const auto version = f.fixture.root / "data/playden/publisher-work/runtime/rockstar/1.2.3.6";
  CHECK(fs::is_regular_file(version / ".complete"));
  CHECK(fs::is_regular_file(version / "x86/runtime.dll"));
  CHECK(Read(f.title / "helper.ini").find("root=Z:\\data\\playden\\publisher-work\\runtime\\rockstar\\1.2.3.6\\x86") !=
        std::string::npos);
  CHECK(f.Logged("publisher runtime rockstar app=220 version=1.2.3.6 extracted=1 ok=1"));
  // The game's record: a game update can't change its version while this pack is pinned.
  CHECK(Read(f.fixture.root / "data/playden/publisher-work/runtime/rockstar/.game-220") ==
        std::string("1.2.3.6\n") + playden::runtime::kPublisherPackVersion + "\n");
  host.Shutdown();
}

// A pack pinning its runtime installer by Steam depot manifest (stage.json runtime.steam_depot): when the game's own
// installer is another one, work the player started downloads the pinned one under the game's app with the account the
// worker read, on the game's page, then the download goes. A failed download falls back to the game's installer and
// isn't tried again within redist_retry_wait; without a session only a kept copy could answer.
struct PinnedDepotAsk {
  std::uint32_t app, depot;
  std::uint64_t manifest;
  std::string file;
  bool session;
  std::string step;
};

struct PinnedRuntimeFixture {
  PublisherFixture f;
  fs::path pinned, runtime;
  std::shared_ptr<std::mutex> mutex = std::make_shared<std::mutex>();
  std::shared_ptr<std::vector<PinnedDepotAsk>> asked = std::make_shared<std::vector<PinnedDepotAsk>>();
  std::shared_ptr<std::vector<std::pair<std::uint32_t, std::uint64_t>>> dropped =
      std::make_shared<std::vector<std::pair<std::uint32_t, std::uint64_t>>>();
  std::shared_ptr<std::atomic<bool>> reachable = std::make_shared<std::atomic<bool>>(true);
  std::shared_ptr<std::atomic<RuntimeHost*>> current = std::make_shared<std::atomic<RuntimeHost*>>(nullptr);

  explicit PinnedRuntimeFixture(bool signed_in) {
    const auto fixtures = fs::path(g_runtime_dir) / "../tests/fixtures/publisher-runtime";
    std::string head = "MZ";
    head.resize(4096, '\0');
    f.config.ensure_publisher_runtime = nullptr;
    runtime = f.fixture.root / "data/playden/publisher-work/runtime/rockstar";
    // The pinned installer (1.2.3.4) where the depot download would leave it; the game ships 1.2.3.5.
    pinned = f.fixture.root / "data/playden/redist/steam-pinned/1899671-42/Redistributables/Example-Setup.exe";
    Write(pinned, head + Read(fixtures / "bcj2.7z"), 0644);
    Write(f.fixture.root / "data/homebrew/FAKE77031/games/220/Redist/Example-Setup.exe",
          head + Read(fixtures / "solid.7z"), 0644);
    auto manifest = PublisherManifest("220");
    const std::string folders = R"("folders": { "x86": "x86" })";
    const auto at = manifest.find(folders);
    CHECK(at != std::string::npos);
    // A key this build doesn't know is ignored (forward compatible).
    manifest.insert(at + folders.size(), R"(,
    "steam_depot": { "depot_id": 1899671, "manifest_id": "42", "file": "Redistributables/Example-Setup.exe",
                     "sha256": ")" + *HashArtifactFile(pinned) + R"(", "version": "1.2.3.4", "later": "ignored" })");
    Write(f.pack / "stage.json", manifest, 0644);
    f.config.online_session = [signed_in]() -> std::optional<playden::runtime::OnlineSession> {
      if (!signed_in) return std::nullopt;
      playden::runtime::OnlineSession session;
      session.steam_id = 76561197960287930ull;
      session.account_name = "player";
      session.refresh_token = "token";
      return session;
    };
    f.config.pinned_depot_file = [mutex = mutex, asked = asked, reachable = reachable, current = current,
                                  pinned = pinned](std::uint32_t app, std::uint32_t depot, std::uint64_t manifest_id,
                                                   const std::string& file,
                                                   const playden::runtime::OnlineSession* session,
                                                   const std::atomic<bool>&,
                                                   const std::function<void(std::uint64_t, std::uint64_t)>& progress) {
      CHECK(!session || (session->account_name == "player" && session->refresh_token == "token"));
      std::string step;
      if (auto* host = current->load()) step = host->Snapshot().work_step;
      {
        std::lock_guard<std::mutex> lock(*mutex);
        asked->push_back({app, depot, manifest_id, file, session != nullptr, step});
      }
      RuntimeHostConfig::SharedDepot out;
      if (session && *reachable) {
        progress(50, 100);
        progress(100, 100);
        out.status = RuntimeHostConfig::SharedDepot::Status::kReady;
        out.file = pinned.string();
        out.downloaded = true;
      } else {
        out.status = RuntimeHostConfig::SharedDepot::Status::kUnavailable;
        out.detail = "network down";
      }
      return out;
    };
    f.config.drop_pinned_depot = [mutex = mutex, dropped = dropped](std::uint32_t depot, std::uint64_t manifest_id,
                                                                    std::string*) {
      std::lock_guard<std::mutex> lock(*mutex);
      dropped->emplace_back(depot, manifest_id);
      return true;
    };
  }
  // Downloads: the calls with a session. Start-up and background republishing may ask too, without one (a kept copy
  // only), and never show a download.
  std::vector<PinnedDepotAsk> Downloads() const {
    std::lock_guard<std::mutex> lock(*mutex);
    std::vector<PinnedDepotAsk> out;
    for (const auto& one : *asked) {
      if (one.session) out.push_back(one);
      else CHECK(one.step != "Downloading Example Runtime");
    }
    return out;
  }
  std::size_t Asked() const {
    std::lock_guard<std::mutex> lock(*mutex);
    return asked->size();
  }
  RuntimeSnapshot Prepare(RuntimeHost& host, int handled) {
    host.Prepare(Hl2());
    return WaitFor(host, [handled](const RuntimeSnapshot& s) { return s.prepares_handled > handled && !s.preparing_app; },
                   60);
  }
};

void PinnedPublisherRuntimeComesFromSteam() {
  {
    // Steam can't be reached: the game's own installer, the log says why, and it isn't asked again soon.
    PinnedRuntimeFixture p(true);
    p.f.config.redist_retry_wait = std::chrono::seconds(3600);
    *p.reachable = false;
    RuntimeHost host(p.f.config);
    *p.current = &host;
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    const auto done = p.Prepare(host, 0);
    CHECK(!done.refusals.count(220));
    auto got = p.Downloads();
    CHECK(got.size() == 1 && got.at(0).app == 220 && got.at(0).depot == 1899671 && got.at(0).manifest == 42 &&
          got.at(0).file == "Redistributables/Example-Setup.exe" && got.at(0).step == "Downloading Example Runtime");
    CHECK(p.f.Logged("publisher runtime rockstar app=220 version=1.2.3.5 extracted=1 ok=1 pin_fallback=network down"));
    CHECK(fs::is_regular_file(p.runtime / "1.2.3.5/.complete") && p.dropped->empty());
    CHECK(done.work_step.empty() && !done.work_progress);
    *p.reachable = true;
    p.Prepare(host, 1);
    CHECK(p.Downloads().size() == 1);
    CHECK(p.f.Logged("pin_fallback=download failed "));
    host.Shutdown();
    *p.current = nullptr;
  }
  {
    // Downloaded: extracted, the game uses the pinned version, and the download is removed.
    PinnedRuntimeFixture p(true);
    RuntimeHost host(p.f.config);
    *p.current = &host;
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    const auto done = p.Prepare(host, 0);
    CHECK(!done.refusals.count(220));
    CHECK(p.Downloads().size() == 1);
    CHECK(p.f.Logged("publisher runtime rockstar app=220 version=1.2.3.4 extracted=1 ok=1 source=pinned-depot"));
    CHECK(Read(p.runtime / ".game-220").rfind("1.2.3.4\n", 0) == 0);
    CHECK(Read(p.f.title / "helper.ini").find("rockstar\\1.2.3.4\\x86") != std::string::npos);
    CHECK(p.dropped->size() == 1 && p.dropped->at(0) == std::make_pair(std::uint32_t{1899671}, std::uint64_t{42}));
    CHECK(done.work_step.empty() && !done.work_progress);
    // From now on the extracted version answers: Steam isn't asked.
    const auto before = p.Asked();
    p.Prepare(host, 1);
    CHECK(p.Asked() == before);
    host.Shutdown();
    *p.current = nullptr;
  }
  {
    // Not signed in: only a kept copy could answer, and the log says why nothing was downloaded.
    PinnedRuntimeFixture p(false);
    RuntimeHost host(p.f.config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    p.Prepare(host, 0);
    CHECK(p.Downloads().empty() && p.Asked() >= 1);
    CHECK(p.f.Logged("version=1.2.3.5 extracted=1 ok=1 pin_fallback=not signed in to Steam"));
    host.Shutdown();
  }
}

// A Rockstar game the pack doesn't list keeps its files and Play says it isn't supported; a game EA's
// launcher starts (even with Social Club files) is left exactly as before: no pack, no files, Play goes on.
void PublisherGamesThePackDoesNotCoverAreUntouched() {
  {
    PublisherFixture f("999");
    RuntimeHost host(f.config);
    f.PrepareReady(host);
    CHECK(Read(f.title / "proxy.dll") == "game-proxy" && !fs::exists(f.title / "helper.dll"));
    CHECK(f.Logged("publisher stage app=220 publisher=rockstar skipped: not in the pack"));
    const auto refused = f.PlayHandled(host);
    CHECK(refused.play_refusal_codes.at(220) == kPlayRefusalPublisherUnsupported);
    CHECK(refused.play_refusals.at(220) == "This game isn't supported yet.");
    // The player is told why (#1210), not only that the game could not start.
    const auto shown = PlayRefusalFor(refused, 220);
    CHECK(shown.detail == "Could not start: This game isn't supported yet." &&
          shown.for_player == "This game isn't supported yet.");
    CHECK(!fs::exists(f.title / "credential.txt"));
    host.Shutdown();
  }
  {
    PublisherFixture f("220", false);
    RuntimeHost host(f.config);
    f.PrepareReady(host);
    CHECK(Read(f.title / "proxy.dll") == "game-proxy" && !fs::exists(f.title / "helper.dll"));
    auto snapshot = host.Snapshot();
    CHECK(!snapshot.installs[0].publisher);
    host.Play(220);
    snapshot = WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
    CHECK(!snapshot.play_refusals.count(220) && !fs::exists(f.title / "credential.txt"));
    CHECK(!f.Logged("publisher stage"));
    host.Shutdown();
  }
}

// An EA app copy added from a folder has no Steam app ID: the EA pack serves it when a content ID its
// __Installer/installerdata.xml names is in one of its titles' vars.content_ids, with that title. A copy whose content
// IDs no title names is left as it is.
void ImportedEaCopyIsServedByItsContentIds() {
  for (const bool listed : {true, false}) {
    PublisherFixture f;
    Write(f.pack / "stage.json", R"({ "version": 1,
  "titles": { "1237970": { "arch": "x64", "args": "", "program": "Bin/Game.exe",
                           "vars": { "content_ids": "1039093", "title": "Titanfall 2" } } },
  "files": [ { "source": "wintrust.dll", "target": "wintrust.dll" } ],
  "ini": { "target": "standin.ini", "lines": ["content_ids=${title.content_ids}", "app=${app}"] }
})", 0644);
    Write(f.pack / "wintrust.dll", "stand-in", 0644);
    f.config.publisher_release = [pack = f.pack](Publisher publisher) {
      if (publisher != Publisher::kEA) return PublisherReleaseResult{false, {}, "no pack"};
      return PublisherReleaseResult{true, pack.string(), {}};
    };
    const auto folder = f.fixture.root / fs::path(kImportedRoot).relative_path();
    WriteImportedGame(folder);
    Write(folder / "__Installer/installerdata.xml", std::string(R"(<?xml version="1.0" encoding="utf-8"?>
<DiPManifest version="4.0">
  <contentIDs><contentID>)") + (listed ? "1039093" : "71530") + R"(</contentID></contentIDs>
  <gameTitles><gameTitle locale="en_US">Titanfall 2</gameTitle></gameTitles>
</DiPManifest>
)", 0644);
    RuntimeHost host(f.config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    const auto number = *host.RuntimeNumberFor(playden::GameId::Local(kImportedId));
    host.Prepare(ImportedRequest(number, kImportedRoot));
    const auto ready = WaitFor(host, [number](const RuntimeSnapshot& s) {
      return !s.preparing_app &&
             (s.refusals.count(number) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (ready.refusals.count(number)) std::fprintf(stderr, "Prepare refused: %s\n", ready.refusals.at(number).c_str());
    CHECK(!ready.refusals.count(number) && ready.installs.size() == 1);
    const auto app = std::to_string(number);
    if (listed) {
      // Staged beside the game's program, with the pack's title and its key for ${app}.
      CHECK(ready.installs[0].publisher == Publisher::kEA);
      CHECK(Read(folder / "Bin/wintrust.dll") == "stand-in");
      CHECK(Read(folder / "Bin/standin.ini") == "content_ids=1039093\r\napp=1237970\r\n");
      CHECK(f.Logged("publisher app=" + app + " publisher=ea folder=Bin content_ids=1039093 listed_as=1237970"));
      CHECK(f.Logged("publisher stage app=" + app + " publisher=ea changed=wintrust.dll,standin.ini"));
    } else {
      CHECK(!ready.installs[0].publisher);
      CHECK(!fs::exists(folder / "Bin/wintrust.dll") && !fs::exists(folder / "Bin/standin.ini"));
      CHECK(f.Logged("publisher app=" + app + " publisher=ea left as it is: the pack lists none of content_ids=71530"));
      CHECK(!f.Logged("publisher stage"));
    }
    host.Shutdown();
  }
}

// Game settings › EA app for an EA game the pack doesn't list (#1474): Automatic serves it through the pack's default
// title when it has EA's licence check (Core/Activation64.dll beside its program), with its own content IDs and name;
// On serves it without one; Off serves none, a listed game included. Each shows the row.
void UnlistedEaGameFollowsTheEaAppRow() {
  struct Case {
    const char* name;
    const char* choice;  // "" = never set
    bool listed;
    bool activation;
    bool served;
    // Another program beside the game's, so EA's data names no folder: the stand-in still goes beside the program.
    bool two_programs = false;
    // An earlier serving's record in another folder, without a licence check there: not one for Automatic.
    bool stale_record = false;
  };
  for (const auto& test : {Case{"auto, licence check", "", false, true, true},
                           Case{"auto, no licence check", "", false, false, false},
                           Case{"on, no licence check", "on", false, false, true},
                           Case{"off, licence check", "off", false, true, false},
                           Case{"off, listed", "off", true, true, false},
                           Case{"auto, licence check, two programs", "", false, true, true, true},
                           Case{"on, two programs", "on", false, false, true, true},
                           Case{"auto, stale record only", "", false, false, false, false, true}}) {
    std::fprintf(stderr, "case: %s\n", test.name);
    PublisherFixture f;
    Write(f.pack / "stage.json", R"({ "version": 1,
  "titles": { "1237970": { "arch": "x64", "args": "", "vars": { "content_ids": "1039093", "title": "Titanfall 2" } } },
  "default_title": { "status": "untested", "args": "", "vars": { "content_ids": "", "title": "" } },
  "files": [ { "source": "wintrust.dll", "target": "wintrust.dll" } ],
  "ini": { "target": "standin.ini", "lines": ["content_ids=${title.content_ids}", "title=${title.title}"] }
})", 0644);
    Write(f.pack / "wintrust.dll", "stand-in", 0644);
    f.config.publisher_release = [pack = f.pack](Publisher publisher) {
      if (publisher != Publisher::kEA) return PublisherReleaseResult{false, {}, "no pack"};
      return PublisherReleaseResult{true, pack.string(), {}};
    };
    if (*test.choice) {
      GameSettingsRecord saved;
      saved.revision = 1;
      saved.overrides["ea_app"] = test.choice;
      f.config.settings_record = [saved](const playden::GameId&) { return std::optional<GameSettingsRecord>(saved); };
    }
    const auto folder = f.fixture.root / fs::path(kImportedRoot).relative_path();
    WriteImportedGame(folder);
    if (test.activation) Write(folder / "Bin/Core/Activation64.dll", "MZ", 0644);
    if (test.two_programs) fs::copy_file(folder / "Bin/Game.exe", folder / "Bin/Config.exe");
    if (test.stale_record) Write(folder / "Old/.playden-publisher-stage", "pack=ea\n", 0644);
    Write(folder / "__Installer/installerdata.xml", std::string(R"(<?xml version="1.0" encoding="utf-8"?>
<DiPManifest version="4.0">
  <contentIDs><contentID>)") + (test.listed ? "1039093" : "1026480") + R"(</contentID><contentID>1026480_pc</contentID></contentIDs>
  <gameTitles><gameTitle locale="en_US">Mirror's Edge Catalyst</gameTitle></gameTitles>
</DiPManifest>
)", 0644);
    RuntimeHost host(f.config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    const auto number = *host.RuntimeNumberFor(playden::GameId::Local(kImportedId));
    host.Prepare(ImportedRequest(number, kImportedRoot));
    const auto ready = WaitFor(host, [number](const RuntimeSnapshot& s) {
      return !s.preparing_app &&
             (s.refusals.count(number) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    CHECK(!ready.refusals.count(number) && ready.installs.size() == 1);
    CHECK(ready.ea_choice_games.count(number) && !ready.publisher_choice_games.count(number));
    const auto app = std::to_string(number);
    if (test.served) {
      CHECK(ready.installs[0].publisher == Publisher::kEA);
      CHECK(Read(folder / "Bin/wintrust.dll") == "stand-in");
      CHECK(Read(folder / "Bin/standin.ini") ==
            "content_ids=1026480,1026480_pc\r\ntitle=Mirror's Edge Catalyst\r\n");
      CHECK(f.Logged("publisher app=" + app + " publisher=ea folder=Bin content_ids=1026480,1026480_pc ea_app=" +
                     (*test.choice ? test.choice : "auto") + (test.activation ? " activation" : "") +
                     " unlisted program=Bin/Game.exe arch=pe64"));
    } else {
      CHECK(!ready.installs[0].publisher);
      CHECK(!fs::exists(folder / "Bin/wintrust.dll") && !fs::exists(folder / "Bin/standin.ini"));
      CHECK(f.Logged(*test.choice ? "publisher app=" + app + " publisher=ea left as it is: ea_app=off"
                                  : "publisher app=" + app + " publisher=ea left as it is: the pack lists none of "
                                                             "content_ids=1026480,1026480_pc ea_app=auto"));
    }
    host.Shutdown();
  }
}

// A Steam game that starts through the EA app and isn't in the EA pack: with EA's licence check, Automatic serves it
// through the default title; without one, it is left as it is and starts (before the EA app row, Play refused it as
// "isn't supported yet").
void UnlistedSteamEaGameFollowsTheEaAppRow() {
  for (const bool activation : {true, false}) {
    std::fprintf(stderr, "case: steam, %s\n", activation ? "licence check" : "no licence check");
    PublisherFixture f("999", false);
    Write(f.pack / "stage.json", R"({ "version": 1,
  "titles": { "1237970": { "arch": "x64", "args": "", "vars": { "content_ids": "1039093", "title": "Titanfall 2" } } },
  "default_title": { "status": "untested", "args": "", "vars": { "content_ids": "", "title": "" } },
  "files": [ { "source": "wintrust.dll", "target": "wintrust.dll" } ],
  "ini": { "target": "standin.ini", "lines": ["content_ids=${title.content_ids}", "title=${title.title}"] }
})", 0644);
    Write(f.pack / "wintrust.dll", "stand-in", 0644);
    f.config.publisher_release = [pack = f.pack](Publisher publisher) {
      if (publisher != Publisher::kEA) return PublisherReleaseResult{false, {}, "no pack"};
      return PublisherReleaseResult{true, pack.string(), {}};
    };
    const auto game = f.fixture.root / "data/homebrew/FAKE77031/games/220";
    std::string pe(0x80 + 26, '\0');
    pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
    pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
    Write(game / "hl2.exe", pe, 0644);
    if (activation) Write(game / "Core/Activation64.dll", "MZ", 0644);
    Write(game / "__Installer/installerdata.xml", R"(<?xml version="1.0" encoding="utf-8"?>
<DiPManifest version="4.0">
  <contentIDs><contentID>1026480</contentID></contentIDs>
  <runtime><launcher><filePath>hl2.exe</filePath></launcher></runtime>
  <gameTitles><gameTitle locale="en_US">Mirror's Edge Catalyst</gameTitle></gameTitles>
</DiPManifest>
)", 0644);
    RuntimeHost host(f.config);
    f.PrepareReady(host);
    const auto ready = host.Snapshot();
    CHECK(ready.installs.size() == 1 && ready.ea_choice_games.count(220) && !ready.publisher_choice_games.count(220));
    if (activation) {
      CHECK(ready.installs[0].publisher == Publisher::kEA);
      CHECK(Read(game / "wintrust.dll") == "stand-in");
      CHECK(Read(game / "standin.ini") == "content_ids=1026480\r\ntitle=Mirror's Edge Catalyst\r\n");
      CHECK(f.Logged("publisher app=220 publisher=ea folder=. content_ids=1026480 ea_app=auto activation unlisted "
                     "program=hl2.exe arch=pe64"));
      // The pack's default title is untested, but it stands for every unlisted game: Play doesn't ask about it.
      const auto played = f.PlayHandled(host);
      CHECK(!played.play_refusal_codes.count(220) || played.play_refusal_codes.at(220) != kPlayRefusalPublisherUntested);
      CHECK(!f.Logged("publisher untested app=220 asks the player first"));
    } else {
      CHECK(!ready.installs[0].publisher && !fs::exists(game / "wintrust.dll"));
      CHECK(f.Logged("publisher app=220 publisher=ea left as it is: the pack lists none of content_ids=1026480 ea_app=auto"));
      const auto played = f.PlayHandled(host);
      CHECK(!played.play_refusals.count(220));
    }
    host.Shutdown();
  }
}

// The pack decides an imported EA copy by its content IDs, so a newer pack decides again while Playden runs: a copy
// an earlier pack didn't list is served at its next Play, with the pack's DLL overrides in its published profile.
// Removed while no pack can be loaded, what Playden placed still leaves the player's folder, from its record. A pack
// program the copy doesn't have gives way to the one its installerdata.xml names.
void ImportedEaCopyFollowsItsPack() {
  // Without a program the player chose, and with one (the import's).
  for (const bool picked : {false, true}) {
    PublisherFixture f;
    if (picked) {
      // As the import does: the player's program, which stays the default when the pack's program is added.
      GameSettingsRecord saved;
      saved.revision = 1;
      saved.overrides["launch_option"] = "program";
      saved.overrides["program"] = "Bin/Game.exe";
      f.config.settings_record = [saved](const playden::GameId&) { return std::optional<GameSettingsRecord>(saved); };
    }
    const auto earlier = f.fixture.root / "earlier-pack";
    fs::create_directories(earlier);
    const auto stage = [](const std::string& vars) {
      return R"({ "version": 1,
    "titles": { "1237970": { "arch": "x64", "args": "", "program": "Titanfall2.exe", "dll_overrides": "wintrust=n,b",
                             "vars": { )" + vars + R"( } } },
    "files": [ { "source": "wintrust.dll", "target": "wintrust.dll" } ],
    "ini": { "target": "standin.ini", "lines": ["app=${app}"] }
  })";
    };
    Write(earlier / "stage.json", stage(R"("title": "Titanfall 2")"), 0644);
    Write(earlier / "wintrust.dll", "stand-in", 0644);
    Write(f.pack / "stage.json", stage(R"("content_ids": "1039093")"), 0644);
    Write(f.pack / "wintrust.dll", "stand-in", 0644);
    // 0: an earlier pack that lists no content IDs, 1: this build's pack, 2: none.
    auto which = std::make_shared<std::atomic<int>>(0);
    f.config.publisher_release = [pack = f.pack, earlier, which](Publisher publisher) {
      if (publisher != Publisher::kEA || which->load() == 2) return PublisherReleaseResult{false, {}, "no pack"};
      if (which->load() == 0) return PublisherReleaseResult{true, earlier.string(), {}, "20261101.1"};
      return PublisherReleaseResult{true, pack.string(), {}};
    };
    const auto folder = f.fixture.root / fs::path(kImportedRoot).relative_path();
    WriteImportedGame(folder);
    Write(folder / "__Installer/installerdata.xml", R"(<?xml version="1.0" encoding="utf-8"?>
  <DiPManifest version="4.0">
    <contentIDs><contentID>1039093</contentID></contentIDs>
    <gameTitles><gameTitle locale="en_US">Titanfall 2</gameTitle></gameTitles>
  </DiPManifest>
  )", 0644);
    RuntimeHost host(f.config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    const auto number = *host.RuntimeNumberFor(playden::GameId::Local(kImportedId));
    const auto app = std::to_string(number);
    host.Prepare(ImportedRequest(number, kImportedRoot));
    const auto ready = WaitFor(host, [number](const RuntimeSnapshot& s) {
      return !s.preparing_app &&
             (s.refusals.count(number) || (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    CHECK(!ready.refusals.count(number) && ready.installs.size() == 1 && !ready.installs[0].publisher);
    CHECK(f.Logged("publisher app=" + app + " publisher=ea left as it is: the pack lists none of content_ids=1039093"));
    CHECK(!fs::exists(folder / "Bin/wintrust.dll"));
    const auto profiles = f.fixture.root / ("data/playden/games/local-" + std::string(kImportedId) + "/library/profiles");
    const auto profile = [&] {
      std::string text;
      std::error_code error;
      for (fs::directory_iterator it(profiles, error), end; !error && it != end; it.increment(error))
        if (it->path().extension() == ".profile") text += Read(it->path());
      return text;
    };
    CHECK(profile().find("wintrust=n,b") == std::string::npos);

    // This build's pack arrives (its download finished): the next Play serves the copy.
    which->store(1);
    host.RefreshPublishers();
    WaitFor(host, [](const RuntimeSnapshot& s) {
      // The copy shows as the pack's game (its markers) once the check found the pack, before any Play.
      return s.installs.size() == 1 && s.installs[0].publisher == Publisher::kEA &&
             s.installs[0].publisher_listed_as == 1237970;
    }, 30);
    host.Play(number);
    const auto played = WaitFor(host, [number](const RuntimeSnapshot& s) {
      return s.handoff_ready || s.play_refusals.count(number);
    }, 30);
    if (played.play_refusals.count(number)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(number).c_str());
    CHECK(played.handoff_ready);
    CHECK(f.Logged("publisher app=" + app + " publisher=ea folder=Bin content_ids=1039093 listed_as=1237970"));
    // The pack names the program where Steam's copy has it; this copy has it where its installerdata.xml says.
    CHECK(f.Logged("publisher program app=" + app + " program=Titanfall2.exe not in this copy: installerdata.xml names Bin/Game.exe"));
    CHECK(Read(folder / "Bin/wintrust.dll") == "stand-in");
    CHECK(Read(folder / "Bin/standin.ini") == "app=1237970\r\n");
    CHECK(profile().find("wintrust=n,b") != std::string::npos);
    const auto served = host.Snapshot();
    CHECK(served.installs.size() == 1 && served.installs[0].publisher == Publisher::kEA &&
          served.installs[0].publisher_listed_as == 1237970);

    host.Shutdown();

    // Playden starts again without a pack, and the PS5 title is removed: the stand-in leaves the folder; the game's own
    // files stay.
    which->store(2);
    f.config.removal_confirm_polls = 3;
    f.config.removal_poll_interval = std::chrono::milliseconds(1);
    f.config.unregister_title = [fixture = &f.fixture](const std::string&, const std::string&) {
      fixture->registered = false; fixture->submitted = false;
      return TitleRemoverResult{true, 0, "answered"};
    };
    RuntimeHost restarted(f.config);
    CHECK(restarted.Start());
    CHECK(WaitFor(restarted, Started).kit_available);
    const auto before = restarted.Snapshot().removals_handled;
    restarted.Remove(number, false);
    const auto removed =
        WaitFor(restarted, [before](const RuntimeSnapshot& s) { return s.removals_handled > before; }, 60);
    if (removed.removal_failures.count(number))
      std::fprintf(stderr, "Remove: %s\n", removed.removal_failures.at(number).c_str());
    CHECK(removed.installs.empty());
    CHECK(!fs::exists(folder / "Bin/wintrust.dll") && !fs::exists(folder / "Bin/standin.ini"));
    CHECK(fs::exists(folder / "Bin/Game.exe") && fs::exists(folder / "__Installer/installerdata.xml"));
    restarted.Shutdown();
  }
}

// A title the pack marks "untested": the first Play is refused with the untested code (the UI says so, with no
// "Can't play"), before the sign-in is asked for or anything placed. Play past the notice is remembered for the
// game, so later Plays and the sign-in's go straight on. A start from Home never asks.
void UntestedPublisherTitleAsksOnceBeforePlay() {
  PublisherFixture f;
  Write(f.pack / "stage.json", PublisherManifest("220", R"(, "status": "untested")"), 0644);
  RuntimeHost host(f.config);
  f.PrepareReady(host);
  // Staged as any listed title.
  CHECK(Read(f.title / "proxy.dll") == "proxy-32" && Read(f.title / "helper.dll") == "helper");
  const auto loaded = WaitFor(host, [](const RuntimeSnapshot& s) {
    return s.publishers.count(Publisher::kRockstar) && s.publishers.at(Publisher::kRockstar).pack_checked;
  });
  CHECK(loaded.publishers.at(Publisher::kRockstar).untested_titles == std::set<std::uint32_t>{220});
  CHECK(loaded.publishers.at(Publisher::kRockstar).listed_titles == std::set<std::uint32_t>{220});
  const auto seen_file = f.accounts / "publisher-untested-rockstar.v1";

  auto refused = f.PlayHandled(host);
  CHECK(refused.play_refusal_codes.at(220) == kPlayRefusalPublisherUntested);
  CHECK(refused.play_refusals.at(220) == "This game hasn't been tested with Playden yet.");
  CHECK(PlayRefusalFor(refused, 220).detail.empty() && PlayRefusalFor(refused, 220).for_player.empty());
  CHECK(!refused.handoff_ready && !fs::exists(f.title / "credential.txt") && !fs::exists(seen_file));
  CHECK(f.Logged("publisher untested app=220 asks the player first"));
  // Asked again until the player goes past it.
  refused = f.PlayHandled(host);
  CHECK(refused.play_refusal_codes.at(220) == kPlayRefusalPublisherUntested);

  // Past the notice: remembered, and Play goes on to the sign-in (signed out here).
  refused = f.PlayHandled(host, true);
  CHECK(refused.play_refusal_codes.at(220) == kPlayRefusalPublisherSignIn);
  CHECK(Read(seen_file) == "220\n");
  CHECK(f.Logged("publisher untested app=220 notice seen"));
  // The Play after the sign-in doesn't ask again.
  const auto good = host.SubmitPublisherSignInNow(Publisher::kRockstar, R"({"token":"c2VjcmV0dG9rZW4=","name":"Player"})",
                                                  std::chrono::seconds(30));
  CHECK(good.ok);
  host.Play(220);
  WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
  CHECK(!host.Snapshot().play_refusal_codes.count(220) && Read(f.title / "credential.txt") == "c2VjcmV0dG9rZW4=\n");
  host.Shutdown();

  // A new run reads what was seen; signing out keeps it.
  {
    std::string reason;
    CHECK(SignOutPublisherAccount(f.accounts.string(), Publisher::kRockstar, &reason));
    CHECK(PublisherUntestedNoticeSeen(f.accounts.string(), Publisher::kRockstar, 220));
  }
}

// The seen file can't be written (a folder in its place): the notice still shows only once this run, so the
// Play after the sign-in goes straight on.
void UntestedNoticeSeenWithoutTheFile() {
  PublisherFixture f;
  Write(f.pack / "stage.json", PublisherManifest("220", R"(, "status": "untested")"), 0644);
  fs::create_directories(f.accounts / "publisher-untested-rockstar.v1" / "blocked");
  RuntimeHost host(f.config);
  f.PrepareReady(host);
  CHECK(f.PlayHandled(host).play_refusal_codes.at(220) == kPlayRefusalPublisherUntested);
  CHECK(f.PlayHandled(host, true).play_refusal_codes.at(220) == kPlayRefusalPublisherSignIn);
  CHECK(f.Logged("publisher untested app=220 notice seen, not remembered"));
  CHECK(f.PlayHandled(host).play_refusal_codes.at(220) == kPlayRefusalPublisherSignIn);
  host.Shutdown();
}

// A start from Home places the credential of an untested title without asking: it can't show the notice.
void UntestedPublisherTitleStartsFromHome() {
  PublisherFixture f;
  Write(f.pack / "stage.json", PublisherManifest("220", R"(, "status": "untested")"), 0644);
  f.fixture.registers = false;
  RuntimeHost host(f.config);
  f.host = &host;
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  CHECK(host.SubmitPublisherSignInNow(Publisher::kRockstar, R"({"token":"c2VjcmV0dG9rZW4=","name":"Player"})",
                                      std::chrono::seconds(30)).ok);
  host.Prepare(Hl2());
  WaitFor(host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && s.installs[0].awaiting_registration;
  }, 60);
  CHECK(Read(f.title / "credential.txt") == "c2VjcmV0dG9rZW4=\n");
  CHECK(f.Logged("publisher credential app=220 placed") && !f.Logged("publisher untested app=220"));
  CHECK(!PublisherUntestedNoticeSeen(f.accounts.string(), Publisher::kRockstar, 220));
  host.Shutdown();
}

// A Rockstar game without the publisher pack can't be prepared, and says why.
void PublisherGameWithoutPackSaysWhy() {
  PublisherFixture f;
  f.config.publisher_release = nullptr;  // the real pack lookup
  f.config.publisher_root = "/data/playden/publisher";
  RuntimeHost host(f.config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(Hl2());
  const auto refused = WaitFor(host, [](const RuntimeSnapshot& s) { return s.prepares_handled > 0; }, 60);
  const std::string wanted = "Games from Rockstar Games need the publisher pack. Install it from builds.playden.club.";
  CHECK(refused.refusals.count(220) && refused.refusals.at(220) == wanted);
  const auto view = WaitFor(host, [](const RuntimeSnapshot& s) {
    return s.publishers.count(Publisher::kRockstar) && s.publishers.at(Publisher::kRockstar).pack_checked;
  }).publishers.at(Publisher::kRockstar);
  CHECK(!view.pack_ready && view.pack_message == wanted);
  CHECK(Read(f.title / "proxy.dll") == "game-proxy");
  host.Shutdown();
}

// While this build's pack isn't on the console yet (its download hasn't finished), a game starts with an earlier
// pack still there, and the game's runtime is kept for that pack.
void PublisherGameStartsWithAnEarlierPack() {
  PublisherFixture f;
  f.config.publisher_release = nullptr;  // the real pack lookup
  f.config.publisher_root = "/data/playden/publisher";
  f.config.publisher_pack_download = true;
  const std::map<std::string, std::string> files = {{"stage.json", PublisherManifest("220")},
                                                    {"proxy32.dll", "proxy-32"},
                                                    {"helper.dll", "helper"},
                                                    {"page/index.html", "<html></html>"}};
  std::string tar;
  std::map<std::string, std::string> digests;
  for (const auto& [name, data] : files) {
    if (name == "page/index.html") tar += tzst_fixture::Directory("page");
    tar += tzst_fixture::File(name, data);
    digests[name] = *HashArtifactBytes(data);
  }
  const auto archive = tzst_fixture::Frame(tar + tzst_fixture::End());
  const PublisherRelease earlier{Publisher::kRockstar, "playden-rgschost-0.9.tzst", *HashArtifactBytes(archive),
                                 PublisherTreeDigest(digests), {"stage.json"}, archive.size()};
  Write(f.fixture.root / "data/playden/publisher/0.9" / earlier.archive, archive, 0644);
  f.config.earlier_publisher_packs = {{"0.9", earlier}};
  RuntimeHost host(f.config);
  f.host = &host;
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(Hl2());
  const auto ready = WaitFor(host, [](const RuntimeSnapshot& s) { return s.prepares_handled > 0 && !s.preparing_app; }, 60);
  CHECK(!ready.refusals.count(220));
  CHECK(f.Logged(std::string("publisher pack rockstar using earlier pack 0.9 until ") +
                 playden::runtime::kPublisherPackVersion + " is ready"));
  CHECK(f.runtime_pack == "0.9");
  CHECK(Read(f.title / "helper.dll") == "helper");
  const auto view = WaitFor(host, [](const RuntimeSnapshot& s) {
    return s.publishers.count(Publisher::kRockstar) && s.publishers.at(Publisher::kRockstar).pack_checked;
  }).publishers.at(Publisher::kRockstar);
  CHECK(view.pack_ready);

  // This build's archive shows up (here a damaged one): Play checks it once, and the earlier pack stays.
  const auto pinned = f.fixture.root / "data/playden/publisher" / playden::runtime::kPublisherPackVersion /
                      playden::runtime::PinnedPublisherRelease(Publisher::kRockstar)->archive;
  Write(pinned, "not the pack", 0644);
  const auto checks = [&] {
    std::lock_guard<std::mutex> lock(*f.log_mutex);
    return std::count_if(f.log->begin(), f.log->end(), [](const std::string& line) {
      return line.find("changed: checking it again over earlier pack 0.9") != std::string::npos;
    });
  };
  const auto play = [&] {
    const auto handled = host.Snapshot().plays_handled;
    host.Play(220);
    WaitFor(host, [handled](const RuntimeSnapshot& s) { return s.plays_handled > handled; }, 60);
  };
  play();
  CHECK(checks() == 1);
  CHECK(f.Logged("publisher pack rockstar using earlier pack 0.9 until"));
  CHECK(host.Snapshot().publishers.at(Publisher::kRockstar).pack_ready);
  play();
  CHECK(checks() == 1);  // unchanged: not hashed again
  host.Shutdown();
}

// A pack put in place while Playden runs (its download, an upload) is loaded without a restart, with its sign-in page
// (#1600); pack_check says which look the view is from.
void PublisherPackIsPickedUpWhilePlaydenRuns() {
  PublisherFixture f;
  f.config.publisher_release = nullptr;  // the real pack lookup
  f.config.publisher_root = "/data/playden/publisher";
  f.config.publisher_pack_download = true;
  const std::map<std::string, std::string> files = {{"stage.json", PublisherManifest("220")},
                                                    {"proxy32.dll", "proxy-32"},
                                                    {"helper.dll", "helper"},
                                                    {"page/index.html", "<html></html>"}};
  std::string tar;
  std::map<std::string, std::string> digests;
  for (const auto& [name, data] : files) {
    if (name == "page/index.html") tar += tzst_fixture::Directory("page");
    tar += tzst_fixture::File(name, data);
    digests[name] = *HashArtifactBytes(data);
  }
  const auto archive = tzst_fixture::Frame(tar + tzst_fixture::End());
  // Pinned as an earlier pack: this build's own archive can't be made here.
  const PublisherRelease release{Publisher::kRockstar, "playden-rgschost-0.9.tzst", *HashArtifactBytes(archive),
                                 PublisherTreeDigest(digests), {"stage.json"}, archive.size()};
  f.config.earlier_publisher_packs = {{"0.9", release}};
  RuntimeHost host(f.config);
  CHECK(host.Start());
  const auto looked = [&](std::uint64_t check) {
    return WaitFor(host, [check](const RuntimeSnapshot& s) {
      return s.publishers.count(Publisher::kRockstar) && s.publishers.at(Publisher::kRockstar).pack_checked &&
             s.publishers.at(Publisher::kRockstar).pack_check >= check;
    }).publishers.at(Publisher::kRockstar);
  };
  const auto before = looked(1);
  CHECK(!before.pack_ready && before.signin_page.empty() && !before.pack_message.empty());
  Write(f.fixture.root / "data/playden/publisher/0.9" / release.archive, archive, 0644);
  const auto check = host.RefreshPublishers();
  CHECK(check > before.pack_check);
  const auto after = looked(check);
  CHECK(after.pack_ready && after.pack_message.empty() && Read(after.signin_page) == "<html></html>");
  host.Shutdown();
}

// With the pack download on (publisher-pack-download), a missing pack points to Settings, where its download is.
void PublisherGameWithoutPackPointsToTheDownload() {
  PublisherFixture f;
  f.config.publisher_release = nullptr;  // the real pack lookup
  f.config.publisher_root = "/data/playden/publisher";
  f.config.publisher_pack_download = true;
  RuntimeHost host(f.config);
  CHECK(host.Start());
  CHECK(WaitFor(host, Started).kit_available);
  host.Prepare(Hl2());
  const auto refused = WaitFor(host, [](const RuntimeSnapshot& s) { return s.prepares_handled > 0; }, 60);
  const std::string wanted = "Games from Rockstar Games need the Rockstar Games pack. Playden downloads it by itself; "
                             "if the download stopped, try again in Settings › Publishers.";
  CHECK(refused.refusals.count(220) && refused.refusals.at(220) == wanted);
  host.Shutdown();
}

namespace {
// A publisher game whose Steam entry is a launcher (Start.exe) and whose pack may name the program
// that starts the game instead: app 4300, both 64-bit, the title folder found by title.rgl.
struct PublisherProgramFixture {
  PublisherFixture f;
  fs::path game;
  std::shared_ptr<std::map<std::uint32_t, GameSettingsRecord>> saved =
      std::make_shared<std::map<std::uint32_t, GameSettingsRecord>>();
  explicit PublisherProgramFixture(const std::string& program, bool program_present = true) {
    game = f.fixture.root / "data/homebrew/FAKE77031/games/4300";
    std::string pe(0x80 + 26, '\0');
    pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
    pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
    Write(game / "Start.exe", pe, 0644);
    if (program_present) Write(game / "Game/game64.exe", pe + "game", 0644);
    Write(game / "Title/title.rgl", "RGLM-example", 0644);
    CHECK(chmod(game.c_str(), 0755) == 0);
    WriteManifest(program);
    f.config.settings_record = [saved = saved](const playden::GameId& id) -> std::optional<GameSettingsRecord> {
      const auto app = id.steam_app();
      const auto found = app ? saved->find(*app) : saved->end();
      return found == saved->end() ? std::nullopt : std::optional<GameSettingsRecord>(found->second);
    };
  }
  void WriteManifest(const std::string& program) {
    Write(f.pack / "stage.json", R"({
  "version": 1,
  "account": {
    "name": "Example Publisher",
    "display_fields": ["name"],
    "stage_fields": ["token"],
    "stage_pattern": { "charset": "base64", "min": 8, "max": 64 },
    "max_bytes": 4096
  },
  "titles": { "4300": { "arch": "x64", "args": "")" +
                                     (program.empty() ? std::string() : ", \"program\": \"" + program + "\"") + R"( } },
  "files": [ { "source": "helper.dll", "target": "helper.dll" } ],
  "credential_file": "credential.txt"
})", 0644);
  }
  static RuntimePrepareRequest Request() {
    RuntimePrepareRequest request{4300, "/data/homebrew/FAKE77031/games/4300", "internal", "Example Title"};
    request.launches = {{"", "Play", "Start.exe", "", ""}};
    return request;
  }
  static RuntimeSnapshot Prepared(RuntimeHost& host) {
    host.Prepare(Request());
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(4300) ||
                                  (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (done.refusals.count(4300)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(4300).c_str());
    return done;
  }
  static RuntimeSnapshot Played(RuntimeHost& host) {
    const auto handled = host.Snapshot().plays_handled;
    host.Play(4300);
    return WaitFor(host, [handled](const RuntimeSnapshot& s) { return s.plays_handled > handled; }, 30);
  }
};
}  // namespace

namespace {
// A made-up NSIS installer: the first header at 512, raw Deflate blocks, a CRC.
std::string NsisInstaller(const std::vector<std::string>& blocks) {
  const auto put = [](std::string* out, std::uint32_t value) {
    for (int i = 0; i < 4; ++i) out->push_back(static_cast<char>((value >> (8 * i)) & 0xff));
  };
  std::string data;
  for (const auto& block : blocks) {
    std::size_t size = 0;
    void* heap = tdefl_compress_mem_to_heap(block.data(), block.size(), &size, 128);
    CHECK(heap);
    put(&data, static_cast<std::uint32_t>(size) | 0x80000000u);
    data.append(static_cast<const char*>(heap), size);
    mz_free(heap);
  }
  std::string out(512, 'S');
  put(&out, 0);
  put(&out, 0xDEADBEEFu);
  out += "NullsoftInst";
  put(&out, 0);
  put(&out, static_cast<std::uint32_t>(28 + data.size() + 4));
  return out + data + "CRC!";
}
}  // namespace

// A Ubisoft Connect game (its loader beside Steam's program): the pack needs no account. Prepare downloads the
// publisher's installer once and takes the allowed DLL from it, stages it with the pack's files, writes the pack's
// machine registry value with the title folder, and the pack's program starts with its arguments. Play needs no
// sign-in, and doesn't download again.
void UbisoftGamePreparesAndPlaysWithoutSignIn(bool network_down = false, bool restart_without_dll = false,
                                              bool remove_without_pack = false, bool other_arch_vendor = false) {
  PublisherFixture f;
  const auto game = f.fixture.root / "data/homebrew/FAKE77031/games/4300";
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(game / "bin/Start.exe", pe, 0644);
  Write(game / "bin/game64.exe", pe + "game", 0644);
  Write(game / "bin/upc_r1_loader.dll", "loader", 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  const std::string real = "Ubisoft's own DLL " + std::string(3000, 'u');
  Write(f.pack / "stage.json", R"({
  "version": 1,
  "titles": { "4300": { "arch": "x64", "args": "", "program": "bin/game64.exe",
                        "program_args": "-upc_session_id playden" } },
  "files": [
    { "source": "helper.dll", "target": ".pub/uplay_r1.dll" },
    { "vendor": "real.dll", "target": ".pub/uplay_r1_real.dll" })" +
                             // A 32-bit title's vendor DLL, not in this installer: the 64-bit title doesn't wait for it.
                             std::string(other_arch_vendor ? R"(,
    { "vendor": "real32.dll", "target": ".pub/uplay_r1_32.dll", "arch": "x86" })" : "") + R"(
  ],
  "registry": [ { "key": "Software\\Ubisoft\\Launcher", "name": "InstallDir", "value": "${title_folder}\\.pub\\" } ],
  "vendor": { "label": "Ubisoft Connect", "url": "https://example.com/setup.exe", "max_bytes": 1048576,
              "format": "nsis", "files": { "real.dll": [")" + *HashArtifactBytes(real) + R"("])" +
                             std::string(other_arch_vendor ? R"(, "real32.dll": [")" + *HashArtifactBytes("absent") + R"("])" : "") + R"( } }
})", 0644);
  f.config.publisher_release = [pack = f.pack](Publisher publisher) {
    if (publisher != Publisher::kUbisoft) return PublisherReleaseResult{false, {}, "no pack"};
    return PublisherReleaseResult{true, pack.string(), {}};
  };
  const auto installer = NsisInstaller({"script", real, "other"});
  auto fetches = std::make_shared<std::atomic<int>>(0);
  f.config.fetch_size = [installer, fetches, network_down](const std::string& url, const std::atomic<bool>&,
                                                           std::string* error) -> std::optional<std::uint64_t> {
    CHECK(url == "https://example.com/setup.exe");
    ++*fetches;
    if (network_down) {
      *error = "no network";
      return std::nullopt;
    }
    return installer.size();
  };
  f.config.fetch_range = [installer](const std::string&, std::uint64_t offset, std::uint64_t length,
                                     const std::atomic<bool>&, std::string*) -> std::optional<std::string> {
    return installer.substr(offset, length);
  };
  auto host = std::make_unique<RuntimeHost>(f.config);
  CHECK(host->Start());
  CHECK(WaitFor(*host, Started).kit_available);
  RuntimePrepareRequest request{4300, "/data/homebrew/FAKE77031/games/4300", "internal", "Example Title"};
  request.launches = {{"", "Play", "bin/Start.exe", "", ""}};
  host->Prepare(request);
  auto done = WaitFor(*host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(4300) ||
                                (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (network_down) {
    // Refused, saying why; a Play right after doesn't download again, and says so.
    CHECK(done.refusals.count(4300) && done.refusals.at(4300) ==
          "Ubisoft Connect's files could not be downloaded (the download didn't start (no network)). Check the network "
          "connection and try again.");
    CHECK(*fetches == 1 && host->Snapshot().work_step.empty());
    host->Prepare(request);
    WaitFor(*host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && s.refusals.count(4300) &&
             s.refusals.at(4300).find("try again in a minute") != std::string::npos;
    }, 60);
    CHECK(*fetches == 1);
    CHECK(f.Logged("publisher vendor app=4300 publisher=ubisoft waits: failed a moment ago"));
    host->Shutdown();
    return;
  }
  if (done.refusals.count(4300)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(4300).c_str());
  CHECK(done.installs.size() == 1 && done.installs[0].publisher == Publisher::kUbisoft);
  CHECK(*fetches == 1);
  CHECK(f.Logged("publisher vendor app=4300 publisher=ubisoft ok=1 downloaded=1 taken=real.dll"));
  // The DLL is kept once per console and staged with the pack's file; the installer is gone.
  const auto vendor = f.fixture.root / "data/playden/publisher-work/vendor/ubisoft";
  CHECK(Read(vendor / "real.dll") == real && !fs::exists(vendor / ".installer"));
  CHECK(Read(game / ".pub/uplay_r1_real.dll") == real && Read(game / ".pub/uplay_r1.dll") == "helper");
  // The pack's program, with its arguments, is the default entry.
  const auto& entries = done.generated_recipes.at(0).launch_entries;
  CHECK(entries[0].id == "publisher" && entries[0].executable == "bin/game64.exe" &&
        entries[0].arguments == "-upc_session_id playden");
  // The machine registry value names the title folder as the game sees it, in both views.
  const auto system = Read(f.fixture.root / "data/playden/games/steam-4300/library/prefixes/game/system.reg");
  const std::string value = R"("InstallDir"="Z:\\data\\homebrew\\FAKE77031\\games\\4300\\.pub\\")";
  CHECK(system.find("[Software\\\\Ubisoft\\\\Launcher]") != std::string::npos);
  CHECK(system.find("[Software\\\\Wow6432Node\\\\Ubisoft\\\\Launcher]") != std::string::npos);
  CHECK(system.find(value) != std::string::npos);
  if (remove_without_pack) {
    // The pack is gone after a restart (removed by FTP, or this Playden no longer finds it): removing the game's PS5
    // title still takes Playden's files out of the game's folder, from the record of what it placed.
    host->Shutdown();
    f.config.publisher_release = [](Publisher) { return PublisherReleaseResult{false, {}, "no pack"}; };
    f.config.removal_confirm_polls = 3;
    f.config.removal_poll_interval = std::chrono::milliseconds(1);
    f.config.unregister_title = [fixture = &f.fixture](const std::string&, const std::string&) {
      fixture->registered = false; fixture->submitted = false;
      return TitleRemoverResult{true, 0, "answered"};
    };
    host = std::make_unique<RuntimeHost>(f.config);
    CHECK(host->Start());
    CHECK(WaitFor(*host, Started).kit_available);
    const auto removals = host->Snapshot().removals_handled;
    host->Remove(4300, false);
    const auto removed = WaitFor(*host, [removals](const RuntimeSnapshot& s) { return s.removals_handled > removals; }, 30);
    if (removed.removal_failures.count(4300))
      std::fprintf(stderr, "Remove failed: %s\n", removed.removal_failures.at(4300).c_str());
    CHECK(!removed.removal_failures.count(4300) && removed.installs.empty());
    CHECK(!fs::exists(game / ".pub/uplay_r1.dll") && !fs::exists(game / ".pub/uplay_r1_real.dll"));
    CHECK(fs::exists(game / "bin/game64.exe"));
    host->Shutdown();
    return;
  }
  if (restart_without_dll) {
    // Newer settings republished at start-up while the DLL is gone: nothing is downloaded then (only for work the
    // player starts), and that isn't held against the next Play, which downloads it.
    host->Shutdown();
    fs::remove(vendor / "real.dll");
    GameSettingsRecord newer;
    newer.revision = 1000;
    f.config.settings_record = [newer](const playden::GameId&) -> std::optional<GameSettingsRecord> { return newer; };
    host = std::make_unique<RuntimeHost>(f.config);
    CHECK(host->Start());
    CHECK(WaitFor(*host, Started).kit_available);
    CHECK(f.Logged("publisher vendor app=4300 publisher=ubisoft waits for Play: start-up and background work don't download"));
    CHECK(*fetches == 1);
    // Nothing refused: the game is still ready.
    const auto restarted = host->Snapshot();
    CHECK(!restarted.refusals.count(4300) && !restarted.play_refusals.count(4300));
    CHECK(restarted.installs.size() == 1 && restarted.installs[0].state == PreparationState::kReady);
    host->Play(4300);
    const auto played =
        WaitFor(*host, [](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(4300); }, 30);
    if (played.play_refusals.count(4300)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(4300).c_str());
    CHECK(played.handoff_ready && *fetches == 2 && Read(vendor / "real.dll") == real);
    host->Shutdown();
    return;
  }
  // No account: Settings says so, and Play goes on without a sign-in or a credential.
  const auto snapshot = WaitFor(*host, [](const RuntimeSnapshot& s) {
    return s.publishers.count(Publisher::kUbisoft) && s.publishers.at(Publisher::kUbisoft).pack_checked;
  });
  CHECK(!snapshot.publishers.at(Publisher::kUbisoft).needs_account);
  CHECK(snapshot.publishers.at(Publisher::kUbisoft).name == "Ubisoft Connect");
  host->Play(4300);
  const auto played = WaitFor(*host, [](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(4300); }, 30);
  if (played.play_refusals.count(4300)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(4300).c_str());
  CHECK(played.handoff_ready && !played.play_refusals.count(4300));
  CHECK(*fetches == 1);  // kept: nothing downloaded again
  CHECK(host->Handoff());
  host->Shutdown();

}

// Game settings › Ubisoft Connect = Automatic serves a game the pack doesn't list when its Steam page names Ubisoft
// Connect: also when Playden reads the page after the game was prepared, and after a restart that hasn't read it again.
// Off still wins.
void UbisoftConnectAutomaticFollowsSteamPage() {
  const std::string stage = R"({ "version": 1, "titles": { "9999": { "arch": "x86", "args": "" } },
      "default_title": { "args": "-uplay_steam_mode", "program_args": "-upc_session_id playden" },
      "files": [ { "source": "helper.dll", "target": ".pub/uplay_r1.dll", "arch": "x86" },
                 { "source": "helper64.dll", "target": ".pub/uplay_r164.dll", "arch": "x64" } ],
      "ini": { "target": ".pub/pdubi.ini", "lines": [ "appid=${app}", "args=${title.args}" ] },
      "registry": [ { "key": "Software\\Ubisoft\\Launcher", "name": "InstallDir", "value": "${title_folder}\\.pub\\" } ]
    })";
  for (const bool off : {false, true}) {
    PublisherFixture f;
    const auto game = f.fixture.root / "data/homebrew/FAKE77031/games/4300";
    std::string pe(0x80 + 26, '\0');
    pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
    pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
    Write(game / "Start.exe", pe, 0644);
    Write(game / "uplay_r1_loader64.dll", "loader", 0644);
    CHECK(chmod(game.c_str(), 0755) == 0);
    Write(f.pack / "stage.json", stage, 0644);
    Write(f.pack / "helper64.dll", "helper-64", 0644);
    f.config.publisher_release = [pack = f.pack](Publisher publisher) {
      if (publisher != Publisher::kUbisoft) return PublisherReleaseResult{false, {}, "no pack"};
      return PublisherReleaseResult{true, pack.string(), {}};
    };
    if (off) {
      GameSettingsRecord saved;
      saved.revision = 1;
      saved.overrides["ubisoft_connect"] = "off";
      f.config.settings_record = [saved](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
    }
    const auto profile = f.fixture.root / "data/playden/games/steam-4300/library/profiles/playden-steam-4300.profile";
    auto host = std::make_unique<RuntimeHost>(f.config);
    CHECK(host->Start());
    CHECK(WaitFor(*host, Started).kit_available);
    RuntimePrepareRequest request{4300, "/data/homebrew/FAKE77031/games/4300", "internal", "Example Title"};
    request.launches = {{"", "Play", "Start.exe", "", ""}};
    if (off) request.store_publisher = "ubisoft";
    host->Prepare(request);
    const auto done = WaitFor(*host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(4300) ||
                                  (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (done.refusals.count(4300)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(4300).c_str());
    CHECK(done.installs.size() == 1);
    if (off) {
      CHECK(!done.installs[0].publisher && !fs::exists(game / ".pub"));
      CHECK(f.Logged("publisher app=4300 publisher=ubisoft left as it is: ubisoft_connect=off"));
      host->Shutdown();
      continue;
    }
    // Steam's page not read yet: an ordinary game.
    CHECK(!done.installs[0].publisher && !fs::exists(game / ".pub"));
    CHECK(f.Logged("publisher app=4300 publisher=ubisoft left as it is: the pack doesn't list it steam_names=unknown"));
    CHECK(Read(profile).find("-upc_session_id") == std::string::npos);
    // The page names Ubisoft Connect: the record keeps it, and the next Play serves the game with the pack's arguments.
    host->SetStorePublishers({{4300, "ubisoft"}});
    for (int i = 0; i < 200 && !f.Logged("store publisher app=4300 unknown->ubisoft"); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(f.Logged("store publisher app=4300 unknown->ubisoft"));
    for (int round = 0; round < 2; ++round) {
      host->Play(4300);
      const auto played =
          WaitFor(*host, [](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(4300); }, 30);
      if (played.play_refusals.count(4300)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(4300).c_str());
      CHECK(played.handoff_ready);
      CHECK(Read(game / ".pub/uplay_r164.dll") == "helper-64" && !fs::exists(game / ".pub/uplay_r1.dll"));
      CHECK(Read(game / ".pub/pdubi.ini") == "appid=4300\r\nargs=-uplay_steam_mode\r\n");
      CHECK(Read(profile).find("arguments = -upc_session_id playden\n") != std::string::npos);
      CHECK(f.Logged("publisher play app=4300 publisher=ubisoft ubisoft_connect=auto steam_names=ubisoft unlisted"));
      // A restart that hasn't read the page again keeps serving it, from the record.
      host->Shutdown();
      if (round == 1) break;
      host = std::make_unique<RuntimeHost>(f.config);
      CHECK(host->Start());
      CHECK(WaitFor(*host, Started).kit_available);
    }
  }
}

// Game settings › DRM system calls = Automatic turns on the runtime kit's syscall dispatch for a game whose Steam page
// names Denuvo: also when Playden reads the page after the game was prepared, and after a restart that hasn't read it
// again. Any other game goes without, since the dispatch costs a syscall-heavy game most of its frame rate.
void DrmSystemCallsFollowSteamPage() {
  PublisherFixture f;
  f.kit.capabilities.push_back(kKitOpenGLZink);
  f.kit.capabilities.push_back(kKitSyscallDispatch);
  std::sort(f.kit.capabilities.begin(), f.kit.capabilities.end());
  f.config.admit_kit = [kit = f.kit](std::string*) { return std::optional<RuntimeKit>(kit); };
  const auto game = f.fixture.root / "data/homebrew/FAKE77031/games/4300";
  std::string pe(0x80 + 26, '\0');
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
  Write(game / "Start.exe", pe, 0644);
  CHECK(chmod(game.c_str(), 0755) == 0);
  const auto profile = f.fixture.root / "data/playden/games/steam-4300/library/profiles/playden-steam-4300.profile";
  auto host = std::make_unique<RuntimeHost>(f.config);
  CHECK(host->Start());
  CHECK(WaitFor(*host, Started).kit_available);
  RuntimePrepareRequest request{4300, "/data/homebrew/FAKE77031/games/4300", "internal", "Example Title"};
  request.launches = {{"", "Play", "Start.exe", "", ""}};
  host->Prepare(request);
  const auto done = WaitFor(*host, [](const RuntimeSnapshot& s) {
    return !s.preparing_app && (s.refusals.count(4300) ||
                                (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
  }, 60);
  if (done.refusals.count(4300)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(4300).c_str());
  CHECK(done.installs.size() == 1);
  // Steam's page not read yet: no dispatch.
  CHECK(fs::exists(profile) && Read(profile).find("PW_SYSCALL_DISPATCH") == std::string::npos);
  // The page names Denuvo: the record keeps it, and the next Play publishes the dispatch, also after a restart.
  host->SetStoreDrm({{4300, "denuvo"}});
  for (int i = 0; i < 200 && !f.Logged("store drm app=4300 unknown->denuvo"); ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  CHECK(f.Logged("store drm app=4300 unknown->denuvo"));
  for (int round = 0; round < 2; ++round) {
    host->Play(4300);
    const auto played =
        WaitFor(*host, [](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(4300); }, 30);
    if (played.play_refusals.count(4300)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(4300).c_str());
    CHECK(played.handoff_ready);
    CHECK(Read(profile).find("\nenv = PW_SYSCALL_DISPATCH=1\n") != std::string::npos);
    host->Shutdown();
    if (round == 1) break;
    host = std::make_unique<RuntimeHost>(f.config);
    CHECK(host->Start());
    CHECK(WaitFor(*host, Started).kit_available);
  }
  // A page that no longer names it turns it off again.
  host = std::make_unique<RuntimeHost>(f.config);
  CHECK(host->Start());
  CHECK(WaitFor(*host, Started).kit_available);
  host->SetStoreDrm({{4300, "none"}});
  for (int i = 0; i < 200 && !f.Logged("store drm app=4300 denuvo->none"); ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  host->Play(4300);
  CHECK(WaitFor(*host, [](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(4300); }, 30)
            .handoff_ready);
  CHECK(Read(profile).find("PW_SYSCALL_DISPATCH") == std::string::npos);
  host->Shutdown();
}

// A 64-bit Windows program whose sections are named the way Denuvo's protector leaves them (Maneater's: ".link",
// ".arch", ".ecode", ".sxdata"), starting in its ".debug$P".
std::string DenuvoLayoutProgram() {
  std::string pe(0x400, '\0');
  const auto put32 = [&pe](std::size_t at, std::uint32_t value) {
    for (int i = 0; i < 4; ++i) pe[at + i] = static_cast<char>((value >> (8 * i)) & 0xff);
  };
  pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
  pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x46] = 5; pe[0x54] = static_cast<char>(0xf0);
  pe[0x58] = 0x0b; pe[0x59] = 0x02;
  put32(0x58 + 16, 0x5010);
  const char* names[] = {".link", ".arch", ".ecode", ".sxdata", ".debug$P"};
  for (std::size_t i = 0; i < 5; ++i) {
    const std::size_t row = 0x58 + 0xf0 + i * 40;
    std::memcpy(&pe[row], names[i], std::strlen(names[i]));
    put32(row + 8, 0x1000);
    put32(row + 12, static_cast<std::uint32_t>(0x1000 * (i + 1)));
  }
  return pe;
}

// An Epic game has no Steam page to name Denuvo: Game settings › DRM system calls = Automatic follows its programs
// instead. One laid out the way Denuvo leaves it (Maneater's game program, beside the launcher Epic starts) turns the
// dispatch on when the game is prepared; a game without one goes without. A game prepared before Playden read its
// programs has them read at its next Play.
void DrmSystemCallsFollowEpicPrograms() {
  using playden::GameId;
  struct Case { bool prepared_before, recorded_none; };
  for (const auto& [prepared_before, recorded_none] : {Case{false, false}, Case{true, false}, Case{true, true}}) {
    const auto epic = GameId::Epic("d43a176b083c4f92867c2313c6326d26");
    Fixture fixture;
    GamesMove move;
    auto kit = SyntheticKit(fixture.root / "kit");
    kit.capabilities.push_back(playden::runtime::kKitSyscallDispatch);
    kit.capabilities.push_back(playden::runtime::kKitLauncherMode);
    kit.capabilities.push_back(playden::runtime::kKitOpenGLZink);  // the profile's [debug] env lines
    std::sort(kit.capabilities.begin(), kit.capabilities.end());
    unsigned uuids = 0;
    auto config = MoveConfig(fixture, kit, &uuids, move);
    const std::string console_root = "/data/playden-games/epic-d43a176b083c4f92867c2313c6326d26";
    const auto root = fixture.root / fs::path(console_root).relative_path();
    std::string pe(0x80 + 26, '\0');
    pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
    pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
    Write(root / "Maneater.exe", pe, 0644);
    if (!prepared_before) Write(root / "Maneater/Binaries/Win64/Maneater-Win64-Shipping.exe", DenuvoLayoutProgram(), 0644);
    else Write(root / "Maneater/Binaries/Win64/Maneater-Win64-Shipping.exe", pe, 0644);
    playden::installs::EpicRecord record;
    record.build_version = "1.0";
    record.manifest_sha1 = std::string(40, 'a');
    record.namespace_id = "tulip";
    record.catalog_item_id = "d43a176b083c4f92867c2313c6326d26";
    record.app_name = "Maneater";
    record.deployment_id = "dep_one";
    Write(root / playden::installs::kInstallRecordName,
          playden::installs::FormatEpicInstallRecord(epic, 4096, 1, "english", record,
                                                     {{"Maneater.exe", "", "", "Maneater"}}),
          0644);
    CHECK(chmod(root.c_str(), 0777) == 0);

    auto host = std::make_unique<RuntimeHost>(config);
    CHECK(host->Start());
    CHECK(WaitFor(*host, Started).kit_available);
    const auto number = *host->RuntimeNumberFor(epic);
    RuntimePrepareRequest request{number, console_root, "internal", "Maneater (Epic)"};
    request.game = epic;
    request.launches = {{"", "Maneater", "Maneater.exe", "", ""}};
    host->Prepare(request);
    const auto done = WaitFor(*host, [number](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(number) ||
                                  (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (done.refusals.count(number)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(number).c_str());
    CHECK(!done.refusals.count(number) && done.installs.size() == 1);
    const auto profile = fixture.root / "data/playden/games" / done.installs[0].install_id / "library/profiles" /
                         ("playden-" + done.installs[0].install_id + ".profile");
    const auto tag = "store drm app=" + std::to_string(number);
    if (!prepared_before) {
      CHECK(move.Logged(tag + " unknown->denuvo (programs read)"));
      CHECK(Read(profile).find("\nenv = PW_SYSCALL_DISPATCH=1\n") != std::string::npos);
      host->Shutdown();
      continue;
    }
    // No Denuvo program: none recorded, no dispatch.
    CHECK(move.Logged(tag + " unknown->none (programs read)"));
    CHECK(Read(profile).find("PW_SYSCALL_DISPATCH") == std::string::npos);
    host->Shutdown();
    // As an older Playden left it: nothing recorded, or "none" by a rule that missed this layout. The game program is
    // Denuvo's now (it was all along).
    const auto installs = config.state_root / "installs.json";
    auto state = Read(installs);
    const std::string field = ",\"store_drm\":\"none\"";
    const std::string rule = ",\"store_drm_rule\":" + std::to_string(playden::runtime::kDenuvoLayoutRule);
    const auto at = state.find(field + rule);
    CHECK(at != std::string::npos);
    if (recorded_none) state.erase(at + field.size(), rule.size());
    else state.erase(at, field.size() + rule.size());
    Write(installs, state, 0666);
    Write(root / "Maneater/Binaries/Win64/Maneater-Win64-Shipping.exe", DenuvoLayoutProgram(), 0644);
    host = std::make_unique<RuntimeHost>(config);
    CHECK(host->Start());
    CHECK(WaitFor(*host, Started).kit_available);
    host->Play(number);
    const auto played = WaitFor(*host, [number](const RuntimeSnapshot& s) {
      return s.handoff_ready || s.play_refusals.count(number);
    }, 30);
    if (played.play_refusals.count(number)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(number).c_str());
    CHECK(played.handoff_ready);
    CHECK(move.Logged(tag + (recorded_none ? " none" : " unknown") + "->denuvo (programs read)"));
    CHECK(Read(profile).find("\nenv = PW_SYSCALL_DISPATCH=1\n") != std::string::npos);
    host->Shutdown();
  }
}

// A Ubisoft Connect game its pack doesn't list, or any while the pack is missing, is an ordinary game: prepared and
// played as before, with nothing staged, downloaded or refused.
void UbisoftGamesThePackDoesNotServeAreUntouched() {
  for (const bool pack_present : {true, false}) {
    PublisherFixture f;
    const auto game = f.fixture.root / "data/homebrew/FAKE77031/games/4300";
    std::string pe(0x80 + 26, '\0');
    pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
    pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
    Write(game / "Start.exe", pe, 0644);
    Write(game / "upc_r2_loader64.dll", "loader", 0644);
    CHECK(chmod(game.c_str(), 0755) == 0);
    Write(f.pack / "stage.json", R"({ "version": 1, "titles": { "9999": { "arch": "x64", "args": "" } },
      "files": [ { "source": "helper.dll", "target": ".pub/uplay_r1.dll" } ] })", 0644);
    f.config.publisher_release = [pack = f.pack, pack_present](Publisher publisher) {
      if (publisher != Publisher::kUbisoft || !pack_present) return PublisherReleaseResult{false, {}, "no pack"};
      return PublisherReleaseResult{true, pack.string(), {}};
    };
    auto fetches = std::make_shared<std::atomic<int>>(0);
    f.config.fetch_size = [fetches](const std::string&, const std::atomic<bool>&, std::string*) {
      ++*fetches;
      return std::optional<std::uint64_t>();
    };
    RuntimeHost host(f.config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    RuntimePrepareRequest request{4300, "/data/homebrew/FAKE77031/games/4300", "internal", "Example Title"};
    request.launches = {{"", "Play", "Start.exe", "", ""}};
    host.Prepare(request);
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(4300) ||
                                  (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (done.refusals.count(4300)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(4300).c_str());
    CHECK(done.installs.size() == 1 && !done.installs[0].publisher);
    CHECK(!fs::exists(game / ".pub"));
    CHECK(f.Logged(pack_present ? "publisher=ubisoft left as it is: the pack doesn't list it"
                                : "publisher=ubisoft left as it is: no pack (no pack)"));
    host.Play(4300);
    const auto played =
        WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(4300); }, 30);
    if (played.play_refusals.count(4300)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(4300).c_str());
    CHECK(played.handoff_ready && *fetches == 0);
    CHECK(host.Handoff());
    host.Shutdown();
  }
}

// Game settings › Ubisoft Connect. On serves a game the pack doesn't list through the pack's default title: the files
// of the arch of the game's own program, the ini with the game's app id, InstallDir, and the default title's
// arguments after the game's. Automatic again takes Playden's files out at the next Play. Off leaves a game the pack
// lists as it is.
void UbisoftConnectChoiceServesAnyGame() {
  const auto stage = [](const std::string& listed) {
    return R"({ "version": 1, "titles": { ")" + listed + R"(": { "arch": "x86", "args": "", "program": "Game.exe",
                                                             "program_args": "-upc_session_id playden" } },
      "default_title": { "args": "-uplay_steam_mode", "program_args": "-upc_session_id playden" },
      "files": [ { "source": "helper.dll", "target": ".pub/uplay_r1.dll", "arch": "x86" },
                 { "source": "helper64.dll", "target": ".pub/uplay_r164.dll", "arch": "x64" } ],
      "ini": { "target": ".pub/pdubi.ini", "lines": [ "appid=${app}", "args=${title.args}" ] },
      "registry": [ { "key": "Software\\Ubisoft\\Launcher", "name": "InstallDir", "value": "${title_folder}\\.pub\\" } ]
    })";
  };
  for (const bool listed_off : {false, true}) {
    PublisherFixture f;
    const auto game = f.fixture.root / "data/homebrew/FAKE77031/games/4300";
    std::string pe(0x80 + 26, '\0');
    pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
    pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
    Write(game / "Start.exe", pe, 0644);
    if (listed_off) Write(game / "Game.exe", pe + "game", 0644);
    Write(game / "uplay_r1_loader64.dll", "loader", 0644);
    CHECK(chmod(game.c_str(), 0755) == 0);
    Write(f.pack / "stage.json", stage(listed_off ? "4300" : "9999"), 0644);
    Write(f.pack / "helper64.dll", "helper-64", 0644);
    f.config.publisher_release = [pack = f.pack](Publisher publisher) {
      if (publisher != Publisher::kUbisoft) return PublisherReleaseResult{false, {}, "no pack"};
      return PublisherReleaseResult{true, pack.string(), {}};
    };
    auto saved = std::make_shared<GameSettingsRecord>();
    auto saved_mutex = std::make_shared<std::mutex>();
    saved->revision = 1;
    saved->overrides["ubisoft_connect"] = listed_off ? "off" : "on";
    f.config.settings_record = [saved, saved_mutex](const playden::GameId&) -> std::optional<GameSettingsRecord> {
      std::lock_guard<std::mutex> lock(*saved_mutex);
      return *saved;
    };
    RuntimeHost host(f.config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    RuntimePrepareRequest request{4300, "/data/homebrew/FAKE77031/games/4300", "internal", "Example Title"};
    request.launches = {{"", "Play", "Start.exe", "", ""}};
    host.Prepare(request);
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) {
      return !s.preparing_app && (s.refusals.count(4300) ||
                                  (!s.installs.empty() && s.installs[0].state == PreparationState::kReady));
    }, 60);
    if (done.refusals.count(4300)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(4300).c_str());
    // The row is offered for the game either way: it has the loader.
    CHECK(done.publisher_choice_games.count(4300));
    const auto profile = f.fixture.root / "data/playden/games/steam-4300/library/profiles/playden-steam-4300.profile";
    if (listed_off) {
      CHECK(done.installs.size() == 1 && !done.installs[0].publisher);
      CHECK(!fs::exists(game / ".pub"));
      CHECK(f.Logged("publisher app=4300 publisher=ubisoft left as it is: ubisoft_connect=off"));
      CHECK(Read(profile).find("-upc_session_id") == std::string::npos);
      // Steam's program starts it, not the one the pack names for the game.
      CHECK(!done.generated_recipes.empty() && done.generated_recipes.at(0).launch_entries.at(0).executable == "Start.exe");
      CHECK(!f.Logged("publisher program app=4300"));
      host.Shutdown();
      continue;
    }
    CHECK(done.installs.size() == 1 && done.installs[0].publisher == Publisher::kUbisoft);
    // The 64-bit files only: the arch is the program's.
    CHECK(Read(game / ".pub/uplay_r164.dll") == "helper-64" && !fs::exists(game / ".pub/uplay_r1.dll"));
    CHECK(Read(game / ".pub/pdubi.ini") == "appid=4300\r\nargs=-uplay_steam_mode\r\n");
    const auto system = Read(f.fixture.root / "data/playden/games/steam-4300/library/prefixes/game/system.reg");
    CHECK(system.find(R"("InstallDir"="Z:\\data\\homebrew\\FAKE77031\\games\\4300\\.pub\\")") != std::string::npos);
    CHECK(Read(profile).find("arguments = -upc_session_id playden\n") != std::string::npos);
    // The lines a shared log needs to add the game to the pack's list.
    CHECK(f.Logged("publisher app=4300 publisher=ubisoft folder=. ubisoft_connect=on unlisted program=Start.exe arch=pe64"));
    CHECK(f.Logged("publisher stage app=4300 publisher=ubisoft ubisoft_connect=on unlisted"));
    host.Play(4300);
    const auto played =
        WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready || s.play_refusals.count(4300); }, 30);
    if (played.play_refusals.count(4300)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(4300).c_str());
    CHECK(played.handoff_ready);
    CHECK(f.Logged("publisher play app=4300 publisher=ubisoft ubisoft_connect=on unlisted"));
    host.Shutdown();
  }
  {
    // Back to Automatic: the pack doesn't list the game, so Playden's files come out when the newer settings are
    // published (here at start-up; after a change in Game settings, at the next Play).
    PublisherFixture f;
    const auto game = f.fixture.root / "data/homebrew/FAKE77031/games/4300";
    std::string pe(0x80 + 26, '\0');
    pe[0] = 'M'; pe[1] = 'Z'; pe[0x3c] = 0x40; pe[0x40] = 'P'; pe[0x41] = 'E';
    pe[0x44] = 0x64; pe[0x45] = static_cast<char>(0x86); pe[0x40 + 24] = 0x0b; pe[0x40 + 25] = 0x02;
    Write(game / "Start.exe", pe, 0644);
    Write(game / "uplay_r1_loader64.dll", "loader", 0644);
    CHECK(chmod(game.c_str(), 0755) == 0);
    Write(f.pack / "stage.json", stage("9999"), 0644);
    Write(f.pack / "helper64.dll", "helper-64", 0644);
    f.config.publisher_release = [pack = f.pack](Publisher publisher) {
      if (publisher != Publisher::kUbisoft) return PublisherReleaseResult{false, {}, "no pack"};
      return PublisherReleaseResult{true, pack.string(), {}};
    };
    auto saved = std::make_shared<GameSettingsRecord>();
    auto saved_mutex = std::make_shared<std::mutex>();
    saved->revision = 1;
    saved->overrides["ubisoft_connect"] = "on";
    f.config.settings_record = [saved, saved_mutex](const playden::GameId&) -> std::optional<GameSettingsRecord> {
      std::lock_guard<std::mutex> lock(*saved_mutex);
      return *saved;
    };
    {
      RuntimeHost host(f.config);
      CHECK(host.Start());
      CHECK(WaitFor(host, Started).kit_available);
      RuntimePrepareRequest request{4300, "/data/homebrew/FAKE77031/games/4300", "internal", "Example Title"};
      request.launches = {{"", "Play", "Start.exe", "", ""}};
      host.Prepare(request);
      WaitFor(host, [](const RuntimeSnapshot& s) {
        return !s.preparing_app && !s.installs.empty() && s.installs[0].state == PreparationState::kReady;
      }, 60);
      CHECK(Read(game / ".pub/uplay_r164.dll") == "helper-64");
      host.Shutdown();
    }
    {
      std::lock_guard<std::mutex> lock(*saved_mutex);
      saved->revision = 2;
      saved->overrides.erase("ubisoft_connect");
    }
    const auto profile = f.fixture.root / "data/playden/games/steam-4300/library/profiles/playden-steam-4300.profile";
    RuntimeHost restarted(f.config);
    CHECK(restarted.Start());
    CHECK(WaitFor(restarted, Started).kit_available);
    WaitFor(restarted, [](const RuntimeSnapshot& s) {
      return !s.installs.empty() && s.installs[0].settings_revision == 2;
    }, 30);
    CHECK(!fs::exists(game / ".pub/uplay_r164.dll") && !fs::exists(game / ".pub/pdubi.ini"));
    CHECK(f.Logged("publisher unstage app=4300 ubisoft_connect=auto"));
    CHECK(Read(profile).find("-upc_session_id") == std::string::npos);
    CHECK(fs::exists(game / "Start.exe") && fs::exists(game / "uplay_r1_loader64.dll"));
    CHECK(!restarted.Snapshot().installs[0].publisher);
    restarted.Shutdown();
  }
}

// A publisher pack that names the game's program for a title makes it the default launch entry of a
// game prepared fresh; Steam's launcher stays a choice, and a program chosen in Game settings wins.
void PublisherProgramStartsAFreshlyPreparedGame() {
  {
    PublisherProgramFixture p("Game/game64.exe");
    RuntimeHost host(p.f.config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    const auto done = PublisherProgramFixture::Prepared(host);
    CHECK(done.installs.size() == 1 && done.installs[0].state == PreparationState::kReady);
    CHECK(done.installs[0].launch_entry_id == "publisher" && done.installs[0].launch_path == "Game/game64.exe");
    CHECK(done.generated_recipes.size() == 1 && done.generated_recipes[0].launch_entries.size() == 2);
    const auto& entries = done.generated_recipes[0].launch_entries;
    CHECK(entries[0].id == "publisher" && entries[0].executable == "Game/game64.exe");
    CHECK(entries[1].id == "launch-1" && entries[1].executable == "Start.exe");
    CHECK(done.generated_recipes[0].architecture == "pe64");
    CHECK(p.f.Logged("publisher program app=4300 program=Game/game64.exe"));
    CHECK(Read(p.game / "Title/helper.dll") == "helper");
    host.Shutdown();
  }
  {
    // The player's choice of Steam's entry, saved before preparing, wins.
    PublisherProgramFixture p("Game/game64.exe");
    GameSettingsRecord record;
    record.revision = 1;
    record.overrides["launch_option"] = "launch-1";
    (*p.saved)[4300] = record;
    RuntimeHost host(p.f.config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    const auto done = PublisherProgramFixture::Prepared(host);
    CHECK(done.installs.size() == 1 && done.installs[0].state == PreparationState::kReady);
    CHECK(done.installs[0].launch_entry_id == "launch-1" && done.installs[0].launch_path == "Start.exe");
    CHECK(done.generated_recipes[0].launch_entries[0].id == "publisher");
    host.Shutdown();
  }
  {
    // GTA IV (#1471): Steam's only entry is a 64-bit stub that starts the Rockstar Games Launcher installer as a second
    // process, and the pack names the 32-bit game in a subfolder. The game is the program that starts, and the recipe
    // takes its architecture: the 64-bit stub isn't kept as a second entry.
    PublisherProgramFixture p("GTAIV/GTAIV.exe");
    std::string pe32(0x80 + 26, '\0');
    pe32[0] = 'M'; pe32[1] = 'Z'; pe32[0x3c] = 0x40; pe32[0x40] = 'P'; pe32[0x41] = 'E';
    pe32[0x44] = 0x4c; pe32[0x45] = 0x01; pe32[0x40 + 24] = 0x0b; pe32[0x40 + 25] = 0x01;
    Write(p.game / "GTAIV/GTAIV.exe", pe32 + "gtaiv", 0644);
    RuntimeHost host(p.f.config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    const auto done = PublisherProgramFixture::Prepared(host);
    CHECK(done.installs.size() == 1 && done.installs[0].state == PreparationState::kReady);
    CHECK(done.installs[0].launch_entry_id == "publisher" && done.installs[0].launch_path == "GTAIV/GTAIV.exe");
    CHECK(done.generated_recipes.size() == 1 && done.generated_recipes[0].launch_entries.size() == 1);
    CHECK(done.generated_recipes[0].launch_entries[0].executable == "GTAIV/GTAIV.exe");
    CHECK(done.generated_recipes[0].architecture == "pe32" && done.generated_recipes[0].runtime == "wine-wow64");
    host.Shutdown();
  }
  {
    // A program the pack names but the game lacks: refused, saying which.
    PublisherProgramFixture p("Game/game64.exe", false);
    RuntimeHost host(p.f.config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    const auto done = PublisherProgramFixture::Prepared(host);
    CHECK(done.installs.empty() && done.refusals.count(4300));
    CHECK(done.refusals.at(4300) ==
          "The Rockstar Games game program Game/game64.exe is missing or not a Windows program; verify the download.");
    host.Shutdown();
  }
}

// A game prepared before its pack named a program gets it on the next Play: the recipe lists it
// first, and that Play starts it, unless the player chose a program.
void PublisherProgramReachesAPreparedGame() {
  {
    PublisherProgramFixture p("");
    {
      RuntimeHost host(p.f.config);
      CHECK(host.Start());
      CHECK(WaitFor(host, Started).kit_available);
      const auto done = PublisherProgramFixture::Prepared(host);
      CHECK(done.installs.size() == 1 && done.installs[0].launch_path == "Start.exe");
      CHECK(done.generated_recipes[0].launch_entries.size() == 1);
      host.Shutdown();
    }
    p.WriteManifest("Game/game64.exe");  // a newer pack
    RuntimeHost host(p.f.config);
    CHECK(host.Start());
    WaitFor(host, [](const RuntimeSnapshot& s) { return Started(s) && !s.generated_recipes.empty(); });
    // Play with unchanged settings: the recipe gets the program (and keeps its id and version), and the title starts it.
    auto played = PublisherProgramFixture::Played(host);
    CHECK(played.generated_recipes.size() == 1 && played.generated_recipes[0].launch_entries.size() == 2);
    CHECK(played.generated_recipes[0].launch_entries[0].id == "publisher");
    CHECK(played.generated_recipes[0].launch_entries[1].id == "launch-1");
    CHECK(played.generated_recipes[0].id == "steam-4300-auto");
    const auto saved_recipe = Read(p.f.fixture.root / "data/runtime-state/recipe-steam-4300-auto.json");
    CHECK(saved_recipe.find("Game/game64.exe") != std::string::npos);
    CHECK(p.f.Logged("publisher program app=4300 program=Game/game64.exe added to recipe=steam-4300-auto"));
    // A settings update keeps it as the program that starts.
    GameSettingsRecord record;
    record.revision = played.installs[0].settings_revision + 1;
    (*p.saved)[4300] = record;
    played = PublisherProgramFixture::Played(host);
    CHECK(played.installs[0].launch_entry_id == "publisher" && played.installs[0].launch_path == "Game/game64.exe");
    CHECK(played.installs[0].settings_revision == record.revision);
    CHECK(p.f.Logged("program switch app=4300 from=launch-1:Start.exe to=publisher:Game/game64.exe"));
    // Playing again changes nothing more.
    played = PublisherProgramFixture::Played(host);
    CHECK(played.installs[0].launch_path == "Game/game64.exe" && played.generated_recipes[0].launch_entries.size() == 2);
    host.Shutdown();
    // After a restart the amended recipe is read back.
    RuntimeHost restarted(p.f.config);
    CHECK(restarted.Start());
    const auto reloaded = WaitFor(restarted, [](const RuntimeSnapshot& s) { return Started(s) && !s.generated_recipes.empty(); });
    CHECK(reloaded.generated_recipes[0].launch_entries[0].id == "publisher");
    restarted.Shutdown();
  }
  {
    // GTA IV (#1471): prepared while the pack named no program, so from Steam's 64-bit stub, which only starts the
    // Rockstar Games Launcher's installer. The newer pack names the 32-bit game: the next Play starts it, without
    // preparing the game again.
    PublisherProgramFixture p("");
    std::string pe32(0x80 + 26, '\0');
    pe32[0] = 'M'; pe32[1] = 'Z'; pe32[0x3c] = 0x40; pe32[0x40] = 'P'; pe32[0x41] = 'E';
    pe32[0x44] = 0x4c; pe32[0x45] = 0x01; pe32[0x40 + 24] = 0x0b; pe32[0x40 + 25] = 0x01;
    Write(p.game / "GTAIV/GTAIV.exe", pe32 + "gtaiv", 0644);
    {
      RuntimeHost host(p.f.config);
      CHECK(host.Start());
      CHECK(WaitFor(host, Started).kit_available);
      const auto done = PublisherProgramFixture::Prepared(host);
      CHECK(done.installs.size() == 1 && done.installs[0].launch_path == "Start.exe");
      CHECK(done.generated_recipes.size() == 1 && done.generated_recipes[0].architecture == "pe64");
      host.Shutdown();
    }
    p.WriteManifest("GTAIV/GTAIV.exe");
    RuntimeHost host(p.f.config);
    CHECK(host.Start());
    WaitFor(host, [](const RuntimeSnapshot& s) { return Started(s) && !s.generated_recipes.empty(); });
    CHECK(host.SubmitPublisherSignInNow(Publisher::kRockstar, R"({"token":"c2VjcmV0dG9rZW4=","name":"Player"})",
                                        std::chrono::seconds(30)).ok);
    auto played = PublisherProgramFixture::Played(host);
    if (played.play_refusals.count(4300)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(4300).c_str());
    CHECK(!played.play_refusals.count(4300));
    CHECK(played.generated_recipes.size() == 1 && played.generated_recipes[0].architecture == "pe32");
    CHECK(played.generated_recipes[0].launch_entries[0].id == "publisher" &&
          played.generated_recipes[0].launch_entries[0].executable == "GTAIV/GTAIV.exe");
    // Steam's 64-bit stub can't stay in a 32-bit recipe (it is still a choice of Program).
    CHECK(played.generated_recipes[0].launch_entries.size() == 1);
    CHECK(played.installs[0].launch_entry_id == "publisher" && played.installs[0].launch_path == "GTAIV/GTAIV.exe");
    CHECK(played.installs[0].settings_revision == 0);
    CHECK(p.f.Logged("program switch app=4300 from=launch-1:Start.exe to=publisher:GTAIV/GTAIV.exe"));
    CHECK(p.f.Logged("differs from the published one (the publisher's program)"));
    const auto profile = Read(p.f.fixture.root / "data/playden/games/steam-4300/library/profiles/playden-steam-4300.profile");
    CHECK(profile.find("\narchitecture = pe32\n") != std::string::npos);
    CHECK(profile.find("GTAIV.exe") != std::string::npos && profile.find("Start.exe") == std::string::npos);
    host.Shutdown();
  }
  {
    // The player's saved choice of Steam's entry stays.
    PublisherProgramFixture p("");
    {
      RuntimeHost host(p.f.config);
      CHECK(host.Start());
      CHECK(WaitFor(host, Started).kit_available);
      CHECK(PublisherProgramFixture::Prepared(host).installs.size() == 1);
      host.Shutdown();
    }
    p.WriteManifest("Game/game64.exe");
    GameSettingsRecord record;
    record.revision = 1;
    record.overrides["launch_option"] = "launch-1";
    (*p.saved)[4300] = record;
    RuntimeHost host(p.f.config);
    CHECK(host.Start());
    WaitFor(host, [](const RuntimeSnapshot& s) { return Started(s) && !s.generated_recipes.empty(); });
    const auto played = PublisherProgramFixture::Played(host);
    CHECK(played.installs[0].settings_revision == 1);  // the update ran
    CHECK(played.installs[0].launch_entry_id == "launch-1" && played.installs[0].launch_path == "Start.exe");
    CHECK(played.generated_recipes[0].launch_entries[0].id == "publisher");
    CHECK(!p.f.Logged("program switch app=4300"));
    host.Shutdown();
  }
  {
    // The program the newer pack names is missing: Play says so and changes nothing.
    PublisherProgramFixture p("", false);
    {
      RuntimeHost host(p.f.config);
      CHECK(host.Start());
      CHECK(WaitFor(host, Started).kit_available);
      CHECK(PublisherProgramFixture::Prepared(host).installs.size() == 1);
      host.Shutdown();
    }
    p.WriteManifest("Game/game64.exe");
    RuntimeHost host(p.f.config);
    CHECK(host.Start());
    WaitFor(host, [](const RuntimeSnapshot& s) { return Started(s) && !s.generated_recipes.empty(); });
    const auto played = PublisherProgramFixture::Played(host);
    CHECK(played.play_refusals.count(4300) &&
          played.play_refusals.at(4300) ==
              "The Rockstar Games game program Game/game64.exe is missing or not a Windows program; verify the download.");
    CHECK(played.generated_recipes[0].launch_entries.size() == 1 && played.installs[0].launch_path == "Start.exe");
    host.Shutdown();
  }
}

// A settings-only community recipe (controller rows only) applied before the pack named the game's program takes
// its program from Playden's own recipe, so the next Play starts the pack's program as it does for a game without
// one, keeping the community recipe and its revision. A settings-only recipe that names a program the copy has, a
// program the player chose, and a full community recipe keep theirs; a switch to a full recipe isn't held up by the
// pack's program.
void PublisherProgramReachesASettingsOnlyRecipe() {
  enum class Case { kControls, kControls32, kNamesMissingProgram, kNamesProgram, kPlayerChose, kFullRecipe, kSwitchAway };
  for (const auto which : {Case::kControls, Case::kControls32, Case::kNamesMissingProgram, Case::kNamesProgram,
                           Case::kPlayerChose, Case::kFullRecipe, Case::kSwitchAway}) {
    PublisherProgramFixture p("");
    RecipeCache cache;
    cache.Wire(p.f.config);
    // GTA IV (#1471): Steam's 64-bit stub, and the 32-bit game the newer pack names.
    const bool other_arch = which == Case::kControls32;
    const bool adopts = which == Case::kControls || other_arch || which == Case::kNamesMissingProgram;
    // The switch away: the pack names a program the copy lacks, which only Playden's own recipe would start.
    const std::string program = other_arch ? "GTAIV/GTAIV.exe" : which == Case::kSwitchAway ? "Game/missing.exe"
                                                                                             : "Game/game64.exe";
    if (other_arch) {
      std::string pe32(0x80 + 26, '\0');
      pe32[0] = 'M'; pe32[1] = 'Z'; pe32[0x3c] = 0x40; pe32[0x40] = 'P'; pe32[0x41] = 'E';
      pe32[0x44] = 0x4c; pe32[0x45] = 0x01; pe32[0x40 + 24] = 0x0b; pe32[0x40 + 25] = 0x01;
      Write(p.game / "GTAIV/GTAIV.exe", pe32 + "gtaiv", 0644);
    }
    // A program of the recipe's own beside Steam's.
    Write(p.game / "Game/Alt.exe", Read(p.game / "Start.exe") + "alt", 0644);
    const std::string extra = which == Case::kNamesProgram ? ", \"program\": \"Game/Alt.exe\""
                              : which == Case::kNamesMissingProgram ? ", \"program\": \"Game/Gone.exe\"" : "";
    const auto settings_only = cache.Add(
        "{\"recipe_id\": \"community-steam-4300-pad\", \"recipe_version\": 1,"
        " \"game\": {\"store\": \"steam\", \"key\": \"4300\", \"name\": \"Example Title\"}, \"name\": \"Example Title\","
        " \"defaults\": {\"controller_preset\": \"gamepad\"" + extra + "},"
        " \"community\": {\"format_version\": 2, \"title\": \"Pad\", \"status\": \"works\", \"author\": \"Ana\"}}");
    // A full recipe that starts Game/Alt.exe.
    const auto full = cache.Add(
        "{\"recipe_id\": \"community-steam-4300-alt\", \"recipe_version\": 1,"
        " \"game\": {\"store\": \"steam\", \"key\": \"4300\", \"name\": \"Example Title\"}, \"name\": \"Example Title\","
        " \"launch_entries\": [{\"id\": \"alt\", \"label\": \"Alt.exe\", \"executable\": \"Game/Alt.exe\","
        " \"working_directory\": \"\", \"arguments\": \"\"}], \"arguments\": \"\", \"resolution_arguments\": \"\","
        " \"dll_overrides\": \"\", \"architecture\": \"pe64\", \"runtime\": \"wine-wow64\", \"prefix\": \"game\","
        " \"graphics\": \"dxvk\", \"detected\": \"\", \"defaults\": {}, \"locked\": [], \"executable\": \"Game/Alt.exe\","
        " \"community\": {\"format_version\": 1, \"title\": \"Alt\", \"tested_kit\": \"0.12\", \"status\": \"works\","
        " \"author\": \"Ana\", \"contributors\": []}}");
    const bool starts_full = which == Case::kFullRecipe;
    const std::string id = starts_full ? "community-steam-4300-alt" : "community-steam-4300-pad";
    GameSettingsRecord record;
    ChooseCommunityRecipe(&record, id, starts_full ? full : settings_only);
    if (which == Case::kPlayerChose) record.overrides["launch_option"] = "launch-1";
    (*p.saved)[4300] = record;
    const std::string before =
        which == Case::kNamesProgram || starts_full ? "Game/Alt.exe" : "Start.exe";
    {
      RuntimeHost host(p.f.config);
      CHECK(host.Start());
      CHECK(WaitFor(host, Started).kit_available);
      const auto done = PublisherProgramFixture::Prepared(host);
      CHECK(done.installs.size() == 1 && done.installs[0].recipe_id == id);
      CHECK(done.installs[0].launch_path == before);
      host.Shutdown();
    }
    if (which == Case::kSwitchAway) {
      ChooseCommunityRecipe(&record, "community-steam-4300-alt", full);
      (*p.saved)[4300] = record;
    }
    p.WriteManifest(program);  // a newer pack
    const auto play = [&](bool sign_in) {
      RuntimeHost host(p.f.config);
      CHECK(host.Start());
      WaitFor(host, [](const RuntimeSnapshot& s) { return Started(s) && !s.generated_recipes.empty(); });
      if (sign_in)
        CHECK(host.SubmitPublisherSignInNow(Publisher::kRockstar, R"({"token":"c2VjcmV0dG9rZW4=","name":"Player"})",
                                            std::chrono::seconds(30)).ok);
      const auto played = PublisherProgramFixture::Played(host);
      if (played.play_refusals.count(4300)) std::fprintf(stderr, "Play refused: %s\n", played.play_refusals.at(4300).c_str());
      CHECK(!played.play_refusals.count(4300));
      host.Shutdown();
      return played;
    };
    auto played = play(true);
    const auto profile = Read(p.f.fixture.root / "data/playden/games/steam-4300/library/profiles/playden-steam-4300.profile");
    CHECK(!played.recipe_fallbacks.count(4300) && !played.recipe_switch_failures.count(4300));
    CHECK(played.installs[0].settings_revision == record.revision);
    if (which == Case::kSwitchAway) {
      CHECK(played.installs[0].recipe_id == "community-steam-4300-alt" && played.installs[0].launch_path == "Game/Alt.exe");
      CHECK(!p.f.Logged("added to recipe=steam-4300-auto"));
      continue;
    }
    // Still the recipe at its revision, neither switched nor fallen back.
    CHECK(played.installs[0].recipe_id == id &&
          played.installs[0].recipe_version == (starts_full ? full : settings_only).substr(0, 32));
    CHECK(!p.f.Logged("recipe switch app=4300"));
    if (adopts) {
      CHECK(played.installs[0].launch_entry_id == "publisher" && played.installs[0].launch_path == program);
      CHECK(p.f.Logged("program switch app=4300 from=launch-1:Start.exe to=publisher:" + program));
      CHECK(profile.find(other_arch ? "GTAIV.exe" : "game64.exe") != std::string::npos &&
            profile.find("Start.exe") == std::string::npos);
      CHECK(profile.find(other_arch ? "\narchitecture = pe32\n" : "\narchitecture = pe64\n") != std::string::npos);
      CHECK(played.generated_recipes[0].launch_entries[0].id == "publisher");
      // Playing again (after a restart) changes nothing more: the recipe isn't amended or published again.
      played = play(false);
      CHECK(played.installs[0].launch_path == program &&
            played.installs[0].recipe_version == settings_only.substr(0, 32));
      std::lock_guard<std::mutex> lock(*p.f.log_mutex);
      CHECK(std::count_if(p.f.log->begin(), p.f.log->end(), [](const std::string& line) {
              return line.find("settings refresh app=4300 publishes again") != std::string::npos ||
                     line.find("added to recipe=steam-4300-auto for recipe=community-steam-4300-pad") != std::string::npos;
            }) == 2);
    } else {
      CHECK(played.installs[0].launch_entry_id != "publisher" && played.installs[0].launch_path == before);
      CHECK(!p.f.Logged("program switch app=4300") && !p.f.Logged("settings refresh app=4300"));
      CHECK(profile.find(before == "Start.exe" ? "Start.exe" : "Alt.exe") != std::string::npos);
    }
  }
}

// A publisher game's first start is from Home, outside Play: the credential is placed when the game
// is prepared (or the account signs in while it waits), and only when the account is signed in.
void PlacesPublisherCredentialForAStartFromHome() {
  const char* const good = R"({"token":"c2VjcmV0dG9rZW4=","name":"Player"})";
  const auto waits = [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && s.installs[0].awaiting_registration;
  };
  {
    PublisherFixture f;
    f.fixture.registers = false;
    RuntimeHost host(f.config);
    f.host = &host;
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    CHECK(host.SubmitPublisherSignInNow(Publisher::kRockstar, good, std::chrono::seconds(30)).ok);
    host.Prepare(Hl2());
    WaitFor(host, waits, 60);
    CHECK(fs::exists(f.title / "credential.txt"));
    CHECK(f.Logged("publisher credential app=220 placed"));
    // Signing out takes it away again.
    host.SignOutPublisher(Publisher::kRockstar);
    WaitFor(host, [&](const RuntimeSnapshot&) { return !fs::exists(f.title / "credential.txt"); }, 30);
    CHECK(!fs::exists(f.title / "credential.txt"));
  }
  {
    PublisherFixture f;
    f.fixture.registers = false;
    RuntimeHost host(f.config);
    f.host = &host;
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(Hl2());
    WaitFor(host, waits, 60);
    CHECK(!fs::exists(f.title / "credential.txt"));
    CHECK(f.Logged("publisher credential app=220 not placed for a start from Home"));
    // The account signs in while the game waits: it gets the credential then.
    CHECK(host.SubmitPublisherSignInNow(Publisher::kRockstar, good, std::chrono::seconds(30)).ok);
    CHECK(fs::exists(f.title / "credential.txt"));
  }
}

// The smallest 32-bit program that imports d3d9.dll: what the title's note names looks like a game to Playden.
void WriteGamePe(const fs::path& path) {
  std::string bytes(0x2400, '\0');
  const auto put32 = [&](std::size_t at, std::uint32_t value) {
    for (int i = 0; i < 4; ++i) bytes[at + i] = static_cast<char>((value >> (8 * i)) & 0xff);
  };
  const auto put16 = [&](std::size_t at, std::uint16_t value) {
    bytes[at] = static_cast<char>(value & 0xff);
    bytes[at + 1] = static_cast<char>(value >> 8);
  };
  bytes[0] = 'M'; bytes[1] = 'Z'; put32(0x3c, 0x40);
  bytes[0x40] = 'P'; bytes[0x41] = 'E';
  put16(0x44, 0x014c); put16(0x46, 2); put16(0x54, 0xe0);
  const std::size_t optional = 0x58, table = optional + 0xe0;
  put16(optional, 0x10b); put32(optional + 16, 0x1010); put16(optional + 68, 2);
  put32(optional + 96 + 8, 0x2000);  // the import table, at the start of .rdata
  const auto section = [&](std::size_t row, const char* name, std::uint32_t address, std::uint32_t raw) {
    for (std::size_t i = 0; name[i]; ++i) bytes[table + row * 40 + i] = name[i];
    put32(table + row * 40 + 8, 0x1000); put32(table + row * 40 + 12, address);
    put32(table + row * 40 + 16, 0x1000); put32(table + row * 40 + 20, raw);
  };
  section(0, ".text", 0x1000, 0x400);
  section(1, ".rdata", 0x2000, 0x1400);
  put32(0x1400 + 12, 0x2400);  // the import's name
  bytes.resize(0x2800, '\0');
  bytes.replace(0x1400 + 0x400, 8, "d3d9.dll");
  fs::create_directories(path.parent_path());
  std::ofstream(path, std::ios::binary) << bytes;
}

// A game whose last run's log shows shared video textures is offered Video decoding once (#1649); a game whose
// player chose a value isn't.
void LogOffersASetting() {
  Fixture fixture;
  auto kit = SyntheticKit(fixture.root / "kit", "native", "kit-1", 'a', "runtime", "f729534-kit-0.12");
  for (const char* capability : {playden::runtime::kKitUsbHid, playden::runtime::kKitOpenGLZink, playden::runtime::kKitVkd3dProton})
    kit.capabilities.push_back(capability);
  std::sort(kit.capabilities.begin(), kit.capabilities.end());
  unsigned uuids = 0;
  std::int64_t now = 1760000000;
  auto config = CommunityConfig(fixture, kit, &uuids, &now);
  config.now_ms = [&now] { return now * 1000; };
  GameSettingsRecord saved;
  config.settings_record = [&](const playden::GameId&) -> std::optional<GameSettingsRecord> { return saved; };
  const auto game = fixture.root / "data/homebrew/FAKE77031/games/10";
  WriteGamePe(game / "Game.exe");
  CHECK(chmod(game.c_str(), 0777) == 0);
  RuntimePrepareRequest request{10, "/data/homebrew/FAKE77031/games/10", "internal", "Example"};
  request.launches = {{"", "", "Game.exe", "", ""}};
  {
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
    host.Prepare(request);
    const auto done = WaitFor(host, [](const RuntimeSnapshot& s) { return s.prepares_handled == 1 && !s.preparing_app; }, 60);
    if (done.refusals.count(10)) std::fprintf(stderr, "Prepare refused: %s\n", done.refusals.at(10).c_str());
    CHECK(!done.refusals.count(10));
    host.Shutdown();
  }
  const auto logs = fixture.root / "data/playden/games/steam-10/library/logs";
  const auto ran = [&](int session, std::int64_t when, bool problem = true) {
    fs::create_directories(logs);
    const auto path = logs / ("session-" + std::to_string(session) + ".log");
    Write(path, std::string("WINE Loaded winegstreamer.dll\n") +
                    (problem ? "WINE err:   D3D11DXGIKeyedMutex::AcquireSync: Not supported\n" : ""), 0644);
    const struct timeval times[2] = {{static_cast<time_t>(when), 0}, {static_cast<time_t>(when), 0}};
    CHECK(utimes(path.c_str(), times) == 0);
  };
  // The logs are read after startup.
  std::atomic<int> checks{0};
  config.log = [&checks](const std::string& line) { checks += line.rfind("log suggestions checked", 0) == 0; };
  const auto offered = [&](bool shown = true) {
    checks = 0;
    RuntimeHost host(config);
    CHECK(host.Start());
    CHECK(WaitFor(host, [&](const RuntimeSnapshot& s) { return Started(s) && checks == 1; }).kit_available);
    const auto found = host.Snapshot().setting_suggestions;
    if (shown && !found.empty()) host.SettingSuggestionShown();
    host.Shutdown();
    return found.count(10) && found.at(10) == "shared-video-textures";
  };
  CHECK(!offered());  // never ran
  ran(0, now - 100, false);
  CHECK(!offered());
  ran(1, now - 30 * 24 * 60 * 60);  // not the newest, and a month old
  CHECK(!offered());
  // Chosen already, by either value.
  for (const char* value : {"memory", "kit"}) {
    saved.overrides = {{"video_decoding", value}};
    ran(2, now - (value[0] == 'm' ? 90 : 80));
    CHECK(!offered());
  }
  saved.overrides.clear();
  CHECK(!offered());  // that report was looked at
  ran(3, now - 70);
  CHECK(offered(false));  // Playden closed before the dialog came up: offered again
  CHECK(offered());
  CHECK(!offered());  // once
  ran(4, now - 60);
  CHECK(!offered());  // once per game, whatever it logs later
  const auto state = fixture.root / "data/runtime-state/log-suggestions.txt";
  CHECK(Read(state) == "playden-log-suggestions 1\nsteam-10 " + std::to_string(now - 60) + " shared-video-textures\n");
  fs::remove(state);
  // A report that can't be read now is looked at next time.
  const auto newest = logs / "session-4.log";
  CHECK(chmod(newest.c_str(), 0) == 0);
  CHECK(!offered());
  CHECK(chmod(newest.c_str(), 0644) == 0);
  CHECK(offered());
  fs::remove(state);
  now += 8 * 24 * 60 * 60;
  CHECK(!offered());  // old news
}

// #1252: a Rockstar game that starts without its sign-in asks for Rockstar's launcher installer, which the title
// refuses and notes. The pack covers that installer, so Playden doesn't offer "Start through a launcher" with it
// (started through it, the game only runs the installer and ends); another program the game asked for still is, and
// so is the installer of a game the pack doesn't list. The offer waits for the pack's check after startup: a pack
// missing then keeps it waiting until a later check finds one.
void PublisherCoveredInstallerIsNoLauncherHint() {
  for (const bool listed : {true, false}) {
    PublisherFixture f(listed ? "220" : "999");
    auto manifest = PublisherManifest(listed ? "220" : "999");
    const std::string titles = R"(  "titles": {)";
    const auto at = manifest.find(titles);
    CHECK(at != std::string::npos);
    manifest.insert(at, R"(  "covered_installers": ["redist/LAUNCHER-setup.exe"],
)");
    Write(f.pack / "stage.json", manifest, 0644);
    auto pack_present = std::make_shared<std::atomic<bool>>(true);
    f.config.publisher_release = [pack = f.pack, releases = f.releases, pack_present](Publisher) {
      ++*releases;
      if (!pack_present->load()) return PublisherReleaseResult{false, {}, "No publisher pack is installed."};
      return PublisherReleaseResult{true, pack.string(), {}};
    };
    const auto game = f.fixture.root / "data/homebrew/FAKE77031/games/220";
    WriteGamePe(game / "Redist/Launcher-Setup.exe");
    WriteGamePe(game / "Redist/Example-Setup.exe");
    WriteGamePe(game / "Other/Game.exe");
    const auto prefix = f.fixture.root / "data/playden/games/steam-220/library/prefixes/game";
    const auto note = [&](const std::string& image) {
      fs::create_directories(prefix);
      std::ofstream(prefix / ".pw-exec-refused", std::ios::binary)
          << "pw-exec-refused 1\nimage=Z:\\data\\homebrew\\FAKE77031\\games\\220\\" << image << "\n";
    };
    {
      RuntimeHost host(f.config);
      f.host = &host;
      f.PrepareReady(host);
      host.Shutdown();
    }
    const auto publishers_checked = [](const RuntimeSnapshot& s) {
      return s.status == RuntimeHostStatus::kReady && s.publishers.count(Publisher::kRockstar) &&
             s.publishers.at(Publisher::kRockstar).pack_checked;
    };
    // Lines that decide a hint (offered or not), not the one saying it waits.
    const auto verdicts = [&] {
      std::lock_guard<std::mutex> lock(*f.log_mutex);
      return std::count_if(f.log->begin(), f.log->end(), [](const std::string& line) {
        return line.find("launcher hint app=220 ") != std::string::npos && line.find(" waits ") == std::string::npos;
      });
    };
    const auto decided = [&](RuntimeHost& host, long before) {
      for (int tries = 0; tries < 300 && verdicts() == before; ++tries)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      CHECK(verdicts() == before + 1);
      return host.Snapshot().launcher_hints;
    };
    // The hints once the pack was checked after startup (and, with refresh, after a second check).
    const auto hints_after_start = [&](const std::string& image, bool refresh = false) {
      note(image);
      const auto before = verdicts();
      RuntimeHost host(f.config);
      f.host = &host;
      CHECK(host.Start());
      WaitFor(host, publishers_checked, 30);
      if (refresh) {
        // The pack's check failed: the hint waits, undecided.
        CHECK(host.Snapshot().launcher_hints.empty() && verdicts() == before);
        pack_present->store(true);
        host.RefreshPublishers();
      }
      const auto hints = decided(host, before);
      host.Shutdown();
      CHECK(!fs::exists(prefix / ".pw-exec-refused"));
      return hints;
    };
    if (listed) {
      // Covered installers, in any case and spelling the manifest uses: no hint.
      CHECK(hints_after_start("Redist\\Launcher-Setup.exe").empty());
      CHECK(f.Logged("launcher hint app=220 program=Redist/Launcher-Setup.exe waits for the publisher pack"));
      CHECK(f.Logged("launcher hint app=220 program=Redist/Launcher-Setup.exe not offered: the publisher pack covers it"));
      CHECK(hints_after_start("Redist\\Example-Setup.exe").empty());
      CHECK(hints_after_start(".\\Redist\\Launcher-Setup.exe").empty());
      // No pack at startup: nothing is offered until a check finds it, and then the covered installer still isn't.
      pack_present->store(false);
      CHECK(hints_after_start("Redist\\Launcher-Setup.exe", true).empty());
      // Anything else is still offered, once the pack was checked.
      const auto other = hints_after_start("Other\\Game.exe");
      CHECK(other.size() == 1 && other.at(220) == "Other/Game.exe");
    } else {
      // The pack doesn't list this game: it doesn't stage it either, so the hint stays.
      const auto hints = hints_after_start("Redist\\Launcher-Setup.exe");
      CHECK(hints.size() == 1 && hints.at(220) == "Redist/Launcher-Setup.exe");
    }
  }
}

// Playden quits so the publisher game the player chose Play on starts from Home: a system
// notification says when that start will lack the publisher's sign-in. A quit for anything else,
// or Play on another game, says nothing about it.
void NotifiesAtQuitWhenAHomeStartLacksTheSignIn() {
  const char* const good = R"({"token":"c2VjcmV0dG9rZW4=","name":"Player"})";
  const auto waits = [](const RuntimeSnapshot& s) {
    return !s.preparing_app && !s.installs.empty() && s.installs[0].awaiting_registration;
  };
  const auto waiting = [&](PublisherFixture& f, RuntimeHost& host) {
    f.fixture.registers = false;
    f.host = &host;
    CHECK(host.Start());
    CHECK(WaitFor(host, Started).kit_available);
  };
  {
    // Signed out: one notification, sent before Shutdown returns.
    PublisherFixture f;
    RuntimeHost host(f.config);
    waiting(f, host);
    host.Prepare(Hl2());
    WaitFor(host, waits, 60);
    CHECK(f.Notices().empty());
    host.ReportHomeStartsAtQuit(220);
    host.Shutdown();
    const auto notices = f.Notices();
    CHECK(notices.size() == 1);
    CHECK(notices[0].find(": not signed in to Rockstar Games. The game starts without your Rockstar Games account. "
                          "Sign in from Playden › Settings › Account.") != std::string::npos);
    CHECK(notices[0].rfind("Half-Life", 0) == 0);
  }
  {
    // Play on another game: the publisher game waiting beside it is not the one starting.
    PublisherFixture f;
    RuntimeHost host(f.config);
    waiting(f, host);
    host.Prepare(Hl2());
    WaitFor(host, waits, 60);
    host.ReportHomeStartsAtQuit(4242);
    host.Shutdown();
    CHECK(f.Notices().empty());
  }
  {
    // Play on a waiting game EA's launcher starts: nothing to say.
    PublisherFixture f("220", false);
    RuntimeHost host(f.config);
    waiting(f, host);
    host.Prepare(Hl2());
    CHECK(!WaitFor(host, waits, 60).installs[0].publisher);
    host.ReportHomeStartsAtQuit(220);
    host.Shutdown();
    CHECK(f.Notices().empty());
  }
  {
    // Signed in: the credential is in place, nothing to say.
    PublisherFixture f;
    RuntimeHost host(f.config);
    waiting(f, host);
    CHECK(host.SubmitPublisherSignInNow(Publisher::kRockstar, good, std::chrono::seconds(30)).ok);
    host.Prepare(Hl2());
    WaitFor(host, waits, 60);
    host.ReportHomeStartsAtQuit(220);
    host.Shutdown();
    CHECK(f.Notices().empty());
    CHECK(fs::exists(f.title / "credential.txt"));
  }
  {
    // Expired since the game was prepared: the expired notification, and no credential stays.
    PublisherFixture f;
    RuntimeHost host(f.config);
    waiting(f, host);
    CHECK(host.SubmitPublisherSignInNow(Publisher::kRockstar, good, std::chrono::seconds(30)).ok);
    host.Prepare(Hl2());
    WaitFor(host, waits, 60);
    std::string reason;
    CHECK(MarkPublisherAccountExpired(f.accounts.string(), Publisher::kRockstar, &reason));
    host.ReportHomeStartsAtQuit(220);
    host.Shutdown();
    const auto notices = f.Notices();
    CHECK(notices.size() == 1 && notices[0].rfind("Half-Life", 0) == 0);
    CHECK(notices[0].find(": your Rockstar Games sign-in has expired. Sign in again in Playden first.") !=
          std::string::npos);
    CHECK(!fs::exists(f.title / "credential.txt"));
  }
  {
    // Signed in, but the pack now refuses the account's credential: Playden could not prepare it.
    PublisherFixture f;
    {
      RuntimeHost host(f.config);
      waiting(f, host);
      CHECK(host.SubmitPublisherSignInNow(Publisher::kRockstar, good, std::chrono::seconds(30)).ok);
      host.Prepare(Hl2());
      WaitFor(host, waits, 60);
      host.Shutdown();
    }
    auto manifest = PublisherManifest("220");
    manifest.replace(manifest.find("\"min\": 8"), 8, "\"min\": 32");
    Write(f.pack / "stage.json", manifest, 0644);
    RuntimeHost host(f.config);
    waiting(f, host);
    CHECK(WaitFor(host, waits, 30).installs[0].publisher == Publisher::kRockstar);
    host.ReportHomeStartsAtQuit(220);
    host.Shutdown();
    const auto notices = f.Notices();
    CHECK(notices.size() == 1 && notices[0].rfind("Half-Life", 0) == 0);
    CHECK(notices[0].find(": Playden could not prepare the Rockstar Games sign-in (") != std::string::npos);
    CHECK(notices[0].find("can't be used. Sign in again).") != std::string::npos);
  }
  {
    // Signed out, but Playden quits without Play on the waiting game: no notification.
    PublisherFixture f;
    RuntimeHost host(f.config);
    waiting(f, host);
    host.Prepare(Hl2());
    WaitFor(host, waits, 60);
    host.Shutdown();
    CHECK(f.Notices().empty());
  }
}

// A start from the PS5 Home screen leaves a status Playden reads when it next starts: an expired
// sign-in expires the account and a start without any sign-in leaves it as it is; both are said as
// system notifications. Statuses of Playden's own sessions are not.
void NotifiesAboutTheStatusOfAStartFromHome() {
  const char* const good = R"({"token":"c2VjcmV0dG9rZW4=","name":"Player"})";
  for (const bool expired : {true, false}) {
    PublisherFixture f;
    {
      RuntimeHost host(f.config);
      f.host = &host;
      f.PrepareReady(host);
      CHECK(host.SubmitPublisherSignInNow(Publisher::kRockstar, good, std::chrono::seconds(30)).ok);
      host.Shutdown();
    }
    CHECK(f.Notices().empty());
    // The game ran from Home and left its status; it is still running when Playden starts again.
    Write(f.title / ".examplepub/status", expired ? "state=stale\n" : "state=none\n", 0644);
    if (expired) AgeStatusAnHour(f.title / ".examplepub/status");  // a fresh sign-in refused keeps the account
    f.fixture.activity->store(static_cast<int>(NativeActivity::kActive));
    {
      RuntimeHost host(f.config);
      f.host = &host;
      CHECK(host.Start());
      WaitFor(host, [](const RuntimeSnapshot& s) {
        return s.publishers.count(Publisher::kRockstar) && s.publishers.at(Publisher::kRockstar).pack_checked;
      }, 30);
      host.Shutdown();
    }
    CHECK(f.Notices().empty() && fs::exists(f.title / ".examplepub/status"));
    // Stopped: the status is read once and said.
    f.fixture.activity->store(static_cast<int>(NativeActivity::kStopped));
    RuntimeHost host(f.config);
    f.host = &host;
    CHECK(host.Start());
    for (int i = 0; i < 300 && f.Notices().empty(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const auto notices = f.Notices();
    CHECK(notices.size() == 1 && notices[0].rfind("Half-Life", 0) == 0);
    CHECK(!fs::exists(f.title / ".examplepub/status"));
    const auto account = WaitFor(host, [](const RuntimeSnapshot& s) {
      return s.publishers.count(Publisher::kRockstar) && s.publishers.at(Publisher::kRockstar).pack_checked;
    }, 30).publishers.at(Publisher::kRockstar).account;
    if (expired) {
      CHECK(notices[0].find(": your Rockstar Games sign-in expired. Sign in again in Settings.") != std::string::npos);
      CHECK(account == PublisherAccountState::kExpired);
    } else {
      CHECK(notices[0].find(": press Play in Playden to sign in to Rockstar Games.") != std::string::npos);
      CHECK(account == PublisherAccountState::kSignedIn);
      CHECK(f.Logged("publisher status app=220 expired=0 missing=1 from Home"));
    }
    host.Shutdown();
  }
}

// A status beside a session Playden started and has not seen end is that session's: it is not
// reported as a start from Home.
void StatusOfAPendingSessionIsNotAHomeStart() {
  PublisherFixture f;
  {
    RuntimeHost host(f.config);
    f.host = &host;
    f.PrepareReady(host);
    CHECK(host.SubmitPublisherSignInNow(Publisher::kRockstar, R"({"token":"c2VjcmV0dG9rZW4=","name":"Player"})",
                                        std::chrono::seconds(30)).ok);
    host.Play(220);
    WaitFor(host, [](const RuntimeSnapshot& s) { return s.handoff_ready; }, 30);
    CHECK(host.Handoff() && f.launches.size() == 1);
    host.Shutdown();
  }
  Write(f.title / ".examplepub/status", "state=none\n", 0644);
  RuntimeHost host(f.config);
  f.host = &host;
  CHECK(host.Start());
  WaitFor(host, [](const RuntimeSnapshot& s) {
    return s.publishers.count(Publisher::kRockstar) && s.publishers.at(Publisher::kRockstar).pack_checked;
  }, 30);
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  host.Shutdown();
  CHECK(f.Notices().empty());
  CHECK(!f.Logged("from Home"));
}

// How long a session ran, from its report (as a Steam CEG game that quits at once writes it): from its own
// phase=running record to the session_end after it.
void SessionRunSecondsFromReport() {
  const std::string id = "15e14840-fdf7-4503-bca8-9cfdece9c3c2";
  const std::string report =
      "PW_REPORT/1 build=b100f9e profile=playden-steam-18040 cycle=1 pid=94 time=1764686950\n"
      "REC seq=1 t=59250.100000000 PW_WINE64 session id=" + id + " origin=playden phase=starting\n"
      "REC seq=677 t=59266.587634509 PW_WINE64 session id=" + id + " phase=running evidence=graphics status=0\n"
      "REC seq=696 t=59274.320512395 PW_WINE64 exit sink_calls=421\n"
      "REC seq=697 t=59274.366361860 PW_WINE64 session_end reason=wine64-exit\n";
  const auto seconds = SessionRunSeconds(report, id);
  CHECK(seconds && *seconds > 7.7 && *seconds < 7.8);
  // Another session's report, a session that never got going, or one whose end isn't written yet: nothing.
  CHECK(!SessionRunSeconds(report, "0d20418a-5721-4b0d-a21f-f53505674438"));
  CHECK(!SessionRunSeconds(report, id.substr(0, 20)));
  CHECK(!SessionRunSeconds(report, ""));
  CHECK(!SessionRunSeconds(report.substr(0, report.find("REC seq=677")), id));
  CHECK(!SessionRunSeconds(report.substr(0, report.find("REC seq=697")), id));
  // Records without a readable time don't count.
  CHECK(!SessionRunSeconds("PW_WINE64 session id=" + id + " phase=running\nREC seq=2 t=9 PW_WINE64 session_end\n", id));
  CHECK(!SessionRunSeconds("REC seq=1 t=x PW_WINE64 session id=" + id + " phase=running\nREC seq=2 t=9 PW_WINE64 session_end\n", id));
  CHECK(!SessionRunSeconds("REC seq=1 t=5 PW_WINE64 session id=" + id + " phase=running\nREC seq=2 t=1e999 PW_WINE64 session_end\n", id));
  CHECK(!SessionRunSeconds("REC seq=1 t=5 PW_WINE64 session id=" + id + " phase=running\nREC seq=2 t=inf PW_WINE64 session_end\n", id));
  // A launcher that handed off to its game: its report's end is not the session's.
  CHECK(!SessionRunSeconds("REC seq=1 t=5 PW_WINE64 session id=" + id + " phase=running\n"
                           "REC seq=2 t=9 PW_WINE64 session_end reason=exec-chain\n", id));
  // A long session ran as long as its records say.
  const auto long_run = SessionRunSeconds("REC seq=1 t=100 PW_WINE64 session id=" + id + " phase=running evidence=graphics\n"
                                          "REC seq=9 t=2100.5 PW_WINE64 session_end reason=wine64-exit\n", id);
  CHECK(long_run && *long_run == 2000.5);
}

int main(int argc, char** argv) {
  CHECK(argc == 2);
  g_runtime_dir = argv[1];
  SessionRunSecondsFromReport();
  // The Online cases run with the experimental feature on; one case turns it off.
  SetOnlineSteamEnabled(true);
  PlayerPresetsResolveRecords(false);
  PlayerPresetsResolveRecords(true);
  LeftoverDeletionSharesThePreparationAndUninstallQueue();
  LeftoverDeletionRefusesANewInstallUsingTheId();
  DeletesLeftoverTitleAndResumesFailures();
  LeftoverRemovalRevalidatesBeforeEffects();
  for (int scenario = 0; scenario < 4; ++scenario) LeftoverRemovalRecoversRetireWriteGap(scenario);
  LeftoverScanRequiresLoadedRecordsAndRepeatsAfterUninstall();
  LeftoverListsTitleOfGameWhoseFilesAreGone();
  LeftoverOfGoneGameRechecksBeforeRemoving();
  ForeignRecordKeepsItsTitleAtStartup();
  KeepsUnrecordedBottlesAsKeptSaves();
  WorkerMovesGamesUnderPublicationLease();
  NoKitRefusesPreparationWithoutDurableEffects();
  ReloadKitAdmitsAKitInstalledWhileRunning();
  QueuedPreparationIsPublishedUntilTaken();
  PrepareNextReordersWaitingPreparations();
  HeldPreparationsWait();
  PausedPreparationsWaitInOrder();
  HoldsEffectiveUidWhileWorking();
  StartupReportsJournalsWithoutResuming();
  LocalGameGetsRuntimeNumber();
  RuntimeNumberWaitsForTheWorkersHold();
  LocalGameKeepsItsBottle();
  LocalGameSteamworksAppId();
  LocalGameShipsSteamEmulator();
  PublicStateRootIsUnavailable();
  PreparesExistingDownloadToReady();
  UsbDriveChangesPlaces();
  DriveUpdateSkipsABusyGame();
  UsbGameNamesNoMount();
  MoveAfterUsbSwap();
  ImportedGameGetsFolderArt();
  StoreGameGetsHeroBackground();
  GogScriptSetsIniAtEachStart();
  EpicLaunchConfigFollowsThePublication();
  EpicGameProgramStartsWithoutSignIn();
  EpicUpdateRewritesLaunchConfig();
  PausedQueueHoldsGogPreparation();
  GogScriptSetsRegistryAtEachStart();
  EaInstallWritesTouchupRegistry();
  EaOlderInstallWritesTouchupDataRegistry();
  GogRedistInstallsAtPlay();
  OlderTitleKeepsItsMount();
  PreparesGameOnUnownedDrive();
  PrepareFixesRootOwnedHomebrewFolder();
  PrepareNamesUnfixableFolder();
  TitleRefusalNamesTheSourceThatCannotAnswer();
  FullRegistryRefusalSaysWhatToDo();
  AnyTitleKitMakesTheGameItsOwnTitle();
  DisplayVrrKitDeclaresTheTitleVrrSupported();
  GameTitleAsksForNoDownloadData();
  RegisterTitleAgainFreesTheDownloadArea();
  PreparationEndsAwaitingRegistration();
  WaitingRegistrationIsPolled();
  FinishSetupHandsOverForHome();
  PreparesGameWithoutShippedRecipe();
  for (int scenario = 0; scenario <= 3; ++scenario) OlderEngineDefaultsArePublishedOnPlay(scenario);
  SteamGameShownInSteamLibrary();
  OnlineWorkshopItemsReachSteamsFile();
  UpdatedFilesSetUpTheLaunchAgain();
  PreparesProgramChosenInSettings();
  SettingsChangeMakesNoFolderThroughLinkAboveGame();
  PreparesSteamProgramChosenAfterDownload();
  SteamEntryWithoutFolderStartsInInstallRoot();
  PreparesUdkGameWithEulaAccepted();
  PreparesSourceGameWithVpkRegistered();
  PlayInstallsMfcForGameThatImportsIt();
  PlayInstallsMfcFromSteamsSharedDepots();
  ResumesInterruptedCaptureFromSavedRequest();
  ResumesInterruptedCaptureFromSavedRequest(true);
  RefreshesInstalledTitleToRespunKit();
  RetryAfterKitRespinBindsTheNewArtifacts();
  SetupFromAnEarlierKitAsksForRecreate();
  DeletedTitleAsksForRecreate();
  RepairsBottleRegistryModes();
  PlaysReadyTitleThroughHandoff();
  HandoffTrustsARecentCheck();
  KeepsPlayHistoryOfPlaydenAndHomeSessions();
  ReplacedKitAsksForRestart();
  MaintainsReadyTitle();
  SharesRuntimeFilesOfAStoppedGame();
  ModdedGameFolderStillPlays();
  KitWithoutUnownedRootsKeepsTightening();
  for (int route = 0; route <= 5; ++route) OwnedPublicationOpenedUpRecovers(route);
  SettingsSavedDuringPrepareReachReadyTitle();
  SettingsSavedBeforeProfileArePublished();
  SettingsSavedDuringFirstPrepareFinish();
  KitRespinKeepsWaitingSettingsUpdate();
  StaleTitleWaitsForUpdateBefore120Hz();
  FreshPrepareOn120HzKitPublishesIt();
  UpdateFinishesAFailedRepublish();
  UpdateWithoutSavedSettingsKeepsThePublication();
  StaleTitleKeeps120HzChoicesForUpdate();
  RemovesTitleKeepingSaves();
  RestoresReadableKeptSaves();
  PreparesGameInstalledAgainElsewhere();
  OpenModesKitOpensBottle();
  OpenBottleWhileAwaitingRegistration();
  OpenBottleWithStaleTitle();
  ExistingBottleOpensWithOpenModesKit();
  KitWithoutOpenModesKeepsBottlePrivate();
  ShippedRecipePreparesWithAnotherKitsRecipe();
  ShippedRecipeWritesGameIni(false);
  ShippedRecipeWritesGameIni(true);
  GeneratedRecipeGetsShippedIni();
  ShippedRecipeEditReachesPreparedGame();
  HalfLife2MovesToEmulator();
  QuantumBreakMovesToItsOwnSteamLibrary();
  DrunkenGoddessVideosLeaveDirect3D12();
  QuantumBreakMoveInterrupted();
  QuantumBreakMovesUnderSettingsOnlyRecipe();
  DrunkenGoddessVideosUnderSettingsOnlyRecipe();
  UnchartedSavedGpuIdFollowsRuntime(true);
  UnchartedSavedGpuIdFollowsRuntime(false);
  UnchartedSavedGpuIdFollowsPublishedConfig();
  TruckProfileFollowsSteamInput(227300, true);
  TruckProfileFollowsSteamInput(270880, false);
  GeneratedRecipeGetsShippedSteamApiCopy();
  GeneratedRecipeGetsShippedGameFile();
  RunsSetupProgramOnce();
  UnpacksSteamStubProgramsALauncherStarts();
  KeepsSteamStubProgramWithOnline();
  ShippedRecipeRequirementsFollowTheKit(false);
  ShippedRecipeRequirementsFollowTheKit(true);
  MigrationRewritesInstallPathsAndRepublishes();
  MovedModdedGameRepublishesUnowned();
  MovedGameStartupKeepsSteamAccount();
  EmulatorWaitingForAccountCatchesUp("emulate");
  EmulatorWaitingForAccountCatchesUp("steamclient");
  StuckMovedGameOffersRecreateBottle();
  PlayBeforeRepublishRepublishesFirst();
  MigrationSkipsRecordsOutsideOldPrefix();
  RestartDuringRepublishResumes();
  MovedGameMissingAtNewRootLetsTheMoveFinish();
  UnownedUpgradeSkippedWhenFolderMissing();
  for (int scenario = 0; scenario <= 9; ++scenario) UnownedUpgradeAfterCommittedSettingsUpdates(scenario);
  MovedGameWithUnreadableOperationRepublishes();
  CopiedGameKeepsItsTitle();
  RelocationWaitsForQueuedPreparation();
  MovedGameKeepsItsTitle();
  RelocationResumesAfterRestart();
  RelocationFallsBackToANewTitle();
  RelocationKeepsTheTitleWhenTheRepublishWaits();
  RelocationStopsWaitingWhenPlaydenCloses();
  CommunityRecipeSwitches();
  AppliedCommunityRecipeSurvivesKitSwap();
  CommunityRecipeOverGeneratedAndKitFallback();
  WorkingFolderTakesTheDiskSpelling();
  SettingsOnlyRecipeStartsPlaydensProgram();
  ImportedFolderRecipeStartsItsProgram();
  ImportedGameTakesItsSteamAppIdsRecipe();
  LinkedRecipeAppliesUnderItsAlias();
  StagesPublisherGameAndPlaysWithAccount();
  RenewsPublisherSignInBeforePlayAndOnCheck();
  ExchangesPastedPublisherTokenAtSignIn();
  RenewsPublisherSignInOnSchedule();
  GivesPublisherAccessTokenToAStore();
  CanceledPublisherAccessTokenReturnsAtOnce();
  RefusedPublisherSignInIsRenewedOnce();
  RefusedFreshSignInKeepsTheAccount();
  CredentialCarriesTheSignInsExtraValue();
  ExtractsPublisherRuntimeFromTheGamesInstaller();
  PinnedPublisherRuntimeComesFromSteam();
  PublisherGamesThePackDoesNotCoverAreUntouched();
  ImportedEaCopyIsServedByItsContentIds();
  UnlistedEaGameFollowsTheEaAppRow();
  UnlistedSteamEaGameFollowsTheEaAppRow();
  ImportedEaCopyFollowsItsPack();
  PublisherHelperKeptOnTitleBehind();
  UntestedPublisherTitleAsksOnceBeforePlay();
  UntestedPublisherTitleStartsFromHome();
  UntestedNoticeSeenWithoutTheFile();
  PublisherProgramStartsAFreshlyPreparedGame();
  UbisoftGamePreparesAndPlaysWithoutSignIn();
  UbisoftGamePreparesAndPlaysWithoutSignIn(true);
  UbisoftGamePreparesAndPlaysWithoutSignIn(false, true);
  UbisoftGamePreparesAndPlaysWithoutSignIn(false, false, true);
  UbisoftGamePreparesAndPlaysWithoutSignIn(false, false, false, true);
  UbisoftConnectAutomaticFollowsSteamPage();
  DrmSystemCallsFollowSteamPage();
  DrmSystemCallsFollowEpicPrograms();
  UbisoftGamesThePackDoesNotServeAreUntouched();
  UbisoftConnectChoiceServesAnyGame();
  PublisherProgramReachesAPreparedGame();
  PublisherProgramReachesASettingsOnlyRecipe();
  PublisherGameWithoutPackSaysWhy();
  PublisherGameWithoutPackPointsToTheDownload();
  PublisherPackIsPickedUpWhilePlaydenRuns();
  PublisherGameStartsWithAnEarlierPack();
  PlacesPublisherCredentialForAStartFromHome();
  PublisherCoveredInstallerIsNoLauncherHint();
  LogOffersASetting();
  NotifiesAtQuitWhenAHomeStartLacksTheSignIn();
  NotifiesAboutTheStatusOfAStartFromHome();
  StatusOfAPendingSessionIsNotAHomeStart();
  std::puts("runtime host tests passed");
  return 0;
}
