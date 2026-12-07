// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Stages Playden's pinned epic-launch.exe into an Epic game's .playden-epic/ folder and writes the per-bottle
// C:\playden\epic-launch.txt configuration that epic-launch.exe reads on cold Home or Playden start.

#include <cstddef>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace playden::runtime {

// Pinned SHA-256 of runtime/epic-launch/epic-launch.exe (tools/epic-launch/build.sh prints it).
inline constexpr const char* kEpicLaunchSha256 = "cf81f1fca8fe91421101ddbed3a4a795d9a0bbdf18f2bf644663266083fcd609";

// Relative path of the staged launcher inside an Epic game folder, as RenderProsperoProfile names it.
inline constexpr const char* kEpicLauncherRelativePath = ".playden-epic/epic-launch.exe";

inline constexpr const char* kEpicLaunchConfigFile = "epic-launch.txt";
inline constexpr const char* kEpicOwnershipTokenFile = "epic.ovt";
// epic-launch.exe writes the token through this file beside it (WriteAtomicFile): a run cut short can leave it.
inline constexpr const char* kEpicOwnershipTokenTemporary = ".session.tmp";

struct EpicLaunchSpec {
  std::string executable_rel;         // relative to game root ('/' or '\' separated)
  std::string working_directory_rel;  // relative to game root; empty for game root itself
  std::string arguments;              // game's own launch arguments + recipe/player extra arguments
  std::string app_name;
  std::string namespace_id;
  std::string catalog_item_id;        // 32 lowercase hex
  std::string deployment_id;
  std::string locale = "en";          // BCP-47 locale for -epiclocale=
  std::string session_path;           // Windows Z:\ path to <user_root>/epic/session
  std::string config_path;            // Windows Z:\ path to <user_root>/epic/client-config
  std::string installed_account_id;   // 32 lowercase hex (optional)
  std::vector<std::string> selected_dlc;
  bool can_run_offline = true;
  bool ownership_token = false;
};

// Whether an Epic game's program starts through epic-launch.exe, which gives it Epic's sign-in arguments, or on its own
// (as a setup program always does). sign_in is the Epic sign-in setting: "on" and "off" decide; "auto" (or anything
// else) gives them to a program Epic lists, and never to one the player picked (player_program). The game program
// Playden starts in place of a launcher (game_instead, launch entry "game") was never meant to get the launcher's
// arguments: it gets them only when the game needs Epic online (can't run offline, or needs an ownership token) or the
// program may sign in to Epic (uses_epic_services, asked only then: it reads the game's files).
bool EpicSignInGiven(std::string_view sign_in, bool player_program, bool game_instead, bool can_run_offline,
                     bool ownership_token, const std::function<bool()>& uses_epic_services);

// prospero-win's limit on a chained program's arguments (PS5_CHAIN_ARGS_MAX), after its quoted executable.
inline constexpr std::size_t kEpicChainArgumentsMax = 512;

// The bytes `AppendWindowsArgValue` in tools/epic-launch/core/elc.c writes for `value`.
std::size_t WindowsArgBytes(std::string_view value);
// What epic-launch.exe adds after the game's own arguments in an online start (ElcFormatOnlineCommandLine), with the
// display name shortened to "" as it is when nothing else fits.
std::size_t EpicLaunchFlagsBytes(const EpicLaunchSpec& spec);

// Maps a Playden Steam content language code ("english", "brazilian", "japanese", ...) to an Epic BCP-47 locale code.
const char* EpicLocaleForSteamLanguage(std::string_view steam_language);

// Renders format=1 epic-launch.txt bytes; false with `reason` when any field is invalid or exceeds elc.h bounds.
bool RenderEpicLaunchConfig(const EpicLaunchSpec& spec, std::string* out, std::string* reason = nullptr);

// Atomically writes <prefix>/drive_c/playden/epic-launch.txt (mode 0600) through ManagedDirectory.
bool WriteEpicLaunchConfig(const std::filesystem::path& prefix, const EpicLaunchSpec& spec,
                           std::string* reason = nullptr);

// A publication's config: StageEpicLaunchConfig writes it beside the live one (epic-launch.txt.next), so Home keeps
// starting what the install record names until the publication commits; CommitStagedEpicLaunchConfig then makes it
// epic-launch.txt, and DropStagedEpicLaunchConfig throws it away when the publication is refused.
// WriteEpicLaunchConfig drops any staged one.
bool StageEpicLaunchConfig(const std::filesystem::path& prefix, const EpicLaunchSpec& spec,
                           std::string* reason = nullptr);
enum class EpicLaunchCommit {
  kNothingStaged,
  kCommitted,
  kFailed,  // the rename or the folder's sync failed: `reason` says which
};
EpicLaunchCommit CommitStagedEpicLaunchConfig(const std::filesystem::path& prefix, std::string* reason = nullptr);
bool DropStagedEpicLaunchConfig(const std::filesystem::path& prefix);

// Removes epic-launch.txt (and any stale epic.ovt) from <prefix>/drive_c/playden. True when none remains.
bool RemoveEpicLaunchFiles(const std::filesystem::path& prefix);

// Removes any single-use <prefix>/drive_c/playden/epic.ovt (and its temporary file) left after a game run. True when
// none remains.
bool RemoveEpicOwnershipToken(const std::filesystem::path& prefix);

// Verifies `source_exe` against `expected_sha256`, stages it at `<game_root>/.playden-epic/epic-launch.exe`, and
// verifies the staged file's readback SHA-256. Uses ManagedDirectory (kUnownedTree) so symlinks are refused on both
// internal storage and exFAT USB drives.
bool StageEpicLauncher(const std::filesystem::path& source_exe, const std::filesystem::path& game_root,
                       std::string* reason = nullptr, std::string_view expected_sha256 = kEpicLaunchSha256);

}  // namespace playden::runtime
