#pragma once

#include "library/store.h"
#include "platform/storage.h"
#include "steam/backend/json.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace playden::runtime {

enum class PreparationState {
  kDownloaded,
  kPreparing,
  kRegistering,
  kReady,
  kFailed,
  kUnavailable,
  kRemoving,
};

enum class TitleAvailability { kFree, kOccupied, kUnknown };

struct NativeTitleAvailability {
  TitleAvailability inventory = TitleAvailability::kUnknown;
  TitleAvailability source_path = TitleAvailability::kUnknown;
};

using NativeAvailabilityQuery =
    std::function<NativeTitleAvailability(const std::string& title_id)>;

struct RuntimeArtifactIdentity {
  std::string artifact_id;
  std::string identity;
  std::string sha256;
};

struct RuntimeFailure {
  std::string code;
  std::string message;
};

struct PreparationJournal {
  std::string operation_id;
  std::string operation;
  std::string step;
};

struct RuntimeInstall {
  std::uint32_t schema_version = 1;
  std::string install_id;
  std::string title_id;
  // The runtime's number for the game ("app_id" on disk, in game-launch.json and the journals): a
  // Steam game's app ID, or a number from the repository's allocator for other stores.
  std::uint32_t runtime_number = 0;
  // The game itself. Stored as "store"/"game" only when not Steam; absent means Steam with the
  // value runtime_number. The repository's records always carry it; a default GameId means a copy
  // that doesn't (an install record read back from a publication journal, whose layout has only
  // the number): comparisons then rely on the number, which the repository keeps to one game.
  GameId game;
  std::string data_root;
  std::string default_profile_id;
  std::string runtime_bundle_id;
  std::string recipe_id;
  std::string recipe_version;
  std::uint64_t settings_revision = 0;
  std::string exit_policy = "exit-title";

  std::string launch_entry_id;
  std::string launch_path;
  std::string launch_arguments;
  std::string launch_working_directory;
  // With no working directory: the program starts in the install root, not its own folder.
  bool launch_in_install_root = false;
  std::string install_path;
  std::string volume_id;
  PreparationState state = PreparationState::kDownloaded;
  std::vector<RuntimeArtifactIdentity> artifacts;
  std::optional<RuntimeFailure> last_failure;
  std::optional<PreparationJournal> journal;
  // Set when the game folder moved with the games root (the 0.6 layout): its earlier
  // install_path, which the committed publication still names. The game needs a
  // republication against install_path; a committed publication clears it. Stored only
  // when set, so older readers (which ignore unknown keys) are unaffected.
  std::string moved_from;
  // A program from the game folder that the title's published profile starts once in place of the game, with the
  // Mouse controller preset (Run launcher or setup), relative to the install root. The next publication puts the
  // saved settings back and clears it, whatever their revision. Stored only when set.
  std::string setup_program;
  // A Steam game's folder name in a Steam library (its app info's installdir), from the preparation that last read
  // it: where a runtime with [steam] shows the game (ProfileTarget::steam_install_dir). Stored only when set.
  std::string steam_install_dir;
  // Whether a Steam game's store page names a launcher that the publisher pack serves only for the games it lists
  // (StoreNoticesNamePublisher): "ubisoft", or "none". Empty while Playden hasn't read the page. Game settings ›
  // Ubisoft Connect = Automatic then serves the game too. Stored only when set.
  std::string store_publisher;
  // Whether a Steam game's store page names copy protection that makes its own system calls (StoreNoticesNameDenuvo):
  // "denuvo", or "none". Empty while Playden hasn't read the page. Game settings › DRM system calls = Automatic then
  // turns them on for the game. Stored only when set.
  std::string store_drm;
  // For an Epic game, whose programs are read instead: the kDenuvoLayoutRule that found "none". An older one's (0: before
  // rules were recorded) is read again at the next Play. Stored only when set; older readers ignore it.
  unsigned store_drm_rule = 0;
};

// The title range reserved for Playden games; excludes the launcher itself.
bool IsManagedTitle(const std::string& title);

// Shared OWNER record validation; this grants no filesystem ownership or readiness.
bool ValidateRuntimeInstallRecord(const RuntimeInstall& record);
// Same install: install, title, runtime number and game, data root and game folder. Runtime
// artifacts, recipe and launch fields are not compared (a kit respin may change
// them). State, revision, journal and failure are checked separately.
bool SameRuntimeInstallIdentity(const RuntimeInstall& first, const RuntimeInstall& second);
// path with its leading `from` replaced by `to`, when path is from or inside it (whole
// path components: /a/games-old is not inside /a/games); nothing otherwise.
std::optional<std::string> RebaseInstallPath(const std::string& path, std::string from, std::string to);

struct ReserveRequest {
  std::string install_id;
  std::uint32_t runtime_number = 0;
  GameId game;  // Steam: GameId::Steam(runtime_number)
  std::string default_profile_id;
  std::string runtime_bundle_id;
  std::string recipe_id;
  std::string recipe_version;
  std::uint64_t settings_revision = 0;
  std::string launch_entry_id;
  std::string launch_path;
  std::string launch_arguments;
  std::string launch_working_directory;
  bool launch_in_install_root = false;
  std::string install_path;
  std::string volume_id;
  std::string steam_install_dir;  // RuntimeInstall::steam_install_dir; empty when unknown
  std::string store_publisher;    // RuntimeInstall::store_publisher; empty when unknown
  std::string store_drm;          // RuntimeInstall::store_drm; empty when unknown
  unsigned store_drm_rule = 0;    // RuntimeInstall::store_drm_rule
  std::vector<std::string> kit_title_variants;
};

struct LegacyInstall {
  std::string install_id;
  std::uint32_t runtime_number = 0;
  GameId game;
  std::string install_path;
  std::string volume_id;
  std::string launch_entry_id;
  std::string launch_path;
  std::string launch_arguments;
  std::string launch_working_directory;
  std::string default_profile_id;
  std::string runtime_bundle_id;
  std::string recipe_id;
  std::string recipe_version;
  std::vector<std::string> kit_title_variants;
};

enum class RepositoryError {
  kNone,
  kNotLoaded,
  kIo,
  kMalformed,
  kUnsupportedSchema,
  kBounds,
  kInvalidRecord,
  kConflict,
  kNotFound,
  kTitleVariantsExhausted,
  kRemovalIncomplete,
};

template <typename T>
class RepositoryResult {
 public:
  static RepositoryResult Success(T value) {
    return RepositoryResult(std::move(value), RepositoryError::kNone, {});
  }
  static RepositoryResult Failure(RepositoryError error, std::string message) {
    return RepositoryResult(std::nullopt, error, std::move(message));
  }
  bool ok() const { return value_.has_value(); }
  const T& value() const { return value_.value(); }
  T& value() { return value_.value(); }
  RepositoryError error() const { return error_; }
  const std::string& message() const { return message_; }

 private:
  RepositoryResult(T value, RepositoryError error, std::string message)
      : value_(std::move(value)), error_(error), message_(std::move(message)) {}
  RepositoryResult(std::nullopt_t, RepositoryError error, std::string message)
      : value_(std::nullopt), error_(error), message_(std::move(message)) {}
  std::optional<T> value_;
  RepositoryError error_;
  std::string message_;
};

template <>
class RepositoryResult<void> {
 public:
  static RepositoryResult Success() {
    return RepositoryResult(true, RepositoryError::kNone, {});
  }
  static RepositoryResult Failure(RepositoryError error, std::string message) {
    return RepositoryResult(false, error, std::move(message));
  }
  bool ok() const { return ok_; }
  RepositoryError error() const { return error_; }
  const std::string& message() const { return message_; }

 private:
  RepositoryResult(bool ok, RepositoryError error, std::string message)
      : ok_(ok), error_(error), message_(std::move(message)) {}
  bool ok_;
  RepositoryError error_;
  std::string message_;
};

// A record of a store this build can't read (written by a later build): only what keeps its identity
// reserved. The repository writes the record back as it was and never hands it to a caller as a game.
struct ForeignInstall {
  std::string install_id;
  std::string title_id;
  std::uint32_t runtime_number = 0;
  // Its pending journal's operation, when the record names one as text: that request file stays.
  std::string journal_operation_id;
  std::string journal_operation;  // that journal's operation name, when given as text
  // The recipe it was published with, when given as text (unchecked): a community one stays in the cache.
  std::string recipe_id;
  std::string recipe_version;
};

// Runtime numbers of games from stores other than Steam: far above any Steam app ID.
inline constexpr std::uint32_t kFirstRuntimeNumber = 0xF0000000u;
inline constexpr std::uint32_t kLastRuntimeNumber = 0xFFFFFFFEu;

// Every public member locks the repository, so the application thread may ask for a runtime
// number (RuntimeNumberFor) while the runtime worker uses it.
class RuntimeInstallRepository {
 public:
  static constexpr std::uint32_t kSchemaVersion = 1;
  // Every title a record can hold (IsManagedTitle: FAKE78000-FAKE78999), so titles run out before records do (#1408).
  static constexpr std::size_t kMaxRecords = 1000;
  // A prepared game's record takes about 1 KB. Room for 8 KB each, more than the longest arguments take: a full
  // registry can still be written with the journal an uninstall adds.
  static constexpr std::size_t kMaxFileBytes = 8 * 1024 * 1024;

  RuntimeInstallRepository(Storage& storage, std::string relative_path,
                           NativeAvailabilityQuery native_availability);

  RepositoryResult<void> Load();
  RepositoryResult<void> Save();
  // False before Load, and after a write whose outcome is unknown until the registry is read again.
  bool Loaded() const { return loaded_; }
  // The records of the stores this build reads. Records of other stores (ForeignInstalls) are never listed or
  // found: nothing prepares, publishes, updates or removes them.
  std::vector<RuntimeInstall> Snapshot() const;
  std::optional<RuntimeInstall> Find(const std::string& install_id) const;
  // Records of stores this build can't read, by install ID. Their install ID, title and number stay taken.
  std::vector<ForeignInstall> ForeignInstalls() const;
  // Every title a record holds, foreign ones included, sorted.
  std::vector<std::string> ReservedTitles() const;
  RepositoryResult<RuntimeInstall> Reserve(const ReserveRequest& request);
  RepositoryResult<RuntimeInstall> Adopt(const LegacyInstall& legacy);
  RepositoryResult<void> Update(const RuntimeInstall& record);
  // Several updates in one durable write: all of them or none.
  RepositoryResult<void> UpdateAll(const std::vector<RuntimeInstall>& records);
  RepositoryResult<void> EraseAfterUnregister(const std::string& install_id);
  // Same, with the caller's fresh observation instead of the availability query:
  // removal confirms with the console inventory and the source folder while
  // ShadowMount's cache is stale. Both must be free; nothing else is relaxed.
  RepositoryResult<void> EraseAfterUnregister(const std::string& install_id,
                                              const NativeTitleAvailability& confirmed);
  // The runtime number for a game: Steam, its app ID; others, the number of its install record,
  // or the one given to it earlier in this session (RememberNumber included: a kept bottle's), or
  // a new one (persisted as next_runtime_number before it is returned). Numbers are unique across
  // the records and never handed out twice. Fails when the registry is not loaded, the game is
  // invalid, the range is used up or the write fails.
  RepositoryResult<std::uint32_t> RuntimeNumberFor(const GameId& game);
  // A number a game already has outside the records (a kept bottle's marker names it): this
  // session's RuntimeNumberFor gives it back to that game and never to another. Refused (kConflict)
  // when the number is another game's, or the game has another one; Steam games need none.
  RepositoryResult<void> RememberNumber(const GameId& game, std::uint32_t runtime_number);

 private:
  RepositoryResult<void> Persist();

  Storage& storage_;
  std::string relative_path_;
  NativeAvailabilityQuery native_availability_;
  bool loaded_ = false;
  std::unordered_map<std::string, RuntimeInstall> installs_;
  std::unordered_map<std::string, std::string> reservations_;
  // Records of stores this build can't read, by install ID: written back as they were read.
  struct Foreign {
    ForeignInstall install;
    steam::json::Value record;
  };
  std::unordered_map<std::string, Foreign> foreign_;
  // The allocator: the next number to try, and whether installs.json carries it (it did when
  // loaded, or a number was allocated), so a Steam-only registry is written as before.
  std::uint32_t next_runtime_number_ = kFirstRuntimeNumber;
  bool write_next_runtime_number_ = false;
  // Numbers allocated in this session for games with no install record yet.
  std::unordered_map<GameId, std::uint32_t> allocated_;
  // Recursive: Adopt and EraseAfterUnregister call other public members.
  mutable std::recursive_mutex mutex_;
};

}  // namespace playden::runtime
