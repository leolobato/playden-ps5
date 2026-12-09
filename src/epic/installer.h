// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Downloads and assembles an Epic BuildPatch Windows build into a game folder (<root>), below EpicInstallRunner.
// Plans once into .playden-epic/plan (secret-free), fetches each unique referenced chunk once across bounded workers,
// writes slices into target files, verifies whole-file SHA-1 + byte size before committing to .playden-download/epic-journal,
// and refreshes ManifestLocation on CDN 401/403 link expiry. Never persists or logs CDN tokens or AES keys.
// The journal also names each slice written, with its SHA-1: a resume keeps the slices of a file left half written that
// still read back as written, and fetches only the rest (#1469). It reads the saved plan and journal before Epic is
// asked anything, so its first progress already counts what it keeps.
//
// With Target::update it stages an update of the game installed at <root> instead (stores/epic_update.h puts it in
// place), and never changes the installed game:
// - <root> must already be a real folder holding the install record: a game whose drive is gone fails with kStorage
//   and nothing is made where it was;
// - the live build is planned into UpdateLayout (.playden-update/epic/plan, its manifest in .playden-update/epic/
//   manifests, its file list .playden-update/files), seeded from the installed .playden-files so paths keep the
//   spelling the drive has, and reused while Epic still names that build. Another build named since drops what was
//   staged for the old one and plans again;
// - before the first chunk: old (a copy of the live .playden-files), paths (both versions' paths) and staged last (the
//   new plan's files epic/update_diff.h calls changed, one path per line). Once staged exists it is never computed
//   again, so a game file the player edits in the middle of an update doesn't change what is staged;
// - only the staged files are downloaded, into .playden-update/staging/<path>, with .playden-update/epic-journal as
//   their journal (keyed by the new plan's index): unchanged files cost nothing. The space check, progress and
//   download_bytes count the staged files only (held is 0). Nothing staged is kNone at once.
// kCanceled, kSignedOut and kNetwork keep the journal and the staging folder for the next run.
//
// Owned DLC (#1483): the DLC epic::OwnedDlcAssets names for the game's catalog item, without Target::excluded_dlc, are
// installed with it. Each DLC's live build (its own ManifestLocation and manifest) is merged over the base game's into
// the one plan, in catalog item ID order (a path two of them place: the last one's file), each file keeping its
// source's ID (PlanEntry::source_id) so its chunks come from that source's CDN links, refreshed per source. The plan
// header names each DLC's build (PlanSource): a saved plan is reused only while Epic names the base build and the same
// DLC builds, so another DLC choice or a DLC update plans again (an update then stages what changed: a DLC turned on
// downloads, one turned off is deleted when the update is put in place). A DLC Epic has no live build for (404) is left
// out (Outcome::dlc_skipped); any other failure to fetch a DLC's location or manifest stops the run as the base game's
// would, so an update never deletes a DLC for want of an answer. The launch program and the prerequisite come from the
// base game's manifest only.

#include "epic/chunk_fetch.h"
#include "epic/client_config.h"
#include "epic/http.h"
#include "epic/plan_file.h"
#include "epic/session.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playden::epic {

inline constexpr std::uint64_t kEpicSpaceMargin = 64ull * 1024 * 1024;
inline constexpr int kDefaultParallel = 4;
inline constexpr int kMaxParallel = 16;
inline constexpr std::size_t kWorkerStackBytes = 256 * 1024;
inline constexpr std::size_t kPlannerStackBytes = 1024 * 1024;
inline constexpr int kMaxLinkRefreshesPerChunk = 2;

class EpicInstaller {
 public:
  struct Hooks {
    std::function<Transport()> make_transport;
    std::function<ClientConfig()> config;
    std::function<AccessToken(const std::atomic<bool>& cancel)> token;
    std::function<std::string()> account_id;
    std::function<void(std::uint64_t generation, std::string_view token)> invalidate;
    std::function<std::uint64_t(const std::string& path)> free_bytes;
    ChunkPause pause;
    std::function<void(const std::string& line)> log;
    std::function<void(const char* endpoint)> endpoint;
    // The app heap's live bytes (default: platform::OwnedHeapLiveBytes, the PS5 app's owned heap; nothing elsewhere):
    // logged after planning and as the download's peak.
    std::function<std::optional<std::size_t>()> heap_bytes;
    int parallel = kDefaultParallel;
  };

  struct Target {
    std::string catalog_item_id;  // 32 lowercase hex
    std::string root;             // absolute path, created when missing
    std::string seed_list;        // optional .playden-files path to preserve case on updates
    bool use_selected_tags = false;
    std::vector<std::string> selected_tags;
    // The language to install the build in (epic/language_tags.h, a Steam content language code); empty: every file.
    // A plan saved for another language (or, for a plan an older Playden saved, any language) is planned again.
    std::string language;
    // Stage an update of the game installed at `root` (see the top of this file) instead of installing.
    bool update = false;
    // The owned DLC (catalog item IDs, 32 lowercase hex) left out: every other one is installed (see the top).
    std::vector<std::string> excluded_dlc;
    // The DLC the game holds now (an update: the record's): owned, they count as its DLC (epic::OwnedDlcAssets).
    std::vector<std::string> known_dlc;
  };

  struct Progress {
    std::uint64_t done = 0;
    std::uint64_t total = 0;
    std::uint64_t held = 0;
  };

  struct Outcome {
    enum class Error {
      kNone,
      kCanceled,
      kSignedOut,
      kNetwork,
      kCorrupt,
      kNoSpace,
      kStorage,
      kProtocol,
      kNoBuild,
      kNotOwned,
      kPartnerLauncher,
      kChunkUnavailable,  // a chunk every CDN says is missing, or still refused after the links were refreshed
      kDlcUnavailable,    // a DLC the install holds (Target::known_dlc, not left out) has no build for this account
    };
    Error error = Error::kProtocol;
    std::uint64_t install_bytes = 0;
    std::uint64_t download_bytes = 0;
    std::size_t files = 0;
    std::string build_version;
    std::string manifest_sha1;
    std::string namespace_id;
    std::string catalog_item_id;
    std::string app_name;
    std::string deployment_id;
    std::string installed_account_id;
    bool can_run_offline = true;
    bool ownership_token = false;
    std::string launch_exe;
    std::string launch_working_dir;
    std::string launch_arguments;
    std::string prereq_name;
    std::string prereq_path;
    std::string prereq_args;
    // The plan's language selection (epic/language_tags.h): by_language false means every file was planned.
    bool by_language = false;
    std::string language;
    std::vector<std::string> install_tags;
    // The DLC the plan holds, as its header names them (sorted by catalog item ID), and the owned DLC Epic has no
    // live build for.
    std::vector<PlanSource> dlc;
    std::size_t dlc_skipped = 0;
    // An update's (Target::update): the staged list's files, their sizes, the installed files the new build lacks,
    // and the disk files hashed for want of an installed plan.
    std::uint64_t staged_files = 0;
    std::uint64_t staged_bytes = 0;
    std::uint64_t removed_files = 0;
    std::uint64_t hashed_files = 0;
    struct Stats {
      int corrupt_retries = 0;
      int stalls = 0;
      int link_fetches = 0;
      int redone_files = 0;
      int parallel = 0;
    } stats;
  };

  explicit EpicInstaller(Hooks hooks);

  Outcome Run(const Target& target, const std::atomic<bool>& cancel,
              const std::function<void(const Progress&)>& progress = {});

  // What resuming `target` would keep, by its saved plan and journal alone (no network, no read-back of the kept parts):
  // what the Queue shows while the session is still being restored. Nothing when there is no plan of this game, or an
  // update with no staged list yet. Run checks the parts on the drive and reports again.
  static std::optional<Progress> SavedProgress(const Target& target);
  // The language `target`'s saved plan (its install's, or with Target::update its update's) was made for
  // (Target::language, empty for every file); nothing when no language was saved with it (no plan, or an older
  // Playden's). A saved language that doesn't read is "\n", which matches no language.
  static std::optional<std::string> SavedLanguage(const Target& target);

 private:
  Hooks hooks_;
};

}  // namespace playden::epic
