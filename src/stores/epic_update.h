// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// An Epic update put in place: the files epic::EpicInstaller staged beside the installed game (Target::update) go over
// the game's, the files the new build dropped are deleted, and the new build's plan, manifest, file list and record
// replace the old ones. It writes the update.json phases InstallService, UpdateLocked, game_move and the scan read, as
// the Steam and GOG updates do (stores/gog_update.h, whose apply this mirrors for Epic's own folders).
//
// The work folder, <root>/.playden-update/ (installs::kUpdateDirName), as the installer and the runner leave it:
// - update.json: {phase staging} while the files download (the runner writes it before the installer runs), then
//   replacing, then deleting. Once it says replacing the update must finish before the game runs again;
// - staged (one path per line: the files to put in place), old (the live .playden-files when staging began), files
//   (the new build's file list), paths (both versions' paths, for an uninstall in between);
// - staging/<path>: each staged file, at the path the new plan places it; epic-journal: the staging's journal;
// - epic/: the new build's plan and its manifest (manifests/<sha1>);
// - record: the new .playden-install.json, written by the runner before the phase leaves staging.
//
// Paths it acts on: a game path (epic::NormalizePath leaves it as it is) whose first component doesn't start with
// ".playden" in any case (epic::IsReservedName). Any other line in the lists is skipped and counted. Paths are matched
// by epic::FoldCase (exFAT ignores case).
//
// ApplyEpicUpdate, phase by phase; every step can run again after an interruption at any point, and none needs the
// network:
// - replacing: each staged path still present in staging/ is renamed over <root>/<path>. Its folders are made from
//   the top; something that isn't a folder in the way goes only when it is a file the old list has and the new list
//   doesn't, otherwise kStorage and the phase stays replacing. A folder where a file now goes is cleared when it holds
//   only the old version's files the new list lacks and folders; anything else in it leaves it as it is: kStorage.
//   Then the folders the new list names are made and the phase becomes deleting;
// - deleting: the old list's files whose key the new list lacks are deleted (also one the new list names in another
//   spelling, unless it is the same file on disk), never through a link; the folders that leaves empty go, deepest
//   first. .playden-files-changed (installs::kFilesChangedName) is written for every update, since the game's start
//   config (epic-launch.txt) is made from the record, which changes with every build; then removing `old` marks the
//   deletion done;
// - finishing: epic/plan and the new manifest are renamed into .playden-epic/ (the other builds' manifests there go),
//   files to .playden-files, each only when still there; record is renamed to .playden-install.json and the folder
//   synced; then the work folder goes: the staged files by the staged list (the console's readdir is unreliable), the
//   journal, epic/, the lists, update.json last, then whatever is left of the folder.
// Cancel stops between files: the phase stays and the next call carries on.
//
// Plain absolute-path POSIX and stdio calls only (no descriptor-relative calls, no streams), so the console runs the
// same code. Nothing is logged: the runner logs the counts.

#include "epic/installer.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace playden::stores {

// The work folder's record, renamed over .playden-install.json when the update finishes.
inline constexpr char kEpicUpdateRecordName[] = "record";

struct EpicUpdateHooks {
  // Tests: after each staged file is renamed into place, with its path. May be empty.
  std::function<void(const std::string& path)> replaced;
};

struct EpicApplyResult {
  // kNone; kCanceled (the phase stays); kStorage (a file or folder could not be written, or something the game wrote is
  // in the way); kProtocol (no update past staging at `root`).
  epic::EpicInstaller::Outcome::Error error = epic::EpicInstaller::Outcome::Error::kProtocol;
  std::uint64_t install_bytes = 0;  // the new record's
  std::uint64_t replaced = 0;       // staged files this call renamed into place
  std::uint64_t deleted = 0;        // old files this call deleted
  std::uint64_t skipped = 0;        // list lines outside the paths an update may touch
};

// Whether an update may touch `path` (see the top of this file).
bool EpicUpdatePath(std::string_view path);

// Puts the update at `root` in place (its phase replacing or deleting), as the top of this file says.
EpicApplyResult ApplyEpicUpdate(const std::string& root, const std::atomic<bool>& cancel,
                                const EpicUpdateHooks& hooks = {});

// Whether the update at `root` is fully staged, so putting it in place needs no session and no network: update.json
// says staging, and the work folder holds the staged, old and new lists, a saved plan that reads, and the record of
// that plan's build. The runner deletes the record before every staging run and writes it only after one that finished.
bool EpicUpdateStaged(const std::string& root);

// Whether every folder the update at `root` needs could be made, and every folder where a staged file now goes could
// be cleared, without changing anything: false when something the old version didn't have is in the way. The runner
// asks before the phase leaves staging, so such an update stops while the game is still playable.
bool EpicUpdateFoldersClear(const std::string& root);

// Deletes a canceled update's work folder (steam::DiscardManagedUpdate), leaving the installed game as it was. Refuses
// once the phase is past staging. `failure`, when given, says why it failed.
bool DiscardEpicUpdate(const std::string& root, std::string* failure = nullptr);

}  // namespace playden::stores
