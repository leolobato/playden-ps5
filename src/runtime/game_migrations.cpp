// SPDX-License-Identifier: GPL-3.0-or-later
#include "runtime/game_migrations.h"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <filesystem>
#include <optional>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

#include "platform/managed_directory.h"

namespace playden::runtime {
namespace {
namespace fs = std::filesystem;
using platform::DirectoryPolicy;
using platform::ManagedDirectory;

constexpr const char* kUserFolder = "drive_c/users/prospero";
constexpr std::size_t kMaxFile = 1024 * 1024;

// One piece of text the game saved, in `file` of every folder directly inside each of `folders` (relative to the
// Windows user folder).
struct GameMigration {
  std::vector<std::uint32_t> steam_apps;
  std::vector<std::string> folders;
  std::string file;
  std::string own_controller;  // the text while the game reads the controller itself
  std::string steam_input;     // the text while Playden gives it a Steam Input controller
};

const std::vector<GameMigration>& Migrations() {
  static const std::vector<GameMigration> migrations = {
      // Euro Truck Simulator 2 and its demo. A profile that uses Steam Cloud keeps its controls in steam_profiles, which
      // is not synced. The buttons are assigned to "joy", whichever device that is, so they stay as the player set them.
      {{227300, 231120},
       {"Documents/Euro Truck Simulator 2/profiles", "Documents/Euro Truck Simulator 2/steam_profiles"},
       "controls.sii",
       "\"device joy `xinput.xinput_gamepad_1`\"",
       "\"device joy `steam.fusion`\""},
  };
  return migrations;
}

bool ReadFile(const ManagedDirectory& directory, const std::string& name, std::string* bytes, mode_t* mode) {
  const int file = directory.OpenRegularFile(name);
  if (file < 0) return false;
  struct stat info {};
  bool ok = ::fstat(file, &info) == 0;
  *mode = info.st_mode & 0777;
  bytes->clear();
  char buffer[4096];
  while (ok) {
    const auto count = ::read(file, buffer, sizeof(buffer));
    if (count < 0 && errno == EINTR) continue;
    if (count < 0 || bytes->size() + static_cast<std::size_t>(count) > kMaxFile) ok = false;
    else if (count == 0) break;
    else bytes->append(buffer, static_cast<std::size_t>(count));
  }
  return ::close(file) == 0 && ok;
}

// Through a synced temporary file renamed over `name`, with the original's permissions: the game writes the file too.
bool WriteFile(const ManagedDirectory& directory, const std::string& name, std::string_view bytes, mode_t mode) {
  const auto temporary = ".playden-" + name + ".tmp";
  struct stat stale {};
  if (directory.InspectChild(temporary, &stale) && !directory.RemoveRegularFile(temporary)) return false;
  const int file = directory.CreateExclusiveFile(temporary, mode);
  if (file < 0) return false;
  bool ok = true;
  std::size_t done = 0;
  while (ok && done < bytes.size()) {
    const auto count = ::write(file, bytes.data() + done, bytes.size() - done);
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) ok = false;
    else done += static_cast<std::size_t>(count);
  }
  ok = ::fsync(file) == 0 && ok;
  ok = ::close(file) == 0 && ok;
  if (!ok || !directory.RenameChild(temporary, directory, name, true, ManagedDirectory::RenameOwners::kReplaceAnyOwner)) {
    directory.RemoveRegularFile(temporary);
    return false;
  }
  return directory.Sync();
}

}  // namespace

GameMigrationResult MigrateGameFiles(const std::string& prefix, std::uint32_t steam_app, bool steam_input) {
  GameMigrationResult result;
  const auto user = fs::path(prefix) / kUserFolder;
  for (const auto& migration : Migrations()) {
    if (std::find(migration.steam_apps.begin(), migration.steam_apps.end(), steam_app) == migration.steam_apps.end())
      continue;
    const auto& from = steam_input ? migration.own_controller : migration.steam_input;
    const auto& to = steam_input ? migration.steam_input : migration.own_controller;
    for (const auto& folder : migration.folders) {
      const auto parent = ManagedDirectory::Open(user / folder, DirectoryPolicy::kApprovedTree);
      if (!parent) {
        // The game makes the folder with the player's first profile.
        if (errno != ENOENT) result.failed.push_back(folder + ": can't be opened");
        continue;
      }
      std::vector<std::string> names;
      std::error_code error;
      for (fs::directory_iterator it(user / folder, error), done; !error && it != done; it.increment(error)) {
        struct stat info {};
        if (::lstat(it->path().c_str(), &info) == 0 && S_ISDIR(info.st_mode)) names.push_back(it->path().filename().string());
      }
      if (error) result.failed.push_back(folder + ": can't be listed");
      std::sort(names.begin(), names.end());
      for (const auto& name : names) {
        const auto relative = folder + "/" + name + "/" + migration.file;
        const auto directory = parent->OpenChild(name, DirectoryPolicy::kApprovedTree);
        struct stat info {};
        if (!directory) {
          result.failed.push_back(relative + ": its folder can't be opened");
          continue;
        }
        if (!directory->InspectChild(migration.file, &info)) {
          if (errno != ENOENT) result.failed.push_back(relative + ": not a plain file");
          continue;
        }
        ++result.files;
        std::string bytes;
        mode_t mode = 0;
        if (!ReadFile(*directory, migration.file, &bytes, &mode)) {
          result.failed.push_back(relative + ": can't be read");
          continue;
        }
        const auto at = bytes.find(from);
        if (at == std::string::npos || bytes.find(from, at + 1) != std::string::npos || bytes.find(to) != std::string::npos)
          continue;
        auto changed = bytes;
        changed.replace(at, from.size(), to);
        mode |= 0600;  // the new file is this process's own, whoever owned the old one
        std::string now;
        mode_t now_mode = 0;
        if (!WriteFile(*directory, migration.file + kGameMigrationBackup, bytes, mode)) {
          result.failed.push_back(relative + ": its backup can't be written");
        } else if (!ReadFile(*directory, migration.file, &now, &now_mode) || now != bytes) {
          // Someone edited it meanwhile (over FTP): theirs stays, and the next preparation looks again.
          result.failed.push_back(relative + ": changed while it was read");
        } else if (!WriteFile(*directory, migration.file, changed, mode)) {
          result.failed.push_back(relative + ": can't be written");
        } else {
          result.changed.push_back(relative);
        }
      }
    }
  }
  return result;
}

bool AutomaticKeepsOwnController(std::uint32_t steam_app) {
  return steam_app == 270880 || steam_app == 441960;  // American Truck Simulator and its demo
}

}  // namespace playden::runtime
