#pragma once

#include "steam/backend/cloud_mapping.h"
#include "steam/backend/cloud_messages.h"
#include "steam/backend/cm_client.h"
#include "steam/backend/http_client.h"
#include "steam/session_store.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace playden::steam::cloud {

// Seams for tests; the defaults use CmClient and HttpClient.
struct CloudHooks {
  std::function<CmError(const StoredSession&, std::uint32_t deadline_ms, const std::atomic<bool>&,
                        const std::function<CmError(const CmClient::ServiceCall&, std::uint64_t steam_id)>&)> session;
  // The app's Steam Cloud declaration from PICS; nothing when Steam does not describe the app.
  std::function<std::optional<CloudSaveInfo>(const StoredSession&, std::uint32_t app_id, const std::atomic<bool>&,
                                             CmError* error)> app_info;
  std::function<HttpResponse(const HttpRequest&, const std::atomic<bool>&)> http;
  // Optional: keeps the open session alive during long work between its calls, and restarts its deadline.
  std::function<void(std::uint32_t deadline_ms)> keep_session;
  // Unix time for baselines and backup folder names.
  std::function<std::int64_t()> now;
  // Optional step markers for diagnosing failures on the console (no names or identifiers).
  std::function<void(const char* step)> trace;
  // Optional: where the last session open or app info request stopped (CmClient::last_failure), so a
  // failure that never reached Steam says why and its log line names the stage.
  std::function<CmFailure()> failure;
};

// Where one game's saves live on this device.
struct GameSaveLocation {
  std::uint32_t app_id = 0;
  std::string game_root;    // the installed game
  std::string prefix_root;  // folder holding drive_c for the game's Windows user folders
  std::string state_root;   // the sync baseline and backups; outlives the install
  // Where the account's Steam storage is (the folder holding <app id>/remote), when it is not the emulator's folder in the
  // bottle (prefix_root/kEmulatorUserData): for a game on Steam features = Online, Valve's client keeps the game's
  // ISteamRemoteStorage files in its own folder, userdata/<Steam3 account ID>. Paths keep naming the emulator's folder;
  // only where they are read and written moves.
  std::string steam_user_root;
};

struct FileFact {
  bool present = false;
  std::vector<std::uint8_t> sha1;
  std::uint64_t size = 0;
  std::uint64_t time = 0;
};

enum class Action { kUnchanged, kDownload, kUpload, kDeleteLocal, kDeleteRemote, kConflict, kUnavailable };

// Why a file needs the player's choice, against the last sync: changed on both sides, or deleted on one side and
// unchanged on the other. kNone for a conflict with no last sync to compare with (the first sync on this device).
enum class ConflictReason { kNone, kChangedBoth, kDeletedHere, kDeletedInCloud };

struct Decision {
  std::string remote_name;
  LocalSavePath local;
  FileFact local_fact;
  FileFact remote_fact;
  Action action = Action::kUnchanged;
  ConflictReason reason = ConflictReason::kNone;  // set with kConflict
};

// What one choice does to a game's saves: every transfer of the plan, the conflicts settled that way.
struct ChoiceOutcome {
  std::size_t downloads = 0, uploads = 0, local_deletes = 0, remote_deletes = 0;
  bool operator==(const ChoiceOutcome&) const = default;
};

enum class PlanStatus {
  kUpToDate,       // nothing to transfer
  kReady,          // transfers can run without a choice
  kConflict,       // the player picks local or Cloud
  kNeedsAccount,   // remote changes wait for the player to confirm this Steam account
  kUnsupported,    // no Cloud saves, or locations Playden cannot map
  kFailed,
};

struct CloudPlan {
  PlanStatus status = PlanStatus::kFailed;
  std::string message;  // short, user-facing
  std::string detail;   // for the log only: the step and what failed (no address, token or account)
  bool canceled = false;  // failed because the caller canceled it, not because of Steam or this device
  std::uint64_t change_number = 0;
  std::string account_key;
  bool requires_account_confirmation = false;
  std::vector<Decision> decisions;
  // "1 save is too large to sync" and the like: files on either side this sync does not touch (kUnavailable). Empty: none.
  std::string left_out;
  std::size_t downloads = 0, uploads = 0, local_deletes = 0, remote_deletes = 0, conflicts = 0;
  // For the conflict dialog: what each side holds.
  std::size_t local_files = 0, remote_files = 0;
  std::uint64_t local_bytes = 0, remote_bytes = 0, local_latest = 0, remote_latest = 0;
  // This console would replace Cloud saves before it ever uploaded any for this game: asked first.
  bool first_overwrite = false;
  // For a conflict: how many files have each reason, and what each choice would do.
  std::size_t changed_both = 0, deleted_here = 0, deleted_in_cloud = 0;
  ChoiceOutcome use_local, use_cloud;
};

enum class Resolution { kAutomatic, kUseLocal, kUseCloud };

// The action a decision takes under a choice: a conflict goes the chosen side's way, which can mean deleting the
// other side's copy. Apply and the plan's ChoiceOutcome both use it, so what the player is told is what happens.
Action ResolvedAction(const Decision& decision, Resolution resolution);

// What the quick check found for one game since its last full check: which side changed, or
// kUnknown when there is nothing to compare with (no index yet, another account, Steam unreachable).
enum class Drift { kUnknown, kUnchanged, kLocal, kRemote, kBoth };

// Bytes moved so far out of the bytes this Apply moves.
using ApplyProgress = std::function<void(std::uint64_t done, std::uint64_t total)>;

struct CloudOutcome {
  bool ok = false;
  std::string message;  // short, user-facing
  std::string detail;   // for the log only: the file and what failed
  bool canceled = false;  // failed because the caller canceled a request, not because of Steam or this device
  std::size_t downloaded = 0, uploaded = 0, removed_local = 0, removed_remote = 0;
  // Both sides once the transfers are done (when ok).
  std::size_t local_files = 0, remote_files = 0;
  std::uint64_t local_bytes = 0, remote_bytes = 0, local_latest = 0, remote_latest = 0;
};

inline constexpr std::size_t kMaxLocalSaveFiles = 10'000;
inline constexpr std::uint64_t kMaxLocalSaveBytes = 8ULL * 1024 * 1024 * 1024;
inline constexpr const char* kMachineName = "Playden";

std::string AccountKey(std::uint64_t steam_id);

// Steam Cloud save sync for one game, run synchronously on a worker thread. Timestamps never pick
// a winner: a file changed on both sides since the last sync is a conflict for the player. Local
// files are backed up under state_root before they are replaced or removed, and so are the Cloud
// copies an upload replaces or removes (under cloud/). A Cloud copy Steam serves damaged (not the size
// and SHA-1 it lists) is kept as it arrived: a download of it fails (one copy per file in
// cloud-damaged/), an upload replaces or removes it (copy in that backup's cloud-damaged/). Backups of the player's own
// choices (which saves to keep, RemoveLocal) are kept apart from those of routine syncs: the newest five of each (#1645).
// The first upload from this console that would replace Cloud saves is asked first (CloudPlan::first_overwrite).
class CloudSync {
 public:
  CloudSync(CmClient& cm, HttpClient& http);
  explicit CloudSync(CloudHooks hooks);
  void SetTrace(std::function<void(const char*)> trace) { hooks_.trace = std::move(trace); }

  CloudPlan Check(const StoredSession& session, const GameSaveLocation& location, const std::atomic<bool>& cancel);
  // Carries out a plan from Check. `resolution` settles conflicts; remote changes on a plan that
  // requires it run only with `confirm_account`.
  CloudOutcome Apply(const StoredSession& session, const GameSaveLocation& location, const CloudPlan& plan,
                     Resolution resolution, bool confirm_account, const std::atomic<bool>& cancel,
                     const ApplyProgress& progress = {});
  // Cheap check of several games against the index each full check leaves in state_root: local
  // save sizes and times, and one change-number request per game in a single Steam session. Only
  // reads; a game that drifted needs a full Check.
  std::vector<Drift> QuickCheck(const StoredSession& session, const std::vector<GameSaveLocation>& locations,
                                const std::atomic<bool>& cancel);
  // Removes the save files the last check found on this device, backed up under state_root first.
  // Cloud is not touched; the next Check offers the Cloud copies again.
  bool RemoveLocal(const GameSaveLocation& location, std::string* message);

 private:
  CloudHooks hooks_;
};

}  // namespace playden::steam::cloud
