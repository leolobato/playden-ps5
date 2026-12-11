// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "library/store.h"

namespace playden::installs {

// One depot of an install, as its record names it.
struct RecordedDepot {
  std::uint32_t id = 0;
  std::uint64_t gid = 0;     // the manifest installed
  std::uint32_t owner = 0;   // whose content it is: the game, or a DLC
  std::uint32_t source = 0;  // the app whose appinfo lists it
  bool operator==(const RecordedDepot& other) const {
    return id == other.id && gid == other.gid && owner == other.owner && source == other.source;
  }
};

// What a GOG install holds: the build, its generation, the product IDs installed (the base game first, then each DLC),
// the GOG language code ("en-US"), the build meta's hash (32 hex digits) and the owned DLC the player turned off
// (sorted, unique, never the base game): an update leaves them out too.
struct GogRecord {
  std::string build_id;
  int generation = 2;
  std::vector<std::uint64_t> products;
  std::string language;
  std::string meta_id;
  std::vector<std::uint64_t> excluded;
  bool operator==(const GogRecord& other) const {
    return build_id == other.build_id && generation == other.generation && products == other.products &&
           language == other.language && meta_id == other.meta_id && excluded == other.excluded;
  }
};

// At most this many products and excluded DLC in a GOG record; a longer list makes the "gog" object unreadable.
inline constexpr std::size_t kMaxGogRecordProducts = 1024;
inline constexpr std::size_t kMaxEpicRecordDlc = 1024;
inline constexpr std::size_t kMaxEpicRecordTags = 256;

// The build of one DLC an Epic install holds (#1483): an update compares it with the build Epic names now.
struct EpicDlcBuild {
  std::string catalog_item_id;
  std::string build_version;
  std::string manifest_sha1;
  bool operator==(const EpicDlcBuild& o) const {
    return catalog_item_id == o.catalog_item_id && build_version == o.build_version && manifest_sha1 == o.manifest_sha1;
  }
};

// What an Epic install holds: the installed buildVersion and base manifest SHA-1, the asset/catalog identity needed by
// epic-launch.exe and update/DLC checks, offline/ownership-token flags, any manifest prerequisite installer, and the
// installed/excluded DLC catalogItemIds.
struct EpicRecord {
  std::string build_version;
  std::string manifest_sha1;
  std::string namespace_id;
  std::string catalog_item_id;
  std::string app_name;
  std::string deployment_id;
  std::string installed_account_id;
  bool can_run_offline = true;
  bool ownership_token = false;
  std::string prereq_name;
  std::string prereq_path;
  std::string prereq_args;
  std::vector<std::string> selected_dlc;
  std::vector<std::string> excluded_dlc;
  std::vector<std::string> install_tags;
  // The files were chosen by the record's language (epic/language_tags.h, #1484): `install_tags` are that language's,
  // empty for the untagged base alone, and an update keeps the language. False: every file of the build is installed.
  bool by_language = false;
  // The builds of selected_dlc, sorted by catalog item ID ("dlc_builds"; an older Playden skips the key). A record
  // written before DLC were installed has none.
  std::vector<EpicDlcBuild> dlc_builds;
  bool operator==(const EpicRecord& other) const {
    return build_version == other.build_version && manifest_sha1 == other.manifest_sha1 &&
           namespace_id == other.namespace_id && catalog_item_id == other.catalog_item_id &&
           app_name == other.app_name && deployment_id == other.deployment_id &&
           installed_account_id == other.installed_account_id && can_run_offline == other.can_run_offline &&
           ownership_token == other.ownership_token && prereq_name == other.prereq_name &&
           prereq_path == other.prereq_path && prereq_args == other.prereq_args &&
           selected_dlc == other.selected_dlc && excluded_dlc == other.excluded_dlc &&
           install_tags == other.install_tags && by_language == other.by_language &&
           dlc_builds == other.dlc_builds;
  }
};

// What an EA install holds: the offer it was downloaded through, the build and its game version, the EA locale its
// files were chosen in ("en_US"; empty when the build names none) and the build's content IDs.
struct EaRecord {
  std::string offer_id;
  std::string build_id;
  std::string version;
  std::string locale;
  std::vector<std::string> content_ids;
  bool operator==(const EaRecord& other) const {
    return offer_id == other.offer_id && build_id == other.build_id && version == other.version &&
           locale == other.locale && content_ids == other.content_ids;
  }
};

inline constexpr std::size_t kMaxEaRecordContentIds = 64;

// A program the install's own files name (GOG's play tasks), kept so Play works signed out and offline. The paths
// are relative to the game folder with `/`; an empty working directory is the game folder itself.
struct RecordedLaunch {
  std::string executable;
  std::string arguments;
  std::string working_directory;
  std::string label;
  bool operator==(const RecordedLaunch& other) const {
    return executable == other.executable && arguments == other.arguments &&
           working_directory == other.working_directory && label == other.label;
  }
};

inline constexpr std::size_t kMaxRecordedLaunches = 32;
inline constexpr std::size_t kMaxRecordedLaunchBytes = 4096;  // each string of a launch

// What a finished install's record (.playden-install.json at the game's root) says it holds.
// Version 1 records (and imported games' copies, which list no depots) read as the public branch in
// English, each depot owned by and listed in the game itself.
struct InstalledRecord {
  int version = 1;
  std::uint32_t app_id = 0;
  std::uint64_t install_bytes = 0;
  std::string branch = "public";
  std::string language = "english";
  std::vector<RecordedDepot> depots;
  // DLC the player turned off when installing: its updates leave them out too, and they don't count as new DLC.
  std::vector<std::uint32_t> excluded_dlc;
  // A GOG install's build and products; nothing for every other store.
  std::optional<GogRecord> gog;
  // An Epic install's build, asset identity, prerequisite and DLC choices; nothing for every other store.
  std::optional<EpicRecord> epic;
  // An EA install's offer, build and locale; nothing for every other store.
  std::optional<EaRecord> ea;
  // The programs the install's files name (GOG, Epic, EA); empty for Steam, whose launch options come from appinfo.
  std::vector<RecordedLaunch> launches;
  bool operator==(const InstalledRecord& other) const {
    return version == other.version && app_id == other.app_id && install_bytes == other.install_bytes &&
           branch == other.branch && language == other.language && depots == other.depots &&
           excluded_dlc == other.excluded_dlc && gog == other.gog && epic == other.epic && ea == other.ea &&
           launches == other.launches;
  }
};

// Whether a depot of the install is a DLC's. Steam may then offer launch options that it didn't before the install.
inline bool HoldsDlc(const InstalledRecord& record) {
  for (const auto& depot : record.depots)
    if (depot.owner != 0 && depot.owner != record.app_id) return true;
  return false;
}

inline constexpr const char* kInstallRecordName = ".playden-install.json";
// Left in the game's root by an update that changed its files (written before the update's record): the
// game's launch, set up from the old files, is made again from the new ones before it starts, and the
// runtime then deletes it. Its content is not read.
inline constexpr const char* kFilesChangedName = ".playden-files-changed";
inline constexpr std::size_t kMaxInstallRecordBytes = 1024 * 1024;

// Reads a record's text: a JSON object; unknown keys are skipped and missing ones keep the defaults.
// Nothing for text that isn't a JSON object or a depot entry without an id. A malformed "gog" object or "launches"
// entry is left out, never the whole record: Steam records go through the same parser. At most
// kMaxRecordedLaunches launches are read, each string at most kMaxRecordedLaunchBytes.
std::optional<InstalledRecord> ParseInstallRecord(std::string_view text);

// A GOG install's record:
// {"version":2,"app_id":0,"store":"gog","game":"<id>","install_bytes":N,"files":N,"branch":"public",
//  "language":"<steam code>","depots":[],"gog":{"build_id":"..","generation":2,"products":["<id>"],
//  "language":"en-US","meta":"<hash>","excluded":["<id>"]},"launches":[{"executable":"..","arguments":"..",
//  "working_directory":"..","label":".."}]}
// "install_bytes" comes early and without a space, as InstallService reads it from the first 4096 bytes. No depots:
// the Steam DLC fields stay Steam's. "excluded" (the DLC turned off, as canonical decimal strings) is written only when
// it lists one, so a record without it is as earlier builds wrote it; at most kMaxGogRecordProducts are written,
// sorted, without repeats or the base game. Earlier builds skip the key: an update made by one of them brings the DLC
// back. Launches past kMaxRecordedLaunches, or with an empty program or a string over
// kMaxRecordedLaunchBytes, are left out, as ParseInstallRecord would leave them.
std::string FormatGogInstallRecord(const GameId& game, std::uint64_t install_bytes, std::uint64_t files,
                                   const std::string& steam_language, const GogRecord& gog,
                                   const std::vector<RecordedLaunch>& launches);
std::string FormatEpicInstallRecord(const GameId& game, std::uint64_t install_bytes, std::uint64_t files,
                                    const std::string& steam_language, const EpicRecord& epic,
                                    const std::vector<RecordedLaunch>& launches);
// An EA install's record: as GOG's, with {"ea":{"offer_id":"..","build_id":"..","version":"..","locale":"..",
// "content_ids":[".."]}} in place of "gog". An "ea" object without an offer or a build reads as none.
std::string FormatEaInstallRecord(const GameId& game, std::uint64_t install_bytes, std::uint64_t files,
                                  const std::string& steam_language, const EaRecord& ea,
                                  const std::vector<RecordedLaunch>& launches);
// The language an install's files were chosen in (a Steam code), where the Language sheet starts: an Epic install by
// language, or an EA one whose build names its languages. Empty: every language's files are installed.
std::string ChosenLanguage(const InstalledRecord& record);
// The record at `path`; nothing when it is missing, larger than kMaxInstallRecordBytes or unreadable.
std::optional<InstalledRecord> ReadInstallRecord(const std::string& path);

// A game update in progress keeps its work in <root>/.playden-update: "update.json" (this state), the chunk
// "journal", the changed files under "staging/", and the new tree, file list and record it finishes with.
// Phases: staging (downloading changed files; the game is untouched and playable), then replacing (staged
// files renamed over the game's) and deleting (files the new version dropped). Once replacing starts the
// update must finish before the game runs again; it needs no network for that.
inline constexpr const char* kUpdateDirName = ".playden-update";
inline constexpr const char* kUpdateStateName = "update.json";
enum class UpdatePhase { kStaging, kReplacing, kDeleting };
const char* UpdatePhaseName(UpdatePhase phase);
struct UpdateState {
  int version = 1;
  UpdatePhase phase = UpdatePhase::kStaging;
  std::vector<RecordedDepot> depots;  // the target manifests (id and gid only)
  std::string branch = "public";
  std::string language = "english";
  bool operator==(const UpdateState& other) const {
    return version == other.version && phase == other.phase && depots == other.depots && branch == other.branch &&
           language == other.language;
  }
};
// {"version":1,"phase":"staging|replacing|deleting","depots":[{"id":1,"manifest":"2"}],"branch":"..","language":".."}
std::string FormatUpdateState(const UpdateState& state);
// Nothing for text that isn't such an object or names no known phase.
std::optional<UpdateState> ParseUpdateState(std::string_view text);
// The state in <install_root>/.playden-update/update.json; nothing when there is none or it doesn't read.
std::optional<UpdateState> ReadUpdateState(const std::string& install_root);

}  // namespace playden::installs
