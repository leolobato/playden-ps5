#pragma once

#include "installs/install_record.h"
#include "library/model.h"
#include "steam/download_rate.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace playden::installs {

struct InstallRequest {
  enum class Action { kInstall, kUninstall, kCancel, kImport, kCopy, kMove };
  Action action = Action::kInstall;
  std::uint32_t app = 0;  // a Steam game's app ID; 0 for other games
  GameId game;            // the game (kImport: none yet)
  // kImport: the drive (install volume id), the game's folder and the program, as LocalLibrarySource::Add takes them.
  // kCopy: the install volume to copy to (empty: the default). kMove of an installed game: the volume to move to.
  std::string volume;
  std::string folder;
  std::string program;
};
// Development request file (dev/install-request.txt), one command per line, in order, at most 64:
//   <game>                              Steam, GOG: install; Local: prepare (set up) the imported game
//   uninstall <game>                    Steam, GOG: uninstall; Local: remove from the library (files stay)
//   cancel <game>                       Steam, GOG: cancel the download
//   copy <local game> [volume]          copy an imported game playing in place into Playden (volume:
//                                       an install volume id; default: the default volume)
//   move <local game>                   move an imported game from the drop folder into Playden
//   move <app id> <volume>              move an installed Steam game to another drive (an install volume id)
//   import <volume> <folder> <program>  add a game playing in place (volume: internal, m2, extended,
//                                       usb0 to usb7; folder: a name in that drive's import folder, or a
//                                       path from the drive's root; program: inside the folder)
// <game> is a Steam app ID (strict decimal), "gog-<product id>" (strict decimal) or "local-<uuid>". Words are separated by spaces or tabs;
// a word with spaces goes in double quotes ("Old School Rally"), which can't hold a quote themselves.
// A line that doesn't parse is skipped.
std::vector<InstallRequest> ParseInstallRequests(const std::string& text);

// How one install selects its content, chosen in the install sheet. Empty fields use the defaults: the
// Settings download language and Steam's public branch. Only Steam's runner reads them.
struct InstallOptions {
  std::string language;  // a Steam content language code ("german")
  std::string branch;    // a Steam branch name
  // DLC the player turned off, sorted, each in the game's own store: not claimed, downloaded or reported
  std::vector<GameId> excluded_dlc;
  // An update that changes the game's DLC (Manage DLC): `excluded_dlc` is the whole choice and replaces what the
  // install record left out, so DLC can be turned on again. Otherwise an update leaves out the record's DLC too.
  bool dlc_choice = false;
  // An update of a Steam game's Workshop items only (#856): the game's own files, install record and update state
  // stay as they are; the DLC fields don't apply. `workshop_off`: the items the player turned off, sorted, the whole
  // choice, which the job saves beside the items; none: the choice saved before. `workshop_all` (Steam features =
  // Online): every subscribed item is on for this job, and the saved choice is neither read nor written (no
  // `workshop_off` then).
  bool workshop = false;
  std::optional<std::vector<std::uint64_t>> workshop_off;
  bool workshop_all = false;
  // An update of a Steam game that also downloads its Steam CEG programs again (runtime::FindSteamCegExecutables),
  // even when they look unchanged: Steam completes a program only as the depot has it, so a completed program that
  // stopped working gets completed again at the next start. Other files update as usual.
  bool restore_drm_programs = false;
  // An update of an Epic (#1484) or EA game that installs it in `language` instead: that language's files are added and
  // the old one's removed, and the record keeps the new language. Otherwise an update keeps the record's language.
  bool language_choice = false;
  bool operator==(const InstallOptions& other) const {
    return language == other.language && branch == other.branch && excluded_dlc == other.excluded_dlc &&
           language_choice == other.language_choice &&
           dlc_choice == other.dlc_choice && workshop == other.workshop && workshop_off == other.workshop_off &&
           workshop_all == other.workshop_all && restore_drm_programs == other.restore_drm_programs;
  }
  bool operator!=(const InstallOptions& other) const { return !(*this == other); }
};

enum class InstallJobState { kQueued, kRunning, kPaused, kFailed };
// A job downloads a game (install), brings an installed one to another version (update) or moves an
// installed one to another volume (move).
enum class InstallJobKind { kInstall, kUpdate, kMove };
// What a running job is doing. An update checks which installed files changed (kCheckingFiles: hashing
// the files of an install that kept no file tree), downloads the changed ones beside the game, then puts
// them in place (kApplying), when the game can't be played until the job finishes. A move copies the
// game's folder (kCopying), checks the copy (kVerifying), has the game's PS5 title follow it
// (kSwitching), then deletes the old folder (kDeletingOld).
enum class InstallStep {
  kStarting, kCheckingLicenses, kDownloading, kCheckingFiles, kApplying, kCopying, kVerifying, kSwitching, kDeletingOld
};

// What the apply gate says about putting an update's files in place now: go ahead, the game runs (or starts), or
// the console didn't say.
enum class ApplyAnswer { kApply, kGameRunning, kUnknown };

// A place games can be installed: a folder on one drive. `available` means the folder exists and
// Playden can write to it now; installs recorded on a volume that is absent stay listed.
struct InstallVolume {
  std::string id;          // stable across runs, e.g. "internal"
  std::string label;       // shown to the player
  std::string games_root;  // absolute folder holding <app id> folders
  bool available = true;
};

struct InstallJobView {
  GameId id;
  InstallJobKind kind = InstallJobKind::kInstall;
  InstallJobState state = InstallJobState::kQueued;
  // An update that is putting its files in place (or was, when Playden stopped): the game must not run
  // until it finishes. A move whose title is following the copy, or that is deleting the old folder:
  // it must finish. Pause and Cancel are refused meanwhile.
  bool locked = false;
  // A move: the volume the game leaves (volume_id is where it goes).
  std::string from_volume_id;
  std::uint64_t done_bytes = 0;
  std::uint64_t total_bytes = 0;
  std::uint64_t held_bytes = 0;  // installed bytes already on disk (see PendingInstallBytes)
  std::optional<std::uint64_t> estimated_bytes;  // what the job was asked with, which its drive reserves
  bool dlc_change = false;  // an update that changes the game's DLC (InstallOptions::dlc_choice)
  // An update of the game's Workshop items only (InstallOptions::workshop): "Workshop items", not an update of the
  // game. It never locks the game for long: only while one item folder changes.
  bool workshop_change = false;
  bool program_restore = false;  // an update that downloads the game's DRM programs again (restore_drm_programs)
  std::string failure;  // short, user-facing
  std::string volume_id;
  std::optional<std::uint64_t> bytes_per_second;
  std::optional<int> eta_seconds;
  std::string server_name;  // while running: where the download comes from, a display name (never a host)
  InstallStep step = InstallStep::kStarting;  // while running
  std::chrono::steady_clock::time_point step_since{};
  // A move checking its copy (kVerifying, or kSwitching while the title's files are checked again): the files
  // checked so far, of how many. 0 total: the step counts nothing.
  std::uint64_t checked_files = 0;
  std::uint64_t check_files = 0;
  // An update checking the installed files (kCheckingFiles): the bytes checked so far, of how many. 0 total: not known.
  std::uint64_t checked_bytes = 0;
  std::uint64_t check_bytes = 0;
};

struct InstalledGame {
  GameId id;
  std::uint64_t install_bytes = 0;
  std::string root;
  std::string volume_id;
  bool available = true;  // false while the game's volume, or its folder on that volume, is missing
  std::int64_t finished_at = 0;  // Unix seconds the install finished (its record's time); 0 unknown
  // What its install record says (branch, language, depots); none while its folder is unavailable or
  // the record can't be read.
  std::optional<InstalledRecord> record;
  // An update that finished this session: what it downloaded (0 for an install, or after a restart).
  std::uint64_t update_bytes = 0;
  bool updated = false;  // that update finished this session, also one that downloaded nothing (a DLC removed)
  // `finished_at` is older than the record: a move copied the record, and the registry keeps the time.
  bool finished_kept = false;
  // Another USB drive that holds the same folder too (a copy, or a move that stopped); empty when none.
  std::string also_on;
};

// A recent finished download that Downloads lists after the queue until the player dismisses it.
struct CompletedDownload {
  GameId id;
  std::uint64_t install_bytes = 0;
  std::string volume_id;
  std::int64_t finished_at = 0;
  std::uint64_t update_bytes = 0;  // an update: what it downloaded; 0 for an install
  bool updated = false;            // an update, also one that downloaded nothing
};

// Installs that finished at most `kCompletedDays` before `now` and were not dismissed (a dismissal
// names the finish time, so installing the game again lists it again), newest first, at most
// `kMaxCompleted`.
inline constexpr std::int64_t kCompletedDays = 7;
inline constexpr std::size_t kMaxCompleted = 20;
std::vector<CompletedDownload> CompletedDownloads(const std::vector<InstalledGame>& installed,
                                                  const std::vector<std::pair<GameId, std::int64_t>>& dismissed,
                                                  std::int64_t now);

// An uninstall whose files could not be deleted: the game is listed as installed again.
struct RemovalFailure {
  GameId id;
  std::string reason;  // short, user-facing
};

struct InstallSnapshot {
  std::uint64_t revision = 0;
  std::vector<InstallJobView> jobs;
  std::vector<InstalledGame> installed;
  std::vector<GameId> uninstalling;  // games whose files are being deleted
  std::vector<CompletedDownload> completed;
  std::vector<InstallVolume> volumes;
  std::string default_volume_id;
  bool default_volume_saved = true;  // false: the choice holds until Playden closes
};

// One game's install, run synchronously on the service worker, for the store it is registered
// for. Implementations report progress and honor cancel. A runner that can't start yet (no
// sign-in, the store out of reach) returns `retry_later`: the job keeps its place, waits and is
// tried again by itself while other jobs run. Remove deletes a game's folder and returns an empty
// string on success or a short failure text.
class InstallRunner {
 public:
  virtual ~InstallRunner() = default;
  struct Result {
    bool ok = false;
    bool canceled = false;
    std::string failure;
    std::uint64_t install_bytes = 0;
    bool retry_later = false;  // the job waits and tries again
    std::string waiting;       // with retry_later: what Downloads says meanwhile
  };
  // An update's `waiting` while the game runs: its files go in place once the game is closed.
  static constexpr const char* kWaitingForGame = "Waiting for the game to close.";
  virtual Result Install(const GameId& id, const std::string& root, const InstallOptions& options,
                         const std::atomic<bool>& cancel,
                         const std::function<void(std::uint64_t done, std::uint64_t total, std::uint64_t held)>& progress,
                         const std::function<void(InstallStep)>& step) = 0;
  virtual std::string Remove(const std::string& root) = 0;
  // Brings the installed game at `root` to the content `options` select. Downloads go beside the game
  // and it stays playable until the runner reports InstallStep::kApplying. Called again after any
  // interruption, it carries on where the update stopped. Right before the game's files start to change
  // (also before an interrupted apply carries on) it asks `may_apply`; false (the game runs): nothing
  // changes and it returns retry_later with kWaitingForGame. After it reports InstallStep::kCheckingFiles and until its
  // next step, `progress` counts the installed bytes checked, not a download. Default: the store can't update.
  virtual Result Update(const GameId& id, const std::string& root, const InstallOptions& options,
                        const std::atomic<bool>& cancel,
                        const std::function<void(std::uint64_t done, std::uint64_t total, std::uint64_t held)>& progress,
                        const std::function<void(InstallStep)>& step, const std::function<bool()>& may_apply) {
    (void)id; (void)root; (void)options; (void)cancel; (void)progress; (void)step; (void)may_apply;
    Result result;
    result.failure = "This game can't be updated.";
    return result;
  }
  // Deletes a canceled update's downloads, leaving the installed game as it was; refuses (a short failure
  // text) once the update is putting its files in place.
  virtual std::string DiscardUpdate(const std::string& root) { (void)root; return {}; }
  // While Install runs, called on its thread from `progress`: the display name of the server the
  // download comes from, or empty.
  virtual std::string DownloadServerName() const { return {}; }
  // An uninstalled game whose folder is missing: forgotten with nothing to delete (on the worker).
  virtual void Forget(const GameId& id) { (void)id; }
  // A new install or update job for the game joined the queue: nothing an earlier job met carries over to it.
  virtual void Queued(const GameId& id) { (void)id; }
};

// A move's switch marker in its copy, written before the game's title is asked to follow the copy:
// from then on the copy may be the folder the title names, so it is never deleted as a partial copy.
inline constexpr const char* kMoveSwitchName = ".playden-copy/switch";

// Moves installed games between volumes (InstallService::Move), for every store, on the service worker.
class MoveRunner {
 public:
  virtual ~MoveRunner() = default;
  // Copies the installed game at `from` to `to` (its folder on volume `volume_id`), checks the copy and
  // has the game's PS5 title follow it. ok: the game plays from `to` (install_bytes from its record); the
  // folder at `from` is still there. Called again after any interruption, it carries on from what is
  // copied. Reports kCopying, kVerifying and kSwitching; a stop or failure before the title follows
  // leaves the game playing from `from`. retry_later: the title runs or the runtime is busy. `checked` counts
  // the files a check has gone through, of how many, from the start of each check.
  virtual InstallRunner::Result Copy(const GameId& id, const std::string& from, const std::string& to,
                                     const std::string& volume_id, const std::atomic<bool>& cancel,
                                     const std::function<void(std::uint64_t done, std::uint64_t total, std::uint64_t held)>& progress,
                                     const std::function<void(InstallStep)>& step,
                                     const std::function<void(std::uint64_t done, std::uint64_t total)>& checked) = 0;
  // Once the service lists the game at `to`: deletes the old folder at `from`, then the copy's journal.
  // Empty, or why not (a short sentence). Safe to run again.
  virtual std::string Finish(const std::string& from, const std::string& to) = 0;
  // A move canceled before its title followed the copy: deletes the partial copy at `to`, only when it is
  // this move's copy of `from` (never a folder that was there before the move).
  virtual std::string Discard(const std::string& from, const std::string& to) = 0;
};

// Install queue for real games under <volume games_root>/<key>. One install runs at a time; jobs
// go to the runner of their game's store, and a store without one can't install.
// Pause keeps the partial download for Resume; Cancel and Uninstall delete only Playden-managed
// folders. A deletion never waits for a download: the running download steps back into the queue
// and carries on after it. An uninstall is in the registry until its folder is gone, so one that
// Playden stopped before it finished carries on at the next start; one that fails lists the game
// again and is reported by TakeRemovalFailures. The first volume is primary: it holds the registry of every managed game (with the
// volume each is on) and the default-volume choice. At start the registry is read: complete
// installs are listed and interrupted downloads come back paused. New installs go to the default
// volume. A job whose runner asks to retry later waits (5 s, doubling up to a minute) while the
// worker runs the next job. The runners outlive the service.
class InstallService {
 public:
  using Runners = std::map<Store, InstallRunner*>;
  // Steam's runner only, on one always-available volume, id "internal".
  InstallService(InstallRunner& steam, std::string games_root);
  // `volumes` must be non-empty; volumes[0] is primary and must be available.
  InstallService(InstallRunner& steam, std::vector<InstallVolume> volumes);
  InstallService(Runners runners, std::vector<InstallVolume> volumes);
  ~InstallService();
  InstallService(const InstallService&) = delete;
  InstallService& operator=(const InstallService&) = delete;

  // Installs to `volume_id`, or the default drive when empty; the default is not changed. The
  // estimate is reserved (less what the download already holds on disk) until the job ends, and
  // the runner still checks the selected manifests before writing game data. `options` go to the
  // runner and are kept with the job across restarts; values that don't fit the registry are dropped.
  void Install(GameId id, std::optional<std::uint64_t> estimated_bytes = std::nullopt,
               const std::string& volume_id = {}, const InstallOptions& options = {});
  // Queues an update of an installed game: `options` select the content; empty fields keep what its
  // install record says (its branch and language). The game stays installed and playable while the
  // update downloads; once the update puts its files in place, Locked is true until it finishes. A
  // game with a job, or that isn't installed and available, is not updated. `estimated_bytes` (the changed files
  // it stages beside the game) is reserved as for installs, less what the staged files already hold; a plain
  // update is not refused when it doesn't fit (its download checks the room), a DLC change is. With
  // `options.dlc_choice` the update changes the game's DLC to
  // `options.excluded_dlc`: DLC turned on downloads, files only a turned-off DLC had are deleted. Empty when
  // queued, or why not (a sentence for the player).
  // With `options.workshop` (Steam games only) the update brings the game's Workshop items in line instead; see
  // SyncWorkshop.
  std::string Update(GameId id, const InstallOptions& options = {}, std::optional<std::uint64_t> estimated_bytes = std::nullopt);
  // Queues a Workshop items job for an installed Steam game (InstallOptions::workshop): it saves `off` (the items
  // the player turned off; none: keep the saved choice) beside the items in the game's bottle, then downloads the
  // subscribed items that are on and deletes the ones Playden downloaded that are off or unsubscribed. Nothing is
  // reserved: the items go to the game's bottle, not its drive. Refused as Update refuses (no job, installed and
  // available); empty when queued, or why not (a sentence for the player). `all` (Online): every subscribed item
  // is on and the saved choice stays as it is; `off` is ignored.
  std::string SyncWorkshop(GameId id, std::optional<std::vector<std::uint64_t>> off = std::nullopt, bool all = false);
  // True while the game's update is putting files in place, also when Playden stopped during that, and
  // while the game's move runs or must finish: the game must not run then.
  bool Locked(GameId id);
  // Queues moving an installed game to `volume_id` (MoveRunner): each game is its own job, run in turn
  // with the downloads. The game must be installed and available, on another volume, with no job and no
  // uninstall, and the destination must have room for the whole game (checked again when the job
  // starts): the old folder stays until the copy is checked and the title follows it. Uninstalls and
  // updates of the game are refused while it moves; Cancel deletes the partial copy until the title
  // follows it. Empty, or why not (a sentence for the player).
  std::string Move(GameId id, const std::string& volume_id);
  // Runs the moves; until it is set they wait. Set once, before or after the service starts.
  void SetMoveRunner(MoveRunner* runner);
  // The free bytes of the drive holding a folder (tests); empty: steam::QueryVolumeSpace. Set before
  // the first Install or Move.
  void SetSpaceQuery(std::function<std::optional<std::uint64_t>(const std::string& path)> free_bytes) {
    space_query_ = std::move(free_bytes);
  }
  // Pause and Cancel do nothing to an update that is putting its files in place. Cancel of an update
  // deletes only its downloads; the game stays as it was.
  void Pause(GameId id);
  void Resume(GameId id);
  // Moves the download to the front of the queue and starts it. A download that was running stops
  // and stays queued right behind it, so it carries on by itself afterwards.
  void DownloadNow(GameId id);
  // Swaps with the previous/next queued download, preserving the running download.
  void MoveQueued(GameId id, bool up);
  void Cancel(GameId id);
  // A failed move whose destination isn't connected stays locked: its copy's switch marker can't be read, so
  // the game's PS5 title may name the copy. The caller has read the title's record: `title_folder` is the game
  // folder it starts, empty when the title names no folder yet, with no relocation, republish or recovery
  // pending. When that is the folder the game is listed in on the move's source, the move unlocks
  // and can be canceled (its partial copy stays on the drive that isn't there). Otherwise nothing changes.
  void ReleaseUnreachableMove(GameId id, const std::string& title_folder);
  void Uninstall(GameId id);
  // Uninstalls whose files could not be deleted since the last call.
  std::vector<RemovalFailure> TakeRemovalFailures();
  // Lists a complete managed install that was made outside the queue (an imported game moved
  // into Playden): its folder on `volume_id` holds the install record. True when it is listed now
  // (or was already); false when the game has a job or files being deleted, its store no runner, or
  // the record is missing.
  bool Adopt(GameId id, const std::string& volume_id, std::uint64_t install_bytes);
  // Lists again complete installs that the registry lost (it was damaged by a crash or power loss), each named by
  // its game and the folder its PS5 title starts it from. A game is listed only when that folder is its folder on
  // an available volume (`<games root>/<key>`) and holds its install record, and it isn't listed already, has no
  // job and no files being deleted. An update found on disk comes back as Scan brings it back (locked while it puts
  // its files in place). The registry is saved once. Returns how many were listed.
  std::size_t Recover(const std::vector<std::pair<GameId, std::string>>& titles);
  // Of games named as for Recover (call it first), those whose files are gone while their PS5 title stays: the
  // folder the title starts is the game's folder on an available volume (`<games root>/<key>`), that folder isn't
  // there, and the game isn't listed as available (one listed as unavailable is: the registry keeps it while its folder
  // is missing), has no job and no files being deleted. A folder that is there (even without
  // its install record) or can't be checked, another drive's or one named elsewhere (a game played in place) is
  // never gone.
  std::vector<GameId> Gone(const std::vector<std::pair<GameId, std::string>>& titles);
  // Receives one line about the registry the service started from (how many games it named, or that it was
  // missing), at once, and one per game Recover lists again.
  void SetLog(std::function<void(const std::string&)> log);
  // Chooses the volume for installs queued from now on; ignored unless it names an available volume.
  void SetDefaultVolume(const std::string& volume_id);
  // Takes a finished download, or every one, off the Completed list in Downloads.
  void DismissCompleted(GameId id);
  void ClearCompleted();
  InstallSnapshot Snapshot();
  // Checks the volume's games folder (and may fix it) when a download starts; a non-empty answer
  // fails the download with it as the message. Set before the first Install; empty: no check.
  void SetFolderCheck(std::function<std::string(const std::string& games_root)> check) { folder_check_ = std::move(check); }
  // Asked on the worker right before an update puts its files in place (also before one that stopped
  // doing so carries on): false while the game may run (its title runs or starts, or that is unknown).
  // Locked is already true while it is asked, so a launch that checks Locked after it marked the game
  // as starting either sees the lock or is seen by the gate. A refused update waits as "Waiting for the
  // game to close." with the game playable (unless it stopped part way) and asks again later. Set
  // any time; until then (or empty) always allowed.
  void SetApplyGate(std::function<ApplyAnswer(GameId)> may_apply);
  // How long a job that asked to retry later waits: `first`, doubling each time up to `most`.
  void SetRetryDelays(std::chrono::milliseconds first, std::chrono::milliseconds most);
  // What the store's jobs waited for may be there now (Steam: a sign-in): the jobs of the store that
  // wait to try again try at once, and a later wait starts short again.
  void RetryWaiting(Store store);
  void Shutdown();

  // The folder a game uses (or would use if installed now); empty if its volume is unknown.
  std::string RootFor(GameId id);
  static constexpr std::size_t kMaxJobs = 64;
  // Games read back from the registry: every installed one (up to a thousand PS5 titles, and games not prepared yet),
  // then the queued downloads, which are written last (#1408). Only bounds a damaged file.
  static constexpr std::size_t kMaxRegistryEntries = 8192;
  static constexpr const char* kPrimaryVolumeId = "internal";

 private:
  struct Job {
    InstallJobView view;
    steam::DownloadRate rate;
    bool cancel_requested = false;  // delete files when the run stops (an update's downloads only)
    bool dropped = false;           // uninstalled while it ran: forget it, the uninstall deletes the files
    std::optional<std::uint64_t> estimated_bytes;
    InstallOptions options;
    // Waiting after a retry_later: not tried again before `not_before`; the next wait is `retry_delay`.
    bool waiting = false;
    std::chrono::steady_clock::time_point not_before{};
    std::chrono::milliseconds retry_delay{0};
    // An update that waits for its game to close: the gate is asked again before the runner runs. Soon while the game
    // runs; after the usual doubling wait while the console doesn't say (each question may take the gate's whole wait).
    bool waiting_for_game = false;
    bool game_unknown = false;
  };
  struct Removal {
    Store store = Store::kSteam;
    std::string root;
    std::optional<GameId> forget;  // set: InstallRunner::Forget instead of deleting `root`
    std::optional<InstalledGame> game;  // an uninstall's folder; none for a canceled download
    bool update = false;  // a canceled update: InstallRunner::DiscardUpdate, the game stays
    bool move = false;    // a canceled move: MoveRunner::Discard of its partial copy, the game stays
    std::string from;     // a canceled move's game folder
  };
  void Run();
  // A move job the worker took (RunMove): the game's folder at `from`, the copy at `to`.
  void RunMove(GameId id, const std::string& from, const std::string& to, const std::string& volume_id,
               bool finishing);
  // Under the lock: drops a move canceled before its copy ran (RunMove discards the copy).
  bool DropCanceledMove(GameId id, const std::string& to);
  // Free bytes of the drive holding `path`: nothing when it can't be read.
  std::optional<std::uint64_t> FreeBytes(const std::string& path) const;
  void Scan();
  void QueueRemoval(Removal removal);
  Job* Find(GameId id);
  void Publish();
  // False when it wasn't saved. The file and its folder are on the storage before it returns: a crash or power
  // loss leaves the old registry or the new one, never an empty file (that would forget every installed game).
  bool SaveRegistry();
  // Under the lock: lists a complete install from its folder on an available volume (Adopt, Recover).
  bool AdoptLocked(GameId id, const std::string& volume_id, std::uint64_t install_bytes, bool publish);
  void SaveDefaultVolume();
  void SaveDismissed();
  void Dismiss(GameId id);
  const InstallVolume* FindVolume(const std::string& id) const;
  std::string RootOn(const std::string& volume_id, GameId id) const;
  std::string LockedRootFor(GameId id) const;

  InstallRunner* RunnerFor(Store store) const;
  static void ClearWait(Job& job);
  bool Admit(Job& job, const std::string& target, std::optional<std::uint64_t> estimated_bytes, bool refuse_short = true);

  Runners runners_;
  std::chrono::milliseconds first_retry_{5000};
  std::chrono::milliseconds most_retry_{60000};
  std::function<std::string(const std::string&)> folder_check_;
  std::function<ApplyAnswer(GameId)> apply_gate_;  // guarded by mutex_, called without it
  ApplyAnswer MayApply(GameId id);
  std::chrono::milliseconds WaitForGame(const Job& job) const;
  ApplyAnswer AskApplyGate(GameId id);
  MoveRunner* mover_ = nullptr;  // guarded by mutex_
  std::function<std::optional<std::uint64_t>(const std::string&)> space_query_;
  std::vector<InstallVolume> volumes_;
  std::string default_volume_id_;
  bool default_volume_saved_ = true;
  std::mutex mutex_;
  std::condition_variable wake_;
  std::deque<Job> jobs_;
  std::vector<InstalledGame> installed_;
  std::vector<std::pair<GameId, std::int64_t>> dismissed_;  // finished downloads taken off Completed
  std::deque<Removal> removals_;  // folders to delete, by the runner of their store
  std::vector<InstalledGame> uninstalling_;  // uninstalls whose folder is not deleted yet
  std::vector<RemovalFailure> removal_failures_;
  std::optional<GameId> active_;
  std::atomic<bool> active_cancel_{false};
  std::uint64_t revision_ = 0;
  bool stopping_ = false;
  std::string scan_summary_;  // what Scan found in the registry, for SetLog
  std::function<void(const std::string&)> log_;  // guarded by mutex_
  std::thread worker_;
};

}  // namespace playden::installs
