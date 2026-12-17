// Compile-time interception is limited to the production settings translation
// unit. This file calls the real syscalls while injecting specific I/O failures.
#undef fsync
#undef openat
#undef rename
#undef renameat
#undef unlink
#undef unlinkat
#include "platform/managed_directory.h"
#include "runtime/game_settings.h"
#include "steam_id.h"
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #c); std::exit(1); } } while (0)
namespace {
bool fail_file_sync = false, fail_directory_sync = false, fail_remove_config = false;
bool reject_relative_operations = false;
int config_renames_before_failure = -1;
std::string Read(const std::filesystem::path& path) {
  std::ifstream input(path);
  CHECK(input.good());
  return {std::istreambuf_iterator<char>(input), {}};
}
mode_t Mode(const std::filesystem::path& path) {
  struct stat status {};
  CHECK(::lstat(path.c_str(), &status) == 0);
  return status.st_mode & 0777;
}
extern "C" int playden_test_openat(int fd, const char* name, int flags, ...) {
  if (reject_relative_operations) {
    errno = EINVAL;
    return -1;
  }
  mode_t mode = 0;
  if (flags & O_CREAT) {
    va_list arguments;
    va_start(arguments, flags);
    mode = static_cast<mode_t>(va_arg(arguments, int));
    va_end(arguments);
  }
  return ::openat(fd, name, flags, mode);
}
}
extern "C" int playden_test_fsync(int fd) {
  struct stat status {};
  if (::fstat(fd, &status) == 0 && S_ISREG(status.st_mode) && fail_file_sync) {
    fail_file_sync = false;
    errno = EIO;
    return -1;
  }
  if (S_ISDIR(status.st_mode) && fail_directory_sync) {
    fail_directory_sync = false;
    errno = EIO;
    return -1;
  }
  return ::fsync(fd);
}
extern "C" int playden_test_renameat(int from_dir, const char* from, int to_dir, const char* to) {
  if (std::string(to) == "dxvk.conf" && config_renames_before_failure >= 0 &&
      config_renames_before_failure-- == 0) {
    errno = EIO;
    return -1;
  }
  return ::renameat(from_dir, from, to_dir, to);
}
extern "C" int playden_test_rename(const char* from, const char* to) {
  const auto name = std::filesystem::path(to).filename().string();
  if (name == "dxvk.conf" && config_renames_before_failure >= 0 &&
      config_renames_before_failure-- == 0) {
    errno = EIO;
    return -1;
  }
  return ::rename(from, to);
}
extern "C" int playden_test_unlinkat(int fd, const char* name, int flags) {
  if (std::string(name) == "dxvk.conf" && fail_remove_config) {
    fail_remove_config = false;
    errno = EIO;
    return -1;
  }
  return ::unlinkat(fd, name, flags);
}
extern "C" int playden_test_unlink(const char* path) {
  if (std::filesystem::path(path).filename() == "dxvk.conf" && fail_remove_config) {
    fail_remove_config = false;
    errno = EIO;
    return -1;
  }
  return ::unlink(path);
}
// Links a readable regular file of another owner (root's, on a host test run) in as `as`, the way an FTP tool
// running as root leaves Playden's settings file (#1427). False where no such file can be linked.
bool LinkForeignFile(const std::filesystem::path& as, std::string* linked_from) {
  for (const char* candidate : {"/private/etc/hosts", "/etc/hosts", "/private/etc/passwd", "/etc/passwd"}) {
    struct stat status {};
    if (::lstat(candidate, &status) != 0 || !S_ISREG(status.st_mode) || status.st_uid == ::geteuid() ||
        !(status.st_mode & S_IROTH))
      continue;
    if (::link(candidate, as.c_str()) == 0) {
      *linked_from = candidate;
      return true;
    }
  }
  return false;
}

int main(int argc, char** argv) {
  using namespace playden::runtime;
  namespace fs = std::filesystem;
  const fs::path source = argc > 1 ? argv[1] : ".";
  const auto root = fs::canonical(fs::temp_directory_path()) / ("playden-settings-io-" + std::to_string(::getpid()));
  fs::remove_all(root);
  fs::create_directories(root / "game"); fs::create_directories(root / "prefix");
  fs::permissions(root, fs::perms::owner_all);
  fs::permissions(root / "prefix", fs::perms::owner_all);
  const auto records = root / "settings.json";
  std::string reason;
  reject_relative_operations = true;
  CHECK(SaveGameSettingsFile(records.string(), {{SteamId(220), {"", {}, 1}}}, &reason));
  CHECK(Mode(records) == 0666);  // open to FTP (#868)
  const auto original = Read(records);
  fail_file_sync = true;
  CHECK(!SaveGameSettingsFile(records.string(), {{SteamId(220), {"", {}, 2}}}, &reason));
  CHECK(Read(records) == original);  // no rename before the data durability barrier
  fail_directory_sync = true;
  CHECK(!SaveGameSettingsFile(records.string(), {{SteamId(220), {"", {}, 2}}}, &reason));
  CHECK(!fail_directory_sync);  // a directory barrier was attempted after rename
  CHECK(SaveGameSettingsFile(records.string(), {{SteamId(220), {"", {}, 2}}}, &reason));
  CHECK(::chmod(records.c_str(), 0644) == 0);  // admitted legacy owner file
  CHECK(SaveGameSettingsFile(records.string(), {{SteamId(220), {"", {}, 3}}}, &reason));
  CHECK(Mode(records) == 0666);  // every replacement opens it to FTP (#868)
  std::map<playden::GameId, GameSettingsRecord> loaded;
  CHECK(::chmod(records.c_str(), 0777) == 0);  // left by a recursive chmod over FTP: still Playden's (#868)
  CHECK(LoadGameSettingsFile(records.string(), &loaded, &reason));
  CHECK(::chmod(records.c_str(), 0600) == 0);
  {
    // A record of a store this build doesn't read (a newer Playden's) is skipped and the rest loads; GOG and Epic
    // records load and are written back as they were.
    const auto stores = root / "stores.json";
    const std::string steam_record = "\"220\":{\"preset\":\"\",\"revision\":3,\"overrides\":{}}";
    const std::string gog_record =
        "\"gog-1207658924\":{\"preset\":\"\",\"revision\":2,\"overrides\":{\"program\":\"Game.exe\"}}";
    const std::string epic_record =
        "\"epic-0f8fad5bd9cb469fa16570867728950e\":{\"preset\":\"\",\"revision\":4,\"overrides\":{\"program\":\"Epic.exe\"}}";
    const std::string unknown_record = "\"itch-0f8fad5bd9cb469fa16570867728950e\":{\"preset\":\"\",\"revision\":1,"
                                       "\"overrides\":{}}";
    std::ofstream(stores) << "{\"version\":1,\"games\":{" + steam_record + "," + unknown_record + "}}\n";
    CHECK(::chmod(stores.c_str(), 0600) == 0);
    std::map<playden::GameId, GameSettingsRecord> stores_loaded;
    CHECK(LoadGameSettingsFile(stores.string(), &stores_loaded, &reason) && stores_loaded.size() == 1 &&
          stores_loaded.at(SteamId(220)).revision == 3);
    const auto gog = playden::GameId::Gog(1207658924);
    const auto epic = playden::GameId::Epic("0f8fad5bd9cb469fa16570867728950e");
    std::ofstream(stores, std::ios::trunc)
        << "{\"version\":1,\"games\":{" + steam_record + "," + gog_record + "," + epic_record + "}}\n";
    CHECK(LoadGameSettingsFile(stores.string(), &stores_loaded, &reason) && stores_loaded.size() == 3 &&
          stores_loaded.at(gog).overrides.at("program") == "Game.exe" && stores_loaded.at(gog).revision == 2 &&
          stores_loaded.at(epic).overrides.at("program") == "Epic.exe" && stores_loaded.at(epic).revision == 4);
    const auto written = Read(stores);
    CHECK(SaveGameSettingsFile(stores.string(), stores_loaded, &reason));
    CHECK(Read(stores) == written);
  }
  {
    // Graphics = Automatic saved by an earlier build (#1525): the startup pass writes the record without it and with the
    // next revision, once; the revision a title is then published at is the one on disk.
    const auto upgraded = root / "upgraded.json";
    std::ofstream(upgraded) << "{\"version\":1,\"games\":{\"70\":{\"preset\":\"\",\"revision\":2,\"overrides\":"
                               "{\"graphics\":\"auto\",\"controller_preset\":\"mouse\"}},\"220\":{\"preset\":\"\","
                               "\"revision\":3,\"overrides\":{\"graphics\":\"dxvk\"}}}}\n";
    CHECK(::chmod(upgraded.c_str(), 0600) == 0);
    std::size_t changed = 9;
    CHECK(SaveUpgradedGameSettingsFile(upgraded.string(), &changed, &reason) && changed == 1);
    std::map<playden::GameId, GameSettingsRecord> after;
    CHECK(LoadGameSettingsFile(upgraded.string(), &after, &reason));
    CHECK(after.at(SteamId(70)).revision == 3 && !after.at(SteamId(70)).changed_on_load &&
          after.at(SteamId(70)).overrides == (std::map<std::string, std::string>{{"controller_preset", "mouse"}}));
    CHECK(after.at(SteamId(220)).revision == 3 && after.at(SteamId(220)).overrides.at("graphics") == "dxvk");
    // Nothing left to change: the file stays as it is.
    const auto settled = Read(upgraded);
    CHECK(SaveUpgradedGameSettingsFile(upgraded.string(), &changed, &reason) && changed == 0 && Read(upgraded) == settled);
  }
  {
    // A game's Steam app ID (another store's game) is saved only when set, even as the record's only
    // value; a malformed one is dropped and the rest of the record loads.
    const auto imported = playden::GameId::Local("0f8fad5b-d9cb-469f-a165-70867728950e");
    GameSettingsRecord only_app;
    only_app.steam_app_id = 99700;
    const auto apps = root / "apps.json";
    CHECK(SaveGameSettingsFile(apps.string(), {{SteamId(220), {"", {}, 3}}, {imported, only_app}}, &reason));
    const auto text = Read(apps);
    CHECK(text.find("\"220\":{\"preset\":\"\",\"revision\":3,\"overrides\":{}}") != std::string::npos);
    CHECK(text.find("\"overrides\":{},\"steam_app_id\":\"99700\"}") != std::string::npos);
    std::map<playden::GameId, GameSettingsRecord> apps_loaded;
    CHECK(LoadGameSettingsFile(apps.string(), &apps_loaded, &reason));
    CHECK(apps_loaded.at(imported) == only_app && apps_loaded.at(SteamId(220)).steam_app_id == 0);
    GameSettingsRecord parsed;
    for (const char* value : {"\"0123\"", "\"0\"", "\"4294967296\"", "\"12a\"", "99700"}) {
      CHECK(ParseGameSettingsRecord(std::string("{\"preset\":\"p\",\"revision\":2,\"steam_app_id\":") + value + "}",
                                    &parsed, &reason));
      CHECK(parsed.steam_app_id == 0 && parsed.preset_id == "p" && parsed.revision == 2);
    }
    CHECK(ParseGameSettingsRecord("{\"steam_app_id\":\" 4294967295\\n\"}", &parsed, &reason) &&
          parsed.steam_app_id == 4294967295u);
    CHECK(!ParseSteamAppId("+5") && !ParseSteamAppId("") && ParseSteamAppId("\t7\r\n") == 7u);
    // The Steam program chosen at Install is saved only when set, as a game-relative path.
    GameSettingsRecord only_launch;
    only_launch.steam_launch = "Win64/RSDragonwilds.exe";
    const auto launches = root / "launches.json";
    CHECK(SaveGameSettingsFile(launches.string(), {{SteamId(1374490), only_launch}}, &reason));
    CHECK(Read(launches).find("\"steam_launch\":\"Win64/RSDragonwilds.exe\"") != std::string::npos);
    std::map<playden::GameId, GameSettingsRecord> launches_loaded;
    CHECK(LoadGameSettingsFile(launches.string(), &launches_loaded, &reason) &&
          launches_loaded.at(SteamId(1374490)) == only_launch);
    CHECK(ParseGameSettingsRecord("{\"steam_launch\":\"Bin\\\\Game.exe\"}", &parsed, &reason) &&
          parsed.steam_launch == "Bin/Game.exe");
    CHECK(ParseGameSettingsRecord("{\"steam_launch\":\"../x.exe\"}", &parsed, &reason) && parsed.steam_launch.empty());
    // The community recipe the player chose, and the recipe a share made, are saved only when set, even
    // as the record's only values.
    const std::string revision(64, 'c');
    GameSettingsRecord only_recipe;
    only_recipe.community_recipe = {"community-steam-274520-fast", revision};
    GameSettingsRecord only_shared;
    only_shared.shared_recipe = {"sub-7", "community-steam-274520-fast"};
    const auto recipes = root / "recipes.json";
    CHECK(SaveGameSettingsFile(recipes.string(), {{SteamId(274520), only_recipe}, {SteamId(220), only_shared}, {SteamId(3), {}}},
                               &reason));
    const auto recipes_text = Read(recipes);
    CHECK(recipes_text.find("\"community_recipe\":{\"id\":\"community-steam-274520-fast\",\"revision\":\"" + revision + "\"}") !=
          std::string::npos);
    CHECK(recipes_text.find("\"shared_recipe\":{\"submission_id\":\"sub-7\",\"recipe_id\":\"community-steam-274520-fast\"}") !=
          std::string::npos);
    CHECK(recipes_text.find("\"3\":") == std::string::npos);
    std::map<playden::GameId, GameSettingsRecord> recipes_loaded;
    CHECK(LoadGameSettingsFile(recipes.string(), &recipes_loaded, &reason) && recipes_loaded.size() == 2 &&
          recipes_loaded.at(SteamId(274520)) == only_recipe && recipes_loaded.at(SteamId(220)) == only_shared);
  }

  // A folder of the app user's at any mode is Playden's own (#868).
  const auto public_private_root = root / "public-settings";
  fs::create_directory(public_private_root);
  CHECK(::chmod(public_private_root.c_str(), 0777) == 0);
  CHECK(SaveGameSettingsFile((public_private_root / "settings.json").string(),
                             {{SteamId(220), {"", {}, 4}}}, &reason));
  CHECK(!SaveGameSettingsFile("relative-settings.json", {{SteamId(220), {"", {}, 4}}}, &reason));
  {
    // #1427: a settings file of another owner (an FTP tool running as root rewrote it) is read, and the next save
    // replaces it with Playden's own; the other owner's file itself is left alone.
    const auto settings = public_private_root / "game-settings.json";
    std::string foreign;
    const bool linked = LinkForeignFile(settings, &foreign);
#if defined(__APPLE__)
    CHECK(linked || ::geteuid() == 0);  // macOS allows the link: never skip there, except as root (nothing is foreign)
#endif
    if (!linked) {
      std::fprintf(stderr, "skipped the other-owner settings file: no such file could be linked\n");
    } else {
      const auto bytes = Read(foreign);
      std::string text, why;
      CHECK(ReadPrivateSettingsFile(settings.string(), &text, &why) == PrivateSettingsRead::kPresent);
      CHECK(text == bytes && why.empty());
      std::map<playden::GameId, GameSettingsRecord> foreign_loaded;
      CHECK(!LoadGameSettingsFile(settings.string(), &foreign_loaded, &reason));
      CHECK(reason == "game settings file is malformed");  // read, then refused for its bytes only
      CHECK(SaveGameSettingsFile(settings.string(), {{SteamId(220), {"", {}, 5}}}, &reason));
      struct stat saved {};
      CHECK(::lstat(settings.c_str(), &saved) == 0 && saved.st_uid == ::geteuid() && saved.st_nlink == 1);
      CHECK(Mode(settings) == 0666);
      CHECK(Read(foreign) == bytes);
      CHECK(LoadGameSettingsFile(settings.string(), &foreign_loaded, &reason) && foreign_loaded.size() == 1 &&
            foreign_loaded.at(SteamId(220)).revision == 5);
      // A malformed file of another owner can still be set aside (my presets, my templates).
      CHECK(::unlink(settings.c_str()) == 0 && LinkForeignFile(settings, &foreign));
      CHECK(SetPrivateSettingsFileAside(settings.string(), "game-settings.json.bad"));
      CHECK(!fs::exists(settings) && Read(public_private_root / "game-settings.json.bad") == bytes);
      CHECK(Read(foreign) == bytes);
      CHECK(::unlink((public_private_root / "game-settings.json.bad").c_str()) == 0);
      // A save may replace another owner's file, but only with one of Playden's own: a renamed-in file of another
      // owner is refused, and a move of one never replaces anything.
      using playden::platform::ManagedDirectory;
      { std::ofstream(settings) << "{}"; }
      CHECK(LinkForeignFile(public_private_root / "foreign-source.json", &foreign));
      auto folder = ManagedDirectory::Open(public_private_root, playden::platform::DirectoryPolicy::kOpenTree);
      CHECK(folder);
      errno = 0;
      CHECK(!folder->RenameChild("foreign-source.json", *folder, "game-settings.json", true,
                                 ManagedDirectory::RenameOwners::kReplaceAnyOwner) && errno == EACCES);
      errno = 0;
      CHECK(!folder->RenameChild("foreign-source.json", *folder, "moved.json", true,
                                 ManagedDirectory::RenameOwners::kMoveAnyOwner) && errno == EINVAL);
      CHECK(Read(settings) == "{}" && Read(foreign) == bytes);
      CHECK(::unlink((public_private_root / "foreign-source.json").c_str()) == 0 && ::unlink(settings.c_str()) == 0);
    }
    // A read that fails says which step failed, its errno, the owners and modes, and Playden's uid.
    const auto fifo = public_private_root / "fifo.json";
    CHECK(::mkfifo(fifo.c_str(), 0600) == 0);
    std::map<playden::GameId, GameSettingsRecord> fifo_loaded;
    CHECK(!LoadGameSettingsFile(fifo.string(), &fifo_loaded, &reason));
    const auto uid = std::to_string(::geteuid());
    CHECK(reason.rfind("cannot read game settings: reading the file: open failed (errno " + std::to_string(EINVAL), 0) == 0);
    CHECK(reason.find("file not a regular file, uid " + uid + ", mode 0600") != std::string::npos);
    CHECK(reason.find("folder uid " + uid + ", mode 0777") != std::string::npos);
    CHECK(reason.find("Playden runs as uid " + uid) != std::string::npos);
    CHECK(::unlink(fifo.c_str()) == 0);
  }
  const auto linked_settings = root / "linked-settings.json";
  CHECK(::symlink(records.c_str(), linked_settings.c_str()) == 0);
  CHECK(!SaveGameSettingsFile(linked_settings.string(), {{SteamId(220), {"", {}, 4}}}, &reason));

  const auto legacy_root = root / "legacy-public";
  const auto migrated_root = root / "migrated-private";
  fs::create_directory(legacy_root);
  fs::create_directory(migrated_root);
  fs::permissions(migrated_root, fs::perms::owner_all);
  const auto legacy = legacy_root / "game-settings.json";
  const auto migrated = migrated_root / "game-settings.json";
  CHECK(MigrateLegacyGameSettingsFile(
      (legacy_root / "missing.json").string(), migrated.string(), &reason));
  CHECK(!fs::exists(migrated));
  { std::ofstream(legacy) << original; }
  CHECK(::chmod(legacy.c_str(), 0644) == 0);
  CHECK(MigrateLegacyGameSettingsFile(legacy.string(), migrated.string(), &reason));
  CHECK(Read(legacy) == original);
  CHECK(Mode(legacy) == 0644);
  CHECK(Mode(migrated) == 0666);
  CHECK(!MigrateLegacyGameSettingsFile(legacy.string(), migrated.string(), &reason));
  CHECK(reason.find("already exist") != std::string::npos);
  const auto malformed = legacy_root / "malformed.json";
  { std::ofstream(malformed) << "{"; }
  CHECK(!MigrateLegacyGameSettingsFile(
      malformed.string(), (migrated_root / "other.json").string(), &reason));
  CHECK(!fs::exists(migrated_root / "other.json"));
  const auto unsafe_mode = legacy_root / "unsafe-mode.json";
  { std::ofstream(unsafe_mode) << original; }
  // Playden's own file at any mode migrates (#868); a link in its place does not.
  CHECK(::chmod(unsafe_mode.c_str(), 0777) == 0);
  CHECK(MigrateLegacyGameSettingsFile(
      unsafe_mode.string(), (migrated_root / "unsafe.json").string(), &reason));
  const auto linked_legacy = legacy_root / "linked.json";
  fs::create_symlink(unsafe_mode, linked_legacy);
  CHECK(!MigrateLegacyGameSettingsFile(
      linked_legacy.string(), (migrated_root / "linked.json").string(), &reason));

  GameRecipe recipe;
  CHECK(ParseGameRecipe(Read(source / "runtime/recipes/steam-220-hl2-v1.json"), &recipe, &reason));
  SettingsLaunchInput input;
  input.recipe = &recipe;
  input.target = {"playden-steam-220", (root / "game").string()};
  input.kit = KitCapabilitiesFromManifest({kKitDxvkConfig}, true);
  input.record.overrides = {{"frame_limit", "30"}, {"windows_version", "win7"}};
  input.runtime_dir = (source / "runtime").string();
  SettingsLaunchPlan plan;
  CHECK(BuildSettingsLaunchPlan(input, &plan, &reason));
  std::ofstream(root / "prefix/user.reg") << "malformed registry";
  const std::string old_config = "# Generated by Playden from this game's settings. old\n";
  std::ofstream(root / "game/dxvk.conf") << old_config;
  config_renames_before_failure = 1; // publish new config, then refuse rollback's rename
  CHECK(!ApplySettingsFiles(plan, (root / "game").string(), (root / "prefix").string(), 1, &reason));
  CHECK(reason.find("rollback failed") != std::string::npos);
  CHECK(reason.find("reconciliation required") != std::string::npos);
  CHECK(Read(root / "game/dxvk.conf") == plan.dxvk_config);

  fs::remove(root / "game/dxvk.conf");
  config_renames_before_failure = -1;
  fail_remove_config = true;
  CHECK(!ApplySettingsFiles(plan, (root / "game").string(), (root / "prefix").string(), 1, &reason));
  CHECK(reason.find("rollback failed") != std::string::npos);
  CHECK(reason.find("reconciliation required") != std::string::npos);
  CHECK(Read(root / "game/dxvk.conf") == plan.dxvk_config);
  CHECK(Read(root / "prefix/user.reg") == "malformed registry");
  fs::remove_all(root);
  std::puts("settings I/O: durability and failed restore/remove diagnostics pass");
}
