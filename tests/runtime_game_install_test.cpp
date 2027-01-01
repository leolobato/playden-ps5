#include "runtime/game_install.h"
#include "runtime/leftover_titles.h"

#include "platform/storage.h"
#include "library/store.h"

#include <cstdio>
#include <set>
#include <cerrno>
#include <dlfcn.h>
#include <sys/stat.h>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace playden::runtime;

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

namespace {
enum class SyncFault { kNone, kFile, kDirectory };
SyncFault sync_fault = SyncFault::kNone;
}
extern "C" int fsync(int fd) {
  struct stat info{};
  if (fstat(fd, &info) == 0 &&
      ((sync_fault == SyncFault::kFile && S_ISREG(info.st_mode)) ||
       (sync_fault == SyncFault::kDirectory && S_ISDIR(info.st_mode)))) {
    errno = EIO;
    return -1;
  }
  static const auto actual = reinterpret_cast<int (*)(int)>(dlsym(RTLD_NEXT, "fsync"));
  if (!actual) { errno = ENOSYS; return -1; }
  return actual(fd);
}

namespace {

struct TemporaryDirectory {
  TemporaryDirectory() {
    auto pattern = (std::filesystem::temp_directory_path() /
                    "playden-runtime-install-XXXXXX").string();
    std::vector<char> writable(pattern.begin(), pattern.end());
    writable.push_back('\0');
    const char* made = ::mkdtemp(writable.data());
    CHECK(made != nullptr);
    path = std::filesystem::canonical(made).string();
  }
  ~TemporaryDirectory() { std::filesystem::remove_all(path); }
  std::string path;
};

ReserveRequest Request(std::string install_id = "install-hl2") {
  ReserveRequest request;
  request.install_id = std::move(install_id);
  request.runtime_number = 220;
  request.default_profile_id = "game";
  request.runtime_bundle_id = "prospero-win-e16ec8f";
  request.recipe_id = "steam-220-hl2-v1";
  request.recipe_version = "1";
  request.settings_revision = std::numeric_limits<std::uint64_t>::max();
  request.launch_entry_id = "0";
  request.launch_path = "hl2.exe";
  request.launch_arguments = "-game hl2 -steam";
  request.launch_working_directory = "";
  request.install_path = "/mnt/ext1/playden/games/220";
  request.volume_id = "m2";
  request.kit_title_variants = {"FAKE78000", "FAKE78001", "FAKE78002"};
  return request;
}

NativeTitleAvailability Free(const std::string&) {
  return {TitleAvailability::kFree, TitleAvailability::kFree};
}

void ReservationSurvivesRestartAndReinstallReusesIdentity() {
  TemporaryDirectory directory;
  playden::Storage storage(directory.path);
  CHECK(storage.EnsureRootDirectory().ok());

  RuntimeInstallRepository first(storage, "runtime-installs.json", Free);
  CHECK(first.Load().ok());
  auto reserved = first.Reserve(Request());
  CHECK(reserved.ok());
  CHECK(reserved.value().title_id == "FAKE78000");
  CHECK(reserved.value().data_root == "/data/playden/games/install-hl2");
  CHECK(reserved.value().exit_policy == "exit-title");

  RuntimeInstallRepository restarted(
      storage, "runtime-installs.json", [](const std::string&) {
        return NativeTitleAvailability{TitleAvailability::kOccupied,
                                       TitleAvailability::kOccupied};
      });
  CHECK(restarted.Load().ok());
  const auto found = restarted.Find("install-hl2");
  CHECK(found && found->title_id == "FAKE78000");
  CHECK(found->settings_revision == std::numeric_limits<std::uint64_t>::max());
  CHECK(found->launch_entry_id == "0" && found->launch_arguments == "-game hl2 -steam");
  auto reinstall = Request();
  reinstall.kit_title_variants = {"FAKE78002"};
  const auto reused = restarted.Reserve(reinstall);
  CHECK(reused.ok() && reused.value().title_id == "FAKE78000");
  CHECK(restarted.Snapshot().size() == 1);
}

void NativeInventoryAndSourceCollisionsAreNeverAllocated() {
  TemporaryDirectory directory;
  playden::Storage storage(directory.path);
  std::unordered_map<std::string, NativeTitleAvailability> availability{
      {"FAKE78000", {TitleAvailability::kOccupied, TitleAvailability::kFree}},
      {"FAKE78001", {TitleAvailability::kFree, TitleAvailability::kUnknown}},
      {"FAKE78002", {TitleAvailability::kUnknown, TitleAvailability::kFree}},
      {"FAKE78003", {TitleAvailability::kFree, TitleAvailability::kFree}},
  };
  RuntimeInstallRepository repository(
      storage, "runtime-installs.json", [&](const std::string& title) {
        return availability.at(title);
      });
  CHECK(repository.Load().ok());
  auto collision_request = Request("collision-test");
  collision_request.kit_title_variants.push_back("FAKE78003");
  const auto reserved = repository.Reserve(collision_request);
  CHECK(reserved.ok() && reserved.value().title_id == "FAKE78003");

  auto exhausted = Request("exhausted-test");
  exhausted.kit_title_variants = {"PPSA99995", "FAKE77031", "FAKE78000", "FAKE78001",
                                  "FAKE78002", "FAKE78003"};
  const auto rejected = repository.Reserve(exhausted);
  CHECK(!rejected.ok() && rejected.error() == RepositoryError::kTitleVariantsExhausted);
}

void LegacyDownloadAdoptsWithoutCopyAndRemainsDownloaded() {
  TemporaryDirectory directory;
  playden::Storage storage(directory.path);
  RuntimeInstallRepository repository(storage, "runtime-installs.json", Free);
  CHECK(repository.Load().ok());

  LegacyInstall request;
  request.install_id = "legacy-hl2";
  request.runtime_number = 220;
  request.install_path = "/data/homebrew/FAKE77031/games/220";
  request.volume_id = "internal";
  request.launch_path = "hl2.exe";
  request.launch_entry_id = "0";
  request.launch_arguments = "-game hl2 -steam";
  request.default_profile_id = "game";
  request.runtime_bundle_id = "prospero-win-e16ec8f";
  request.recipe_id = "steam-220-hl2-v1";
  request.recipe_version = "1";
  request.kit_title_variants = {"FAKE78003"};
  const auto adopted = repository.Adopt(request);
  CHECK(adopted.ok());
  CHECK(adopted.value().state == PreparationState::kDownloaded);
  CHECK(adopted.value().install_path == "/data/homebrew/FAKE77031/games/220");
  CHECK(!std::filesystem::exists(std::filesystem::path(directory.path) / "data" / "playden" /
                                 "games" / "legacy-hl2"));
}

void StateArtifactsFailureAndJournalRoundTrip() {
  TemporaryDirectory directory;
  playden::Storage storage(directory.path);
  RuntimeInstallRepository repository(storage, "runtime-installs.json", Free);
  CHECK(repository.Load().ok());
  auto reserved = repository.Reserve(Request("stateful"));
  CHECK(reserved.ok());
  auto record = reserved.value();
  record.state = PreparationState::kRemoving;
  record.artifacts = {
      {"runtime", "e16ec8f", "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"},
      {"helper", "e9f2cfc", "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210"}};
  record.last_failure = RuntimeFailure{"registration-busy", "native service busy"};
  record.journal = PreparationJournal{"remove-1", "unregister", "source-retired"};
  CHECK(repository.Update(record).ok());
  auto invalid_hash = record;
  invalid_hash.artifacts[0].sha256 = "short";
  CHECK(repository.Update(invalid_hash).error() == RepositoryError::kInvalidRecord);
  auto invalid_version = record;
  invalid_version.recipe_version = "../unversioned";
  CHECK(repository.Update(invalid_version).error() == RepositoryError::kInvalidRecord);
  auto reassigned = record;
  reassigned.title_id = "FAKE78999";
  CHECK(repository.Update(reassigned).error() == RepositoryError::kConflict);

  RuntimeInstallRepository restarted(storage, "runtime-installs.json", Free);
  CHECK(restarted.Load().ok());
  const auto loaded = restarted.Find("stateful");
  CHECK(loaded && loaded->state == PreparationState::kRemoving);
  CHECK(loaded->artifacts.size() == 2 && loaded->artifacts[1].identity == "e9f2cfc");
  CHECK(loaded->last_failure && loaded->last_failure->code == "registration-busy");
  CHECK(loaded->journal && loaded->journal->step == "source-retired");

  auto contender = Request("contender");
  contender.kit_title_variants = {loaded->title_id};
  CHECK(restarted.Reserve(contender).error() == RepositoryError::kTitleVariantsExhausted);
  bool source_free = false;
  RuntimeInstallRepository removal_repository(
      storage, "runtime-installs.json", [&](const std::string&) {
        return NativeTitleAvailability{TitleAvailability::kFree,
                                       source_free ? TitleAvailability::kFree
                                                   : TitleAvailability::kOccupied};
      });
  CHECK(removal_repository.Load().ok());
  CHECK(removal_repository.EraseAfterUnregister("stateful").error() ==
        RepositoryError::kRemovalIncomplete);
  CHECK(removal_repository.Find("stateful"));
  source_free = true;
  CHECK(removal_repository.EraseAfterUnregister("stateful").ok());
  CHECK(!removal_repository.Find("stateful"));
  CHECK(removal_repository.Reserve(contender).ok());
}

// With one shell for every game the candidates are the whole FAKE78001-FAKE78999 range
// (runtime::KitTitleCandidates): more than ten games each get the lowest free title, titles
// taken on the console are skipped, games kept on old fixed titles keep them, a removed game's
// title is used again, and a title reserved before a stop stays with its game after a restart.
void AnyTitleRangeAllocatesBeyondTenAndReusesRemovedTitles() {
  TemporaryDirectory directory;
  playden::Storage storage(directory.path);
  std::vector<std::string> range;
  for (int number = 1; number <= 999; ++number) {
    char title[16];
    std::snprintf(title, sizeof(title), "FAKE78%03d", number);
    range.push_back(title);
  }
  // FAKE78003 is someone else's folder; FAKE78004 is still listed by the console.
  const auto availability = [](const std::string& title) {
    if (title == "FAKE78003") return NativeTitleAvailability{TitleAvailability::kFree, TitleAvailability::kOccupied};
    if (title == "FAKE78004") return NativeTitleAvailability{TitleAvailability::kOccupied, TitleAvailability::kFree};
    return NativeTitleAvailability{TitleAvailability::kFree, TitleAvailability::kFree};
  };
  RuntimeInstallRepository repository(storage, "runtime-installs.json", availability);
  CHECK(repository.Load().ok());
  // A game prepared with an older ten-title kit keeps its fixed title.
  auto fixed = Request("old-fixed");
  fixed.kit_title_variants = {"FAKE78001"};
  CHECK(repository.Reserve(fixed).ok());

  std::vector<std::string> titles;
  for (int game = 0; game < 12; ++game) {
    auto request = Request("game-" + std::to_string(game));
    request.kit_title_variants = range;
    const auto reserved = repository.Reserve(request);
    CHECK(reserved.ok());
    titles.push_back(reserved.value().title_id);
  }
  CHECK(titles.front() == "FAKE78002" && titles[1] == "FAKE78005" && titles.back() == "FAKE78015");
  CHECK(std::set<std::string>(titles.begin(), titles.end()).size() == 12);
  CHECK(repository.Snapshot().size() == 13);

  // Removing a game frees its title for the next one, and only once it is gone.
  auto removed = *repository.Find("game-3");
  CHECK(removed.title_id == "FAKE78007");
  removed.state = PreparationState::kRemoving;
  CHECK(repository.Update(removed).ok());
  auto next = Request("game-new");
  next.kit_title_variants = range;
  auto reserved = repository.Reserve(next);
  CHECK(reserved.ok() && reserved.value().title_id == "FAKE78016");  // still reserved while removing
  CHECK(repository.EraseAfterUnregister("game-3").ok());
  auto again = Request("game-again");
  again.kit_title_variants = range;
  reserved = repository.Reserve(again);
  CHECK(reserved.ok() && reserved.value().title_id == "FAKE78007");

  // After a restart every reservation still holds, registered or not.
  RuntimeInstallRepository restarted(storage, "runtime-installs.json", availability);
  CHECK(restarted.Load().ok());
  CHECK(restarted.Find("game-again")->title_id == "FAKE78007");
  auto after = Request("after-restart");
  after.kit_title_variants = range;
  reserved = restarted.Reserve(after);
  CHECK(reserved.ok() && reserved.value().title_id == "FAKE78017");
}

void MalformedAndUnsupportedFilesDoNotBecomeEmptyRepositories() {
  TemporaryDirectory directory;
  playden::Storage storage(directory.path);
  CHECK(storage.EnsureRootDirectory().ok());
  const auto write = [&](const std::string& text) {
    return storage.WriteAtomic("runtime-installs.json",
                               playden::Bytes(text.begin(), text.end()));
  };

  CHECK(write("{broken").ok());
  RuntimeInstallRepository malformed(storage, "runtime-installs.json", Free);
  CHECK(malformed.Load().error() == RepositoryError::kMalformed);
  CHECK(malformed.Reserve(Request()).error() == RepositoryError::kNotLoaded);

  CHECK(write(R"({"schema_version":2,"reservations":[],"installs":[]})").ok());
  RuntimeInstallRepository unsupported(storage, "runtime-installs.json", Free);
  CHECK(unsupported.Load().error() == RepositoryError::kUnsupportedSchema);
  CHECK(unsupported.Reserve(Request()).error() == RepositoryError::kNotLoaded);

  CHECK(write(R"({"schema_version":1,"reservations":[],"installs":[{"schema_version":1,"install_id":"x","title_id":"FAKE78000","app_id":"220"}]})").ok());
  RuntimeInstallRepository wrong_type(storage, "runtime-installs.json", Free);
  CHECK(wrong_type.Load().error() == RepositoryError::kMalformed);

  std::string oversized(RuntimeInstallRepository::kMaxFileBytes + 1, 'x');
  CHECK(write(oversized).ok());
  RuntimeInstallRepository bounded(storage, "runtime-installs.json", Free);
  CHECK(bounded.Load().error() == RepositoryError::kBounds);
}

void LongLaunchArgumentsRoundTripWithinTheRepositoryBound() {
  TemporaryDirectory directory;
  playden::Storage storage(directory.path);
  RuntimeInstallRepository repository(storage, "runtime-installs.json", Free);
  CHECK(repository.Load().ok());
  auto request = Request("long-arguments");
  request.launch_arguments = std::string(4096, 'a');
  CHECK(repository.Reserve(request).ok());
  RuntimeInstallRepository restarted(storage, "runtime-installs.json", Free);
  CHECK(restarted.Load().ok());
  CHECK(restarted.Find(request.install_id)->launch_arguments == request.launch_arguments);
  request.install_id = "overlong-arguments";
  request.launch_arguments.push_back('a');
  CHECK(!restarted.Reserve(request).ok());
  CHECK(!restarted.Find(request.install_id));
}

// A registry file of `count` records on FAKE78000 and up, each as large as a game's on the console (about
// 1,100 bytes: a prepared game lists its artifacts). Written in one go: a Reserve rewrites and syncs the whole file.
std::string RegistryOf(unsigned count) {
  std::string reservations, installs;
  for (unsigned index = 0; index < count; ++index) {
    const auto id = "steam-" + std::to_string(1000000 + index);
    const auto title = "FAKE" + std::to_string(78000 + index);
    const auto comma = index ? "," : "";
    std::string artifacts;
    for (const auto* name : {"wine", "graphics", "template", "title-shell"})
      artifacts += std::string(artifacts.empty() ? "" : ",") + R"({"artifact_id":")" + name +
                   R"(","identity":"playden-kit-0.53","sha256":")" + std::string(64, 'a') + "\"}";
    reservations += comma + (R"({"install_id":")" + id) + R"(","title_id":")" + title + "\"}";
    installs += comma + (R"({"schema_version":1,"install_id":")" + id) + R"(","title_id":")" + title +
                R"(","app_id":)" + std::to_string(1000000 + index) + R"(,"data_root":"/data/playden/games/)" + id +
                R"(","default_profile_id":"game","runtime_bundle_id":"prospero-win-e16ec8f","recipe_id":")" + id +
                R"(-auto","recipe_version":"1","settings_revision":7,"exit_policy":"exit-title","launch_entry_id":"0",)"
                R"("launch_path":"Game.exe","launch_arguments":"","launch_working_directory":"","install_path":")"
                "/data/playden-games/" + std::to_string(1000000 + index) +
                R"(","volume_id":"internal","state":"ready","artifacts":[)" + artifacts +
                R"(],"last_failure":null,"journal":null})";
  }
  return R"({"schema_version":1,"reservations":[)" + reservations + R"(],"installs":[)" + installs + "]}";
}

// More than 128 games (#1408): each new one is written and the larger file loads again.
void MoreThan128GamesAreReservedAndLoadedAgain() {
  TemporaryDirectory directory;
  playden::Storage storage(directory.path);
  RuntimeInstallRepository repository(storage, "runtime-installs.json", Free);
  CHECK(repository.Load().ok());
  for (unsigned index = 0; index < 140; ++index) {
    auto request = Request("install-" + std::to_string(index));
    request.kit_title_variants = {"FAKE" + std::to_string(78000 + index)};
    CHECK(repository.Reserve(request).ok());
  }
  RuntimeInstallRepository restarted(storage, "runtime-installs.json", Free);
  CHECK(restarted.Load().ok());
  CHECK(restarted.Snapshot().size() == 140);
  CHECK(restarted.Find("install-139")->title_id == "FAKE78139");
}

// Every title ID can hold a game of the usual size: the last one is reserved, written and loaded again, and only
// then is a game refused, without touching the file.
void EveryTitleCanHoldAGame() {
  TemporaryDirectory directory;
  playden::Storage storage(directory.path);
  CHECK(storage.EnsureRootDirectory().ok());
  const auto text = RegistryOf(999);
  CHECK(text.size() > 999 * 1000);
  CHECK(storage.WriteAtomic("runtime-installs.json", playden::Bytes(text.begin(), text.end())).ok());
  RuntimeInstallRepository repository(storage, "runtime-installs.json", Free);
  CHECK(repository.Load().ok());
  CHECK(repository.Snapshot().size() == 999);
  auto last = Request("install-last");
  last.kit_title_variants = {"FAKE78998", "FAKE78999"};
  const auto reserved = repository.Reserve(last);
  CHECK(reserved.ok() && reserved.value().title_id == "FAKE78999");
  auto extra = Request("install-extra");
  extra.kit_title_variants = {"FAKE78000", "FAKE78999"};
  CHECK(repository.Reserve(extra).error() == RepositoryError::kBounds);
  CHECK(repository.Reserve(last).ok());  // a game that has its title keeps it
  RuntimeInstallRepository restarted(storage, "runtime-installs.json", Free);
  CHECK(restarted.Load().ok());
  CHECK(restarted.Snapshot().size() == 1000);
  CHECK(!restarted.Find("install-extra"));
}

void DescriptorIdentifiersMatchTheNativeGrammar() {
  TemporaryDirectory directory;
  playden::Storage storage(directory.path);
  RuntimeInstallRepository repository(storage, "runtime-installs.json", Free);
  CHECK(repository.Load().ok());
  const std::vector<std::string> invalid = {
      "bad+id", "bad.id", "Bad", "_bad", "-bad", std::string(65, 'a')};
  for (const auto& value : invalid) {
    for (unsigned field = 0; field < 5; ++field) {
      auto request = Request();
      if (field == 0) request.install_id = value;
      if (field == 1) request.default_profile_id = value;
      if (field == 2) request.runtime_bundle_id = value;
      if (field == 3) request.recipe_id = value;
      if (field == 4) request.recipe_version = value;
      CHECK(repository.Reserve(request).error() == RepositoryError::kInvalidRecord);
      CHECK(repository.Snapshot().empty());
    }
  }
  auto valid = Request(std::string(64, 'a'));
  valid.default_profile_id = "0-game_profile";
  CHECK(repository.Reserve(valid).ok());
}

void LaunchPathsUseTheSharedSteamPathContract() {
  TemporaryDirectory directory;
  playden::Storage storage(directory.path);
  RuntimeInstallRepository repository(storage, "runtime-installs.json", Free);
  CHECK(repository.Load().ok());
  auto request = Request();
  request.launch_path = ".\\bin//./Game.exe";
  request.launch_working_directory = ".\\bin//.";
  auto reserved = repository.Reserve(request);
  CHECK(reserved.ok());
  CHECK(reserved.value().launch_path == "bin/Game.exe");
  CHECK(reserved.value().launch_working_directory == "bin");
  auto changed = reserved.value();
  changed.launch_working_directory = "../../outside";
  CHECK(repository.Update(changed).error() == RepositoryError::kInvalidRecord);
  for (const auto& path : {"../../outside", "C:\\outside", "/outside", ".gn-download/x"}) {
    request.install_id = "invalid-path";
    request.launch_working_directory = path;
    CHECK(repository.Reserve(request).error() == RepositoryError::kInvalidRecord);
  }
  // Starting in the install root is kept across a restart; it only holds without a working folder.
  request.install_id = "install-root";
  request.launch_working_directory = ".";
  request.launch_in_install_root = true;
  CHECK(repository.Reserve(request).ok());
  request.install_id = "install-root-folder";
  request.launch_working_directory = "bin";
  auto with_folder = repository.Reserve(request);
  CHECK(with_folder.ok() && !with_folder.value().launch_in_install_root);
  RuntimeInstallRepository restarted(storage, "runtime-installs.json", Free);
  CHECK(restarted.Load().ok());
  CHECK(restarted.Find("install-hl2")->launch_path == "bin/Game.exe");
  CHECK(!restarted.Find("install-hl2")->launch_in_install_root);
  CHECK(restarted.Find("install-root")->launch_in_install_root &&
        restarted.Find("install-root")->launch_working_directory.empty());
}

void JournalSyncFailureRequiresReloadBeforeFurtherEffects() {
  for (const auto fault : {SyncFault::kFile, SyncFault::kDirectory}) {
    TemporaryDirectory directory;
    playden::Storage storage(directory.path);
    RuntimeInstallRepository repository(storage, "runtime-installs.json", Free);
    CHECK(repository.Load().ok());
    sync_fault = fault;
    CHECK(repository.Reserve(Request()).error() == RepositoryError::kIo);
    CHECK(!repository.Find("install-hl2"));
    CHECK(repository.Save().error() == RepositoryError::kNotLoaded);
    sync_fault = SyncFault::kNone;
    CHECK(repository.Load().ok());
    // Rename may already have published the new record before directory sync.
    CHECK(bool(repository.Find("install-hl2")) == (fault == SyncFault::kDirectory));
    CHECK(repository.Reserve(Request()).ok());
    struct stat info{};
    CHECK(lstat((directory.path + "/runtime-installs.json").c_str(), &info) == 0);
    CHECK(S_ISREG(info.st_mode) && info.st_uid == geteuid() && (info.st_mode & 07777) == 0600);
  }
}

void JournalUpdateSyncFailureReconcilesPublishedState() {
  for (const auto fault : {SyncFault::kFile, SyncFault::kDirectory}) {
    TemporaryDirectory directory;
    playden::Storage storage(directory.path);
    RuntimeInstallRepository repository(storage, "runtime-installs.json", Free);
    CHECK(repository.Load().ok());
    auto reserved = repository.Reserve(Request());
    CHECK(reserved.ok());
    auto changed = reserved.value();
    ++changed.settings_revision;
    sync_fault = fault;
    CHECK(repository.Update(changed).error() == RepositoryError::kIo);
    CHECK(repository.Load().error() == RepositoryError::kIo);
    CHECK(repository.Save().error() == RepositoryError::kNotLoaded);
    sync_fault = SyncFault::kNone;
    CHECK(repository.Load().ok());
    CHECK(repository.Find(changed.install_id)->settings_revision ==
          (fault == SyncFault::kDirectory ? changed.settings_revision : reserved.value().settings_revision));
  }
}

void RegistryPublicationRejectsSymlinkDestination() {
  TemporaryDirectory directory;
  playden::Storage storage(directory.path);
  RuntimeInstallRepository repository(storage, "runtime-installs.json", Free);
  CHECK(repository.Load().ok());
  std::ofstream(directory.path + "/outside") << "sentinel";
  CHECK(symlink("outside", (directory.path + "/runtime-installs.json").c_str()) == 0);
  CHECK(repository.Reserve(Request()).error() == RepositoryError::kIo);
  CHECK(repository.Save().error() == RepositoryError::kNotLoaded);
  std::ifstream sentinel(directory.path + "/outside");
  std::string text; sentinel >> text;
  CHECK(text == "sentinel");
  CHECK(symlink(directory.path.c_str(), (directory.path + "/alias").c_str()) == 0);
  playden::Storage alias(directory.path + "/alias");
  RuntimeInstallRepository linked_root(alias, "runtime-installs.json", Free);
  CHECK(linked_root.Load().error() == RepositoryError::kIo);
}

void RegistryRejectsSymlinksAndDoesNotTouchOldTemporaryFiles() {
  TemporaryDirectory directory;
  playden::Storage storage(directory.path);
  RuntimeInstallRepository repository(storage, "runtime-installs.json", Free);
  CHECK(repository.Load().ok());
  std::ofstream(directory.path + "/outside") << "sentinel";
  CHECK(symlink("outside", (directory.path + "/runtime-installs.json.tmp").c_str()) == 0);
  CHECK(repository.Reserve(Request()).ok());
  std::ifstream sentinel(directory.path + "/outside");
  std::string text; sentinel >> text;
  CHECK(text == "sentinel");
  CHECK(unlink((directory.path + "/runtime-installs.json").c_str()) == 0);
  CHECK(symlink("outside", (directory.path + "/runtime-installs.json").c_str()) == 0);
  CHECK(repository.Load().error() == RepositoryError::kIo);
}

}  // namespace

// The 0.6 games move: records under the old root are rewritten together, keep the old path as
// their mark (written only when set), and an invalid one leaves every record as it was.
void MovedRecordsRewriteTogetherAndKeepTheirMark() {
  CHECK(RebaseInstallPath("/data/homebrew/FAKE77031/games/220", "/data/homebrew/FAKE77031/games", "/data/playden-games") ==
        std::optional<std::string>("/data/playden-games/220"));
  CHECK(RebaseInstallPath("/data/homebrew/FAKE77031/games", "/data/homebrew/FAKE77031/games/", "/data/playden-games") ==
        std::optional<std::string>("/data/playden-games"));
  CHECK(!RebaseInstallPath("/data/homebrew/FAKE77031/games-old/1", "/data/homebrew/FAKE77031/games", "/data/playden-games"));
  CHECK(!RebaseInstallPath("/mnt/usb1/games/1", "/data/homebrew/FAKE77031/games", "/data/playden-games"));

  TemporaryDirectory directory;
  playden::Storage storage(directory.path);
  CHECK(storage.EnsureRootDirectory().ok());
  RuntimeInstallRepository repository(storage, "installs.json", Free);
  CHECK(repository.Load().ok());
  auto first = Request("install-a"); first.install_path = "/data/homebrew/FAKE77031/games/220";
  auto second = Request("install-b"); second.runtime_number = 400; second.install_path = "/data/homebrew/FAKE77031/games/400";
  CHECK(repository.Reserve(first).ok() && repository.Reserve(second).ok());
  const auto unmarked = storage.ReadDurable("installs.json", 1 << 20);
  CHECK(unmarked.ok() && std::string(unmarked.value().begin(), unmarked.value().end()).find("moved_from") == std::string::npos);

  auto a = *repository.Find("install-a"), b = *repository.Find("install-b");
  a.moved_from = a.install_path; a.install_path = "/data/playden-games/220";
  b.moved_from = b.install_path; b.install_path = "/data/playden-games/400";
  auto invalid = b; invalid.moved_from = invalid.install_path;  // the mark must name another place
  CHECK(!repository.UpdateAll({a, invalid}).ok());
  CHECK(repository.Find("install-a")->install_path == "/data/homebrew/FAKE77031/games/220");
  auto renamed = b; renamed.data_root = "/data/playden/games/other";
  CHECK(!repository.UpdateAll({a, renamed}).ok());
  CHECK(repository.UpdateAll({a, b}).ok());

  RuntimeInstallRepository restarted(storage, "installs.json", Free);
  CHECK(restarted.Load().ok());
  CHECK(restarted.Find("install-a")->install_path == "/data/playden-games/220" &&
        restarted.Find("install-a")->moved_from == "/data/homebrew/FAKE77031/games/220");
  CHECK(restarted.Find("install-b")->moved_from == "/data/homebrew/FAKE77031/games/400");
  auto cleared = *restarted.Find("install-a"); cleared.moved_from.clear();
  CHECK(restarted.Update(cleared).ok());
  RuntimeInstallRepository again(storage, "installs.json", Free);
  CHECK(again.Load().ok() && again.Find("install-a")->moved_from.empty() && !again.Find("install-b")->moved_from.empty());

  // A program's run (Run launcher or setup) is kept the same way, only while set, and only as a path in the game folder.
  auto setup = *again.Find("install-a"); setup.setup_program = "Binaries/BmLauncher.exe";
  auto outside = setup; outside.setup_program = "../BmLauncher.exe";
  CHECK(!again.Update(outside).ok());
  CHECK(again.Update(setup).ok());
  RuntimeInstallRepository reloaded(storage, "installs.json", Free);
  CHECK(reloaded.Load().ok() && reloaded.Find("install-a")->setup_program == "Binaries/BmLauncher.exe" &&
        reloaded.Find("install-b")->setup_program.empty());
  setup.setup_program.clear();
  CHECK(reloaded.Update(setup).ok());
  const auto unset = storage.ReadDurable("installs.json", 1 << 20);
  CHECK(unset.ok() && std::string(unset.value().begin(), unset.value().end()).find("setup_program") == std::string::npos);

  // Steam's folder name for the game (installdir), kept only while set and only as one folder name.
  auto named = *reloaded.Find("install-a"); named.steam_install_dir = "Half-Life 2";
  auto path = named; path.steam_install_dir = "Half-Life 2/bin";
  CHECK(!reloaded.Update(path).ok());
  CHECK(reloaded.Update(named).ok());
  RuntimeInstallRepository by_name(storage, "installs.json", Free);
  CHECK(by_name.Load().ok() && by_name.Find("install-a")->steam_install_dir == "Half-Life 2" &&
        by_name.Find("install-b")->steam_install_dir.empty());
  named.steam_install_dir.clear();
  CHECK(by_name.Update(named).ok());
  const auto unnamed = storage.ReadDurable("installs.json", 1 << 20);
  CHECK(unnamed.ok() && std::string(unnamed.value().begin(), unnamed.value().end()).find("steam_install_dir") == std::string::npos);

  // What the game's Steam page says about Ubisoft Connect: kept only while known, and only a value the record takes.
  auto paged = *by_name.Find("install-a"); paged.store_publisher = "ubisoft";
  auto odd = paged; odd.store_publisher = "rockstar";
  CHECK(!by_name.Update(odd).ok());
  CHECK(by_name.Update(paged).ok());
  RuntimeInstallRepository by_page(storage, "installs.json", Free);
  CHECK(by_page.Load().ok() && by_page.Find("install-a")->store_publisher == "ubisoft" &&
        by_page.Find("install-b")->store_publisher.empty());
  paged.store_publisher.clear();
  CHECK(by_page.Update(paged).ok());
  const auto unpaged = storage.ReadDurable("installs.json", 1 << 20);
  CHECK(unpaged.ok() && std::string(unpaged.value().begin(), unpaged.value().end()).find("store_publisher") == std::string::npos);

  // What it says about Denuvo, the same way.
  auto drm = *by_page.Find("install-a"); drm.store_drm = "denuvo";
  auto odd_drm = drm; odd_drm.store_drm = "securom";
  CHECK(!by_page.Update(odd_drm).ok());
  CHECK(by_page.Update(drm).ok());
  RuntimeInstallRepository by_drm(storage, "installs.json", Free);
  CHECK(by_drm.Load().ok() && by_drm.Find("install-a")->store_drm == "denuvo" && by_drm.Find("install-b")->store_drm.empty());
  CHECK(by_drm.Find("install-a")->store_drm_rule == 0);
  // And which rule found "none" (an Epic game's programs), written only when set.
  drm.store_drm = "none"; drm.store_drm_rule = 2;
  CHECK(by_drm.Update(drm).ok());
  RuntimeInstallRepository by_rule(storage, "installs.json", Free);
  CHECK(by_rule.Load().ok() && by_rule.Find("install-a")->store_drm == "none" &&
        by_rule.Find("install-a")->store_drm_rule == 2 && by_rule.Find("install-b")->store_drm_rule == 0);
  drm.store_drm.clear(); drm.store_drm_rule = 0;
  CHECK(by_drm.Update(drm).ok());
  const auto undrm = storage.ReadDurable("installs.json", 1 << 20);
  CHECK(undrm.ok() && std::string(undrm.value().begin(), undrm.value().end()).find("store_drm") == std::string::npos);
}

std::string ReadText(const std::string& path) {
  std::ifstream input(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

void WriteText(const std::string& path, const std::string& text) {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  output << text;
}

// What the code before runtime numbers wrote for these two Steam installs (captured from it).
constexpr const char* kSteamRegistryBefore =
    R"({"schema_version":1,"reservations":[{"install_id":"steam-220","title_id":"FAKE78000"},{"install_id":"steam-440","title_id":"FAKE78001"}],"installs":[{"schema_version":1,"install_id":"steam-220","title_id":"FAKE78000","app_id":220,"data_root":"/data/playden/games/steam-220","default_profile_id":"game","runtime_bundle_id":"prospero-win-e16ec8f","recipe_id":"steam-220-hl2-v1","recipe_version":"1","settings_revision":7,"exit_policy":"exit-title","launch_entry_id":"0","launch_path":"hl2.exe","launch_arguments":"-game hl2","launch_working_directory":"","install_path":"/mnt/ext1/playden/games/220","volume_id":"m2","state":"downloaded","artifacts":[],"last_failure":null,"journal":null},{"schema_version":1,"install_id":"steam-440","title_id":"FAKE78001","app_id":440,"data_root":"/data/playden/games/steam-440","default_profile_id":"game","runtime_bundle_id":"prospero-win-e16ec8f","recipe_id":"steam-440-auto","recipe_version":"1","settings_revision":7,"exit_policy":"exit-title","launch_entry_id":"0","launch_path":"bin/tf.exe","launch_arguments":"-game hl2","launch_working_directory":"","launch_in_install_root":true,"install_path":"/data/playden-games/440","volume_id":"internal","state":"failed","artifacts":[{"artifact_id":"wine","identity":"wine-1","sha256":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}],"last_failure":{"code":"copy-failed","message":"No \"space\""},"journal":{"operation_id":"op-1","operation":"prepare","step":"copy"},"moved_from":"/mnt/ext1/playden/games/440"}]})";

ReserveRequest SteamRequest(std::uint32_t app, std::string install_path) {
  ReserveRequest request;
  request.install_id = "steam-" + std::to_string(app);
  request.runtime_number = app;  // no game: Steam, as on disk
  request.default_profile_id = "game";
  request.runtime_bundle_id = "prospero-win-e16ec8f";
  request.recipe_id = "steam-220-hl2-v1";
  request.recipe_version = "1";
  request.settings_revision = 7;
  request.launch_entry_id = "0";
  request.launch_path = "hl2.exe";
  request.launch_arguments = "-game hl2";
  request.install_path = std::move(install_path);
  request.volume_id = "m2";
  request.kit_title_variants = {"FAKE78000", "FAKE78001", "FAKE78002", "FAKE78003"};
  return request;
}

const auto kLocalA = playden::GameId::Local("0f8fad5b-d9cb-469f-a165-70867728950e");
const auto kLocalB = playden::GameId::Local("7c9e6679-7425-40de-944b-e07fc1f90ae7");

ReserveRequest LocalRequest(const playden::GameId& game, std::uint32_t number) {
  auto request = SteamRequest(220, "/data/playden-games/" + playden::ToInstallId(game));
  request.install_id = playden::ToInstallId(game);
  request.runtime_number = number;
  request.game = game;
  request.recipe_id = playden::GeneratedRecipeId(game);
  return request;
}

void SteamRegistryBytesAreUnchanged() {
  TemporaryDirectory directory;
  playden::Storage storage(directory.path);
  CHECK(storage.EnsureRootDirectory().ok());
  RuntimeInstallRepository repository(storage, "installs.json", Free);
  CHECK(repository.Load().ok());
  CHECK(repository.Reserve(SteamRequest(220, "/mnt/ext1/playden/games/220")).ok());
  auto tf2 = SteamRequest(440, "/data/playden-games/440");
  tf2.recipe_id = "steam-440-auto"; tf2.launch_path = "bin/tf.exe"; tf2.launch_in_install_root = true;
  tf2.volume_id = "internal";
  auto reserved = repository.Reserve(tf2);
  CHECK(reserved.ok() && reserved.value().game == playden::GameId::Steam(440));
  auto record = reserved.value();
  record.state = PreparationState::kFailed;
  record.last_failure = RuntimeFailure{"copy-failed", "No \"space\""};
  record.journal = PreparationJournal{"op-1", "prepare", "copy"};
  record.moved_from = "/mnt/ext1/playden/games/440";
  record.artifacts.push_back({"wine", "wine-1", std::string(64, 'a')});
  CHECK(repository.Update(record).ok());
  // A Steam game's number is its app ID and allocates nothing.
  const auto steam = repository.RuntimeNumberFor(playden::GameId::Steam(570));
  CHECK(steam.ok() && steam.value() == 570);
  const auto path = directory.path + "/installs.json";
  CHECK(ReadText(path) == kSteamRegistryBefore);

  // The old file reads as Steam and saves byte for byte.
  RuntimeInstallRepository restarted(storage, "installs.json", Free);
  CHECK(restarted.Load().ok());
  CHECK(restarted.Find("steam-440")->game == playden::GameId::Steam(440));
  CHECK(restarted.Find("steam-440")->runtime_number == 440);
  CHECK(restarted.Save().ok());
  CHECK(ReadText(path) == kSteamRegistryBefore);
}

void LocalGamesGetNumbersFromTheReservedRange() {
  TemporaryDirectory directory;
  playden::Storage storage(directory.path);
  CHECK(storage.EnsureRootDirectory().ok());
  RuntimeInstallRepository repository(storage, "installs.json", Free);
  CHECK(!repository.RuntimeNumberFor(kLocalA).ok());  // not loaded
  CHECK(repository.Load().ok());
  CHECK(repository.Reserve(SteamRequest(220, "/mnt/ext1/playden/games/220")).ok());
  const auto path = directory.path + "/installs.json";
  const auto steam_only = ReadText(path);

  const auto first = repository.RuntimeNumberFor(kLocalA);
  CHECK(first.ok() && first.value() == 0xF0000000u);
  // Saved before it is handed out: only the allocator's key is new.
  const auto allocated = ReadText(path);
  CHECK(allocated == steam_only.substr(0, steam_only.size() - 1) + ",\"next_runtime_number\":4026531841}");
  // The same game keeps its number, also before it has a record; another game gets the next one.
  CHECK(repository.RuntimeNumberFor(kLocalA).value() == 0xF0000000u);
  CHECK(ReadText(path) == allocated);
  const auto second = repository.RuntimeNumberFor(kLocalB);
  CHECK(second.ok() && second.value() == 0xF0000001u);
  CHECK(!repository.RuntimeNumberFor(playden::GameId{}).ok());
  CHECK(!repository.RuntimeNumberFor(playden::GameId{playden::Store::kLocal, "not-a-uuid"}).ok());

  // A record keeps store and game; a number held by another game is refused.
  // Given to kLocalA (no record yet): kLocalB can't take it.
  CHECK(repository.Reserve(LocalRequest(kLocalB, 0xF0000000u)).error() == RepositoryError::kConflict);
  auto reserved = repository.Reserve(LocalRequest(kLocalA, 0xF0000000u));
  CHECK(reserved.ok() && reserved.value().game == kLocalA && reserved.value().runtime_number == 0xF0000000u);
  CHECK(reserved.value().install_id == "local-0f8fad5b-d9cb-469f-a165-70867728950e");
  auto stolen = LocalRequest(kLocalB, 0xF0000000u);
  CHECK(repository.Reserve(stolen).error() == RepositoryError::kConflict);
  auto steam_number = LocalRequest(kLocalB, 220);
  CHECK(repository.Reserve(steam_number).error() == RepositoryError::kConflict);
  auto out_of_range = LocalRequest(kLocalB, 4000);
  CHECK(repository.Reserve(out_of_range).error() == RepositoryError::kInvalidRecord);
  const auto text = ReadText(path);
  CHECK(text.find("\"app_id\":4026531840,\"store\":\"local\",\"game\":\"0f8fad5b-d9cb-469f-a165-70867728950e\",") !=
        std::string::npos);
  CHECK(text.find("\"next_runtime_number\":4026531842}") != std::string::npos);
  // The Steam record's bytes are as before.
  const auto steam_record_end = steam_only.find("]}");
  const auto steam_record = steam_only.substr(steam_only.find("\"installs\":[") + 12,
                                              steam_record_end - steam_only.find("\"installs\":[") - 12);
  CHECK(text.find(steam_record) != std::string::npos);
  // Identity is immutable.
  auto changed = reserved.value(); changed.game = kLocalB;
  CHECK(repository.Update(changed).error() == RepositoryError::kConflict);
  auto unnamed = reserved.value(); unnamed.game = {};  // as read back from a journal: keeps its game
  unnamed.settings_revision = 9;
  CHECK(repository.Update(unnamed).ok() && repository.Find(reserved.value().install_id)->game == kLocalA);

  RuntimeInstallRepository restarted(storage, "installs.json", Free);
  CHECK(restarted.Load().ok());
  const auto found = restarted.Find(reserved.value().install_id);
  CHECK(found && found->game == kLocalA && found->runtime_number == 0xF0000000u);
  CHECK(restarted.RuntimeNumberFor(kLocalA).value() == 0xF0000000u);  // from its record
  // kLocalB's number was handed out but never recorded: it is not handed out again.
  const auto third = restarted.RuntimeNumberFor(kLocalB);
  CHECK(third.ok() && third.value() == 0xF0000002u);
  CHECK(restarted.Save().ok());
  CHECK(ReadText(path).find("\"next_runtime_number\":4026531843}") != std::string::npos);

  // Uninstalled in this session, the game gets its number back when installed again.
  auto removing = *restarted.Find(reserved.value().install_id);
  removing.state = PreparationState::kRemoving;
  CHECK(restarted.Update(removing).ok());
  CHECK(restarted.EraseAfterUnregister(removing.install_id).ok());
  CHECK(!restarted.Find(removing.install_id));
  CHECK(restarted.RuntimeNumberFor(kLocalA).value() == 0xF0000000u);
  CHECK(restarted.Reserve(LocalRequest(kLocalA, 0xF0000000u)).ok());
}

void RuntimeNumbersRefuseOverflowAndDuplicates() {
  TemporaryDirectory directory;
  playden::Storage storage(directory.path);
  CHECK(storage.EnsureRootDirectory().ok());
  const auto path = directory.path + "/installs.json";
  const std::string empty = R"({"schema_version":1,"reservations":[],"installs":[])";
  {
    WriteText(path, empty + R"(,"next_runtime_number":4294967294})");
    RuntimeInstallRepository repository(storage, "installs.json", Free);
    CHECK(repository.Load().ok());
    const auto last = repository.RuntimeNumberFor(kLocalA);
    CHECK(last.ok() && last.value() == 0xFFFFFFFEu);
    const auto none = repository.RuntimeNumberFor(kLocalB);
    CHECK(!none.ok() && none.error() == RepositoryError::kBounds);
    CHECK(ReadText(path) == empty + R"(,"next_runtime_number":4294967295})");
    RuntimeInstallRepository restarted(storage, "installs.json", Free);
    CHECK(restarted.Load().ok() && restarted.RuntimeNumberFor(kLocalB).error() == RepositoryError::kBounds);
  }
  for (const char* bad : {R"(,"next_runtime_number":4294967296})", R"(,"next_runtime_number":5})",
                          R"(,"next_runtime_number":"x"})"}) {
    WriteText(path, empty + bad);
    RuntimeInstallRepository repository(storage, "installs.json", Free);
    CHECK(repository.Load().error() == RepositoryError::kMalformed);
  }
  // A file that has the key keeps it, even with only Steam games.
  WriteText(path, empty + R"(,"next_runtime_number":4026531840})");
  {
    RuntimeInstallRepository repository(storage, "installs.json", Free);
    CHECK(repository.Load().ok() && repository.Save().ok());
    CHECK(ReadText(path) == empty + R"(,"next_runtime_number":4026531840})");
  }

  // Two games with one number: the registry is refused.
  WriteText(path, empty + "}");
  {
    RuntimeInstallRepository repository(storage, "installs.json", Free);
    CHECK(repository.Load().ok());
    CHECK(repository.RuntimeNumberFor(kLocalA).value() == 0xF0000000u);
    CHECK(repository.RuntimeNumberFor(kLocalB).value() == 0xF0000001u);
    CHECK(repository.Reserve(LocalRequest(kLocalA, 0xF0000000u)).ok());
    CHECK(repository.Reserve(LocalRequest(kLocalB, 0xF0000001u)).ok());
  }
  const auto valid = ReadText(path);
  {
    RuntimeInstallRepository repository(storage, "installs.json", Free);
    CHECK(repository.Load().ok());
  }
  auto duplicate = valid;
  const std::string second = "\"app_id\":4026531841,";
  CHECK(duplicate.find(second) != std::string::npos);
  duplicate.replace(duplicate.find(second), second.size(), "\"app_id\":4026531840,");
  WriteText(path, duplicate);
  {
    RuntimeInstallRepository repository(storage, "installs.json", Free);
    CHECK(repository.Load().error() == RepositoryError::kConflict);
  }
  // A record past the allocator's next moves it on; Steam numbers, stores and games are checked ("gog" with a Local
  // UUID is an invalid GOG game).
  auto behind = valid;
  behind.replace(behind.find("\"next_runtime_number\":4026531842"), 32, "\"next_runtime_number\":4026531840");
  WriteText(path, behind);
  {
    RuntimeInstallRepository repository(storage, "installs.json", Free);
    CHECK(repository.Load().ok());
    CHECK(repository.RuntimeNumberFor(playden::GameId::Local("9a1d1f2e-0000-4000-8000-000000000001")).value() ==
          0xF0000002u);
  }
  for (const auto& [from, to] : std::vector<std::pair<std::string, std::string>>{
           {"\"store\":\"local\"", "\"store\":\"steam\""},
           {"\"store\":\"local\"", "\"store\":\"gog\""},
           {"\"game\":\"0f8fad5b", "\"game\":\"0F8FAD5B"},
           {"\"app_id\":4026531840,", "\"app_id\":4000,"},
           {",\"store\":\"local\"", ""}}) {
    auto edited = valid;
    CHECK(edited.find(from) != std::string::npos);
    edited.replace(edited.find(from), from.size(), to);
    WriteText(path, edited);
    RuntimeInstallRepository repository(storage, "installs.json", Free);
    CHECK(!repository.Load().ok());
  }
}

// A prepared GOG game, as a build that installs them writes it: the same record as a Local game's, store "gog".
constexpr const char* kGogRegistry =
    R"({"schema_version":1,"reservations":[{"install_id":"gog-1207658924","title_id":"FAKE78000"}],"installs":[{"schema_version":1,"install_id":"gog-1207658924","title_id":"FAKE78000","app_id":4026531841,"store":"gog","game":"1207658924","data_root":"/data/playden/games/gog-1207658924","default_profile_id":"game","runtime_bundle_id":"prospero-win-e16ec8f","recipe_id":"gog-1207658924-auto","recipe_version":"1","settings_revision":7,"exit_policy":"exit-title","launch_entry_id":"0","launch_path":"Game.exe","launch_arguments":"","launch_working_directory":"","install_path":"/data/playden-games/gog-1207658924","volume_id":"internal","state":"ready","artifacts":[],"last_failure":null,"journal":null}],"next_runtime_number":4026531842})";

void GogRecordsLoadAndKeepTheirBytes() {
  TemporaryDirectory directory;
  playden::Storage storage(directory.path);
  CHECK(storage.EnsureRootDirectory().ok());
  const auto path = directory.path + "/installs.json";
  const auto gog = playden::GameId::Gog(1207658924);
  WriteText(path, kGogRegistry);
  {
    RuntimeInstallRepository repository(storage, "installs.json", Free);
    CHECK(repository.Load().ok());
    const auto found = repository.Find("gog-1207658924");
    CHECK(found && found->game == gog && found->runtime_number == 0xF0000001u &&
          found->state == PreparationState::kReady && found->recipe_id == "gog-1207658924-auto");
    CHECK(repository.RuntimeNumberFor(gog).value() == 0xF0000001u);  // from its record
    CHECK(repository.Save().ok());
    CHECK(ReadText(path) == kGogRegistry);
    CHECK((repository.ReservedTitles() == std::vector<std::string>{"FAKE78000"}));
  }
  // After a restart: its title stays reserved and its number its own, and leftover-title cleanup leaves the title.
  {
    RuntimeInstallRepository restarted(storage, "installs.json", Free);
    CHECK(restarted.Load().ok());
    CHECK((restarted.ReservedTitles() == std::vector<std::string>{"FAKE78000"}));
    CHECK(restarted.RuntimeNumberFor(gog).value() == 0xF0000001u);
    CHECK(restarted.Find("gog-1207658924")->recipe_id == "gog-1207658924-auto");
    const auto candidate = [](const char* id) {
      return playden::runtime::LeftoverTitleCandidate{id, true, false, 1234, true, "Synthetic", 42, 3, 99};
    };
    const auto leftovers = playden::runtime::FindLeftoverTitles(
        "/data/homebrew", true, restarted.Snapshot(), [](const std::string&) { return NativeActivity::kStopped; }, 1234,
        [&](const std::filesystem::path&, uid_t, const std::unordered_set<std::string>&) {
          return std::vector<playden::runtime::LeftoverTitleCandidate>{candidate("FAKE78000"), candidate("FAKE78005")};
        });
    CHECK(leftovers.size() == 1 && leftovers[0].title_id == "FAKE78005");
    CHECK(ReadText(path) == kGogRegistry);
  }
  // A GOG game written by Reserve reads back the same way.
  {
    TemporaryDirectory fresh;
    playden::Storage fresh_storage(fresh.path);
    CHECK(fresh_storage.EnsureRootDirectory().ok());
    RuntimeInstallRepository repository(fresh_storage, "installs.json", Free);
    CHECK(repository.Load().ok());
    const auto number = repository.RuntimeNumberFor(gog);
    CHECK(number.ok() && number.value() == 0xF0000000u);
    CHECK(repository.Reserve(LocalRequest(gog, number.value())).ok());
    const auto text = ReadText(fresh.path + "/installs.json");
    CHECK(text.find("\"install_id\":\"gog-1207658924\"") != std::string::npos &&
          text.find("\"app_id\":4026531840,\"store\":\"gog\",\"game\":\"1207658924\",") != std::string::npos);
    RuntimeInstallRepository restarted(fresh_storage, "installs.json", Free);
    CHECK(restarted.Load().ok() && restarted.Find("gog-1207658924")->game == gog);
  }
  // A GOG game's number comes from the allocator's range, never a Steam app's.
  for (const char* number : {"\"app_id\":1207658924,", "\"app_id\":4000,"}) {
    std::string edited = kGogRegistry;
    const std::string from = "\"app_id\":4026531841,";
    edited.replace(edited.find(from), from.size(), number);
    WriteText(path, edited);
    RuntimeInstallRepository repository(storage, "installs.json", Free);
    CHECK(!repository.Load().ok());
  }
}

constexpr const char* kEaRegistry =
    R"({"schema_version":1,"reservations":[{"install_id":"ea-1039093","title_id":"FAKE78000"}],"installs":[{"schema_version":1,"install_id":"ea-1039093","title_id":"FAKE78000","app_id":4026531841,"store":"ea","game":"1039093","data_root":"/data/playden/games/ea-1039093","default_profile_id":"game","runtime_bundle_id":"prospero-win-e16ec8f","recipe_id":"ea-1039093-auto","recipe_version":"1","settings_revision":7,"exit_policy":"exit-title","launch_entry_id":"0","launch_path":"Titanfall2.exe","launch_arguments":"","launch_working_directory":"","install_path":"/data/playden-games/ea-1039093","volume_id":"internal","state":"ready","artifacts":[],"last_failure":null,"journal":null}],"next_runtime_number":4026531842})";

// An EA game's record (key ea-<content id>) loads, saves back unchanged, and a new one is written with its store.
void EaRecordsLoadAndKeepTheirBytes() {
  TemporaryDirectory directory;
  playden::Storage storage(directory.path);
  CHECK(storage.EnsureRootDirectory().ok());
  const auto path = directory.path + "/installs.json";
  const auto ea = playden::GameId::Ea("1039093");
  WriteText(path, kEaRegistry);
  {
    RuntimeInstallRepository repository(storage, "installs.json", Free);
    CHECK(repository.Load().ok());
    const auto found = repository.Find("ea-1039093");
    CHECK(found && found->game == ea && found->runtime_number == 0xF0000001u &&
          found->state == PreparationState::kReady && found->recipe_id == "ea-1039093-auto");
    CHECK(repository.RuntimeNumberFor(ea).value() == 0xF0000001u);
    CHECK(repository.Save().ok());
    CHECK(ReadText(path) == kEaRegistry);
  }
  {
    TemporaryDirectory fresh;
    playden::Storage fresh_storage(fresh.path);
    CHECK(fresh_storage.EnsureRootDirectory().ok());
    RuntimeInstallRepository repository(fresh_storage, "installs.json", Free);
    CHECK(repository.Load().ok());
    const auto number = repository.RuntimeNumberFor(ea);
    CHECK(number.ok() && number.value() == 0xF0000000u);
    CHECK(repository.Reserve(LocalRequest(ea, number.value())).ok());
    const auto text = ReadText(fresh.path + "/installs.json");
    CHECK(text.find("\"install_id\":\"ea-1039093\"") != std::string::npos &&
          text.find("\"app_id\":4026531840,\"store\":\"ea\",\"game\":\"1039093\",") != std::string::npos);
    RuntimeInstallRepository restarted(fresh_storage, "installs.json", Free);
    CHECK(restarted.Load().ok() && restarted.Find("ea-1039093")->game == ea);
  }
  // A Steam app's number, or a game that isn't a content ID value, is damage.
  for (const auto& [from, to] : {std::pair<std::string, std::string>{"\"app_id\":4026531841,", "\"app_id\":4000,"},
                                 std::pair<std::string, std::string>{"\"game\":\"1039093\",", "\"game\":\"71715_pc\","}}) {
    std::string edited = kEaRegistry;
    edited.replace(edited.find(from), from.size(), to);
    WriteText(path, edited);
    RuntimeInstallRepository repository(storage, "installs.json", Free);
    CHECK(!repository.Load().ok());
  }
}

constexpr const char* kEpicRegistry =
    R"({"schema_version":1,"reservations":[{"install_id":"epic-0f8fad5bd9cb469fa16570867728950e","title_id":"FAKE78000"}],"installs":[{"schema_version":1,"install_id":"epic-0f8fad5bd9cb469fa16570867728950e","title_id":"FAKE78000","app_id":4026531841,"store":"epic","game":"0f8fad5bd9cb469fa16570867728950e","data_root":"/data/playden/games/epic-0f8fad5bd9cb469fa16570867728950e","default_profile_id":"game","runtime_bundle_id":"prospero-win-e16ec8f","recipe_id":"epic-0f8fad5bd9cb469fa16570867728950e-auto","recipe_version":"1","settings_revision":7,"exit_policy":"exit-title","launch_entry_id":"0","launch_path":"Game.exe","launch_arguments":"","launch_working_directory":"","install_path":"/data/playden-games/epic-0f8fad5bd9cb469fa16570867728950e","volume_id":"internal","state":"ready","artifacts":[],"last_failure":null,"journal":null}],"next_runtime_number":4026531842})";

void EpicRecordsLoadAndKeepTheirBytes() {
  TemporaryDirectory directory;
  playden::Storage storage(directory.path);
  CHECK(storage.EnsureRootDirectory().ok());
  const auto path = directory.path + "/installs.json";
  const auto epic = playden::GameId::Epic("0f8fad5bd9cb469fa16570867728950e");
  WriteText(path, kEpicRegistry);
  {
    RuntimeInstallRepository repository(storage, "installs.json", Free);
    CHECK(repository.Load().ok());
    const auto found = repository.Find("epic-0f8fad5bd9cb469fa16570867728950e");
    CHECK(found && found->game == epic && found->runtime_number == 0xF0000001u &&
          found->state == PreparationState::kReady &&
          found->recipe_id == "epic-0f8fad5bd9cb469fa16570867728950e-auto");
    CHECK(repository.RuntimeNumberFor(epic).value() == 0xF0000001u);
    CHECK(repository.Save().ok());
    CHECK(ReadText(path) == kEpicRegistry);
    CHECK((repository.ReservedTitles() == std::vector<std::string>{"FAKE78000"}));
  }
  {
    TemporaryDirectory fresh;
    playden::Storage fresh_storage(fresh.path);
    CHECK(fresh_storage.EnsureRootDirectory().ok());
    RuntimeInstallRepository repository(fresh_storage, "installs.json", Free);
    CHECK(repository.Load().ok());
    const auto number = repository.RuntimeNumberFor(epic);
    CHECK(number.ok() && number.value() == 0xF0000000u);
    CHECK(repository.Reserve(LocalRequest(epic, number.value())).ok());
    const auto text = ReadText(fresh.path + "/installs.json");
    CHECK(text.find("\"install_id\":\"epic-0f8fad5bd9cb469fa16570867728950e\"") != std::string::npos &&
          text.find("\"app_id\":4026531840,\"store\":\"epic\",\"game\":\"0f8fad5bd9cb469fa16570867728950e\",") !=
              std::string::npos);
    RuntimeInstallRepository restarted(fresh_storage, "installs.json", Free);
    CHECK(restarted.Load().ok() && restarted.Find("epic-0f8fad5bd9cb469fa16570867728950e")->game == epic);
  }
  for (const char* edit_pair : {"\"app_id\":4000,", "\"game\":\"not-32-hex\","}) {
    std::string edited = kEpicRegistry;
    const std::string from = std::string(edit_pair).rfind("\"app_id\"", 0) == 0
                                 ? "\"app_id\":4026531841,"
                                 : "\"game\":\"0f8fad5bd9cb469fa16570867728950e\",";
    edited.replace(edited.find(from), from.size(), edit_pair);
    WriteText(path, edited);
    RuntimeInstallRepository repository(storage, "installs.json", Free);
    CHECK(!repository.Load().ok());
  }
}

// A record of a store this build can't read ("itch" stands for one), as a later build writes it: an unknown field
// ("build_id") and values of any JSON type. Beside it a Steam game and a Local game.
constexpr const char* kForeignId = "itch-0f8fad5bd9cb469fa16570867728950e";
constexpr std::uint32_t kForeignNumber = 0xF0000005u;
constexpr const char* kForeignRecord =
    R"({"schema_version":1,"install_id":"itch-0f8fad5bd9cb469fa16570867728950e","title_id":"FAKE78007","app_id":4026531845,"store":"itch","game":"0f8fad5bd9cb469fa16570867728950e","build_id":"123","data_root":"/data/playden/games/itch-0f8fad5bd9cb469fa16570867728950e","default_profile_id":"game","runtime_bundle_id":"prospero-win-e16ec8f","recipe_id":"itch-0f8fad5bd9cb469fa16570867728950e-auto","recipe_version":"1","settings_revision":3,"exit_policy":"exit-title","launch_entry_id":"0","launch_path":"Game.exe","launch_arguments":"","launch_working_directory":"","install_path":"/data/playden-games/itch-0f8fad5bd9cb469fa16570867728950e","volume_id":"internal","state":"ready","artifacts":[{"artifact_id":"wine","identity":"wine-1","sha256":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}],"last_failure":null,"journal":{"operation_id":"op-itch","operation":"settings-request","step":"capture"},"later":{"values":[1,2.5,-3e2,0,true,false,null],"empty":{},"none":[]}})";
constexpr const char* kForeignSteamRecord =
    R"({"schema_version":1,"install_id":"steam-220","title_id":"FAKE78000","app_id":220,"data_root":"/data/playden/games/steam-220","default_profile_id":"game","runtime_bundle_id":"prospero-win-e16ec8f","recipe_id":"steam-220-hl2-v1","recipe_version":"1","settings_revision":7,"exit_policy":"exit-title","launch_entry_id":"0","launch_path":"hl2.exe","launch_arguments":"-game hl2","launch_working_directory":"","install_path":"/mnt/ext1/playden/games/220","volume_id":"m2","state":"ready","artifacts":[],"last_failure":null,"journal":null})";
constexpr const char* kForeignLocalRecord =
    R"({"schema_version":1,"install_id":"local-0f8fad5b-d9cb-469f-a165-70867728950e","title_id":"FAKE78001","app_id":4026531840,"store":"local","game":"0f8fad5b-d9cb-469f-a165-70867728950e","data_root":"/data/playden/games/local-0f8fad5b-d9cb-469f-a165-70867728950e","default_profile_id":"game","runtime_bundle_id":"prospero-win-e16ec8f","recipe_id":"local-0f8fad5b-d9cb-469f-a165-70867728950e-auto","recipe_version":"1","settings_revision":7,"exit_policy":"exit-title","launch_entry_id":"0","launch_path":"Game.exe","launch_arguments":"","launch_working_directory":"","install_path":"/data/playden-import/Game","volume_id":"internal","state":"ready","artifacts":[],"last_failure":null,"journal":null})";

std::string ForeignRegistry(const std::string& foreign = kForeignRecord, const std::string& next = "") {
  return std::string(R"({"schema_version":1,"reservations":[{"install_id":"steam-220","title_id":"FAKE78000"},)") +
         R"({"install_id":"local-0f8fad5b-d9cb-469f-a165-70867728950e","title_id":"FAKE78001"},)" +
         R"({"install_id":"itch-0f8fad5bd9cb469fa16570867728950e","title_id":"FAKE78007"}],"installs":[)" + foreign +
         "," + kForeignLocalRecord + "," + kForeignSteamRecord + "]" + next + "}";
}

void ForeignRecordsLoadAndStayReserved() {
  TemporaryDirectory directory;
  playden::Storage storage(directory.path);
  CHECK(storage.EnsureRootDirectory().ok());
  WriteText(directory.path + "/installs.json", ForeignRegistry());
  RuntimeInstallRepository repository(storage, "installs.json", Free);
  CHECK(repository.Load().ok());
  const auto records = repository.Snapshot();
  CHECK(records.size() == 2 && records[0].install_id == "local-0f8fad5b-d9cb-469f-a165-70867728950e" &&
        records[1].install_id == "steam-220");
  CHECK(!repository.Find(kForeignId));
  const auto foreign = repository.ForeignInstalls();
  CHECK(foreign.size() == 1 && foreign[0].install_id == kForeignId && foreign[0].title_id == "FAKE78007" &&
        foreign[0].runtime_number == kForeignNumber && foreign[0].journal_operation_id == "op-itch");
  CHECK((repository.ReservedTitles() == std::vector<std::string>{"FAKE78000", "FAKE78001", "FAKE78007"}));

  // Its install ID, number and title are nobody else's.
  auto same_id = LocalRequest(kLocalB, 0xF0000010u);
  same_id.install_id = kForeignId;
  CHECK(repository.Reserve(same_id).error() == RepositoryError::kConflict);
  CHECK(repository.Reserve(LocalRequest(kLocalB, kForeignNumber)).error() == RepositoryError::kConflict);
  auto steam_number = SteamRequest(220, "/mnt/ext1/playden/games/220");
  steam_number.install_id = "steam-other";
  steam_number.runtime_number = kForeignNumber;
  CHECK(repository.Reserve(steam_number).error() == RepositoryError::kConflict);
  auto only_its_title = LocalRequest(kLocalB, 0xF0000010u);
  only_its_title.kit_title_variants = {"FAKE78007"};
  CHECK(repository.Reserve(only_its_title).error() == RepositoryError::kTitleVariantsExhausted);
  CHECK(repository.RememberNumber(kLocalB, kForeignNumber).error() == RepositoryError::kConflict);
  // The allocator is past it (the file has no next_runtime_number: the records move it on).
  const auto number = repository.RuntimeNumberFor(kLocalB);
  CHECK(number.ok() && number.value() == kForeignNumber + 1);

  // Nothing updates or removes it.
  auto update = records[0];
  update.install_id = kForeignId;
  update.title_id = "FAKE78007";
  update.runtime_number = kForeignNumber;
  update.data_root = std::string("/data/playden/games/") + kForeignId;
  update.game = playden::GameId{};
  CHECK(repository.Update(update).error() == RepositoryError::kNotFound);
  CHECK(repository.UpdateAll({update}).error() == RepositoryError::kNotFound);
  CHECK(repository.EraseAfterUnregister(kForeignId).error() == RepositoryError::kNotFound);
  CHECK(repository.EraseAfterUnregister(kForeignId, {TitleAvailability::kFree, TitleAvailability::kFree}).error() ==
        RepositoryError::kNotFound);
  CHECK(repository.ForeignInstalls().size() == 1);
  CHECK(ReadText(directory.path + "/installs.json").find(kForeignRecord) != std::string::npos);
}

void ForeignRecordsAreWrittenBackUnchanged() {
  TemporaryDirectory directory;
  playden::Storage storage(directory.path);
  CHECK(storage.EnsureRootDirectory().ok());
  const auto path = directory.path + "/installs.json";
  const auto original = ForeignRegistry(kForeignRecord, R"(,"next_runtime_number":4026531846)");
  WriteText(path, original);
  {
    RuntimeInstallRepository repository(storage, "installs.json", Free);
    CHECK(repository.Load().ok() && repository.Save().ok());
    CHECK(ReadText(path) == original);
    // Another game reserved beside it: the record keeps its place in install ID order and its bytes.
    auto request = SteamRequest(440, "/data/playden-games/440");
    CHECK(repository.Reserve(request).ok());
    const auto text = ReadText(path);
    CHECK(text.find(std::string("[") + kForeignRecord + ",") != std::string::npos);
    CHECK(text.find(R"({"install_id":"itch-0f8fad5bd9cb469fa16570867728950e","title_id":"FAKE78007"})") !=
          std::string::npos);
  }
  {
    RuntimeInstallRepository restarted(storage, "installs.json", Free);
    CHECK(restarted.Load().ok() && restarted.Snapshot().size() == 3 && restarted.ForeignInstalls().size() == 1);
  }
  // Escaped text comes back escaped the same way.
  std::string escaped = kForeignRecord;
  const std::string build = R"("build_id":"123")";
  escaped.replace(escaped.find(build), build.size(), R"("build_id":"say \"hi\"\u0001\\ \t")");
  const auto with_escapes = ForeignRegistry(escaped, R"(,"next_runtime_number":4026531846)");
  WriteText(path, with_escapes);
  RuntimeInstallRepository repository(storage, "installs.json", Free);
  CHECK(repository.Load().ok() && repository.Save().ok());
  CHECK(ReadText(path) == with_escapes);
}

void ForeignRecordsStillNeedAnIdentity() {
  TemporaryDirectory directory;
  playden::Storage storage(directory.path);
  CHECK(storage.EnsureRootDirectory().ok());
  const auto path = directory.path + "/installs.json";
  const auto valid = ForeignRegistry();
  const std::string reservation = R"(,{"install_id":"itch-0f8fad5bd9cb469fa16570867728950e","title_id":"FAKE78007"})";
  const std::string foreign_id = R"("install_id":"itch-0f8fad5bd9cb469fa16570867728950e")";
  const auto replace_all = [](std::string text, const std::string& from, const std::string& to) {
    for (auto at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size()))
      text.replace(at, from.size(), to);
    return text;
  };
  const auto edit = [&](const std::string& from, const std::string& to) {
    CHECK(valid.find(from) != std::string::npos);
    auto edited = valid;
    edited.replace(edited.find(from), from.size(), to);
    return edited;
  };
  const std::vector<std::string> refused = {
      edit(reservation, ""),                                                    // no reservation
      edit(R"("app_id":4026531845)", R"("app_id":4026531840)"),                 // the Local game's number
      replace_all(valid, foreign_id, R"("install_id":"local-0f8fad5b-d9cb-469f-a165-70867728950e")"),  // one ID twice
      edit(R"("store":"itch")", R"("store":"Itch!")"),
      edit(R"("store":"itch")", R"("store":"steam")"),
      edit(R"("store":"itch")", R"("store":"itchgamesstore123")"),            // 17 characters: not a store key
      edit(R"("store":"itch","game":"0f8fad5bd9cb469fa16570867728950e")",
           R"("store":"gog","game":"0f8fad5b-d9cb-469f-a165-70867728950e")"),   // an invalid GOG game
      edit(R"("store":"itch","game":"0f8fad5bd9cb469fa16570867728950e")",
           R"("store":"epic","game":"0f8fad5b-d9cb-469f-a165-70867728950e")"),  // an invalid Epic game
      edit(R"("app_id":4026531845)", R"("app_id":4000)"),
      edit(R"("app_id":4026531845)", R"("app_id":4294967295)"),
      edit(R"("app_id":4026531845)", R"("app_id":"4026531845")"),
      edit(R"("title_id":"FAKE78007","app_id")", R"("title_id":"FAKE77031","app_id")"),
      edit(R"("game":"0f8fad5bd9cb469fa16570867728950e")", R"("game":"")"),
      edit(R"("game":"0f8fad5bd9cb469fa16570867728950e")", R"("game":7)"),
      edit(R"("game":"0f8fad5bd9cb469fa16570867728950e",)", ""),
      edit(R"("game":"0f8fad5bd9cb469fa16570867728950e")", "\"game\":\"" + std::string(65, 'a') + "\""),
      edit(R"({"schema_version":1,"install_id":"itch-)", R"({"install_id":"itch-)"),
  };
  for (const auto& text : refused) {
    WriteText(path, text);
    RuntimeInstallRepository repository(storage, "installs.json", Free);
    const auto loaded = repository.Load();
    CHECK(!loaded.ok() && (loaded.error() == RepositoryError::kMalformed || loaded.error() == RepositoryError::kConflict));
    CHECK(!repository.Loaded());
  }
  // A foreign record at another schema is a later format: refused as unsupported, like any record's.
  WriteText(path, edit(R"({"schema_version":1,"install_id":"itch-)", R"({"schema_version":2,"install_id":"itch-)"));
  {
    RuntimeInstallRepository repository(storage, "installs.json", Free);
    CHECK(repository.Load().error() == RepositoryError::kUnsupportedSchema);
  }
  // Two foreign records with one number.
  std::string second = replace_all(kForeignRecord, "0f8fad5bd9cb469fa16570867728950e", "7c9e6679742540de944be07fc1f90ae7");
  second = replace_all(second, "FAKE78007", "FAKE78008");
  auto twice = ForeignRegistry(std::string(kForeignRecord) + "," + second);
  twice.replace(twice.find(reservation) + reservation.size(), 0,
                R"(,{"install_id":"itch-7c9e6679742540de944be07fc1f90ae7","title_id":"FAKE78008"})");
  WriteText(path, twice);
  {
    RuntimeInstallRepository repository(storage, "installs.json", Free);
    CHECK(repository.Load().error() == RepositoryError::kConflict);
  }
  // With its own number it loads.
  twice.replace(twice.rfind(R"("app_id":4026531845)"), 19, R"("app_id":4026531846)");
  WriteText(path, twice);
  RuntimeInstallRepository repository(storage, "installs.json", Free);
  CHECK(repository.Load().ok() && repository.ForeignInstalls().size() == 2);
}

int main() {
  SteamRegistryBytesAreUnchanged();
  GogRecordsLoadAndKeepTheirBytes();
  EpicRecordsLoadAndKeepTheirBytes();
  EaRecordsLoadAndKeepTheirBytes();
  ForeignRecordsLoadAndStayReserved();
  ForeignRecordsAreWrittenBackUnchanged();
  ForeignRecordsStillNeedAnIdentity();
  LocalGamesGetNumbersFromTheReservedRange();
  RuntimeNumbersRefuseOverflowAndDuplicates();
  JournalSyncFailureRequiresReloadBeforeFurtherEffects();
  JournalUpdateSyncFailureReconcilesPublishedState();
  RegistryRejectsSymlinksAndDoesNotTouchOldTemporaryFiles();
  RegistryPublicationRejectsSymlinkDestination();
  ReservationSurvivesRestartAndReinstallReusesIdentity();
  NativeInventoryAndSourceCollisionsAreNeverAllocated();
  AnyTitleRangeAllocatesBeyondTenAndReusesRemovedTitles();
  LegacyDownloadAdoptsWithoutCopyAndRemainsDownloaded();
  StateArtifactsFailureAndJournalRoundTrip();
  MalformedAndUnsupportedFilesDoNotBecomeEmptyRepositories();
  LongLaunchArgumentsRoundTripWithinTheRepositoryBound();
  DescriptorIdentifiersMatchTheNativeGrammar();
  MoreThan128GamesAreReservedAndLoadedAgain();
  EveryTitleCanHoldAGame();
  LaunchPathsUseTheSharedSteamPathContract();
  MovedRecordsRewriteTogetherAndKeepTheirMark();
  std::puts("runtime_game_install_test: all assertions passed");
  return EXIT_SUCCESS;
}
