#pragma once
// update_service.h - Finds a newer Playden release on GitHub, downloads and stages it, and swaps
// the app folder when Playden quits. One background worker; the UI reads Snapshot().
// Copyright (c) 2026 Playden contributors
// SPDX-License-Identifier: MIT
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "update/asset_download.h"
#include "update/release.h"
#include "update/version.h"

namespace playden::update {

// Which builds are offered: stable releases only; stable and beta releases; or those and the nightly builds
// listed at UpdateConfig::nightly_site, whichever is newest.
enum class UpdateTrack { kStable, kBeta, kNightly };

struct UpdateConfig {
  std::string latest_release_url;               // https://api.github.com/repos/<owner>/<repo>/releases/latest
  std::string releases_page;                    // https://github.com/<owner>/<repo>/releases (release notes links)
  std::string nightly_page;                     // where nightly builds and their notes are listed
  std::string title_id = "FAKE77031";
  std::string installed_root;                   // /data/homebrew/FAKE77031
  std::string work_root;                        // /data/playden/self-update
  std::string kits_root;                        // /data/playden/kits; the kit lives at <kits_root>/<kit_id>
  // The kit this build was made for (runtime/kit_trust.h): CheckKit offers it when the installed kit
  // is missing, incomplete or another one. Empty: no kit-only install.
  std::string kit_id;
  std::string kit_manifest_sha256;
  // Ids the kit had before (runtime::kKitIdRenames): a Playden that used one leaves its kit at
  // <kits_root>/<that id> when it updates to this one, and Start retires it as a previous kit.
  std::vector<std::string> renamed_kit_ids;
  std::string appmeta_root;                     // /user/appmeta/FAKE77031
  std::string registered_app_root;              // /user/app/FAKE77031
  // The 0.6 layout move's record (/data/playden/runtime-state/layout-0.6.json). While it exists,
  // going back below 0.6.0 is refused whatever the current version. Empty: the version rule only.
  std::string layout_journal;
  Version current;
  // A nightly's base release (NightlyBase): it already holds that release, so that one and older are no update.
  std::optional<Version> nightly_base;
  UpdateTrack track = UpdateTrack::kStable;
  // Feature nightly-updates: on the nightly track, the nightly builds listed at <nightly_site>updates.json are offered
  // too, and a running nightly takes its own kit from there when the console lacks it (on any track). The site ("https://builds.playden.club/")
  // is the only place their files are downloaded from. Empty: GitHub releases only.
  std::string nightly_site;
  Fetch fetch;
  std::function<std::optional<std::string>(const std::string& path)> hash_file;
  // The verified kit's manifest SHA-256, or nullopt when the folder is not a complete kit.
  std::function<std::optional<std::string>(const std::string& kit_root)> verify_kit;
  // Runs work with root's effective user id (the title's folders under /data are root-owned).
  std::function<bool(const std::function<bool()>& work)> as_root;
  std::function<std::optional<std::uint64_t>(const std::string& path)> free_bytes;
  std::function<void(const std::string& line)> log;
  std::function<std::int64_t()> now;            // seconds since the epoch
  std::function<void(int attempt)> wait_before_retry;
  std::size_t worker_stack_bytes = 1 << 20;
  // Console testing: when this folder holds release.json, the check reads the release from it and
  // takes playden-update.json and the release's zips from it too, instead of from GitHub. Likewise
  // updates.json and the zips it names for the nightly builds.
  std::string local_release_dir;
  // The publisher packs' archives (runtime/publisher_pack_install.h), one per publisher: CheckPack downloads each whose
  // ready() says the pinned one is not in place, in order, and its install() puts it there. None: no pack download
  // (feature publisher-pack-download off).
  struct PublisherPack {
    std::string name = "publisher pack";  // for the player: "the <name>"
    std::string url;
    std::string allowed_url_prefix;  // the only URLs downloaded from (redirects included)
    std::string archive;             // file name
    std::uint64_t size = 0;
    std::string sha256;
    std::function<bool()> ready;
    // The download's SHA-256 check; empty: config.hash_file.
    std::function<std::optional<std::string>(const std::string& path)> hash_file;
    std::function<bool(const std::string& archive_path, std::string* reason)> install;
  };
  std::vector<PublisherPack> packs;
};

enum class UpdatePhase {
  kIdle,         // nothing known
  kChecking,
  kUpToDate,
  kAvailable,    // a newer release can be installed
  kDownloading,
  kUnpacking,
  kStaged,       // ready: restart Playden to finish
  kFailed,
};

const char* UpdatePhaseName(UpdatePhase phase);

// The kit-only install (CheckKit, InstallKit): the running version's kit, put in place at once.
enum class KitInstallPhase {
  kIdle,
  kChecking,
  kNotNeeded,    // the installed kit is this version's
  kUnavailable,  // no release on GitHub has this version's kit (a development build)
  kAvailable,    // can be downloaded
  kDownloading,
  kUnpacking,
  kInstalled,    // in place: the runtime can admit it now
  kFailed,
};

const char* KitInstallPhaseName(KitInstallPhase phase);

struct KitInstallSnapshot {
  KitInstallPhase phase = KitInstallPhase::kIdle;
  bool replaces = false;             // another, complete kit is installed: this one replaces it
  bool reinstall = false;            // ReinstallKit asked for it: the installed kit is replaced whatever it is
  std::string version;               // the release that has the kit ("0.6.0")
  std::uint64_t download_bytes = 0;  // 0 when a copy is ready on the console already
  std::uint64_t done = 0;
  std::uint64_t total = 0;
  std::string error;                 // for kFailed: one short sentence
};

// The publisher pack download (CheckPack): never offered, it runs as soon as the pack is found missing.
enum class PackInstallPhase {
  kIdle,
  kNotNeeded,    // the pinned pack is in place
  kDownloading,
  kInstalling,
  kInstalled,    // in place: the runtime can use it now
  kFailed,       // also a cancelled download: CheckPack again resumes it
};

const char* PackInstallPhaseName(PackInstallPhase phase);

struct PackInstallSnapshot {
  PackInstallPhase phase = PackInstallPhase::kIdle;
  std::string name;   // the pack downloading, installing, installed or failed last (config.packs[].name)
  std::uint64_t done = 0;
  std::uint64_t total = 0;
  std::string error;  // for kFailed: one short sentence
};

struct UpdateSnapshot {
  std::uint64_t revision = 0;
  UpdatePhase phase = UpdatePhase::kIdle;
  Version current;
  Version available;
  std::string notes;
  std::string notes_url;       // the available release's page
  // The running version's release notes and page, for Settings and the first start after an update.
  std::string current_notes;
  std::string current_notes_url;
  bool whats_new = false;      // the previous run updated Playden: show what's new (cleared with the message)
  std::string part;            // "kit" or "app" while downloading or unpacking
  std::uint64_t done = 0;      // bytes in the current step
  std::uint64_t total = 0;
  std::uint64_t download_bytes = 0;  // what Install will download
  bool kit_needed = false;
  std::string error;           // for kFailed: one short sentence
  bool user_check = false;     // the last check was asked for in Settings
  bool restart_requested = false;
  // The version kept from the last update, which "go back" restores; empty when there is none.
  std::string previous;
  bool rollback_requested = false;
  // The available version is one the player went back from or skipped: Settings lists it, no dialog
  // offers it. A newer version is offered again.
  bool quiet = false;
  // One-shot result of the previous run's update ("Playden was updated to 0.3.0."), shown once.
  std::string finished_message;
  bool finished_failed = false;
  KitInstallSnapshot kit;
  // Counts that outlast kit, which each check resets: kit installs that finished (the runtime reloads the kit once
  // for each), and ReinstallKit runs that ended, whatever the outcome (kit.phase then says which).
  std::uint64_t kit_installs = 0;
  std::uint64_t kit_reinstalls_done = 0;
  PackInstallSnapshot pack;
  // Why each pack of the last CheckPack that failed did (PublisherPack::name -> its error): pack shows only the last.
  std::map<std::string, std::string> pack_errors;
  bool pack_checking = false;  // a CheckPack was asked for and hasn't ended
  // Publisher packs installed since Playden started: the runtime looks for them again whenever this grows.
  std::uint64_t packs_installed = 0;
};

class UpdateService {
 public:
  explicit UpdateService(UpdateConfig config);
  ~UpdateService();
  UpdateService(const UpdateService&) = delete;
  UpdateService& operator=(const UpdateService&) = delete;

  // Reads the saved state: confirms or reports an update applied on the previous quit, and offers
  // an update that is already staged. Call once at startup.
  void Start();
  // Looks for a newer release in the background. Ignored while the worker is busy.
  void Check(bool user_asked);
  // Thread-safe: the worker reads the current preference at each check.
  // Returns whether the track changed. A download of a version the new track doesn't offer is cancelled.
  bool SetTrack(UpdateTrack track);
  // Downloads, unpacks and stages the available release in the background.
  void Install();
  void Cancel();
  // Looks for the running version's kit when the installed one is missing, incomplete or another
  // one. Skipped while an update is staged (its restart brings a kit). In the background.
  void CheckKit();
  // Downloads the kit CheckKit found and puts it in place at once (the installed one, if any, is
  // moved aside). In the background.
  void InstallKit();
  // Settings' Reinstall runtime kit: downloads the running version's kit again and puts it in place at once,
  // even when the installed one is that kit (a file of it may have been changed or lost). No offer comes
  // first; the snapshot's kit phases report it with reinstall set. Skipped while an update is staged or
  // downloading (it brings a kit). In the background.
  void ReinstallKit();
  // Downloads and installs each publisher pack's archive whose pinned one is not in place (config.packs), with no
  // offer first. Skipped while an update is staged or on its way (the new Playden checks its own pin). In the
  // background; Cancel stops it.
  void CheckPack();
  // Stops offering `version` in a dialog (it stays in Settings): saved in the work root, so it holds
  // after a restart, until a newer version is published. Only while it is the available version. In
  // the background; refused while the worker is busy, so the caller asks again once Busy() is false.
  // Returns whether it was taken (or there is nothing to do).
  bool SkipAvailable(const Version& version);
  // Marks a staged update to be applied when Playden quits.
  void RequestRestart();
  // Marks the previous version (and its kit) to be put back when Playden quits.
  void RequestRollback();
  UpdateSnapshot Snapshot() const;
  // True while the background worker runs.
  bool Busy() const;
  // Clears finished_message (and whats_new) after the UI showed it.
  void AcknowledgeFinished();

  // Stops the worker (cancels a download; the bytes are kept for next time).
  void Shutdown();
  // Last step before the process exits, with every other service stopped: swaps the app folder
  // when a staged update was requested. Returns true when the new version is in place.
  bool ApplyAtQuit();
  // The newest app backup (".../backup/<version>-<time>") and its version, when it is complete.
  struct Backup {
    std::string path;
    Version version;
  };
  std::optional<Backup> LatestBackup() const;

 private:
  // The version a release has to be newer than: the running one, or the release a nightly is built on.
  const Version& UpdateFloor() const;
  struct Shared;
  void Run(std::function<void()> work);
  void DoCheck(bool user_asked);
  void DoInstall();
  void DoSkip(const Version& version);
  void ConfirmApplied(const std::string& state);
  bool RollBackAtQuit();
  // Why going back to `to` is refused (it can't read the 0.6 data layout), or empty.
  std::string LayoutRefusal(const Version& to) const;
  void FindPrevious();
  void LoadCurrentNotes();
  std::string PageFor(const std::string& tag) const;
  // The folder holding a checked copy of the release's kit: the installed kit, a kit staged
  // earlier (".next-<kit_id>-<revision>"), or empty when it must be downloaded.
  std::string ReadyKit(const KitPart& kit) const;
  // Downloads and unpacks the kit into ".next-<kit_id>-<revision>"; kit_only reports in snapshot.kit.
  bool StageKit(const ReleaseAsset& asset, const KitPart& kit, bool kit_only);
  void DoCheckKit(bool reinstall = false);
  void DoInstallKit(bool reinstall = false);
  void FailKit(const std::string& message, const std::string& detail);
  void DoPack();
  bool InstallPack(const UpdateConfig::PublisherPack& pack);
  void FailPack(const std::string& message, const std::string& detail);
  std::optional<std::vector<Release>> FetchReleases(std::string* error);
  // The nightly builds list (config.nightly_site), or the local test copy.
  std::optional<std::vector<NightlyBuild>> FetchNightlies(std::string* error);
  // A nightly as a release with its manifest, so the update and the kit install treat it like one.
  Release NightlyRelease(const NightlyBuild& build) const;
  // Whether a build is newer than the running one on the update track (TrackOlder).
  bool NewerThanRunning(const Version& version, const std::optional<Version>& base) const;
  // Downloads(part), limited to the nightly site when url is on it.
  DownloadOptions DownloadsFor(const std::string& url, const std::string& part);
  bool StageApp(const Release& release, const UpdateManifest& manifest);
  void Fail(const std::string& message, const std::string& detail);
  void Set(const std::function<void(UpdateSnapshot&)>& change);
  DownloadOptions Downloads(const std::string& part);
  void Log(const std::string& line) const;
  std::string StatePath() const;
  bool SaveState(const std::string& phase, const std::string& extra = {});
  std::string StagedFields() const;
  bool PrepareWorkRoot();
  bool RemoveOwnedTree(const std::string& path);
  void RemoveReplacedKits();
  void RetireRenamedKits();
  void CleanUpLeftovers();

  // Whether the current track offers this version (a nightly only on Nightly, a beta not on Stable).
  bool OnTrack(const Version& version) const;
  UpdateConfig config_;
  std::atomic<UpdateTrack> track_{UpdateTrack::kStable};
  std::shared_ptr<Shared> shared_;
  std::optional<Release> release_;
  std::optional<UpdateManifest> manifest_;
  // release_'s base when it is a nightly from the nightly site.
  std::optional<Version> release_base_;
  // The kit zip release_ needs (the console has no copy of its kit): its own, or an older release's
  // with the same name when release_ left the zip out.
  std::optional<ReleaseAsset> kit_zip_;
  // The staged update (from this run or a previous one): app folder, version, and the staged kit
  // folder with its kit id (empty when the installed kit is already the release's).
  std::string staged_folder_;
  Version staged_version_;
  std::optional<Version> staged_base_;
  std::string staged_kit_;
  std::string staged_kit_id_;
  // What CheckKit found: the kit zip (from the running version's release or an older one with the same zip).
  std::optional<ReleaseAsset> kit_asset_;
  std::optional<KitPart> kit_part_;
};

}  // namespace playden::update
