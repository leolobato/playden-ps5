// SPDX-License-Identifier: GPL-3.0-or-later
#include "runtime/game_migrations.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#ifdef PLAYDEN_TEST_AT_UNAVAILABLE
#include <cerrno>
#include <fcntl.h>
// The console's openat takes only AT_FDCWD.
extern "C" int openat(int, const char*, int, ...) {
  errno = EINVAL;
  return -1;
}
#endif

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

namespace fs = std::filesystem;
using namespace playden::runtime;

namespace {
void Write(const fs::path& path, const std::string& bytes) {
  fs::create_directories(path.parent_path());
  std::ofstream(path, std::ios::binary) << bytes;
}
std::string Read(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}
mode_t Mode(const fs::path& path) {
  struct stat info {};
  return ::stat(path.c_str(), &info) == 0 ? info.st_mode & 0777 : 0;
}
// A profile's controls as the game writes them, with a button the player assigned.
std::string Controls(const std::string& device, const std::string& second = "") {
  return "SiiNunit\r\n{\r\ninput_config : _nameless.1 {\r\n config_lines[0]: \"device keyboard `sys.keyboard`\"\r\n"
         " config_lines[2]: \"device joy `" + device + "`\"\r\n config_lines[4]: \"device joy2 `" + second + "`\"\r\n"
         " config_lines[10]: \"input j_steer `joy.x`\"\r\n config_lines[358]: \"mix horn `joy.lb?0`\"\r\n}\r\n}\r\n";
}
const std::string kPad = "xinput.xinput_gamepad_1", kSteam = "steam.fusion";
}  // namespace

int main() {
  // The temporary folder without links: managed folders refuse them.
  const auto scratch = fs::canonical(fs::temp_directory_path()) / ("playden-migrations-" + std::to_string(::getpid()));
  fs::remove_all(scratch);
  const auto prefix = scratch / "prefix";
  const auto documents = prefix / "drive_c/users/prospero/Documents/Euro Truck Simulator 2";

  // No bottle, or no profile yet.
  auto result = MigrateGameFiles(prefix.string(), 227300, true);
  CHECK(result.files == 0 && result.changed.empty() && result.failed.empty());

  const auto local = documents / "profiles/6C656F/controls.sii";
  const auto cloud = documents / "steam_profiles/416E61/controls.sii";
  const auto wheel = documents / "profiles/77686565/controls.sii";
  const auto twice = documents / "profiles/7477696365/controls.sii";
  const auto binary = documents / "profiles/62696E/controls.sii";
  const auto both = documents / "profiles/626F7468/controls.sii";
  const std::string doubled = Controls(kPad) + Controls(kPad);
  const auto wheel_text = Controls("di8.'{wheel}'", kPad);
  Write(local, Controls(kPad));
  Write(cloud, Controls(kPad));
  Write(wheel, wheel_text);
  Write(twice, doubled);
  Write(both, Controls(kPad) + Controls(kSteam));
  Write(binary, std::string("ScsC\0\x01\x02", 7));
  Write(documents / "profiles/656D707479/profile.sii", "no controls yet");
  Write(documents / "profiles/readme.txt", Controls(kPad));
  CHECK(::chmod(local.c_str(), 0666) == 0 && ::chmod(cloud.c_str(), 0600) == 0);

  // Another game's files are never looked at.
  result = MigrateGameFiles(prefix.string(), 4242, true);
  CHECK(result.files == 0 && result.changed.empty() && Read(local) == Controls(kPad));

  // With Steam Input, both kinds of profile move to its controller; only that text changes, and the file as it was
  // stays beside it. A wheel, a file that isn't as expected and an encrypted one are left alone.
  for (const std::uint32_t app : {227300u, 231120u}) {
    result = MigrateGameFiles(prefix.string(), app, true);
    CHECK(result.files == 6 && result.changed.size() == 2 && result.failed.empty());
    CHECK(Read(local) == Controls(kSteam) && Read(cloud) == Controls(kSteam));
    CHECK(Read(local.string() + kGameMigrationBackup) == Controls(kPad));
    CHECK(Mode(local) == 0666 && Mode(cloud) == 0600);
    CHECK(Read(wheel) == wheel_text && !fs::exists(wheel.string() + kGameMigrationBackup));
    CHECK(Read(both) == Controls(kPad) + Controls(kSteam));  // could not be undone
    CHECK(Read(twice) == doubled && Read(binary) == std::string("ScsC\0\x01\x02", 7));
    // Again: nothing left to do.
    result = MigrateGameFiles(prefix.string(), app, true);
    CHECK(result.files == 6 && result.changed.empty() && result.failed.empty());
    // Without Steam Input: back to the game's own.
    result = MigrateGameFiles(prefix.string(), app, false);
    CHECK(result.changed.size() == 2 && Read(local) == Controls(kPad) && Read(cloud) == Controls(kPad));
    CHECK(Read(local.string() + kGameMigrationBackup) == Controls(kSteam));
    result = MigrateGameFiles(prefix.string(), app, false);
    CHECK(result.changed.empty() && result.failed.empty());
  }
  for (const auto& entry : fs::recursive_directory_iterator(documents))
    CHECK(entry.path().filename().string().rfind(".playden-", 0) != 0);

  // A link is never followed.
  const auto outside = scratch / "outside.sii";
  Write(outside, Controls(kPad));
  fs::remove(local);
  fs::create_symlink(outside, local);
  Write(scratch / "elsewhere/controls.sii", Controls(kPad));
  fs::create_directory_symlink(scratch / "elsewhere", documents / "profiles/6C696E6B");
  result = MigrateGameFiles(prefix.string(), 227300, true);
  CHECK(result.changed.size() == 1 && result.failed.size() == 1 && Read(outside) == Controls(kPad));
  CHECK(Read(scratch / "elsewhere/controls.sii") == Controls(kPad));

  // American Truck Simulator waits for a console test.
  CHECK(AutomaticKeepsOwnController(270880) && AutomaticKeepsOwnController(441960));
  CHECK(!AutomaticKeepsOwnController(227300) && !AutomaticKeepsOwnController(231120) && !AutomaticKeepsOwnController(362890));
  fs::remove_all(scratch);
  return 0;
}
