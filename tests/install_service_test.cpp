#include "steam/install_service.h"
#include "steam/install_volumes.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <mutex>
#include <thread>
#include <unistd.h>
#include "steam_id.h"

using namespace playden;
using namespace playden::steam;
using playden::installs::ApplyAnswer;
using namespace std::chrono_literals;

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

namespace {

class Sessions final : public SessionRepository {
 public:
  std::atomic<bool> present{true};
  Result<std::optional<StoredSession>> Load() const override {
    if (!present) return Result<std::optional<StoredSession>>::Success(std::nullopt);
    return Result<std::optional<StoredSession>>::Success(StoredSession{123, "synthetic", "refresh", "access", {}});
  }
  Result<void> Save(const StoredSession&) const override { return Result<void>::Success(); }
  Result<void> Clear() const override { return Result<void>::Success(); }
};

class Runner final : public SessionInstallRunner {
 public:
  explicit Runner(SessionRepository& sessions) : SessionInstallRunner(sessions) {}
  std::atomic<bool> block{false};
  std::atomic<bool> checking_licenses{false};  // holds the run in the license check
  bool telemetry = false;
  std::uint64_t held = 0;  // bytes the fake install reports on disk
  std::string server;      // DownloadServerName while installing
  std::atomic<int> installs{0};
  std::atomic<int> canceled{0};
  std::atomic<int> unreachable{0};  // this many runs find Steam out of reach
  // An unreachable run first reports its step and what an earlier run kept, as a resumed Epic download does (#1476).
  std::atomic<bool> report_before_unreachable{false};
  std::mutex mutex;
  std::vector<std::string> removed;
  std::vector<std::string> install_roots;
  std::vector<InstallOptions> install_options;
  Result InstallApp(const StoredSession&, std::uint32_t, const std::string& root, const InstallOptions& options,
                    const std::atomic<bool>& cancel,
                 const std::function<void(std::uint64_t, std::uint64_t, std::uint64_t)>& progress,
                 const std::function<void(InstallStep)>& step) override {
    ++installs;
    {
      std::lock_guard<std::mutex> lock(mutex);
      install_roots.push_back(root);
      install_options.push_back(options);
    }
    if (unreachable > 0) {
      --unreachable;
      if (report_before_unreachable) {
        step(InstallStep::kDownloading);
        progress(40, 100, held);
      }
      return {false, false, "Could not reach Steam.", 0, true};
    }
    if (checking_licenses) {
      step(InstallStep::kCheckingLicenses);
      while (checking_licenses) {
        if (cancel) return {false, true, {}, 0};
        std::this_thread::sleep_for(1ms);
      }
      step(InstallStep::kDownloading);
    }
    if (telemetry) { progress(9000000000ull, 10000000000ull, held); progress(9100000000ull, 10000000000ull, held); }
    else progress(10, 100, held);
    while (block) {
      if (cancel) {
        if (telemetry) progress(9200000000ull, 10000000000ull, held); // a late callback after Pause
        ++canceled; return {false, true, {}, 0};
      }
      std::this_thread::sleep_for(1ms);
    }
    std::filesystem::create_directories(root);
    std::ofstream(std::filesystem::path(root) / ".playden-install.json") << "{\"install_bytes\":4096}";
    progress(100, 100, held);
    return {true, false, {}, 4096};
  }
  // Updates: a fake that stages (holding while `block`), reports kApplying, holds while `apply_block`
  // (cancel leaves it putting files in place), then writes a record of 8192 bytes.
  std::atomic<bool> apply_block{false};
  std::atomic<bool> workshop_block{false};
  std::atomic<bool> check_block{false};  // reports the installed files' check (700 of 1000 bytes) and holds there first
  std::atomic<int> updates{0};
  std::atomic<int> finishes{0};
  std::vector<std::string> update_roots;
  std::vector<InstallOptions> update_options;
  std::vector<std::string> discarded;
  static void WriteState(const std::string& root, const char* phase) {
    std::filesystem::create_directories(std::filesystem::path(root) / ".playden-update");
    std::ofstream(std::filesystem::path(root) / ".playden-update" / "update.json")
        << "{\"version\":1,\"phase\":\"" << phase << "\",\"depots\":[],\"branch\":\"public\",\"language\":\"english\"}";
  }
  static Result Finish(const std::string& root) {
    std::ofstream(std::filesystem::path(root) / ".playden-install.json") << "{\"install_bytes\":8192,\"branch\":\"beta\"}";
    std::filesystem::remove_all(std::filesystem::path(root) / ".playden-update");
    return {true, false, {}, 8192};
  }
  Result UpdateApp(const StoredSession&, std::uint32_t, const std::string& root, const InstallOptions& options,
                   const std::atomic<bool>& cancel,
                   const std::function<void(std::uint64_t, std::uint64_t, std::uint64_t)>& progress,
                   const std::function<void(InstallStep)>& step, const std::function<bool()>& may_apply) override {
    ++updates;
    {
      std::lock_guard<std::mutex> lock(mutex);
      update_roots.push_back(root);
      update_options.push_back(options);
    }
    if (options.workshop) {
      // As SteamInstallRunner's Workshop items: the game's folder is never touched. Downloads, asks before an item
      // folder changes, reports downloading again after it, holds while `workshop_block`, then reports nothing installed.
      step(InstallStep::kDownloading);
      progress(10, 100, 0);
      while (block) {
        if (cancel) return {false, true, {}, 0};
        std::this_thread::sleep_for(1ms);
      }
      if (may_apply && !may_apply()) return {false, false, {}, 0, true, kWaitingForGame};
      step(InstallStep::kDownloading);
      while (workshop_block) {
        if (cancel) return {false, true, {}, 0};
        std::this_thread::sleep_for(1ms);
      }
      return {true, false, {}, 0};
    }
    if (check_block) {
      step(InstallStep::kCheckingFiles);
      progress(700, 1000, 0);
      while (check_block) {
        if (cancel) return {false, true, {}, 0};
        std::this_thread::sleep_for(1ms);
      }
    }
    WriteState(root, "staging");
    step(InstallStep::kDownloading);
    progress(10, 100, 0);
    while (block) {
      if (cancel) return {false, true, {}, 0};
      std::this_thread::sleep_for(1ms);
    }
    // As the installer: asked before the game's files change; the game running, the update waits.
    if (may_apply && !may_apply()) return {false, false, {}, 0, true, kWaitingForGame};
    step(InstallStep::kApplying);
    WriteState(root, "replacing");
    while (apply_block) {
      if (cancel) return {false, true, {}, 0};
      std::this_thread::sleep_for(1ms);
    }
    return Finish(root);
  }
  std::optional<Result> FinishUpdate(const std::string& root, const std::atomic<bool>& cancel,
                                     const std::function<void(InstallStep)>& step) override {
    const auto state = playden::installs::ReadUpdateState(root);
    if (!state || state->phase == playden::installs::UpdatePhase::kStaging) return std::nullopt;
    ++finishes;
    step(InstallStep::kApplying);
    while (apply_block) {
      if (cancel) return Result{false, true, {}, 0};
      std::this_thread::sleep_for(1ms);
    }
    return Finish(root);
  }
  std::string DiscardUpdate(const std::string& root) override {
    std::lock_guard<std::mutex> lock(mutex);
    discarded.push_back(root);
    std::filesystem::remove_all(std::filesystem::path(root) / ".playden-update");
    return {};
  }
  std::string DownloadServerName() const override { return server; }
  std::string remove_failure;  // the next removals fail with this, leaving the folder
  std::string Remove(const std::string& root) override {
    std::lock_guard<std::mutex> lock(mutex);
    removed.push_back(root);
    if (!remove_failure.empty()) return remove_failure;
    std::filesystem::remove_all(root);
    return {};
  }
};

template <typename Ready>
void AwaitAt(int line, InstallService& service, Ready ready) {
  const auto deadline = std::chrono::steady_clock::now() + 6s;
  while (std::chrono::steady_clock::now() < deadline) {
    if (ready(service.Snapshot())) return;
    std::this_thread::sleep_for(1ms);
  }
  std::fprintf(stderr, "deadline waiting at line %d\n", line);
  std::exit(1);
}

const InstallJobView* JobOf(const InstallSnapshot& snapshot, GameId id) {
  for (const auto& job : snapshot.jobs) if (job.id == id) return &job;
  return nullptr;
}

bool Installed(const InstallSnapshot& snapshot, GameId id) {
  for (const auto& game : snapshot.installed) if (game.id == id) return true;
  return false;
}

void SpaceAdmission(const std::filesystem::path& root) {
  std::filesystem::create_directories(root);
  Sessions sessions;
  Runner runner(sessions); runner.block = true;
  InstallService service(runner, root.string());
  // No wraparound can turn an impossible estimate into an accepted install.
  service.Install(SteamId(901), std::numeric_limits<std::uint64_t>::max());
  auto snapshot = service.Snapshot();
  CHECK(JobOf(snapshot, SteamId(901)) && JobOf(snapshot, SteamId(901))->state == InstallJobState::kFailed);
  CHECK(runner.installs == 0);
  CHECK(JobOf(snapshot, SteamId(901))->failure.find("space") != std::string::npos);

  const auto space = QueryVolumeSpace(root.string());
  CHECK(space && space->free_bytes > 256ull * 1024 * 1024);
  const auto estimate = space->free_bytes / 4 * 3;
  service.Install(SteamId(902), estimate);
  AwaitAt(__LINE__, service, [&](const InstallSnapshot&) { return runner.installs == 1; });
  service.Install(SteamId(903), estimate);
  snapshot = service.Snapshot();
  CHECK(JobOf(snapshot, SteamId(903)) && JobOf(snapshot, SteamId(903))->state == InstallJobState::kFailed);
  CHECK(runner.installs == 1); // the running job's reservation prevents overcommit
  service.Cancel(SteamId(902));
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return !JobOf(s, SteamId(902)); });
  service.Install(SteamId(904), estimate);
  AwaitAt(__LINE__, service, [&](const InstallSnapshot&) { return runner.installs == 2; });
  service.Cancel(SteamId(904));
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return !JobOf(s, SteamId(904)); });
  // A download that already holds its estimate on the drive reserves nothing more: free space
  // already counts those bytes.
  runner.held = estimate;
  service.Install(SteamId(906), estimate);
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return runner.installs == 3 && JobOf(s, SteamId(906)) && JobOf(s, SteamId(906))->held_bytes == estimate; });
  service.Install(SteamId(907), estimate);
  snapshot = service.Snapshot();
  CHECK(JobOf(snapshot, SteamId(907)) && JobOf(snapshot, SteamId(907))->state != InstallJobState::kFailed);
  // An install can name its own drive; one the service does not know is refused, not redirected.
  service.Install(SteamId(908), std::nullopt, "missing-drive");
  snapshot = service.Snapshot();
  CHECK(JobOf(snapshot, SteamId(908)) && JobOf(snapshot, SteamId(908))->state == InstallJobState::kFailed &&
        JobOf(snapshot, SteamId(908))->volume_id == "missing-drive");
  CHECK(snapshot.default_volume_id != "missing-drive");
  service.Shutdown();
  std::filesystem::remove_all(root);

  // An unreadable destination is not equivalent to infinite (or zero) capacity.
  std::ofstream(root) << "not a directory";
  Runner unavailable_runner(sessions);
  InstallService unavailable(unavailable_runner, (root / "games").string());
  unavailable.Install(SteamId(905));
  snapshot = unavailable.Snapshot();
  CHECK(JobOf(snapshot, SteamId(905)) && JobOf(snapshot, SteamId(905))->state == InstallJobState::kFailed);
  CHECK(JobOf(snapshot, SteamId(905))->failure.find("unavailable") != std::string::npos);
  CHECK(unavailable_runner.installs == 0);
  unavailable.Shutdown();
  std::filesystem::remove(root);
}

void LiveTelemetryDecaysWithoutCallbacks(const std::filesystem::path& root) {
  Sessions sessions;
  Runner runner(sessions); runner.block = true; runner.telemetry = true; runner.server = "Fastly";
  InstallService service(runner, root.string());
  service.Install(SteamId(900));
  AwaitAt(__LINE__, service, [](const InstallSnapshot& snapshot) {
    const auto* job = JobOf(snapshot, SteamId(900));
    return job && job->bytes_per_second && *job->bytes_per_second > 0;
  });
  const auto moving = service.Snapshot();
  const auto* job = JobOf(moving, SteamId(900));
  CHECK(job && *job->bytes_per_second <= 100000000 && job->eta_seconds);
  CHECK(job->done_bytes == 9100000000ull); // only the fresh 100 MB belongs in the rate
  CHECK(job->server_name == "Fastly");  // the runner's download server, with each progress report
  const auto deadline = std::chrono::steady_clock::now() + 9s;
  bool stalled = false;
  while (std::chrono::steady_clock::now() < deadline) {
    const auto snapshot = service.Snapshot();
    const auto* current = JobOf(snapshot, SteamId(900));
    CHECK(current && current->done_bytes == job->done_bytes);
    if (current->bytes_per_second == 0) {
      CHECK(!current->eta_seconds && snapshot.revision > moving.revision);
      stalled = true; break;
    }
    std::this_thread::sleep_for(10ms);
  }
  CHECK(stalled);
  service.Pause(SteamId(900));
  const auto paused = service.Snapshot();
  CHECK(!JobOf(paused, SteamId(900))->bytes_per_second && !JobOf(paused, SteamId(900))->eta_seconds);
  AwaitAt(__LINE__, service, [&](const InstallSnapshot&) { return runner.canceled == 1; });
  CHECK(!JobOf(service.Snapshot(), SteamId(900))->bytes_per_second); // late callback cannot restore it
  CHECK(JobOf(service.Snapshot(), SteamId(900))->server_name.empty());
  service.Resume(SteamId(900));
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& snapshot) {
    const auto* current = JobOf(snapshot, SteamId(900));
    return runner.installs == 2 && current && current->state == InstallJobState::kRunning;
  });
  const auto resumed = service.Snapshot();
  CHECK(!JobOf(resumed, SteamId(900))->bytes_per_second && !JobOf(resumed, SteamId(900))->eta_seconds);
  service.Shutdown();
  std::filesystem::remove_all(root);
}

}  // namespace

// Finished downloads stay listed after the queue for a week, newest first, until dismissed.
void CompletedDownloadsList(const std::filesystem::path& root) {
  constexpr std::int64_t kDay = 24 * 60 * 60;
  const std::int64_t now = 1'800'000'000;
  std::vector<InstalledGame> installed = {
      {SteamId(1), 10, "/g/1", "internal", true, now - 60},
      {SteamId(2), 20, "/g/2", "m2", true, now - 3 * kDay},
      {SteamId(3), 30, "/g/3", "internal", true, now - 8 * kDay},  // older than a week
      {SteamId(4), 40, "/g/4", "internal", true, 0},      // unknown finish time
      {SteamId(5), 50, "/g/5", "internal", true, now - 10},
  };
  auto completed = CompletedDownloads(installed, {}, now);
  CHECK(completed.size() == 3 && completed[0].id == SteamId(5) && completed[1].id == SteamId(1) && completed[2].id == SteamId(2));
  CHECK(completed[2].volume_id == "m2" && completed[2].install_bytes == 20 && completed[2].finished_at == now - 3 * kDay);
  // A dismissal names the finish time: the same game installed again is listed again.
  completed = CompletedDownloads(installed, {{SteamId(5), now - 10}, {SteamId(1), now - 999}}, now);
  CHECK(completed.size() == 2 && completed[0].id == SteamId(1) && completed[1].id == SteamId(2));
  std::vector<InstalledGame> many;
  for (std::uint32_t id = 1; id <= kMaxCompleted + 5; ++id) many.push_back({SteamId(id), 1, "/g", "internal", true, now - id});
  completed = CompletedDownloads(many, {}, now);
  CHECK(completed.size() == kMaxCompleted && completed.front().id == SteamId(1) && completed.back().id == SteamId(kMaxCompleted));

  // The service lists an install as it finishes, keeps dismissals across a restart, and Clear
  // dismisses everything listed.
  std::filesystem::remove_all(root);
  Sessions sessions;
  {
    Runner runner(sessions);
    InstallService service(runner, root.string());
    service.Install(SteamId(70));
    service.Install(SteamId(71));
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { return Installed(s, SteamId(70)) && Installed(s, SteamId(71)); });
    const auto snapshot = service.Snapshot();
    CHECK(snapshot.completed.size() == 2 && snapshot.completed[0].install_bytes == 4096);
    const auto revision = snapshot.revision;
    service.DismissCompleted(SteamId(70));
    const auto dismissed = service.Snapshot();
    CHECK(dismissed.revision > revision);
    CHECK(dismissed.completed.size() == 1 && dismissed.completed[0].id == SteamId(71));
    CHECK(Installed(dismissed, SteamId(70)));
  }
  {
    Runner runner(sessions);
    InstallService restarted(runner, root.string());
    const auto snapshot = restarted.Snapshot();
    CHECK(snapshot.completed.size() == 1 && snapshot.completed[0].id == SteamId(71) && snapshot.completed[0].finished_at > 0);
    restarted.ClearCompleted();
    CHECK(restarted.Snapshot().completed.empty());
    // Uninstalling drops the game's dismissal with it.
    restarted.Uninstall(SteamId(70));
    restarted.DismissCompleted(SteamId(71));
  }
  {
    std::ifstream dismissed(root / ".playden-downloads-dismissed");
    const std::string text((std::istreambuf_iterator<char>(dismissed)), std::istreambuf_iterator<char>());
    CHECK(text.find("71\t") == 0 && text.find("70\t") == std::string::npos);
  }
  std::filesystem::remove_all(root);

  // Clear dismisses every finished download, not only the `kMaxCompleted` the list shows.
  {
    Runner runner(sessions);
    InstallService service(runner, root.string());
    const std::uint32_t count = kMaxCompleted + 3;
    for (std::uint32_t id = 100; id < 100 + count; ++id) service.Install(SteamId(id));
    AwaitAt(__LINE__, service, [count](const InstallSnapshot& s) {
      for (std::uint32_t id = 100; id < 100 + count; ++id)
        if (!Installed(s, SteamId(id))) return false;
      return true;
    });
    CHECK(service.Snapshot().completed.size() == kMaxCompleted);
    service.ClearCompleted();
    CHECK(service.Snapshot().completed.empty());
  }
  std::filesystem::remove_all(root);
}

// A download that cannot reach Steam keeps its place and waits instead of failing; the job behind
// it runs meanwhile.
void UnreachableSteamWaits(const std::filesystem::path& root) {
  std::filesystem::remove_all(root);
  Sessions sessions;
  Runner runner(sessions);
  runner.unreachable = 1;
  InstallService service(runner, root.string());
  service.SetRetryDelays(10s, 60s);
  service.Install(SteamId(80));
  service.Install(SteamId(81));
  AwaitAt(__LINE__, service, [](const InstallSnapshot& s) {
    const auto* job = JobOf(s, SteamId(80));
    return job && job->state == InstallJobState::kQueued && job->failure.find("Waiting to reach Steam") == 0 &&
           Installed(s, SteamId(81));
  });
  CHECK(runner.installs == 2);
  service.Resume(SteamId(80));  // the player's request ends the wait at once
  AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { return Installed(s, SteamId(80)) && s.jobs.empty(); });
  std::filesystem::remove_all(root);
}

int AttemptsAt(Runner& runner, const std::filesystem::path& root);

// A run that reports its step and what an earlier run kept, then can't reach the store, waits longer each time: only
// downloading more than it had starts the wait short again (#1476: a resumed Epic download retried every 30 s for an
// hour while DNS was down).
void UnreachableAfterReportBacksOff(const std::filesystem::path& root) {
  std::filesystem::remove_all(root);
  Sessions sessions;
  Runner runner(sessions);
  runner.unreachable = 1000;
  runner.report_before_unreachable = true;
  InstallService service(runner, root.string());
  service.SetRetryDelays(20ms, 10s);
  service.Install(SteamId(80));
  // Doubling waits (20, 40, 80, 160, 320 ms...) allow about 6 tries in 700 ms; waits that start short each time
  // would allow about 30.
  std::this_thread::sleep_for(700ms);
  const int tries = AttemptsAt(runner, root / "80");
  CHECK(tries >= 3 && tries <= 8);
  CHECK(JobOf(service.Snapshot(), SteamId(80)) != nullptr);
  runner.unreachable = 0;
  service.Resume(SteamId(80));
  AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { return Installed(s, SteamId(80)); });
  std::filesystem::remove_all(root);
}

int AttemptsAt(Runner& runner, const std::filesystem::path& root) {
  std::lock_guard<std::mutex> lock(runner.mutex);
  return static_cast<int>(std::count(runner.install_roots.begin(), runner.install_roots.end(), root.string()));
}

// Installs another store's games; holds them while `block` is set.
class LocalRunner final : public InstallRunner {
 public:
  std::atomic<bool> block{false};
  std::atomic<bool> ignore_cancel{false};  // the run finishes whatever a cancel says (it came too late)
  std::mutex mutex;
  std::vector<GameId> installed;
  std::vector<std::string> removed;
  std::vector<GameId> forgotten;
  Result Install(const GameId& id, const std::string& root, const InstallOptions&, const std::atomic<bool>& cancel,
                 const std::function<void(std::uint64_t, std::uint64_t, std::uint64_t)>& progress,
                 const std::function<void(InstallStep)>&) override {
    while (block) {
      if (cancel && !ignore_cancel) return {false, true, {}, 0};
      std::this_thread::sleep_for(1ms);
    }
    std::filesystem::create_directories(root);
    std::ofstream(std::filesystem::path(root) / ".playden-install.json") << "{\"install_bytes\":7}";
    progress(7, 7, 0);
    std::lock_guard<std::mutex> lock(mutex);
    installed.push_back(id);
    return {true, false, {}, 7};
  }
  std::string Remove(const std::string& root) override {
    std::lock_guard<std::mutex> lock(mutex);
    removed.push_back(root);
    std::filesystem::remove_all(root);
    return {};
  }
  void Forget(const GameId& id) override {
    std::lock_guard<std::mutex> lock(mutex);
    forgotten.push_back(id);
  }
};

// A cancel that arrives while the run finishes comes too late: the run's install stays, and
// nothing is removed (a copy may already have deleted its source). An uninstall of a game whose
// folder is missing deletes nothing but tells its runner to forget it.
void LateCancelKeepsTheInstall(const std::filesystem::path& root) {
  const auto local = GameId::Local("0f8fad5b-d9cb-469f-a165-70867728950e");
  std::filesystem::remove_all(root);
  {
    Sessions sessions;
    Runner steam(sessions);
    LocalRunner imports;
    imports.block = true;
    imports.ignore_cancel = true;
    InstallService service({{Store::kSteam, &steam}, {Store::kLocal, &imports}},
                           {{InstallService::kPrimaryVolumeId, "Console storage", root.string(), true}});
    service.Install(local, 7);
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) {
      const auto* job = JobOf(s, local);
      return job && job->state == InstallJobState::kRunning;
    });
    service.Cancel(local);
    imports.block = false;
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return Installed(s, local) && s.jobs.empty(); });
    {
      std::lock_guard<std::mutex> lock(imports.mutex);
      CHECK(imports.removed.empty() && imports.installed.size() == 1);
    }
    CHECK(std::filesystem::exists(root / ToKey(local) / ".playden-install.json"));
  }
  // Its folder goes missing while Playden is closed: listed unavailable, then uninstalled.
  std::filesystem::remove_all(root / ToKey(local));
  {
    Sessions sessions;
    Runner steam(sessions);
    LocalRunner imports;
    InstallService service({{Store::kSteam, &steam}, {Store::kLocal, &imports}},
                           {{InstallService::kPrimaryVolumeId, "Console storage", root.string(), true}});
    const auto listed = service.Snapshot();
    CHECK(listed.installed.size() == 1 && listed.installed[0].id == local && !listed.installed[0].available);
    service.Uninstall(local);
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) {
      std::lock_guard<std::mutex> lock(imports.mutex);
      return !Installed(s, local) && imports.forgotten.size() == 1;
    });
    std::lock_guard<std::mutex> lock(imports.mutex);
    CHECK(imports.forgotten[0] == local && imports.removed.empty());
  }
  std::filesystem::remove_all(root);
}

// Jobs waiting to try again never hold up the queue: another store's job behind a Steam job that
// waits for the sign-in runs, two waiting Steam jobs both keep trying, and a waiting job can be
// canceled, paused and resumed.
// More than 256 installed games (#1408): all of them, and the download queued behind them, come back after a restart.
void HundredsOfGamesKeepTheQueue(const std::filesystem::path& root) {
  std::filesystem::remove_all(root);
  std::filesystem::create_directories(root);
  constexpr std::uint32_t kGames = 1000;
  {
    std::ofstream registry(root / ".playden-games");
    for (std::uint32_t app = 1; app <= kGames; ++app) registry << 1000000 + app << "\tinternal\t100\n";
    registry << "80\tinternal\t0\tpaused\n";
  }
  for (int start = 0; start < 2; ++start) {
    Sessions sessions;
    Runner runner(sessions);
    InstallService service(runner, root.string());
    const auto snapshot = service.Snapshot();
    CHECK(snapshot.installed.size() == kGames + start);
    const auto* job = JobOf(snapshot, SteamId(80));
    CHECK(job && job->state == InstallJobState::kPaused);
    // One more game: the service writes the registry itself, for the second start.
    service.Install(SteamId(81 + start));
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return Installed(s, SteamId(81 + start)); });
    service.Shutdown();
  }
  std::filesystem::remove_all(root);
}

void WaitingJobsDontBlockTheQueue(const std::filesystem::path& root) {
  const auto local = GameId::Local("0f8fad5b-d9cb-469f-a165-70867728950e");
  {
    std::filesystem::remove_all(root);
    Sessions sessions;
    sessions.present = false;
    Runner steam(sessions);
    LocalRunner imports;
    InstallService service({{Store::kSteam, &steam}, {Store::kLocal, &imports}},
                           {{InstallService::kPrimaryVolumeId, "Console storage", root.string(), true}});
    service.Install(SteamId(80));
    service.Install(local);
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) {
      const auto* job = JobOf(s, SteamId(80));
      return Installed(s, local) && job && job->state == InstallJobState::kQueued &&
             job->failure == "Waiting for the Steam sign-in.";
    });
    CHECK(steam.installs == 0 && std::filesystem::exists(root / ToKey(local) / ".playden-install.json"));
    // The Local game's removal goes to its own runner.
    service.Uninstall(local);
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return !Installed(s, local); });
    for (auto deadline = std::chrono::steady_clock::now() + 6s;; std::this_thread::sleep_for(1ms)) {
      std::lock_guard<std::mutex> lock(imports.mutex);
      if (!imports.removed.empty()) { CHECK(imports.removed[0] == (root / ToKey(local)).string()); break; }
      CHECK(std::chrono::steady_clock::now() < deadline);
    }
    {
      std::lock_guard<std::mutex> lock(steam.mutex);
      CHECK(steam.removed.empty());
    }
    // Signed in: the waiting job carries on by itself after its wait.
    service.SetRetryDelays(5ms, 20ms);
    sessions.present = true;
    service.Resume(SteamId(80));
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { return Installed(s, SteamId(80)); });
  }
  {
    // Two Steam jobs out of reach both keep trying, each after its own wait, and finish by themselves.
    std::filesystem::remove_all(root);
    Sessions sessions;
    Runner runner(sessions);
    runner.unreachable = 1000;
    InstallService service(runner, root.string());
    service.SetRetryDelays(5ms, 40ms);
    service.Install(SteamId(80));
    service.Install(SteamId(81));
    for (auto deadline = std::chrono::steady_clock::now() + 6s;
         AttemptsAt(runner, root / "80") < 3 || AttemptsAt(runner, root / "81") < 3; std::this_thread::sleep_for(1ms))
      CHECK(std::chrono::steady_clock::now() < deadline);
    runner.unreachable = 0;
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { return Installed(s, SteamId(80)) && Installed(s, SteamId(81)); });
  }
  {
    // Other requests don't cut a wait short; Pause keeps a waiting job off the worker, Resume tries it
    // at once, and Cancel takes it out of the queue.
    std::filesystem::remove_all(root);
    Sessions sessions;
    Runner runner(sessions);
    runner.unreachable = 1000;
    InstallService service(runner, root.string());
    service.SetRetryDelays(30s, 60s);
    service.Install(SteamId(80));
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) {
      const auto* job = JobOf(s, SteamId(80));
      return job && job->state == InstallJobState::kQueued && !job->failure.empty();
    });
    service.Install(SteamId(81));
    service.Install(SteamId(82));
    AwaitAt(__LINE__, service, [&](const InstallSnapshot&) { return AttemptsAt(runner, root / "82") == 1; });
    CHECK(AttemptsAt(runner, root / "80") == 1 && AttemptsAt(runner, root / "81") == 1);
    service.Pause(SteamId(80));
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) {
      const auto* job = JobOf(s, SteamId(80));
      return job && job->state == InstallJobState::kPaused && job->failure.empty();
    });
    service.Cancel(SteamId(81));
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { return !JobOf(s, SteamId(81)); });
    runner.unreachable = 0;
    std::this_thread::sleep_for(50ms);
    CHECK(AttemptsAt(runner, root / "80") == 1 && JobOf(service.Snapshot(), SteamId(80))->state == InstallJobState::kPaused);
    service.Resume(SteamId(80));
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { return Installed(s, SteamId(80)); });
    CHECK(AttemptsAt(runner, root / "81") == 1 && JobOf(service.Snapshot(), SteamId(82)));
    service.Cancel(SteamId(82));
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { return s.jobs.empty(); });
  }
  std::filesystem::remove_all(root);
}

// A Steam sign-in ends the wait of Steam jobs waiting for one (their next try may be a minute away);
// another store's waiting jobs keep theirs.
void SignInEndsSteamWait(const std::filesystem::path& root) {
  std::filesystem::remove_all(root);
  Sessions sessions;
  sessions.present = false;
  Runner steam(sessions);
  InstallService service({{Store::kSteam, &steam}},
                         {{InstallService::kPrimaryVolumeId, "Console storage", root.string(), true}});
  service.SetRetryDelays(60s, 60s);
  service.Install(SteamId(80));
  AwaitAt(__LINE__, service, [](const InstallSnapshot& s) {
    const auto* job = JobOf(s, SteamId(80));
    return job && job->state == InstallJobState::kQueued && job->failure == "Waiting for the Steam sign-in.";
  });
  sessions.present = true;
  service.RetryWaiting(Store::kLocal);  // not Steam's: the wait goes on
  std::this_thread::sleep_for(50ms);
  CHECK(steam.installs == 0 && !Installed(service.Snapshot(), SteamId(80)));
  const auto started = std::chrono::steady_clock::now();
  service.RetryWaiting(Store::kSteam);
  AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { return Installed(s, SteamId(80)) && s.jobs.empty(); });
  CHECK(std::chrono::steady_clock::now() - started < 10s && steam.installs == 1);
  std::filesystem::remove_all(root);
}

// A GOG game's runner as far as the queue sees it: it waits for a sign-in while `signed_out`, and holds while `block`.
class GogRunner final : public playden::installs::InstallRunner {
 public:
  std::atomic<bool> signed_out{false};
  std::atomic<bool> block{false};
  std::atomic<int> installs{0};
  Result Install(const GameId&, const std::string& root, const InstallOptions&, const std::atomic<bool>& cancel,
                 const std::function<void(std::uint64_t, std::uint64_t, std::uint64_t)>& progress,
                 const std::function<void(InstallStep)>& step) override {
    ++installs;
    step(InstallStep::kDownloading);
    if (signed_out) return {false, false, {}, 0, true, "Downloads paused · Sign in to GOG"};
    std::filesystem::create_directories(std::filesystem::path(root) / ".playden-download");
    progress(10, 100, 0);
    while (block) {
      if (cancel) return {false, true, {}, 0};
      std::this_thread::sleep_for(1ms);
    }
    std::filesystem::remove_all(std::filesystem::path(root) / ".playden-download");
    std::ofstream(std::filesystem::path(root) / ".playden-install.json") << "{\"install_bytes\":2048,\"store\":\"gog\"}";
    progress(100, 100, 0);
    return {true, false, {}, 2048};
  }
  std::string Remove(const std::string& root) override {
    std::filesystem::remove_all(root);
    return {};
  }
  // Updates: it records the options, holds while `block` (staging) or `apply_block` (past staging), then finishes.
  std::atomic<bool> apply_block{false};
  std::atomic<int> updates{0};
  std::mutex mutex;
  std::vector<InstallOptions> update_options;
  Result Update(const GameId&, const std::string& root, const InstallOptions& options, const std::atomic<bool>& cancel,
                const std::function<void(std::uint64_t, std::uint64_t, std::uint64_t)>&,
                const std::function<void(InstallStep)>& step, const std::function<bool()>&) override {
    ++updates;
    {
      std::lock_guard<std::mutex> lock(mutex);
      update_options.push_back(options);
    }
    const auto state = playden::installs::ReadUpdateState(root);
    const bool applying = state && state->phase != playden::installs::UpdatePhase::kStaging;
    step(applying ? InstallStep::kApplying : InstallStep::kDownloading);
    while (applying ? apply_block.load() : block.load()) {
      if (cancel && !applying) return {false, true, {}, 0};
      std::this_thread::sleep_for(1ms);
    }
    std::filesystem::remove_all(std::filesystem::path(root) / ".playden-update");
    return {true, false, {}, 4096};
  }
  std::string DiscardUpdate(const std::string& root) override {
    std::filesystem::remove_all(std::filesystem::path(root) / ".playden-update");
    return {};
  }
};

std::uint64_t InstalledBytes(const InstallSnapshot& snapshot, GameId id);

// An installed GOG game at <root>/gog-1900000001 with its record (the Steam language `language`), listed in the
// registry.
void WriteInstalledGog(const std::filesystem::path& root, const std::string& language) {
  const auto folder = root / "gog-1900000001";
  std::filesystem::create_directories(folder);
  playden::installs::GogRecord record;
  record.build_id = "1000000000000000101";
  record.products = {1900000001};
  record.language = "de-DE";
  record.meta_id = std::string(32, 'a');
  std::ofstream(folder / ".playden-install.json")
      << playden::installs::FormatGogInstallRecord(GameId::Gog(1900000001), 5555, 3, language, record,
                                                   {{"bin/Game.exe", "", "", "Synthetic Game"}});
  std::ofstream(root / ".playden-games") << "gog-1900000001\tinternal\t5555\n";
}

// Update() of an installed GOG game queues an update with its record's language; it runs on GOG's runner.
void GogUpdateUsesTheRecordLanguage(const std::filesystem::path& root) {
  std::filesystem::remove_all(root);
  WriteInstalledGog(root, "german");
  const auto game = GameId::Gog(1900000001);
  GogRunner gog;
  gog.block = true;
  InstallService service({{Store::kGog, &gog}}, {{InstallService::kPrimaryVolumeId, "Console storage", root.string(), true}});
  CHECK(service.Update(game).empty());
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) {
    const auto* job = JobOf(s, game);
    return job && job->kind == InstallJobKind::kUpdate && job->state == InstallJobState::kRunning;
  });
  {
    std::lock_guard<std::mutex> lock(gog.mutex);
    CHECK(gog.update_options.size() == 1 && gog.update_options[0].language == "german");
  }
  CHECK(!service.Locked(game) && gog.installs == 0);
  gog.block = false;
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return !JobOf(s, game) && InstalledBytes(s, game) == 4096; });
  std::filesystem::remove_all(root);
}

// At start a GOG game whose update.json says replacing comes back as an update job, locked until it finishes.
void GogUpdateAtReplacingRestoresLocked(const std::filesystem::path& root) {
  std::filesystem::remove_all(root);
  WriteInstalledGog(root, "english");
  const auto game = GameId::Gog(1900000001);
  std::filesystem::create_directories(root / "gog-1900000001" / ".playden-update");
  playden::installs::UpdateState state;
  state.phase = playden::installs::UpdatePhase::kReplacing;
  std::ofstream(root / "gog-1900000001" / ".playden-update" / "update.json") << playden::installs::FormatUpdateState(state);
  GogRunner gog;
  gog.apply_block = true;
  InstallService service({{Store::kGog, &gog}}, {{InstallService::kPrimaryVolumeId, "Console storage", root.string(), true}});
  {
    const auto snapshot = service.Snapshot();
    const auto* job = JobOf(snapshot, game);
    CHECK(job && job->kind == InstallJobKind::kUpdate && job->locked && Installed(snapshot, game));
    CHECK(service.Locked(game));
  }
  AwaitAt(__LINE__, service, [&](const InstallSnapshot&) { return gog.updates == 1; });
  CHECK(service.Locked(game));
  gog.apply_block = false;
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return !JobOf(s, game) && InstalledBytes(s, game) == 4096; });
  CHECK(!service.Locked(game) && gog.installs == 0);
  std::filesystem::remove_all(root);
}

// A GOG job is in the registry like any other: one paused (or running) when Playden stopped comes back paused (or
// queued, carrying on by itself) under its gog-<id> folder.
void GogJobSurvivesARestart(const std::filesystem::path& root) {
  std::filesystem::remove_all(root);
  const auto game = GameId::Gog(1900000001);
  const std::vector<InstallVolume> volumes{{InstallService::kPrimaryVolumeId, "Console storage", root.string(), true}};
  GogRunner gog;
  gog.block = true;
  {
    InstallService service({{Store::kGog, &gog}}, volumes);
    service.Install(game);
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) {
      const auto* job = JobOf(s, game);
      return job && job->state == InstallJobState::kRunning;
    });
    service.Pause(game);
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) {
      const auto* job = JobOf(s, game);
      return job && job->state == InstallJobState::kPaused;
    });
  }
  CHECK(std::filesystem::exists(root / "gog-1900000001" / ".playden-download"));
  {
    std::ifstream registry(root / ".playden-games");
    const std::string text{std::istreambuf_iterator<char>(registry), {}};
    CHECK(text.find("gog-1900000001\tinternal\t0\tpaused") != std::string::npos);
  }
  {
    InstallService service({{Store::kGog, &gog}}, volumes);
    const auto snapshot = service.Snapshot();
    const auto* job = JobOf(snapshot, game);
    CHECK(job && job->state == InstallJobState::kPaused && job->failure == "Interrupted. Resume to continue.");
    CHECK(gog.installs == 1);
    // Running when Playden stops: it carries on by itself at the next start.
    service.Resume(game);
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) {
      const auto* running = JobOf(s, game);
      return running && running->state == InstallJobState::kRunning;
    });
  }
  {
    InstallService service({{Store::kGog, &gog}}, volumes);
    gog.block = false;
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return Installed(s, game) && s.jobs.empty(); });
    CHECK(gog.installs == 3);
    CHECK(service.RootFor(game) == (root / "gog-1900000001").string());
  }
  std::filesystem::remove_all(root);
}

// A GOG sign-in wakes GOG's waiting jobs only: Steam's keep waiting for Steam.
void GogSignInWakesOnlyGogJobs(const std::filesystem::path& root) {
  std::filesystem::remove_all(root);
  Sessions sessions;
  sessions.present = false;
  Runner steam(sessions);
  GogRunner gog;
  gog.signed_out = true;
  const auto game = GameId::Gog(1900000001);
  InstallService service({{Store::kSteam, &steam}, {Store::kGog, &gog}},
                         {{InstallService::kPrimaryVolumeId, "Console storage", root.string(), true}});
  service.SetRetryDelays(60s, 60s);
  service.Install(SteamId(80));
  service.Install(game);
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) {
    const auto* steam_job = JobOf(s, SteamId(80));
    const auto* gog_job = JobOf(s, game);
    return steam_job && steam_job->failure == "Waiting for the Steam sign-in." && gog_job &&
           gog_job->state == InstallJobState::kQueued && gog_job->failure == "Downloads paused · Sign in to GOG";
  });
  CHECK(gog.installs == 1 && steam.installs == 0);
  sessions.present = true;  // Steam could go on now, but only its own sign-in says so
  gog.signed_out = false;
  service.RetryWaiting(Store::kGog);
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return Installed(s, game) && !JobOf(s, game); });
  std::this_thread::sleep_for(50ms);
  CHECK(gog.installs == 2 && steam.installs == 0);
  const auto snapshot = service.Snapshot();
  const auto* steam_job = JobOf(snapshot, SteamId(80));
  CHECK(steam_job && steam_job->failure == "Waiting for the Steam sign-in." && !Installed(snapshot, SteamId(80)));
  std::filesystem::remove_all(root);
}

// The gog-store line off: no GOG runner. An installed GOG game stays listed with its record, and its registry line
// survives the registry's next save.
void GogGameStaysWithoutItsRunner(const std::filesystem::path& root) {
  std::filesystem::remove_all(root);
  const auto folder = root / "gog-1900000001";
  std::filesystem::create_directories(folder);
  {
    playden::installs::GogRecord record;
    record.build_id = "1000000000000000101";
    record.products = {1900000001};
    record.language = "en-US";
    record.meta_id = std::string(32, 'a');
    std::ofstream(folder / ".playden-install.json")
        << playden::installs::FormatGogInstallRecord(GameId::Gog(1900000001), 5555, 3, "english", record,
                                                     {{"bin/Game.exe", "", "", "Synthetic Game"}});
    std::ofstream(root / ".playden-games") << "gog-1900000001\tinternal\t5555\n";
  }
  Sessions sessions;
  Runner steam(sessions);
  {
    InstallService service({{Store::kSteam, &steam}},
                           {{InstallService::kPrimaryVolumeId, "Console storage", root.string(), true}});
    const auto snapshot = service.Snapshot();
    const auto game = std::find_if(snapshot.installed.begin(), snapshot.installed.end(),
                                   [](const InstalledGame& entry) { return entry.id == GameId::Gog(1900000001); });
    CHECK(game != snapshot.installed.end() && game->available && game->install_bytes == 5555);
    CHECK(game->record && game->record->gog && game->record->launches.size() == 1);
    // A Steam install saves the registry: the GOG line stays.
    service.Install(SteamId(70));
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { return Installed(s, SteamId(70)) && s.jobs.empty(); });
    // Without a runner nothing deletes it: an uninstall lists it again with a failure.
    service.Uninstall(GameId::Gog(1900000001));
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) {
      return Installed(s, GameId::Gog(1900000001)) && s.uninstalling.empty();
    });
    const auto failures = service.TakeRemovalFailures();
    CHECK(failures.size() == 1 && failures[0].id == GameId::Gog(1900000001));
  }
  std::ifstream registry(root / ".playden-games");
  const std::string text{std::istreambuf_iterator<char>(registry), {}};
  CHECK(text.find("gog-1900000001\tinternal\t5555") != std::string::npos);
  CHECK(std::filesystem::exists(folder / ".playden-install.json"));
  std::filesystem::remove_all(root);
}

// A running job reports its step, so a slow license check can show before the download starts (issue #47).
void RunningJobReportsItsStep(const std::filesystem::path& root) {
  std::filesystem::remove_all(root);
  Sessions sessions;
  Runner runner(sessions);
  runner.checking_licenses = true;
  InstallService service(runner, root.string());
  const auto before = std::chrono::steady_clock::now();
  service.Install(SteamId(70));
  AwaitAt(__LINE__, service, [](const InstallSnapshot& s) {
    const auto* job = JobOf(s, SteamId(70));
    return job && job->step == InstallStep::kCheckingLicenses;
  });
  const auto checking = service.Snapshot();
  CHECK(JobOf(checking, SteamId(70))->state == InstallJobState::kRunning && JobOf(checking, SteamId(70))->step_since >= before);
  runner.checking_licenses = false;
  AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { return Installed(s, SteamId(70)); });
  std::filesystem::remove_all(root);
}

// A folder check that names a problem fails the download before the runner starts; an empty answer proceeds.
void FolderCheckGuardsDownloadStart(const std::filesystem::path& root) {
  std::filesystem::remove_all(root);
  Sessions sessions;
  Runner runner(sessions);
  InstallService service(runner, root.string());
  std::mutex mutex;
  std::string answer = "The folder /games is not writable.";
  std::string checked;
  service.SetFolderCheck([&](const std::string& games_root) {
    std::lock_guard<std::mutex> lock(mutex);
    checked = games_root;
    return answer;
  });
  service.Install(SteamId(90));
  AwaitAt(__LINE__, service, [](const InstallSnapshot& s) {
    const auto* job = JobOf(s, SteamId(90));
    return job && job->state == InstallJobState::kFailed;
  });
  CHECK(JobOf(service.Snapshot(), SteamId(90))->failure == "The folder /games is not writable.");
  CHECK(runner.installs == 0);
  {
    std::lock_guard<std::mutex> lock(mutex);
    CHECK(checked == root.string());
    answer.clear();
  }
  service.Install(SteamId(91));
  AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { return Installed(s, SteamId(91)); });
  CHECK(runner.installs == 1);
  std::filesystem::remove_all(root);
}

bool Uninstalling(const InstallSnapshot& snapshot, GameId id) {
  return std::find(snapshot.uninstalling.begin(), snapshot.uninstalling.end(), id) != snapshot.uninstalling.end();
}

void InstalledGameFolder(const std::filesystem::path& root) {
  std::filesystem::create_directories(root / "bin");
  std::ofstream(root / ".playden-install.json") << "{\"install_bytes\":4096}";
  std::ofstream(root / "bin/game.exe") << "game";
}

// Uninstalling deletes the game's folder on any drive, prepared or not, even while a long
// download runs; an uninstall Playden stopped carries on at the next start, and one whose files
// could not be deleted lists the game again and says why.
void UninstallDeletesFilesWhileDownloading(const std::filesystem::path& base) {
  std::filesystem::remove_all(base);
  const auto primary = base / "data";
  const auto m2 = base / "ext1";
  for (const auto id : {11, 12, 13}) InstalledGameFolder(primary / std::to_string(id));
  InstalledGameFolder(m2 / "21");
  std::filesystem::create_directories(primary);
  std::ofstream(primary / ".playden-games") << "11\tinternal\t4096\n12\tinternal\t4096\n13\tinternal\t4096\n21\tm2\t4096\n";
  const std::vector<InstallVolume> volumes{{"internal", "Console storage", primary.string(), true},
                                           {"m2", "M.2 SSD", m2.string(), true}};
  Sessions sessions;
  {
    Runner runner(sessions);
    runner.block = true;
    InstallService service(runner, volumes);
    service.Install(SteamId(30));
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) {
      const auto* job = JobOf(s, SteamId(30));
      return job && job->state == InstallJobState::kRunning;
    });
    // The download is still running: the folders go now, on console storage and on the M.2 drive.
    service.Uninstall(SteamId(11));
    service.Uninstall(SteamId(21));
    CHECK(!Installed(service.Snapshot(), SteamId(11)) && !Installed(service.Snapshot(), SteamId(21)));
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) {
      return !Uninstalling(s, SteamId(11)) && !Uninstalling(s, SteamId(21)) && !std::filesystem::exists(primary / "11") &&
             !std::filesystem::exists(m2 / "21");
    });
    CHECK(runner.block);
    // The download stepped back into the queue and carried on.
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) {
      const auto* job = JobOf(s, SteamId(30));
      return runner.installs >= 2 && job && job->state == InstallJobState::kRunning;
    });

    // Files that cannot be deleted: the game is listed again and the reason is reported once.
    {
      std::lock_guard<std::mutex> lock(runner.mutex);
      runner.remove_failure = "Some of the game's files could not be deleted (Permission denied).";
    }
    service.Uninstall(SteamId(12));
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { return Installed(s, SteamId(12)) && !Uninstalling(s, SteamId(12)); });
    auto failures = service.TakeRemovalFailures();
    CHECK(failures.size() == 1 && failures[0].id == SteamId(12) && failures[0].reason.find("Permission denied") != std::string::npos);
    CHECK(service.TakeRemovalFailures().empty());
    CHECK(std::filesystem::exists(primary / "12/.playden-install.json"));
    // Uninstalling it again tries again.
    {
      std::lock_guard<std::mutex> lock(runner.mutex);
      runner.remove_failure.clear();
    }
    service.Uninstall(SteamId(12));
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) {
      return !Installed(s, SteamId(12)) && !Uninstalling(s, SteamId(12)) && !std::filesystem::exists(primary / "12");
    });
    CHECK(service.TakeRemovalFailures().empty());
    runner.block = false;
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { return Installed(s, SteamId(30)); });
  }
  {
    // Playden stopped before the folder was gone: the registry still names the uninstall, so the
    // next start deletes the folder instead of forgetting it.
    std::ofstream(primary / ".playden-games") << "13\tinternal\t4096\tremoving\n30\tinternal\t4096\n22\tusb0\t4096\tremoving\n"
                                              << "local-3bb51844-7741-4ff2-a345-cdcc1e62a872\tusb0\t4096\tremoving\n";
    Runner runner(sessions);
    InstallService service(runner, volumes);
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) {
      return !Uninstalling(s, SteamId(13)) && !std::filesystem::exists(primary / "13");
    });
    const auto snapshot = service.Snapshot();
    CHECK(!Installed(snapshot, SteamId(13)) && Installed(snapshot, SteamId(30)));
    // One on a drive that is not connected waits for the drive, and the game cannot be installed meanwhile.
    CHECK(Uninstalling(snapshot, SteamId(22)) && !Installed(snapshot, SteamId(22)));
    service.Install(SteamId(22));
    CHECK(!JobOf(service.Snapshot(), SteamId(22)));
  }
  {
    std::ifstream registry(primary / ".playden-games");
    const std::string text((std::istreambuf_iterator<char>(registry)), std::istreambuf_iterator<char>());
    CHECK(text.find("13\t") == std::string::npos && text.find("22\tusb0\t4096\tremoving") != std::string::npos);
    // An imported game's key is kept as it was.
    CHECK(text.find("local-3bb51844-7741-4ff2-a345-cdcc1e62a872\tusb0\t4096\tremoving") != std::string::npos);
  }
  std::filesystem::remove_all(base);
}

// Install records: version 1 reads as the public branch in English with the game owning every depot.
void InstallRecordsParse(const std::filesystem::path& root) {
  using playden::installs::InstalledRecord;
  using playden::installs::ParseInstallRecord;
  using playden::installs::RecordedDepot;
  const auto v1 = ParseInstallRecord(
      "{\"version\":1,\"app_id\":220,\"install_bytes\":5000000000,\"files\":3,\"depots\":[{\"id\":221,"
      "\"manifest\":\"1234567890123456789\"},{\"id\":222,\"manifest\":\"18446744073709551615\"}]}\n");
  CHECK(v1 && v1->version == 1 && v1->app_id == 220 && v1->install_bytes == 5000000000ull);
  CHECK(v1->branch == "public" && v1->language == "english");
  CHECK((v1->depots == std::vector<RecordedDepot>{{221, 1234567890123456789ull, 220, 220},
                                                  {222, 18446744073709551615ull, 220, 220}}));
  const auto v2 = ParseInstallRecord(
      "{\"version\":2,\"app_id\":220,\"install_bytes\":10,\"files\":1,\"branch\":\"beta\",\"language\":\"german\","
      "\"future\":{\"nested\":[1,2]},\"depots\":[{\"id\":221,\"manifest\":\"5\",\"owner\":220,\"source\":220,\"x\":true},"
      "{\"id\":330,\"manifest\":\"6\",\"owner\":330,\"source\":330}]}");
  CHECK(v2 && v2->version == 2 && v2->branch == "beta" && v2->language == "german");
  CHECK((v2->depots == std::vector<RecordedDepot>{{221, 5, 220, 220}, {330, 6, 330, 330}}));
  // An imported game's copy and the test fakes' records: no version, no depots.
  const auto copy = ParseInstallRecord("{\"version\":1,\"app_id\":4026531841,\"store\":\"local\",\"game\":\"x\",\"install_bytes\":7}");
  CHECK(copy && copy->app_id == 4026531841u && copy->depots.empty() && copy->install_bytes == 7);
  const auto bare = ParseInstallRecord("{}");
  CHECK(bare && *bare == InstalledRecord{});
  CHECK(!ParseInstallRecord(""));
  CHECK(!ParseInstallRecord("[1]"));
  CHECK(!ParseInstallRecord("{\"install_bytes\":"));
  CHECK(!ParseInstallRecord("{\"depots\":[{\"manifest\":\"5\"}]}"));
  // A Steam v2 record reads no GOG fields.
  CHECK(!v2->gog && v2->launches.empty());

  // A GOG record round-trips: its build, products and launches come back as written.
  using playden::installs::FormatGogInstallRecord;
  using playden::installs::GogRecord;
  using playden::installs::RecordedLaunch;
  GogRecord gog;
  gog.build_id = "50000000000000002";
  gog.products = {1900000001ull, 1900000002ull, 18446744073709551615ull};
  gog.language = "en-US";
  gog.meta_id = "0123456789abcdef0123456789abcdef";
  const std::vector<RecordedLaunch> launches = {
      {"SyntheticLauncher.exe", "", "", "Synthetic Game"},
      {"bin/game.exe", "-windowed \"a b\"", "bin", "Quoted \"name\" \\ and\ttab"},
  };
  const auto gog_text =
      FormatGogInstallRecord(playden::GameId::Gog(1900000001), 123456789, 42, "english", gog, launches);
  CHECK(gog_text.rfind("{\"version\":2,\"app_id\":0,\"store\":\"gog\",\"game\":\"1900000001\",\"install_bytes\":123456789,", 0) == 0);
  const auto gog_read = ParseInstallRecord(gog_text);
  CHECK(gog_read && gog_read->version == 2 && gog_read->app_id == 0 && gog_read->install_bytes == 123456789);
  CHECK(gog_read->branch == "public" && gog_read->language == "english" && gog_read->depots.empty());
  CHECK(!playden::installs::HoldsDlc(*gog_read));
  CHECK(gog_read->gog && *gog_read->gog == gog && gog_read->launches == launches);
  // A malformed launch entry is skipped, and the rest of the record still reads.
  const auto skipped = ParseInstallRecord(
      "{\"version\":2,\"app_id\":0,\"install_bytes\":9,\"launches\":[{\"executable\":\"a.exe\"},7,"
      "{\"executable\":\"\"},{\"executable\":\"b.exe\",\"arguments\":3},{\"arguments\":\"x\"},"
      "{\"executable\":\"c.exe\",\"label\":\"C\"}]}");
  CHECK(skipped && skipped->install_bytes == 9 &&
        (skipped->launches == std::vector<RecordedLaunch>{{"a.exe", "", "", ""}, {"c.exe", "", "", "C"}}));
  // A malformed gog object is left out, never the record.
  for (const char* bad : {"\"gog\":7", "\"gog\":{\"products\":[\"1\"]}", "\"gog\":{\"build_id\":\"1\",\"products\":[\"01\"]}",
                          "\"gog\":{\"build_id\":\"1\",\"products\":[\"1\"],\"generation\":3}",
                          "\"gog\":{\"build_id\":\"1\",\"products\":[\"1\"],\"meta\":\"xyz\"}"}) {
    const auto read = ParseInstallRecord(std::string("{\"install_bytes\":5,") + bad + "}");
    CHECK(read && read->install_bytes == 5 && !read->gog);
  }
  // A record without DLC turned off has no "excluded" key: byte for byte what earlier builds wrote.
  CHECK(gog_text.find("excluded") == std::string::npos);
  CHECK(gog_text.find("\"meta\":\"0123456789abcdef0123456789abcdef\"},\"launches\":[") != std::string::npos);
  // The DLC turned off round-trip, written sorted and once each, never the base game.
  {
    GogRecord off = gog;
    off.products = {1900000001ull};
    off.excluded = {1900000003ull, 1900000002ull, 1900000003ull, 1900000001ull};
    const auto text = FormatGogInstallRecord(playden::GameId::Gog(1900000001), 5, 1, "english", off, {});
    CHECK(text.find("\"meta\":\"0123456789abcdef0123456789abcdef\",\"excluded\":[\"1900000002\",\"1900000003\"]},") !=
          std::string::npos);
    const auto read = ParseInstallRecord(text);
    CHECK(read && read->gog && (read->gog->excluded == std::vector<std::uint64_t>{1900000002ull, 1900000003ull}));
    off.excluded = {1900000002ull, 1900000003ull};
    CHECK(*read->gog == off);
    // Numbers read too; an empty list reads as none.
    const auto numbers = ParseInstallRecord(
        "{\"gog\":{\"build_id\":\"1\",\"products\":[\"5\"],\"excluded\":[7,\"6\",7,5]}}");
    CHECK(numbers && numbers->gog && (numbers->gog->excluded == std::vector<std::uint64_t>{6, 7}));
    const auto none = ParseInstallRecord("{\"gog\":{\"build_id\":\"1\",\"products\":[\"5\"],\"excluded\":[]}}");
    CHECK(none && none->gog && none->gog->excluded.empty());
  }
  // A malformed "excluded" leaves the gog object out, never the record; so do more than 1024 entries.
  for (const char* bad : {"\"excluded\":[\"01\"]", "\"excluded\":[-1]", "\"excluded\":[{}]", "\"excluded\":[\"0\"]",
                          "\"excluded\":[\"x\"]", "\"excluded\":\"1900000002\"", "\"excluded\":{}"}) {
    const auto read = ParseInstallRecord(
        std::string("{\"install_bytes\":5,\"gog\":{\"build_id\":\"1\",\"products\":[\"1\"],") + bad + "}}");
    CHECK(read && read->install_bytes == 5 && !read->gog);
  }
  {
    std::string many = "{\"install_bytes\":5,\"gog\":{\"build_id\":\"1\",\"products\":[\"1\"],\"excluded\":[";
    for (int index = 0; index < 1025; ++index)
      many += std::string(index ? "," : "") + "\"" + std::to_string(index + 2) + "\"";
    const auto over = ParseInstallRecord(many + "]}}");
    CHECK(over && over->install_bytes == 5 && !over->gog);
    many = "{\"install_bytes\":5,\"gog\":{\"build_id\":\"1\",\"products\":[\"1\"],\"excluded\":[";
    for (int index = 0; index < 1024; ++index)
      many += std::string(index ? "," : "") + "\"" + std::to_string(index + 2) + "\"";
    const auto full = ParseInstallRecord(many + "]}}");
    CHECK(full && full->gog && full->gog->excluded.size() == 1024);
    // The writer keeps to the cap, so its record always reads.
    GogRecord capped = gog;
    for (std::uint64_t id = 2; id < 1200; ++id) capped.excluded.push_back(id);
    const auto capped_read =
        ParseInstallRecord(FormatGogInstallRecord(playden::GameId::Gog(1900000001), 5, 1, "english", capped, {}));
    CHECK(capped_read && capped_read->gog && capped_read->gog->excluded.size() == 1024);
  }
  // Launch strings over 4096 bytes are left out, and at most 32 are read.
  {
    std::string many = "{\"launches\":[";
    for (int index = 0; index < 40; ++index) many += std::string(index ? "," : "") + "{\"executable\":\"x.exe\"}";
    many += ",{\"executable\":\"" + std::string(4097, 'a') + "\"}]}";
    const auto read = ParseInstallRecord(many);
    CHECK(read && read->launches.size() == 32);
    const auto too_long = ParseInstallRecord("{\"launches\":[{\"executable\":\"" + std::string(4097, 'a') + "\"}]}");
    CHECK(too_long && too_long->launches.empty());
  }

  // Scan reads each installed game's record into the installed view.
  std::filesystem::remove_all(root);
  std::filesystem::create_directories(root / "220");
  std::filesystem::create_directories(root / "230");
  std::ofstream(root / "220" / ".playden-install.json")
      << "{\"version\":2,\"app_id\":220,\"install_bytes\":10,\"branch\":\"beta\",\"language\":\"german\","
         "\"depots\":[{\"id\":221,\"manifest\":\"5\",\"owner\":220,\"source\":220}]}";
  std::ofstream(root / "230" / ".playden-install.json") << "not json";
  // A GOG record with 32 long launches: install_bytes still sits in the first 4096 bytes.
  std::vector<RecordedLaunch> long_launches;
  for (int index = 0; index < 32; ++index)
    long_launches.push_back({"bin/" + std::string(200, 'p') + std::to_string(index) + ".exe", std::string(3000, 'a'),
                             "bin", std::string(120, 'l')});
  const auto long_text =
      FormatGogInstallRecord(playden::GameId::Gog(1900000001), 987654321, 3, "english", gog, long_launches);
  CHECK(long_text.size() > 64 * 1024 && long_text.find("\"install_bytes\":987654321,") < 4096 - 32);
  const auto long_read = ParseInstallRecord(long_text);
  CHECK(long_read && long_read->launches == long_launches && long_read->gog == gog);
  std::filesystem::create_directories(root / "gog-1900000001");
  std::ofstream(root / "gog-1900000001" / ".playden-install.json") << long_text;
  std::ofstream(root / ".playden-games") << "220\tinternal\t10\n230\tinternal\t20\ngog-1900000001\tinternal\t30\n";
  Sessions sessions;
  Runner runner(sessions);
  InstallService service(runner, root.string());
  auto snapshot = service.Snapshot();
  const auto game = [&snapshot](GameId id) -> const InstalledGame* {
    for (const auto& entry : snapshot.installed)
      if (entry.id == id) return &entry;
    return nullptr;
  };
  CHECK(game(SteamId(220)) && game(SteamId(220))->record && game(SteamId(220))->record->branch == "beta" &&
        game(SteamId(220))->record->language == "german" &&
        (game(SteamId(220))->record->depots == std::vector<RecordedDepot>{{221, 5, 220, 220}}));
  // A record that doesn't read still lists the game (by its bytes, as before), without a record.
  CHECK(game(SteamId(230)) && !game(SteamId(230))->record);
  const auto* gog_game = game(playden::GameId::Gog(1900000001));
  CHECK(gog_game && gog_game->install_bytes == 987654321 && gog_game->record && gog_game->record->gog == gog &&
        gog_game->record->launches.size() == 32);
  // A finished install has its record at once.
  service.Install(SteamId(240));
  AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { return Installed(s, SteamId(240)); });
  snapshot = service.Snapshot();
  CHECK(game(SteamId(240)) && game(SteamId(240))->record && game(SteamId(240))->record->install_bytes == 4096 &&
        game(SteamId(240))->record->language == "english");
  service.Shutdown();
  std::filesystem::remove_all(root);
}

// A registry a crash left zero-filled names no game (#907): the log says so, and each game whose PS5 title starts
// it from its Playden folder comes back with Recover, which saves the registry again.
void DamagedRegistryRecoversFromTitles(const std::filesystem::path& root) {
  std::filesystem::remove_all(root);
  InstalledGameFolder(root / "310");
  InstalledGameFolder(root / "320");
  std::filesystem::create_directories(root / "330");  // a download that never finished: no install record
  InstalledGameFolder(root / "340");
  Runner::WriteState((root / "340").string(), "replacing");  // an update putting its files in place
  { std::ofstream(root / ".playden-games") << std::string(512, '\0'); }
  Sessions sessions;
  Runner runner(sessions);
  std::vector<std::string> lines;
  std::mutex lines_mutex;
  const auto log = [&](const std::string& line) {
    std::lock_guard<std::mutex> lock(lines_mutex);
    lines.push_back(line);
  };
  const auto logged = [&](const std::string& text) {
    std::lock_guard<std::mutex> lock(lines_mutex);
    return std::any_of(lines.begin(), lines.end(), [&](const std::string& line) { return line == text; });
  };
  {
    InstallService service(runner, root.string());
    service.SetLog(log);
    CHECK(logged("registry games=0 skipped=1"));
    CHECK(service.Snapshot().installed.empty());
    // 320's title starts it from another folder, 330 has no install record, and an invalid game or an empty
    // folder names nothing: only 310 is listed, with one registry save.
    runner.apply_block = true;
    CHECK(service.Recover({{SteamId(310), (root / "310").string()},
                           {SteamId(320), (root / "elsewhere" / "320").string()},
                           {SteamId(330), (root / "330").string()},
                           {GameId{}, (root / "310").string()},
                           {SteamId(320), ""}}) == 1);
    CHECK(logged("registry recovered game=310 volume=internal"));
    // An update on disk comes back with its game, locked as at a normal start: the game can't run until it ends.
    CHECK(service.Recover({{SteamId(340), (root / "340").string()}}) == 1);
    CHECK(logged("registry recovered game=340 volume=internal update=1"));
    CHECK(service.Locked(SteamId(340)));
    {
      const auto recovered = service.Snapshot();
      const auto* job = JobOf(recovered, SteamId(340));
      CHECK(Installed(recovered, SteamId(340)) && job && job->kind == InstallJobKind::kUpdate && job->locked);
    }
    runner.apply_block = false;
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { return s.jobs.empty(); });
    auto snapshot = service.Snapshot();
    CHECK(Installed(snapshot, SteamId(310)) && snapshot.installed.front().install_bytes == 4096 &&
          snapshot.installed.front().record);
    CHECK(service.Recover({{SteamId(310), (root / "310").string()}}) == 0);  // already listed
    CHECK(!Installed(service.Snapshot(), SteamId(320)) && !Installed(service.Snapshot(), SteamId(330)));
    // Files gone while the PS5 title stays (#1167): 350's folder is not there. 310 and 340 are listed, 320's title
    // names another folder, 330's folder is there without its install record, 370's has the game's files without it,
    // and 360's can't be checked: none of those is gone.
    std::filesystem::create_directories(root / "360");
    std::ofstream(root / "360" / ".playden-install.json") << "{}";
    std::filesystem::create_directories(root / "370" / "bin");
    std::ofstream(root / "370" / "bin" / "game.exe") << "game";
    std::filesystem::permissions(root, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    CHECK((service.Gone({{SteamId(310), (root / "310").string()},
                         {SteamId(320), (root / "elsewhere" / "320").string()},
                         {SteamId(330), (root / "330").string()},
                         {SteamId(340), (root / "340").string()},
                         {SteamId(350), (root / "350").string()},
                         {SteamId(360), (root / "360").string()},
                         {GameId{}, (root / "350").string()},
                         {SteamId(350), ""}}).empty()));  // the games root can't be searched: nothing is certain
    std::filesystem::permissions(root, std::filesystem::perms::owner_all);
    CHECK((service.Gone({{SteamId(310), (root / "310").string()},
                         {SteamId(320), (root / "elsewhere" / "320").string()},
                         {SteamId(330), (root / "330").string()},
                         {SteamId(340), (root / "340").string()},
                         {SteamId(350), (root / "350").string()},
                         {SteamId(370), (root / "370").string()},
                         {GameId{}, (root / "350").string()},
                         {SteamId(350), ""}}) == std::vector<GameId>{SteamId(350)}));
    std::filesystem::remove_all(root / "360");
    std::filesystem::remove_all(root / "370");
    service.Shutdown();
  }
  {
    std::lock_guard<std::mutex> lock(lines_mutex);
    lines.clear();
  }
  {
    // Saved: the next start lists it from the registry.
    InstallService service(runner, root.string());
    service.SetLog(log);
    CHECK(logged("registry games=2 skipped=0"));
    CHECK(Installed(service.Snapshot(), SteamId(310)) && Installed(service.Snapshot(), SteamId(340)) &&
          !Installed(service.Snapshot(), SteamId(320)));
    service.Shutdown();
  }
  // 310's folder goes while Playden is closed (#1167): the registry lists it as unavailable, and with its drive
  // connected and its folder not there it is gone. Uninstalling it forgets it without touching another folder.
  std::filesystem::remove_all(root / "310");
  {
    InstallService service(runner, root.string());
    const auto listed = service.Snapshot();
    const auto game = std::find_if(listed.installed.begin(), listed.installed.end(),
                                   [](const InstalledGame& entry) { return entry.id == SteamId(310); });
    CHECK(game != listed.installed.end() && !game->available);
    CHECK((service.Gone({{SteamId(310), (root / "310").string()}, {SteamId(340), (root / "340").string()}}) ==
           std::vector<GameId>{SteamId(310)}));
    service.Uninstall(SteamId(310));
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { return !Installed(s, SteamId(310)); });
    CHECK(Installed(service.Snapshot(), SteamId(340)) && std::filesystem::exists(root / "340" / ".playden-install.json"));
    service.Shutdown();
  }
  std::filesystem::remove(root / ".playden-games");
  {
    InstallService service(runner, root.string());
    service.SetLog(log);
    CHECK(logged("registry missing"));
    service.Shutdown();
  }
  std::filesystem::remove_all(root);
}

// The install sheet's choices reach the runner, and a job keeps them in the registry across a restart.
void InstallOptionsReachTheRunner(const std::filesystem::path& root) {
  std::filesystem::remove_all(root);
  Sessions sessions;
  Runner runner(sessions);
  const auto options_at = [&runner](const std::filesystem::path& game) {
    std::lock_guard<std::mutex> lock(runner.mutex);
    std::optional<InstallOptions> found;
    for (std::size_t index = 0; index < runner.install_roots.size(); ++index)
      if (runner.install_roots[index] == game.string()) found = runner.install_options[index];
    return found;
  };
  {
    InstallService service(runner, root.string());
    runner.block = true;
    service.Install(SteamId(900), std::nullopt, {}, {"german", "beta"});
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { auto* job = JobOf(s, SteamId(900)); return job && job->state == InstallJobState::kRunning; });
    CHECK(options_at(root / "900") == (InstallOptions{"german", "beta"}));
    service.Install(SteamId(901));
    service.Install(SteamId(902), std::nullopt, {}, {"french", {}});
    service.Pause(SteamId(902));
    // Values the registry can't hold are dropped: the defaults apply.
    service.Install(SteamId(903), std::nullopt, {}, {"bad value", "a\tb"});
    // DLC turned off, kept sorted; hundreds of them still fit a registry line.
    service.Install(SteamId(906), std::nullopt, {}, {{}, {}, SteamIds({30, 10, 20, 10, 0})});
    // What the job was asked with, which its drive reserves, also comes back.
    service.Install(SteamId(909), 4096);
    service.Pause(SteamId(909));
    std::vector<GameId> many;
    for (std::uint32_t dlc = 0; dlc < 900; ++dlc) many.push_back(SteamId(4000000000u + dlc));
    service.Install(SteamId(907), std::nullopt, {}, {{}, {}, many});
  }
  {
    std::ifstream registry(root / ".playden-games");
    const std::string text((std::istreambuf_iterator<char>(registry)), std::istreambuf_iterator<char>());
    const auto line_of = [&](const std::string& id) {
      const auto at = text.find(id + "\t");
      return at == std::string::npos ? std::string() : text.substr(at, text.find('\n', at) - at);
    };
    CHECK(line_of("900") == "900\tinternal\t0\tlang=german\tbranch=beta");
    CHECK(line_of("901") == "901\tinternal\t0");
    CHECK(line_of("902") == "902\tinternal\t0\tpaused\tlang=french");
    CHECK(line_of("903") == "903\tinternal\t0");
    CHECK(line_of("906") == "906\tinternal\t0\tnodlc=10,20,30");
    CHECK(line_of("909") == "909\tinternal\t0\tpaused\test=4096");
  }
  // Fields after the bytes come in any order, unknown ones are skipped, and bad values are dropped.
  {
    std::ofstream registry(root / ".playden-games", std::ios::app);
    registry << "904\tinternal\t0\tbranch=public\tfuture=1\tlang=spanish\tpaused\n"
             << "905\tinternal\t0\tlang=\x01x\n"
             << "908\tinternal\t0\tnodlc=7,bad,,9\n";
  }
  runner.block = false;
  InstallService again(runner, root.string());
  AwaitAt(__LINE__, again, [](const InstallSnapshot& s) {
    return Installed(s, SteamId(900)) && Installed(s, SteamId(901)) && Installed(s, SteamId(903)) && Installed(s, SteamId(905)) &&
           Installed(s, SteamId(906)) && Installed(s, SteamId(907)) && Installed(s, SteamId(908));
  });
  CHECK(options_at(root / "906") == (InstallOptions{{}, {}, SteamIds({10, 20, 30})}));
  CHECK(options_at(root / "907") && options_at(root / "907")->excluded_dlc.size() == 900);
  CHECK(options_at(root / "908") == (InstallOptions{{}, {}, SteamIds({7, 9})}));
  CHECK(options_at(root / "900") == (InstallOptions{"german", "beta"}));
  CHECK(options_at(root / "901") == InstallOptions{});
  CHECK(options_at(root / "903") == InstallOptions{});
  CHECK(options_at(root / "905") == InstallOptions{});
  const auto paused = again.Snapshot();
  CHECK(JobOf(paused, SteamId(909)) && JobOf(paused, SteamId(909))->estimated_bytes == std::optional<std::uint64_t>(4096));
  CHECK(JobOf(paused, SteamId(902)) && JobOf(paused, SteamId(902))->state == InstallJobState::kPaused);
  CHECK(JobOf(paused, SteamId(904)) && JobOf(paused, SteamId(904))->state == InstallJobState::kPaused);
  again.Resume(SteamId(902));
  again.Resume(SteamId(904));
  AwaitAt(__LINE__, again, [](const InstallSnapshot& s) { return Installed(s, SteamId(902)) && Installed(s, SteamId(904)); });
  CHECK(options_at(root / "902") == (InstallOptions{"french", {}}));
  CHECK(options_at(root / "904") == (InstallOptions{"spanish", "public"}));
  again.Shutdown();
  std::filesystem::remove_all(root);
}


std::string ReadText(const std::filesystem::path& path) {
  std::ifstream in(path);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::string RegistryLine(const std::filesystem::path& root, const std::string& key) {
  const auto text = ReadText(root / ".playden-games");
  const auto at = text.find(key + "\t");
  return at == std::string::npos ? std::string() : text.substr(at, text.find('\n', at) - at);
}

std::uint64_t InstalledBytes(const InstallSnapshot& snapshot, GameId id) {
  for (const auto& game : snapshot.installed) if (game.id == id) return game.install_bytes;
  return 0;
}

// The check of the installed files has counts of its own: none of it is a download, so there is no speed and a pause
// keeps no download counts, and the download that follows starts from its own.
void AnUpdatesCheckCountsApart(const std::filesystem::path& root) {
  std::filesystem::remove_all(root);
  Sessions sessions;
  Runner runner(sessions);
  InstallService service(runner, root.string());
  const auto game = SteamId(701);
  service.Install(game);
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return Installed(s, game) && !JobOf(s, game); });
  runner.check_block = true;
  runner.block = true;
  CHECK(service.Update(game).empty());
  const auto checking = [&](const InstallSnapshot& s) {
    const auto* job = JobOf(s, game);
    return job && job->step == InstallStep::kCheckingFiles && job->check_bytes == 1000;
  };
  AwaitAt(__LINE__, service, checking);
  auto snapshot = service.Snapshot();
  const auto* job = JobOf(snapshot, game);
  CHECK(job->checked_bytes == 700 && job->done_bytes == 0 && job->total_bytes == 0 && !job->bytes_per_second && !job->locked);
  service.Pause(game);
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return JobOf(s, game)->state == InstallJobState::kPaused; });
  snapshot = service.Snapshot();
  CHECK(JobOf(snapshot, game)->done_bytes == 0 && JobOf(snapshot, game)->total_bytes == 0);
  service.Resume(game);
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return runner.updates == 2 && checking(s); });
  runner.check_block = false;
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return JobOf(s, game)->total_bytes == 100; });
  CHECK(JobOf(service.Snapshot(), game)->done_bytes == 10);
  runner.block = false;
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return !JobOf(s, game); });
}

// An update keeps the game installed and playable while it downloads; once it puts files in place the
// game is locked, Pause and Cancel do nothing, and it finishes with the new record.
void UpdatesAnInstalledGame(const std::filesystem::path& root) {
  std::filesystem::remove_all(root);
  Sessions sessions;
  Runner runner(sessions);
  InstallService service(runner, root.string());
  const auto game = SteamId(700);
  // Not installed: nothing to update, and the answer says why.
  CHECK(service.Update(game) == "The game is not installed.");
  CHECK(!JobOf(service.Snapshot(), game));
  service.Install(game);
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return Installed(s, game) && !JobOf(s, game); });
  std::ofstream(root / "700" / ".playden-install.json")
      << "{\"version\":2,\"install_bytes\":4096,\"branch\":\"beta\",\"language\":\"german\"}";
  // The record is read again at the next scan; Adopt-free: restart the service to read it.
  service.Shutdown();
  InstallService again(runner, root.string());
  runner.block = true;
  runner.apply_block = true;
  CHECK(again.Update(game).empty());
  CHECK(again.Update(game) == "The game is already in the Queue.");
  AwaitAt(__LINE__, again, [&](const InstallSnapshot& s) {
    const auto* job = JobOf(s, game);
    return job && job->state == InstallJobState::kRunning && job->step == InstallStep::kDownloading && runner.updates == 1;
  });
  auto snapshot = again.Snapshot();
  CHECK(JobOf(snapshot, game)->kind == InstallJobKind::kUpdate && !JobOf(snapshot, game)->locked);
  CHECK(Installed(snapshot, game) && !again.Locked(game));
  {
    std::lock_guard<std::mutex> lock(runner.mutex);
    // The record's branch and language, as nothing else was chosen.
    CHECK(runner.update_options.back() == (InstallOptions{"german", "beta"}));
    CHECK(runner.update_roots.back() == (root / "700").string());
  }
  // A second update or an install of the same game is refused while the job is there.
  again.Update(game, {"french", {}});
  again.Install(game);
  CHECK(again.Snapshot().jobs.size() == 1);
  CHECK(RegistryLine(root, "700") == "700\tinternal\t4096\tupdate\tlang=german\tbranch=beta");
  runner.block = false;
  AwaitAt(__LINE__, again, [&](const InstallSnapshot&) { return again.Locked(game); });
  snapshot = again.Snapshot();
  CHECK(JobOf(snapshot, game)->locked && JobOf(snapshot, game)->step == InstallStep::kApplying && Installed(snapshot, game));
  again.Pause(game);
  again.Cancel(game);
  snapshot = again.Snapshot();
  CHECK(JobOf(snapshot, game) && JobOf(snapshot, game)->state == InstallJobState::kRunning);
  runner.apply_block = false;
  AwaitAt(__LINE__, again, [&](const InstallSnapshot& s) { return !JobOf(s, game); });
  snapshot = again.Snapshot();
  CHECK(Installed(snapshot, game) && InstalledBytes(snapshot, game) == 8192 && !again.Locked(game));
  for (const auto& entry : snapshot.installed)
    if (entry.id == game) CHECK(entry.record && entry.record->branch == "beta" && entry.finished_at > 0);
  CHECK(std::count_if(snapshot.installed.begin(), snapshot.installed.end(), [&](const InstalledGame& g) { return g.id == game; }) == 1);
  // Its finished entry says what the update downloaded, not the game's size.
  const auto finished = std::find_if(snapshot.completed.begin(), snapshot.completed.end(),
                                     [&](const playden::installs::CompletedDownload& entry) { return entry.id == game; });
  CHECK(finished != snapshot.completed.end() && finished->update_bytes == 10 && finished->install_bytes == 8192);
  CHECK(RegistryLine(root, "700") == "700\tinternal\t8192");
  {
    std::lock_guard<std::mutex> lock(runner.mutex);
    CHECK(runner.removed.empty() && runner.discarded.empty());
  }
  // Chosen options win over the record's; empty ones keep it.
  runner.block = true;
  again.Update(game, {"french", {}});
  AwaitAt(__LINE__, again, [&](const InstallSnapshot&) { return runner.updates == 2; });
  {
    std::lock_guard<std::mutex> lock(runner.mutex);
    CHECK(runner.update_options.back() == (InstallOptions{"french", "beta"}));
  }
  // Cancel while downloading deletes only the update's downloads.
  again.Cancel(game);
  AwaitAt(__LINE__, again, [&](const InstallSnapshot& s) {
    std::lock_guard<std::mutex> lock(runner.mutex);
    return !JobOf(s, game) && !runner.discarded.empty();
  });
  snapshot = again.Snapshot();
  CHECK(Installed(snapshot, game) && std::filesystem::exists(root / "700" / ".playden-install.json"));
  CHECK(!std::filesystem::exists(root / "700" / ".playden-update"));
  {
    std::lock_guard<std::mutex> lock(runner.mutex);
    CHECK(runner.removed.empty() && runner.discarded.back() == (root / "700").string());
  }
  // Cancel of a queued (not running) update: the same.
  again.Pause(game);
  again.Update(game);
  again.Pause(game);
  CHECK(JobOf(again.Snapshot(), game) && JobOf(again.Snapshot(), game)->state == InstallJobState::kPaused);
  CHECK(RegistryLine(root, "700") == "700\tinternal\t8192\tupdate\tpaused\tlang=english\tbranch=beta");
  again.Cancel(game);
  AwaitAt(__LINE__, again, [&](const InstallSnapshot& s) {
    std::lock_guard<std::mutex> lock(runner.mutex);
    return !JobOf(s, game) && runner.discarded.size() == 2;
  });
  CHECK(Installed(again.Snapshot(), game));
  // Uninstall during an update: the update goes and the game's folder is deleted.
  again.Update(game);
  AwaitAt(__LINE__, again, [&](const InstallSnapshot& s) { auto* job = JobOf(s, game); return job && job->state == InstallJobState::kRunning; });
  again.Uninstall(game);
  AwaitAt(__LINE__, again, [&](const InstallSnapshot& s) {
    return !JobOf(s, game) && !Installed(s, game) && s.uninstalling.empty();
  });
  {
    std::lock_guard<std::mutex> lock(runner.mutex);
    CHECK(runner.removed.size() == 1 && runner.removed[0] == (root / "700").string());
  }
  CHECK(!std::filesystem::exists(root / "700") && RegistryLine(root, "700").empty());
  runner.block = false;
  again.Shutdown();
  std::filesystem::remove_all(root);
}

// Manage DLC: an update with the whole DLC choice. Turning every DLC on leaves nothing out, so only the flag says the
// choice replaces the record's; it reaches the runner with the record's branch and language, and a change Playden stopped
// keeps it across a restart, also with nothing left out.
// A Workshop items job (#856) is the game's update in the Queue but leaves the game as it is: its record, size, install
// time and registry line, and it isn't listed as updated. The choice it carries survives a restart.
void WorkshopJobLeavesTheGame(const std::filesystem::path& root) {
  std::filesystem::remove_all(root);
  Sessions sessions;
  Runner runner(sessions);
  const auto game = SteamId(720);
  {
    InstallService service(runner, root.string());
    service.Install(game);
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return Installed(s, game) && !JobOf(s, game); });
  }
  const std::string record = "{\"version\":2,\"install_bytes\":4096,\"branch\":\"public\",\"language\":\"german\",\"excluded_dlc\":[721]}";
  std::ofstream(root / "720" / ".playden-install.json") << record;
  const auto record_text = [&root] {
    std::ifstream in(root / "720" / ".playden-install.json");
    return std::string(std::istreambuf_iterator<char>(in), {});
  };
  std::int64_t finished_at = 0;
  runner.block = true;
  {
    InstallService service(runner, root.string());
    for (const auto& installed : service.Snapshot().installed)
      if (installed.id == game) finished_at = installed.finished_at;
    CHECK(service.SyncWorkshop(SteamId(721), std::vector<std::uint64_t>{}) == "The game is not installed.");
    // More items turned off than the bottle's choice keeps: refused with a sentence, never cut (the IDs cut would
    // download). Repeats and zeros don't count toward it.
    std::vector<std::uint64_t> too_many, at_cap{0, 1};
    for (std::uint64_t item = 1; item <= 1001; ++item) too_many.push_back(item);
    for (std::uint64_t item = 1; item <= 1000; ++item) at_cap.push_back(item);
    CHECK(service.SyncWorkshop(game, too_many) == "Playden can keep at most 1,000 Workshop items turned off.");
    CHECK(!JobOf(service.Snapshot(), game) && runner.updates == 0);
    CHECK(service.SyncWorkshop(game, at_cap).empty());
    AwaitAt(__LINE__, service, [&](const InstallSnapshot&) { return runner.updates == 1; });
    {
      std::lock_guard<std::mutex> lock(runner.mutex);
      CHECK(runner.update_options.back().workshop_off && runner.update_options.back().workshop_off->size() == 1000);
    }
    service.Cancel(game);
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return !JobOf(s, game); });
    runner.updates = 0;
    CHECK(service.SyncWorkshop(game, std::vector<std::uint64_t>{9, 3, 3, 0}).empty());
    CHECK(service.SyncWorkshop(game) == "The game is already in the Queue.");
    AwaitAt(__LINE__, service, [&](const InstallSnapshot&) { return runner.updates == 1; });
    {
      std::lock_guard<std::mutex> lock(runner.mutex);
      const auto& asked = runner.update_options.back();
      CHECK(asked.workshop && asked.workshop_off == (std::vector<std::uint64_t>{3, 9}));
      CHECK(asked.excluded_dlc.empty() && !asked.dlc_choice);
    }
    const auto running = service.Snapshot();
    const auto* job = JobOf(running, game);
    CHECK(job && job->kind == InstallJobKind::kUpdate && job->workshop_change && !job->dlc_change);
    CHECK(job && !job->estimated_bytes);  // the items go to the bottle: nothing reserved on the game's drive
    CHECK(RegistryLine(root, "720") == "720\tinternal\t4096\tupdate\tlang=german\tbranch=public\tworkshop\twsoff=3,9");
    // Playden closes while it downloads: the job and its choice wait in the registry.
  }
  runner.workshop_block = true;
  {
    InstallService service(runner, root.string());
    std::atomic<int> asked{0};
    std::atomic<bool> locked_when_asked{false};
    service.SetApplyGate([&](GameId id) {
      locked_when_asked = service.Locked(id);
      ++asked;
      return ApplyAnswer::kApply;
    });
    AwaitAt(__LINE__, service, [&](const InstallSnapshot&) { return runner.updates == 2; });
    {
      const auto restored = service.Snapshot();
      const auto* job = JobOf(restored, game);
      CHECK(job && job->workshop_change && !job->locked);
      std::lock_guard<std::mutex> lock(runner.mutex);
      CHECK(runner.update_options.back().workshop &&
            runner.update_options.back().workshop_off == (std::vector<std::uint64_t>{3, 9}));
    }
    runner.block = false;
    // Held only while the item folder changes: the step after it lets the game run again.
    AwaitAt(__LINE__, service, [&](const InstallSnapshot&) { return asked == 1; });
    CHECK(locked_when_asked);
    AwaitAt(__LINE__, service, [&](const InstallSnapshot&) { return !service.Locked(game); });
    CHECK(JobOf(service.Snapshot(), game));
    runner.workshop_block = false;
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return !JobOf(s, game); });
    const auto done = service.Snapshot();
    const auto installed = std::find_if(done.installed.begin(), done.installed.end(),
                                        [&](const playden::installs::InstalledGame& entry) { return entry.id == game; });
    CHECK(installed != done.installed.end() && installed->install_bytes == 4096 && !installed->updated &&
          installed->update_bytes == 0 && installed->finished_at == finished_at);
    CHECK(installed != done.installed.end() && installed->record && installed->record->language == "german" &&
          installed->record->excluded_dlc == std::vector<std::uint32_t>{721});
    CHECK(std::none_of(done.completed.begin(), done.completed.end(),
                       [&](const playden::installs::CompletedDownload& entry) { return entry.id == game && entry.updated; }));
    CHECK(record_text() == record && !std::filesystem::exists(root / "720" / ".playden-update"));
    CHECK(RegistryLine(root, "720") == "720\tinternal\t4096");
  }
  {
    // Still installed after a restart. Without a choice the saved one holds: no "wsoff=". A Workshop job canceled
    // deletes nothing of the game.
    InstallService again(runner, root.string());
    CHECK(Installed(again.Snapshot(), game) && !JobOf(again.Snapshot(), game));
    runner.block = true;
    CHECK(again.SyncWorkshop(game).empty());
    AwaitAt(__LINE__, again, [&](const InstallSnapshot&) { return runner.updates == 3; });
    CHECK(RegistryLine(root, "720") == "720\tinternal\t4096\tupdate\tlang=german\tbranch=public\tworkshop");
    {
      std::lock_guard<std::mutex> lock(runner.mutex);
      CHECK(runner.update_options.back().workshop && !runner.update_options.back().workshop_off);
    }
    again.Cancel(game);
    AwaitAt(__LINE__, again, [&](const InstallSnapshot& s) { return !JobOf(s, game); });
    runner.block = false;
    CHECK(Installed(again.Snapshot(), game) && record_text() == record);
    std::lock_guard<std::mutex> lock(runner.mutex);
    CHECK(runner.discarded.empty());
  }
  {
    // The game runs: the job waits for it to close, and the game stays playable meanwhile.
    InstallService service(runner, root.string());
    service.SetRetryDelays(20ms, 30s);
    std::atomic<bool> running{true};
    service.SetApplyGate([&](GameId) { return running.load() ? ApplyAnswer::kGameRunning : ApplyAnswer::kApply; });
    CHECK(service.SyncWorkshop(game, std::vector<std::uint64_t>{}).empty());
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) {
      const auto* job = JobOf(s, game);
      return job && job->state == InstallJobState::kQueued && job->failure == InstallRunner::kWaitingForGame;
    });
    CHECK(!service.Locked(game));
    running = false;
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return !JobOf(s, game); });
    CHECK(RegistryLine(root, "720") == "720\tinternal\t4096" && record_text() == record);
  }
  {
    // Workshop fields read back strictly: bad IDs are skipped, the rest of the line stays.
    std::ofstream(root / ".playden-games")
        << "720\tinternal\t4096\tupdate\tpaused\tworkshop\twsoff=07,x,0,5,,18446744073709551616,4\n";
    InstallService service(runner, root.string());
    CHECK(JobOf(service.Snapshot(), game) && JobOf(service.Snapshot(), game)->workshop_change);
    service.Resume(game);
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return !JobOf(s, game); });
    std::lock_guard<std::mutex> lock(runner.mutex);
    CHECK(runner.update_options.back().workshop_off == (std::vector<std::uint64_t>{4, 5}));
  }
  {
    // Online: every item on, and no choice carried (the one saved in the bottle stays); kept across a restart.
    std::ofstream(root / ".playden-games") << "720\tinternal\t4096\n";
    runner.workshop_block = true;
    {
      InstallService service(runner, root.string());
      CHECK(service.SyncWorkshop(game, std::vector<std::uint64_t>{7}, true).empty());
      AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return JobOf(s, game) != nullptr; });
      CHECK(RegistryLine(root, "720").find("\tworkshop\twsall") != std::string::npos &&
            RegistryLine(root, "720").find("wsoff=") == std::string::npos);
    }
    runner.workshop_block = false;
    InstallService service(runner, root.string());
    service.Resume(game);
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return !JobOf(s, game); });
    std::lock_guard<std::mutex> lock(runner.mutex);
    CHECK(runner.update_options.back().workshop && runner.update_options.back().workshop_all &&
          !runner.update_options.back().workshop_off);
  }
}

// #1208: an update reserves the changed files it was asked with, not the whole game, and a plain update that looks
// short is still queued (the player may start it anyway; its download checks the room).
void UpdateReservesItsChangedFiles(const std::filesystem::path& root) {
  std::filesystem::remove_all(root);
  std::filesystem::create_directories(root);
  Sessions sessions;
  Runner runner(sessions);
  const auto game = SteamId(930);
  InstallService service(runner, root.string());
  service.Install(game);
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return Installed(s, game) && !JobOf(s, game); });
  runner.block = true;
  CHECK(service.Update(game, {}, std::numeric_limits<std::uint64_t>::max()).empty());
  auto snapshot = service.Snapshot();
  const auto* job = JobOf(snapshot, game);
  CHECK(job && job->kind == InstallJobKind::kUpdate && job->state != InstallJobState::kFailed &&
        job->estimated_bytes == std::optional<std::uint64_t>(std::numeric_limits<std::uint64_t>::max()));
  service.Cancel(game);
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return !JobOf(s, game); });

  const auto space = QueryVolumeSpace(root.string());
  CHECK(space && space->free_bytes > 256ull * 1024 * 1024);
  const auto estimate = space->free_bytes / 4 * 3;
  CHECK(service.Update(game, {}, estimate).empty());
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) {
    const auto* running = JobOf(s, game);
    return running && running->state == InstallJobState::kRunning;
  });
  CHECK(RegistryLine(root, "930").find("\test=" + std::to_string(estimate)) != std::string::npos);
  // The update's changed files are reserved: an install that would need the same room is refused.
  service.Install(SteamId(931), estimate);
  snapshot = service.Snapshot();
  CHECK(JobOf(snapshot, SteamId(931)) && JobOf(snapshot, SteamId(931))->state == InstallJobState::kFailed);
  service.Cancel(SteamId(931));
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return !JobOf(s, SteamId(931)); });
  // A second update started anyway on the same drive is queued too, though the first holds the room; a DLC
  // change is refused as an install is.
  const auto second = SteamId(932);
  runner.block = false;
  service.Cancel(game);
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return !JobOf(s, game); });
  service.Install(second);
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return Installed(s, second) && !JobOf(s, second); });
  runner.block = true;
  CHECK(service.Update(game, {}, space->free_bytes).empty());
  CHECK(service.Update(second, {}, space->free_bytes).empty());
  snapshot = service.Snapshot();
  CHECK(JobOf(snapshot, second) && JobOf(snapshot, second)->state != InstallJobState::kFailed);
  service.Cancel(second);
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return !JobOf(s, second); });
  InstallOptions dlc;
  dlc.dlc_choice = true;
  CHECK(service.Update(second, dlc, space->free_bytes).empty());
  snapshot = service.Snapshot();
  CHECK(JobOf(snapshot, second) && JobOf(snapshot, second)->state == InstallJobState::kFailed);
  service.Shutdown();
  std::filesystem::remove_all(root);
}

// Downloading a game's DRM programs again (Steam CEG) is an update the registry keeps across a restart, shown as
// its own kind of job; a plain update after it doesn't carry it.
void ProgramRestoreKeepsItsChoice(const std::filesystem::path& root) {
  std::filesystem::remove_all(root);
  Sessions sessions;
  Runner runner(sessions);
  const auto game = SteamId(730);
  {
    InstallService service(runner, root.string());
    service.Install(game);
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return Installed(s, game) && !JobOf(s, game); });
  }
  runner.block = true;
  {
    InstallService service(runner, root.string());
    InstallOptions restore;
    restore.restore_drm_programs = true;
    CHECK(service.Update(game, restore).empty());
    AwaitAt(__LINE__, service, [&](const InstallSnapshot&) { return runner.updates == 1; });
    {
      std::lock_guard<std::mutex> lock(runner.mutex);
      CHECK(runner.update_options.back().restore_drm_programs);
    }
    const auto running = service.Snapshot();
    const auto* job = JobOf(running, game);
    CHECK(job && job->program_restore && !job->dlc_change);
    CHECK(RegistryLine(root, "730").find("\tupdate") != std::string::npos &&
          RegistryLine(root, "730").find("\tdrmexe") != std::string::npos);
  }
  {
    InstallService again(runner, root.string());
    AwaitAt(__LINE__, again, [&](const InstallSnapshot&) { return runner.updates == 2; });
    const auto restored = again.Snapshot();
    const auto* job = JobOf(restored, game);
    CHECK(job && job->kind == InstallJobKind::kUpdate && job->program_restore);
    {
      std::lock_guard<std::mutex> lock(runner.mutex);
      CHECK(runner.update_options.back().restore_drm_programs);
    }
    runner.block = false;
    AwaitAt(__LINE__, again, [&](const InstallSnapshot& s) { return !JobOf(s, game); });
    CHECK(again.Update(game).empty());
    AwaitAt(__LINE__, again, [&](const InstallSnapshot& s) { return !JobOf(s, game) && runner.updates == 3; });
    std::lock_guard<std::mutex> lock(runner.mutex);
    CHECK(!runner.update_options.back().restore_drm_programs);
  }
  std::filesystem::remove_all(root);
}

void DlcChangeKeepsItsChoice(const std::filesystem::path& root) {
  std::filesystem::remove_all(root);
  Sessions sessions;
  Runner runner(sessions);
  const auto game = SteamId(710);
  {
    InstallService service(runner, root.string());
    service.Install(game);
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return Installed(s, game) && !JobOf(s, game); });
  }
  std::ofstream(root / "710" / ".playden-install.json")
      << "{\"version\":2,\"install_bytes\":4096,\"branch\":\"public\",\"language\":\"german\",\"excluded_dlc\":[711,712]}";
  runner.block = true;
  {
    InstallService service(runner, root.string());
    InstallOptions all_on;
    all_on.dlc_choice = true;
    CHECK(service.Update(game, all_on, 2048).empty());
    AwaitAt(__LINE__, service, [&](const InstallSnapshot&) { return runner.updates == 1; });
    {
      std::lock_guard<std::mutex> lock(runner.mutex);
      CHECK(runner.update_options.back() == (InstallOptions{"german", "public", {}, true}));
    }
    const auto running = service.Snapshot();
    const auto* job = JobOf(running, game);
    CHECK(job && job->dlc_change && job->estimated_bytes == std::optional<std::uint64_t>(2048));
    CHECK(RegistryLine(root, "710") == "710\tinternal\t4096\tupdate\tlang=german\tbranch=public\tdlcset\test=2048");
    // Playden closes while it downloads: the change waits in the registry.
  }
  {
    InstallService again(runner, root.string());
    AwaitAt(__LINE__, again, [&](const InstallSnapshot&) { return runner.updates == 2; });
    const auto restored = again.Snapshot();
    const auto* job = JobOf(restored, game);
    CHECK(job && job->kind == InstallJobKind::kUpdate && job->dlc_change);
    {
      std::lock_guard<std::mutex> lock(runner.mutex);
      CHECK(runner.update_options.back() == (InstallOptions{"german", "public", {}, true}));
    }
    runner.block = false;
    AwaitAt(__LINE__, again, [&](const InstallSnapshot& s) { return !JobOf(s, game); });
    // Completed lists it as an update, whatever it downloaded (a change that only removes DLC downloads nothing).
    const auto done = again.Snapshot();
    const auto finished = std::find_if(done.completed.begin(), done.completed.end(),
                                       [&](const playden::installs::CompletedDownload& entry) { return entry.id == game; });
    CHECK(finished != done.completed.end() && finished->updated);
    // A plain update is no DLC change: the runner keeps the record's DLC left out.
    CHECK(again.Update(game).empty());
    AwaitAt(__LINE__, again, [&](const InstallSnapshot& s) { return !JobOf(s, game) && runner.updates == 3; });
    std::lock_guard<std::mutex> lock(runner.mutex);
    CHECK(!runner.update_options.back().dlc_choice);
  }
  // A Steam game's DLC are its app IDs in the registry, as before they were named by game ID.
  runner.block = true;
  {
    InstallService service(runner, root.string());
    InstallOptions some_off;
    some_off.excluded_dlc = SteamIds({712, 711, 712});
    some_off.dlc_choice = true;
    CHECK(service.Update(game, some_off).empty());
    // Awaited by what it was asked with: the runner counts an update before it records the options.
    AwaitAt(__LINE__, service, [&](const InstallSnapshot&) {
      std::lock_guard<std::mutex> lock(runner.mutex);
      return runner.update_options.size() == 4;
    });
    // The runner's last update wrote the record this one starts from.
    CHECK(RegistryLine(root, "710") == "710\tinternal\t8192\tupdate\tlang=english\tbranch=beta\tnodlc=711,712\tdlcset");
    std::lock_guard<std::mutex> lock(runner.mutex);
    CHECK(runner.update_options.back().excluded_dlc == SteamIds({711, 712}));
  }
  runner.block = false;

  // A GOG game's DLC are GOG keys. Only the game's own store's DLC stay, other than the game itself.
  const auto gog_game = GameId::Gog(1900000001);
  const std::vector<InstallVolume> volumes{{InstallService::kPrimaryVolumeId, "Console storage", root.string(), true}};
  const auto gog_options = [](GogRunner& gog) {
    std::lock_guard<std::mutex> lock(gog.mutex);
    return gog.update_options.empty() ? InstallOptions{} : gog.update_options.back();
  };
  const auto gog_line = [&root] { return RegistryLine(root, "gog-1900000001"); };
  // The runner counts an update before it records the options: they are what is awaited.
  const auto gog_asked = [](GogRunner& gog) {
    std::lock_guard<std::mutex> lock(gog.mutex);
    return gog.update_options.size() == 1;
  };
  std::filesystem::remove_all(root);
  WriteInstalledGog(root, "english");
  {
    GogRunner gog;
    gog.block = true;
    InstallService service({{Store::kGog, &gog}}, volumes);
    InstallOptions mixed;
    mixed.excluded_dlc = {GameId::Steam(711), gog_game, GameId::Gog(1900000003), GameId{}};
    mixed.dlc_choice = true;
    CHECK(service.Update(gog_game, mixed).empty());
    AwaitAt(__LINE__, service, [&](const InstallSnapshot&) { return gog_asked(gog); });
    CHECK(gog_options(gog).excluded_dlc == std::vector<GameId>{GameId::Gog(1900000003)});
    CHECK(gog_line().find("\tnodlc=gog-1900000003\tdlcset") != std::string::npos);
  }
  // A DLC change keeps its GOG keys across a restart, up to the largest product ID.
  std::filesystem::remove_all(root);
  WriteInstalledGog(root, "english");
  const std::vector<GameId> two{GameId::Gog(1900000002), GameId::Gog(18446744073709551615ull)};
  {
    GogRunner gog;
    gog.block = true;
    InstallService service({{Store::kGog, &gog}}, volumes);
    InstallOptions choice;
    choice.excluded_dlc = {two[1], two[0]};
    choice.dlc_choice = true;
    CHECK(service.Update(gog_game, choice).empty());
    AwaitAt(__LINE__, service, [&](const InstallSnapshot&) { return gog_asked(gog); });
    CHECK(gog_line().find("\tnodlc=gog-1900000002,gog-18446744073709551615\tdlcset") != std::string::npos);
  }
  {
    GogRunner gog;
    gog.block = true;
    InstallService again({{Store::kGog, &gog}}, volumes);
    AwaitAt(__LINE__, again, [&](const InstallSnapshot&) { return gog_asked(gog); });
    const auto restored = gog_options(gog);
    CHECK(restored.excluded_dlc == two && restored.dlc_choice);
  }
  // A line written by hand: an entry that isn't a key is skipped, and the line and its other entries stay.
  std::filesystem::remove_all(root);
  WriteInstalledGog(root, "english");
  std::ofstream(root / ".playden-games") << "gog-1900000001\tinternal\t5555\tupdate\tnodlc=gog-01,abc,gog-5,711\tdlcset\n";
  {
    GogRunner gog;
    gog.block = true;
    InstallService service({{Store::kGog, &gog}}, volumes);
    CHECK(Installed(service.Snapshot(), gog_game));
    AwaitAt(__LINE__, service, [&](const InstallSnapshot&) { return gog_asked(gog); });
    const auto restored = gog_options(gog);
    CHECK(restored.excluded_dlc == std::vector<GameId>{GameId::Gog(5)} && restored.dlc_choice);
  }
  // As many GOG DLC as the registry keeps, each with the longest key, fit its line.
  std::filesystem::remove_all(root);
  WriteInstalledGog(root, "english");
  std::vector<GameId> most;
  for (std::uint64_t dlc = 0; dlc < 1000; ++dlc) most.push_back(GameId::Gog(18446744073709551615ull - dlc));
  std::sort(most.begin(), most.end());
  {
    GogRunner gog;
    gog.block = true;
    InstallService service({{Store::kGog, &gog}}, volumes);
    InstallOptions choice;
    choice.excluded_dlc = most;
    choice.dlc_choice = true;
    CHECK(service.Update(gog_game, choice).empty());
    AwaitAt(__LINE__, service, [&](const InstallSnapshot&) { return gog_asked(gog); });
    CHECK(gog_line().size() > 24 * 1024);
  }
  {
    GogRunner gog;
    gog.block = true;
    InstallService again({{Store::kGog, &gog}}, volumes);
    CHECK(Installed(again.Snapshot(), gog_game));
    AwaitAt(__LINE__, again, [&](const InstallSnapshot&) { return gog_asked(gog); });
    CHECK(gog_options(gog).excluded_dlc == most);
  }
  // 1,000 excluded Epic DLC keys (37 bytes each + comma: >38 KiB) fit the 64 KiB registry reader across a restart.
  std::filesystem::remove_all(root);
  const auto epic_game = GameId::Epic("00000000000000000000000000000001");
  std::filesystem::create_directories(root / ToKey(epic_game));
  std::ofstream(root / ToKey(epic_game) / ".playden-install.json") << "{\"install_bytes\":5555}\n";
  std::ofstream(root / ".playden-games") << ToKey(epic_game) << "\tinternal\t5555\n";
  std::vector<GameId> epic_most;
  for (std::uint64_t dlc = 2; dlc < 1002; ++dlc) {
    char hex[33]{};
    std::snprintf(hex, sizeof(hex), "%032llx", static_cast<unsigned long long>(dlc));
    epic_most.push_back(GameId::Epic(hex));
  }
  std::sort(epic_most.begin(), epic_most.end());
  {
    GogRunner epic_runner;
    epic_runner.block = true;
    InstallService service({{Store::kEpic, &epic_runner}}, volumes);
    InstallOptions choice;
    choice.excluded_dlc = epic_most;
    choice.dlc_choice = true;
    CHECK(service.Update(epic_game, choice).empty());
    AwaitAt(__LINE__, service, [&](const InstallSnapshot&) { return gog_asked(epic_runner); });
    CHECK(RegistryLine(root, ToKey(epic_game)).size() > 37 * 1024);
  }
  {
    GogRunner epic_runner;
    epic_runner.block = true;
    InstallService again({{Store::kEpic, &epic_runner}}, volumes);
    CHECK(Installed(again.Snapshot(), epic_game));
    AwaitAt(__LINE__, again, [&](const InstallSnapshot&) { return gog_asked(epic_runner); });
    CHECK(gog_options(epic_runner).excluded_dlc == epic_most);
  }
  std::filesystem::remove_all(root);
}

// At start an update on disk is read before the record: downloading → paused (the game playable);
// putting files in place → the game is locked and the update finishes by itself, without a sign-in.
void ScanFindsUpdatesFirst(const std::filesystem::path& root) {
  std::filesystem::remove_all(root);
  for (const char* key : {"710", "720", "730", "740"}) {
    std::filesystem::create_directories(root / key);
    std::ofstream(root / key / ".playden-install.json") << "{\"install_bytes\":4096}";
  }
  Runner::WriteState((root / "710").string(), "staging");
  Runner::WriteState((root / "720").string(), "replacing");
  Runner::WriteState((root / "730").string(), "deleting");
  std::ofstream(root / ".playden-games") << "710\tinternal\t4096\n720\tinternal\t4096\n730\tinternal\t4096\tupdate\tpaused\n"
                                         << "740\tinternal\t4096\tupdate\tlang=german\n";
  Sessions sessions;
  sessions.present = false;  // finishing needs no sign-in
  Runner runner(sessions);
  runner.apply_block = true;
  runner.block = true;
  {
    InstallService service(runner, root.string());
    auto snapshot = service.Snapshot();
    for (const auto id : {710u, 720u, 730u, 740u}) CHECK(Installed(snapshot, SteamId(id)));
    const auto* staging = JobOf(snapshot, SteamId(710));
    CHECK(staging && staging->kind == InstallJobKind::kUpdate && staging->state == InstallJobState::kPaused &&
          staging->failure == "Interrupted. Resume to continue." && !staging->locked);
    CHECK(!service.Locked(SteamId(710)));
    CHECK(service.Locked(SteamId(720)) && service.Locked(SteamId(730)));
    // A queued update that hadn't started (no update.json) carries on; it waits for the sign-in.
    const auto* queued = JobOf(snapshot, SteamId(740));
    CHECK(queued && queued->kind == InstallJobKind::kUpdate && !queued->locked);
    AwaitAt(__LINE__, service, [&](const InstallSnapshot&) { return runner.finishes >= 1; });
    // Shutting down while one puts files in place leaves it to finish next time.
  }
  CHECK(RegistryLine(root, "720").find("\tupdate") != std::string::npos);
  CHECK(RegistryLine(root, "730").find("\tupdate") != std::string::npos);
  CHECK(RegistryLine(root, "740") == "740\tinternal\t4096\tupdate\tlang=german");
  runner.apply_block = false;
  InstallService service(runner, root.string());
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return !JobOf(s, SteamId(720)) && !JobOf(s, SteamId(730)); });
  CHECK(!service.Locked(SteamId(720)) && !service.Locked(SteamId(730)));
  auto snapshot = service.Snapshot();
  CHECK(InstalledBytes(snapshot, SteamId(720)) == 8192 && InstalledBytes(snapshot, SteamId(730)) == 8192);
  CHECK(runner.updates == 0);
  CHECK(JobOf(snapshot, SteamId(710)) && JobOf(snapshot, SteamId(710))->state == InstallJobState::kPaused);
  // Signed in, a resumed download-phase update runs as an update.
  AwaitAt(__LINE__, service, [](const InstallSnapshot& s) {
    const auto* job = JobOf(s, SteamId(740));
    return job && job->state == InstallJobState::kQueued && job->failure == SessionInstallRunner::kWaitingForSignIn;
  });
  sessions.present = true;
  runner.block = false;
  service.RetryWaiting(Store::kSteam);
  service.Resume(SteamId(710));
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return !JobOf(s, SteamId(710)) && !JobOf(s, SteamId(740)); });
  CHECK(runner.updates == 2 && runner.installs == 0);
  {
    std::lock_guard<std::mutex> lock(runner.mutex);
    CHECK(std::find(runner.update_options.begin(), runner.update_options.end(), InstallOptions{"german", {}}) !=
          runner.update_options.end());
  }
  service.Shutdown();
  std::filesystem::remove_all(root);
}

// The game runs when an update is ready to put its files in place: the update waits, the game stays playable
// (not locked) while it waits, the gate is asked again without running the update again, and the files go in
// place once the game is closed. Locked is already true while the gate is asked. An update that stopped part
// way through applying waits too, and stays locked.
void UpdateWaitsForTheGameToClose(const std::filesystem::path& root) {
  std::filesystem::remove_all(root);
  std::filesystem::create_directories(root / "750");
  std::filesystem::create_directories(root / "760");
  std::ofstream(root / "750" / ".playden-install.json") << "{\"install_bytes\":4096}";
  std::ofstream(root / "760" / ".playden-install.json") << "{\"install_bytes\":4096}";
  Runner::WriteState((root / "760").string(), "replacing");
  std::ofstream(root / ".playden-games") << "750\tinternal\t4096\n760\tinternal\t4096\tupdate\n";
  Sessions sessions;
  Runner runner(sessions);
  InstallService service(runner, root.string());
  service.SetRetryDelays(100ms, 30s);  // longer than saving the registry takes on a slow disk
  std::atomic<bool> running{true};
  std::atomic<int> asked{0};
  std::mutex calls_mutex;
  std::vector<std::pair<GameId, bool>> calls;  // each question, with Locked as it was then
  service.SetApplyGate([&](GameId id) {
    ++asked;
    const bool locked = service.Locked(id);
    std::lock_guard<std::mutex> lock(calls_mutex);
    calls.emplace_back(id, locked);
    return running.load() ? ApplyAnswer::kGameRunning : ApplyAnswer::kApply;
  });
  // The interrupted apply asks first and waits, still locked.
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) {
    const auto* job = JobOf(s, SteamId(760));
    return job && job->state == InstallJobState::kQueued && job->failure == InstallRunner::kWaitingForGame;
  });
  CHECK(service.Locked(SteamId(760)) && runner.finishes == 0);
  const auto game = SteamId(750);
  service.Update(game);
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) {
    const auto* job = JobOf(s, game);
    return job && job->state == InstallJobState::kQueued && job->failure == InstallRunner::kWaitingForGame;
  });
  CHECK(!service.Locked(game) && !JobOf(service.Snapshot(), game)->locked && runner.updates == 1);
  CHECK(Installed(service.Snapshot(), game));
  // Waiting, the gate is asked again at the first retry's pace: 20 more questions come well within AwaitAt's
  // deadline, where doubling waits would take minutes. The update is not run again for it.
  const int before = asked.load();
  AwaitAt(__LINE__, service, [&](const InstallSnapshot&) { return asked.load() >= before + 20; });
  CHECK(runner.updates == 1 && !service.Locked(game) && runner.finishes == 0);
  // Closed: both put their files in place.
  running = false;
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return !JobOf(s, game) && !JobOf(s, SteamId(760)); });
  CHECK(runner.updates == 2 && runner.finishes == 1);
  {
    // The question that let each apply go was asked with the game locked; the interrupted apply stayed locked.
    std::lock_guard<std::mutex> lock(calls_mutex);
    const auto last = std::find_if(calls.rbegin(), calls.rend(), [&](const auto& call) { return call.first == game; });
    CHECK(last != calls.rend() && last->second);
    for (const auto& call : calls) if (call.first == SteamId(760)) CHECK(call.second);
  }
  CHECK(InstalledBytes(service.Snapshot(), game) == 8192 && InstalledBytes(service.Snapshot(), SteamId(760)) == 8192);
  service.Shutdown();
  std::filesystem::remove_all(root);
}

// The console doesn't say whether the game runs (each question may take the gate's whole wait): the update waits
// longer each time, as for Steam, so it doesn't keep the worker from the other jobs. Once the game is seen running,
// it is asked soon again.
void UpdateWaitsLongerWhenTheConsoleDoesNotSay(const std::filesystem::path& root) {
  std::filesystem::remove_all(root);
  std::filesystem::create_directories(root / "750");
  std::ofstream(root / "750" / ".playden-install.json") << "{\"install_bytes\":4096}";
  std::ofstream(root / ".playden-games") << "750\tinternal\t4096\n";
  Sessions sessions;
  Runner runner(sessions);
  InstallService service(runner, root.string());
  service.SetRetryDelays(20ms, 30s);
  std::atomic<int> answer{static_cast<int>(ApplyAnswer::kUnknown)};
  std::atomic<int> asked{0};
  service.SetApplyGate([&](GameId) {
    ++asked;
    return static_cast<ApplyAnswer>(answer.load());
  });
  const auto game = SteamId(750);
  service.Update(game);
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) {
    const auto* job = JobOf(s, game);
    return job && job->state == InstallJobState::kQueued && job->failure == InstallRunner::kWaitingForGame;
  });
  // Doubling from 20 ms, 1.5 s has room for about seven questions; at the first retry's pace it would be some 75.
  std::this_thread::sleep_for(1500ms);
  CHECK(asked.load() <= 10 && runner.updates == 1);
  // Seen running now: once the doubled wait ends the job holds again, and from then on it is asked soon each time.
  answer = static_cast<int>(ApplyAnswer::kGameRunning);
  const int before = asked.load();
  AwaitAt(__LINE__, service, [&](const InstallSnapshot&) { return asked.load() >= before + 20; });
  // Closed: the files go in place.
  answer = static_cast<int>(ApplyAnswer::kApply);
  AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) { return !JobOf(s, game); });
  CHECK(runner.updates == 2);
  service.Shutdown();
  std::filesystem::remove_all(root);
}

// The console can mount USB drives the other way round, or on another port: a game's line names the mount it
// had, and its folder decides where it is now. Only USB volumes change places.
void UsbDrivesChangePlaces(const std::filesystem::path& base) {
  std::filesystem::remove_all(base);
  const auto primary = base / "data";
  const auto usb0 = base / "usb0";
  const auto usb1 = base / "usb1";
  const auto usb2 = base / "usb2";
  for (const auto& folder : {primary, usb0, usb1, usb2}) std::filesystem::create_directories(folder);
  const auto copying = [](const std::filesystem::path& root) {
    std::filesystem::create_directories(root / ".playden-copy");
    std::ofstream(root / ".playden-copy" / "plan.json") << "{}";
  };
  InstalledGameFolder(usb1 / "40");  // on the other mount
  InstalledGameFolder(usb0 / "41");
  InstalledGameFolder(usb1 / "41");  // on both: stays where it was recorded
  InstalledGameFolder(usb1 / "43");
  InstalledGameFolder(usb2 / "43");  // on two others: can't tell which
  InstalledGameFolder(usb1 / "44");  // recorded on console storage: never followed
  std::filesystem::create_directories(usb1 / "45");
  std::ofstream(usb1 / "45" / ".playden-download") << "x";  // a download's partial folder
  InstalledGameFolder(usb1 / "46");  // an uninstall that hadn't finished
  // A paused move from usb0 to usb1, drives swapped: the partial copy is now on usb0 and the original on usb1.
  InstalledGameFolder(usb1 / "47");
  copying(usb0 / "47");
  // One past its switch, deleting the old folder: the copy (with its journal) is on usb0, the old folder on usb1.
  InstalledGameFolder(usb0 / "48");
  copying(usb0 / "48");
  InstalledGameFolder(usb1 / "48");
  // A move that hadn't copied anything: the game is now on the drive it was going to.
  InstalledGameFolder(usb1 / "49");
  // Fully moved to usb1 with only the line left, drives swapped: the copy is on usb0 and there's nothing to do.
  InstalledGameFolder(usb0 / "50");
  std::ofstream(primary / ".playden-games")
      << "40\tusb0\t4096\n41\tusb0\t4096\n42\tusb0\t4096\n43\tusb0\t4096\n44\tinternal\t4096\n"
      << "45\tusb0\t0\tpaused\n46\tusb0\t4096\tremoving\n"
      << "47\tusb0\t4096\tmove=usb1\tfrom=usb0\tpaused\n48\tusb1\t4096\tmove=usb1\tfrom=usb0\tpaused\n"
      << "49\tusb0\t4096\tmove=usb1\tfrom=usb0\tpaused\n50\tusb1\t4096\tmove=usb1\tfrom=usb0\tpaused\n";
  const std::vector<InstallVolume> volumes{{"internal", "Console storage", primary.string(), true},
                                           {"usb0", "USB drive", usb0.string(), true},
                                           {"usb1", "USB drive 2", usb1.string(), true},
                                           {"usb2", "USB drive 3", usb2.string(), true}};
  Sessions sessions;
  Runner runner(sessions);
  InstallService service(runner, volumes);
  const auto game = [&](std::uint32_t app) -> InstalledGame {
    for (const auto& installed : service.Snapshot().installed)
      if (installed.id == SteamId(app)) return installed;
    CHECK(false);
    return {};
  };
  CHECK(game(40).volume_id == "usb1" && game(40).available && game(40).root == (usb1 / "40").string());
  CHECK(game(41).volume_id == "usb0" && game(41).available && game(41).also_on == "usb1");
  CHECK(game(40).also_on.empty());
  CHECK(game(42).volume_id == "usb0" && !game(42).available);
  CHECK(game(43).volume_id == "usb0" && !game(43).available);
  CHECK(game(44).volume_id == "internal" && !game(44).available);
  // #1167: a listed game whose folder is missing on a USB port is never gone (another disk may be on that port; 43's
  // files are on two others), while one on console storage is: 44's folder isn't there.
  CHECK((service.Gone({{SteamId(42), (usb0 / "42").string()}, {SteamId(43), (usb0 / "43").string()},
                       {SteamId(44), (primary / "44").string()}}) == std::vector<GameId>{SteamId(44)}));
  const auto snapshot = service.Snapshot();
  const auto* download = JobOf(snapshot, SteamId(45));
  CHECK(download && download->volume_id == "usb1");
  // The partial copy is the destination, whatever the line says: it is never copied over the original.
  CHECK(game(47).volume_id == "usb1" && game(47).available);
  const auto* move = JobOf(snapshot, SteamId(47));
  CHECK(move && move->volume_id == "usb0" && move->from_volume_id == "usb1");
  // Past the switch the game plays from the copy, and the folder left to delete is the old one.
  CHECK(game(48).volume_id == "usb0" && game(48).available);
  const auto* finishing = JobOf(snapshot, SteamId(48));
  CHECK(finishing && finishing->volume_id == "usb0" && finishing->from_volume_id == "usb1");
  // Nothing copied yet: still bound for the other drive.
  CHECK(game(49).volume_id == "usb1");
  const auto* queued = JobOf(snapshot, SteamId(49));
  CHECK(queued && queued->volume_id == "usb0" && queued->from_volume_id == "usb1");
  // A finished move is not made again, and its only copy isn't taken for an old folder.
  CHECK(game(50).volume_id == "usb0" && game(50).available && !JobOf(snapshot, SteamId(50)));
  // What was found is saved: the next start reads it, and no drive has to stay where it is.
  const auto text = ReadText(primary / ".playden-games");
  CHECK(text.find("40\tusb1\t") != std::string::npos);
  CHECK(text.find("41\tusb0\t") != std::string::npos);
  CHECK(text.find("44\tinternal\t") != std::string::npos);
  // The uninstall deletes the folder where it is now.
  AwaitAt(__LINE__, service, [&](const InstallSnapshot&) { return !std::filesystem::exists(usb1 / "46"); });
  service.Shutdown();
}

int main() {
  DamagedRegistryRecoversFromTitles(std::filesystem::temp_directory_path() /
                                    ("playden-registry-recover-" + std::to_string(::getpid())));
  UsbDrivesChangePlaces(std::filesystem::temp_directory_path() / ("playden-usb-swap-" + std::to_string(::getpid())));
  UpdateWaitsLongerWhenTheConsoleDoesNotSay(std::filesystem::temp_directory_path() /
                                            ("playden-update-unknown-" + std::to_string(::getpid())));
  UpdateWaitsForTheGameToClose(std::filesystem::temp_directory_path() / ("playden-update-wait-" + std::to_string(::getpid())));
  AnUpdatesCheckCountsApart(std::filesystem::temp_directory_path() / ("playden-update-check-service-" + std::to_string(::getpid())));
  UpdatesAnInstalledGame(std::filesystem::temp_directory_path() / ("playden-update-service-" + std::to_string(::getpid())));
  DlcChangeKeepsItsChoice(std::filesystem::temp_directory_path() / ("playden-dlc-change-service-" + std::to_string(::getpid())));
  ProgramRestoreKeepsItsChoice(std::filesystem::temp_directory_path() / ("playden-program-restore-service-" + std::to_string(::getpid())));
  WorkshopJobLeavesTheGame(std::filesystem::temp_directory_path() / ("playden-workshop-service-" + std::to_string(::getpid())));
  ScanFindsUpdatesFirst(std::filesystem::temp_directory_path() / ("playden-update-scan-" + std::to_string(::getpid())));
  InstallRecordsParse(std::filesystem::temp_directory_path() / ("playden-record-service-" + std::to_string(::getpid())));
  InstallOptionsReachTheRunner(std::filesystem::temp_directory_path() / ("playden-options-service-" + std::to_string(::getpid())));
  FolderCheckGuardsDownloadStart(std::filesystem::temp_directory_path() / ("playden-foldercheck-service-" + std::to_string(::getpid())));
  UninstallDeletesFilesWhileDownloading(std::filesystem::temp_directory_path() /
                                        ("playden-uninstall-service-" + std::to_string(::getpid())));
  RunningJobReportsItsStep(std::filesystem::temp_directory_path() / ("playden-step-service-" + std::to_string(::getpid())));
  SpaceAdmission(std::filesystem::temp_directory_path() / ("playden-space-service-" + std::to_string(::getpid())));
  UpdateReservesItsChangedFiles(std::filesystem::temp_directory_path() / ("playden-update-reserve-service-" + std::to_string(::getpid())));
  LiveTelemetryDecaysWithoutCallbacks(std::filesystem::temp_directory_path() / ("playden-rate-service-" + std::to_string(::getpid())));
  UnreachableSteamWaits(std::filesystem::temp_directory_path() / ("playden-unreachable-service-" + std::to_string(::getpid())));
  UnreachableAfterReportBacksOff(std::filesystem::temp_directory_path() /
                                 ("playden-backoff-service-" + std::to_string(::getpid())));
  HundredsOfGamesKeepTheQueue(std::filesystem::temp_directory_path() / ("playden-many-games-service-" + std::to_string(::getpid())));
  WaitingJobsDontBlockTheQueue(std::filesystem::temp_directory_path() / ("playden-waiting-service-" + std::to_string(::getpid())));
  LateCancelKeepsTheInstall(std::filesystem::temp_directory_path() / ("playden-late-cancel-service-" + std::to_string(::getpid())));
  SignInEndsSteamWait(std::filesystem::temp_directory_path() / ("playden-signin-wait-service-" + std::to_string(::getpid())));
  GogJobSurvivesARestart(std::filesystem::temp_directory_path() / ("playden-gog-restart-service-" + std::to_string(::getpid())));
  GogSignInWakesOnlyGogJobs(std::filesystem::temp_directory_path() / ("playden-gog-wait-service-" + std::to_string(::getpid())));
  GogGameStaysWithoutItsRunner(std::filesystem::temp_directory_path() / ("playden-gog-no-runner-service-" + std::to_string(::getpid())));
  GogUpdateUsesTheRecordLanguage(std::filesystem::temp_directory_path() / ("playden-gog-update-service-" + std::to_string(::getpid())));
  GogUpdateAtReplacingRestoresLocked(std::filesystem::temp_directory_path() / ("playden-gog-locked-service-" + std::to_string(::getpid())));
  CompletedDownloadsList(std::filesystem::temp_directory_path() / ("playden-completed-service-" + std::to_string(::getpid())));
  const auto requests = ParseInstallRequests("uninstall 439490\n439490\ncancel 108600\n108600\n");
  CHECK(requests.size() == 4);
  CHECK(requests[0].action == InstallRequest::Action::kUninstall && requests[0].app == 439490);
  CHECK(requests[1].action == InstallRequest::Action::kInstall && requests[1].app == 439490);
  CHECK(requests[2].action == InstallRequest::Action::kCancel && requests[2].app == 108600);
  CHECK(requests[3].action == InstallRequest::Action::kInstall && requests[3].app == 108600);
  CHECK(ParseInstallRequests("0\n-1\n4294967296\n12x\nuninstall 12 extra\nunknown 12\n").empty());
  CHECK(ParseInstallRequests("  cancel 42  \r\n")[0].app == 42);
  CHECK(requests[0].game == playden::GameId::Steam(439490));
  {
    // Imported games: by their key, and `import` adds one in place (quoted words may hold spaces).
    const std::string uuid = "0f8fad5b-d9cb-469f-a165-70867728950e";
    const auto local = ParseInstallRequests("local-" + uuid + "\nuninstall local-" + uuid + "\n"
                                            "import usb0 Delores Delores.exe\n"
                                            "import\tusb0 \"Old School Rally\" \"bin/Old School Rally.exe\"\r\n"
                                            "import internal playden-import/Night-Sky NightSky.exe\n");
    CHECK(local.size() == 5);
    CHECK(local[0].action == InstallRequest::Action::kInstall && local[0].game == playden::GameId::Local(uuid) && local[0].app == 0);
    CHECK(local[1].action == InstallRequest::Action::kUninstall && local[1].game == playden::GameId::Local(uuid));
    CHECK(local[2].action == InstallRequest::Action::kImport && local[2].volume == "usb0" && local[2].folder == "Delores" &&
          local[2].program == "Delores.exe" && !local[2].game.valid());
    CHECK(local[3].folder == "Old School Rally" && local[3].program == "bin/Old School Rally.exe");
    CHECK(local[4].volume == "internal" && local[4].folder == "playden-import/Night-Sky");
    // `copy` copies an imported game into Playden, to the default volume or the one named.
    const auto copies = ParseInstallRequests("copy local-" + uuid + "\ncopy local-" + uuid + " usb0\ncopy 220\n"
                                             "copy local-" + uuid + " usb0 extra\ncopy\n");
    CHECK(copies.size() == 2);
    CHECK(copies[0].action == InstallRequest::Action::kCopy && copies[0].game == playden::GameId::Local(uuid) &&
          copies[0].volume.empty());
    CHECK(copies[1].action == InstallRequest::Action::kCopy && copies[1].volume == "usb0");
    // `move` moves a drop-folder game into Playden, or an installed Steam game to the drive named.
    const auto moves = ParseInstallRequests("move local-" + uuid + "\nmove 220 usb0\nmove 220\nmove local-" + uuid +
                                            " usb0\nmove 220 usb0 extra\nmove 220 USB!\n");
    CHECK(moves.size() == 2);
    CHECK(moves[0].action == InstallRequest::Action::kMove && moves[0].game == playden::GameId::Local(uuid) &&
          moves[0].volume.empty());
    CHECK(moves[1].action == InstallRequest::Action::kMove && moves[1].game == playden::GameId::Steam(220) &&
          moves[1].volume == "usb0");
    // Refused: a cancel (imported games have no download), a malformed key, missing or extra words,
    // unclosed or empty quotes, a quote glued to the next word.
    CHECK(ParseInstallRequests("cancel local-" + uuid + "\nlocal-XYZ\nlocal-" + uuid + " extra\n"
                               "import usb0 Delores\nimport usb0 Delores a.exe b.exe\nimport usb0 \"Delores a.exe\n"
                               "import usb0 \"\" a.exe\nimport usb0 \"Del\"ores a.exe\nimport\n").empty());
  }
  {
    // GOG games by their key: install, uninstall and cancel; the product ID is strict decimal.
    const auto gog = ParseInstallRequests("gog-1207658924\nuninstall gog-1207658924\ncancel gog-1207658924\n");
    CHECK(gog.size() == 3);
    CHECK(gog[0].action == InstallRequest::Action::kInstall && gog[0].game == playden::GameId::Gog(1207658924) &&
          gog[0].app == 0);
    CHECK(gog[1].action == InstallRequest::Action::kUninstall && gog[1].game == playden::GameId::Gog(1207658924));
    CHECK(gog[2].action == InstallRequest::Action::kCancel && gog[2].game == playden::GameId::Gog(1207658924));
    CHECK(ParseInstallRequests("gog-\ngog-0\ngog-012\ngog-12x\ngog--1\ngog-99999999999999999999\ngog-12 extra\n").empty());
  }
  {
    // Epic games by their key: install, uninstall, cancel and move; catalog item IDs are 32 lowercase hex digits.
    const std::string item = "0f8fad5bd9cb469fa16570867728950e";
    const auto epic = ParseInstallRequests("epic-" + item + "\nuninstall epic-" + item + "\ncancel epic-" + item +
                                           "\nmove epic-" + item + " usb0\n");
    CHECK(epic.size() == 4);
    CHECK(epic[0].action == InstallRequest::Action::kInstall && epic[0].game == playden::GameId::Epic(item) &&
          epic[0].app == 0);
    CHECK(epic[1].action == InstallRequest::Action::kUninstall && epic[1].game == playden::GameId::Epic(item));
    CHECK(epic[2].action == InstallRequest::Action::kCancel && epic[2].game == playden::GameId::Epic(item));
    CHECK(epic[3].action == InstallRequest::Action::kMove && epic[3].game == playden::GameId::Epic(item) &&
          epic[3].volume == "usb0");
    CHECK(ParseInstallRequests("epic-\nepic-1\nepic-0F8FAD5BD9CB469FA16570867728950E\n"
                               "epic-0f8fad5bd9cb469fa16570867728950\nepic-0f8fad5bd9cb469fa16570867728950ee\n"
                               "epic-0f8fad5bd9cb469fa16570867728950g\nepic-" + item + " extra\nmove epic-" + item + "\n"
                               "copy epic-" + item + "\nitch-" + item + "\n").empty());
  }
  {
    // EA games by their key (the content ID): install, uninstall, cancel and move.
    const auto game = playden::GameId::Ea("71715-pc");
    const auto ea = ParseInstallRequests(
        "ea-71715-pc\nuninstall ea-71715-pc\ncancel ea-71715-pc\nmove ea-71715-pc usb0\n");
    CHECK(ea.size() == 4);
    CHECK(ea[0].action == InstallRequest::Action::kInstall && ea[0].game == game && ea[0].app == 0);
    CHECK(ea[1].action == InstallRequest::Action::kUninstall && ea[1].game == game);
    CHECK(ea[2].action == InstallRequest::Action::kCancel && ea[2].game == game);
    CHECK(ea[3].action == InstallRequest::Action::kMove && ea[3].game == game && ea[3].volume == "usb0");
    CHECK(ParseInstallRequests("ea-\nea-71715_pc\nea--1\nEA-1039093\nea-1039093 extra\nmove ea-1039093\n"
                               "copy ea-1039093\n").empty());
  }
  std::string many_requests;
  for (int app = 1; app <= 70; ++app) many_requests += std::to_string(app) + "\n";
  CHECK(ParseInstallRequests(many_requests).size() == 64);
  {
    // Installed records must survive removal of the title's /app0 view.
    const auto stable = std::filesystem::temp_directory_path() /
        ("playden-stable-title-" + std::to_string(::getpid()));
    std::filesystem::remove_all(stable);
    std::filesystem::create_directories(stable / "games/220");
    std::ofstream(stable / "games/.playden-games") << "220\n";
    std::ofstream(stable / "games/220/.playden-install.json") << "{\"install_bytes\":8192}";
    auto candidates = ConsoleVolumeCandidates(stable.string());
    candidates.resize(1);
    Sessions sessions;
    Runner runner(sessions);
    InstallService service(runner, DiscoverInstallVolumes(candidates));
    const auto installed = service.Snapshot().installed;
    CHECK(installed.size() == 1 && installed[0].id == SteamId(220) && installed[0].available);
    CHECK(installed[0].root == (stable / "games/220").string() && installed[0].install_bytes == 8192);
    std::filesystem::remove_all(stable);
  }

  const auto root = std::filesystem::temp_directory_path() / ("playden-install-service-" + std::to_string(::getpid()));
  std::filesystem::remove_all(root);
  std::filesystem::create_directories(root / "100");
  std::ofstream(root / "100" / ".playden-install.json") << "{\"version\":1,\"app_id\":100,\"install_bytes\":777}";
  std::filesystem::create_directories(root / "200" / ".playden-download");
  std::filesystem::create_directories(root / "not-a-game");
  std::ofstream(root / ".playden-games") << "100\n200\nnot-a-number\n0\n";

  Sessions sessions;
  Runner runner(sessions);
  {
    // Queue order survives progress snapshots and restart without interrupting the active download.
    const auto reorder_root = root / "reorder";
    Runner reorder_runner(sessions);
    reorder_runner.block = true;
    {
      InstallService service(reorder_runner, reorder_root.string());
      service.Install(SteamId(10));
      AwaitAt(__LINE__, service, [](const InstallSnapshot& s) {
        return JobOf(s, SteamId(10)) && JobOf(s, SteamId(10))->state == InstallJobState::kRunning;
      });
      service.Install(SteamId(20));
      service.Install(SteamId(30));
      service.Install(SteamId(40));
      service.Pause(SteamId(30));
      service.MoveQueued(SteamId(20), false);
      auto snapshot = service.Snapshot();
      CHECK(snapshot.jobs[0].id == SteamId(10) && snapshot.jobs[1].id == SteamId(40) && snapshot.jobs[3].id == SteamId(20));
      CHECK(JobOf(snapshot, SteamId(10))->state == InstallJobState::kRunning && reorder_runner.canceled == 0);
      service.MoveQueued(SteamId(20), true);
      CHECK(service.Snapshot().jobs[1].id == SteamId(20));
      service.MoveQueued(SteamId(20), true);  // first queued: cannot displace the running download
      service.MoveQueued(SteamId(10), false);  // running downloads cannot be moved
      service.MoveQueued(SteamId(30), false);  // paused downloads cannot be moved
      service.MoveQueued(SteamId(999), false);
      CHECK(service.Snapshot().jobs[0].id == SteamId(10) && service.Snapshot().jobs[1].id == SteamId(20));
      service.MoveQueued(SteamId(20), false);
      service.MoveQueued(SteamId(20), false);  // last queued: stays put
      CHECK(service.Snapshot().jobs[3].id == SteamId(20));
    }
    {
      InstallService restored(reorder_runner, reorder_root.string());
      const auto snapshot = restored.Snapshot();
      CHECK(snapshot.jobs.size() == 4);
      CHECK(snapshot.jobs[0].id == SteamId(10) && snapshot.jobs[1].id == SteamId(40) &&
            snapshot.jobs[2].id == SteamId(30) && snapshot.jobs[3].id == SteamId(20));
      CHECK(JobOf(snapshot, SteamId(30))->state == InstallJobState::kPaused);
    }
    std::filesystem::remove_all(reorder_root);
  }
  {
    InstallService service(runner, root.string());
    const auto start = service.Snapshot();
    CHECK(start.installed.size() == 1 && start.installed[0].id == SteamId(100) && start.installed[0].install_bytes == 777);
    CHECK(start.jobs.size() == 1 && start.jobs[0].id == SteamId(200) && start.jobs[0].state == InstallJobState::kPaused);

    // Install, pause while running, resume to completion.
    runner.block = true;
    service.Install(SteamId(300));
    service.Install(SteamId(300));  // duplicates are ignored
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { auto* job = JobOf(s, SteamId(300)); return job && job->state == InstallJobState::kRunning && job->total_bytes == 100; });
    service.Pause(SteamId(300));
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { auto* job = JobOf(s, SteamId(300)); return job && job->state == InstallJobState::kPaused; });
    AwaitAt(__LINE__, service, [&](const InstallSnapshot&) { return runner.canceled.load() == 1; });
    runner.block = false;
    service.Resume(SteamId(300));
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { return Installed(s, SteamId(300)) && !JobOf(s, SteamId(300)); });
    CHECK(runner.installs == 2);
    service.Install(SteamId(300));  // already installed
    CHECK(!JobOf(service.Snapshot(), SteamId(300)));

    // Download now: the chosen download goes first and starts; the running one waits right behind it.
    runner.block = true;
    service.Install(SteamId(610));
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { auto* job = JobOf(s, SteamId(610)); return job && job->state == InstallJobState::kRunning; });
    service.Install(SteamId(620));
    service.Install(SteamId(630));
    service.DownloadNow(SteamId(630));
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) {
      auto* now = JobOf(s, SteamId(630)); auto* before = JobOf(s, SteamId(610));
      return now && now->state == InstallJobState::kRunning && before && before->state == InstallJobState::kQueued;
    });
    {
      const auto snapshot = service.Snapshot();
      const auto at = [&](GameId id) {
        return std::find_if(snapshot.jobs.begin(), snapshot.jobs.end(), [id](const InstallJobView& job) { return job.id == id; }) -
               snapshot.jobs.begin();
      };
      CHECK(at(SteamId(630)) == 0 && at(SteamId(610)) == 1 && at(SteamId(620)) > 1);
      CHECK(JobOf(snapshot, SteamId(620))->state == InstallJobState::kQueued);
    }
    // When it finishes, the one it interrupted carries on by itself.
    service.Cancel(SteamId(630));
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) {
      auto* resumed = JobOf(s, SteamId(610));
      return !JobOf(s, SteamId(630)) && resumed && resumed->state == InstallJobState::kRunning;
    });
    service.DownloadNow(SteamId(610));  // already running: nothing changes
    CHECK(JobOf(service.Snapshot(), SteamId(610))->state == InstallJobState::kRunning);
    service.Cancel(SteamId(620));
    service.Cancel(SteamId(610));
    // The run stops for the cancel first (one that finished meanwhile would stay installed).
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { return !JobOf(s, SteamId(610)); });
    runner.block = false;
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) {
      std::lock_guard<std::mutex> lock(runner.mutex);
      return !JobOf(s, SteamId(610)) && !JobOf(s, SteamId(620)) && !JobOf(s, SteamId(630)) && runner.removed.size() >= 3;
    });
    {
      std::lock_guard<std::mutex> lock(runner.mutex);
      runner.removed.clear();
    }

    // Cancel a running install deletes its files; uninstall removes a finished one.
    runner.block = true;
    service.Install(SteamId(400));
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { auto* job = JobOf(s, SteamId(400)); return job && job->state == InstallJobState::kRunning; });
    service.Cancel(SteamId(400));
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { return !JobOf(s, SteamId(400)); });
    runner.block = false;
    service.Uninstall(SteamId(100));
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) {
      std::lock_guard<std::mutex> lock(runner.mutex);
      return !Installed(s, SteamId(100)) && runner.removed.size() >= 2;
    });
    {
      std::lock_guard<std::mutex> lock(runner.mutex);
      CHECK(std::find(runner.removed.begin(), runner.removed.end(), (root / "400").string()) != runner.removed.end());
      CHECK(std::find(runner.removed.begin(), runner.removed.end(), (root / "100").string()) != runner.removed.end());
    }

    // Without a session (Playden may still be restoring it) the job waits, queued, and says why.
    sessions.present = false;
    service.Install(SteamId(510));
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) {
      auto* job = JobOf(s, SteamId(510));
      return job && job->state == InstallJobState::kQueued && job->failure == "Waiting for the Steam sign-in.";
    });
    // Once the sign-in is there it carries on by itself.
    sessions.present = true;
    service.Resume(SteamId(510));
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { return Installed(s, SteamId(510)) && !JobOf(s, SteamId(510)); });
    // A waiting job the player pauses comes back paused after a restart.
    sessions.present = false;
    service.Install(SteamId(500));
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { auto* job = JobOf(s, SteamId(500)); return job && !job->failure.empty(); });
    service.Pause(SteamId(500));
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { auto* job = JobOf(s, SteamId(500)); return job && job->state == InstallJobState::kPaused; });
  }
  {
    // The registry survives a restart: the finished 300 and failed 500 are found again.
    std::ifstream registry(root / ".playden-games");
    const std::string text((std::istreambuf_iterator<char>(registry)), std::istreambuf_iterator<char>());
    CHECK(text.find("300") != std::string::npos);
    InstallService again(runner, root.string());
    CHECK(Installed(again.Snapshot(), SteamId(300)));
    // 500 was paused before it wrote anything; it comes back paused instead of disappearing.
    const auto restored = again.Snapshot();
    auto* failed = JobOf(restored, SteamId(500));
    CHECK(failed && failed->state == InstallJobState::kPaused && !failed->failure.empty());
  }
  std::filesystem::remove_all(root);

  {
    // Downloads that were running or queued when Playden stopped carry on after the restart (a
    // game started, or Playden was restarted); one the player paused waits for Resume.
    const auto resume_root = std::filesystem::temp_directory_path() / ("playden-install-resume-" + std::to_string(::getpid()));
    std::filesystem::remove_all(resume_root);
    Sessions resume_sessions;
    Runner resume_runner(resume_sessions);
    {
      InstallService service(resume_runner, resume_root.string());
      resume_runner.block = true;
      service.Install(SteamId(600));
      AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { auto* job = JobOf(s, SteamId(600)); return job && job->state == InstallJobState::kRunning; });
      service.Install(SteamId(700));
      service.Install(SteamId(800));
      service.Pause(SteamId(800));
    }
    std::ifstream registry(resume_root / ".playden-games");
    const std::string text((std::istreambuf_iterator<char>(registry)), std::istreambuf_iterator<char>());
    auto line_of = [&](const std::string& id) {
      const auto at = text.find(id + "\t");
      return at == std::string::npos ? std::string() : text.substr(at, text.find('\n', at) - at);
    };
    CHECK(!line_of("600").empty() && line_of("600").find("paused") == std::string::npos);
    CHECK(!line_of("700").empty() && line_of("700").find("paused") == std::string::npos);
    CHECK(line_of("800").find("\tpaused") != std::string::npos);
    resume_runner.block = false;
    InstallService again(resume_runner, resume_root.string());
    AwaitAt(__LINE__, again, [](const InstallSnapshot& s) { return Installed(s, SteamId(600)) && Installed(s, SteamId(700)); });
    const auto restored = again.Snapshot();
    auto* paused = JobOf(restored, SteamId(800));
    CHECK(paused && paused->state == InstallJobState::kPaused);
    std::filesystem::remove_all(resume_root);
  }

  // Several volumes: the primary keeps the registry; new installs follow the default volume.
  const auto primary = std::filesystem::temp_directory_path() / ("playden-install-primary-" + std::to_string(::getpid()));
  const auto second = std::filesystem::temp_directory_path() / ("playden-install-second-" + std::to_string(::getpid()));
  std::filesystem::remove_all(primary);
  std::filesystem::remove_all(second);
  std::filesystem::create_directories(primary / "100");
  std::ofstream(primary / "100" / ".playden-install.json") << "{\"install_bytes\":10}";
  std::filesystem::create_directories(second / "600");
  std::ofstream(second / "600" / ".playden-install.json") << "{\"install_bytes\":60}";
  // Legacy line (primary), a game on a drive that is absent now, a game on the second drive, and junk.
  std::ofstream(primary / ".playden-games") << "100\n500\tusb0\t1234\n600\tm2\t0\n700\tBAD VOLUME\t1\n";
  const std::vector<InstallVolume> volumes = {
      {"internal", "Console storage", primary.string(), true},
      {"m2", "M.2 SSD", second.string(), true},
      {"usb0", "USB drive", (second / "absent").string(), false},
  };
  sessions.present = true;
  {
    Runner multi(sessions);
    InstallService service(multi, volumes);
    auto start = service.Snapshot();
    CHECK(start.default_volume_id == "internal");
    CHECK(start.volumes.size() == 3);
    CHECK(start.installed.size() == 3);
    const auto on = [&](GameId id) {
      for (const auto& game : start.installed) if (game.id == id) return &game;
      return static_cast<const InstalledGame*>(nullptr);
    };
    CHECK(on(SteamId(100)) && on(SteamId(100))->volume_id == "internal" && on(SteamId(100))->available && on(SteamId(100))->install_bytes == 10);
    CHECK(on(SteamId(500)) && on(SteamId(500))->volume_id == "usb0" && !on(SteamId(500))->available && on(SteamId(500))->install_bytes == 1234);
    CHECK(on(SteamId(600)) && on(SteamId(600))->volume_id == "m2" && on(SteamId(600))->available && on(SteamId(600))->install_bytes == 60);
    CHECK(!on(SteamId(700)));

    service.SetDefaultVolume("usb0");  // unavailable: ignored
    CHECK(service.Snapshot().default_volume_id == "internal");
    // A refused write (a full disk) keeps the choice for the session and says it wasn't saved.
    std::filesystem::permissions(primary, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
    service.SetDefaultVolume("m2");
    CHECK(service.Snapshot().default_volume_id == "m2" && !service.Snapshot().default_volume_saved);
    std::filesystem::permissions(primary, std::filesystem::perms::owner_all);
    CHECK(service.RootFor(SteamId(800)) == (second / "800").string());
    CHECK(service.RootFor(SteamId(100)) == (primary / "100").string());

    service.Install(SteamId(800));
    AwaitAt(__LINE__, service, [](const InstallSnapshot& s) { return Installed(s, SteamId(800)); });
    {
      std::lock_guard<std::mutex> lock(multi.mutex);
      CHECK(multi.install_roots.size() == 1 && multi.install_roots[0] == (second / "800").string());
    }
    // With room again, the next registry write saves the choice too, without choosing it again.
    CHECK(service.Snapshot().default_volume_saved);
    for (const auto& game : service.Snapshot().installed) if (game.id == SteamId(800)) CHECK(game.volume_id == "m2");

    service.Uninstall(SteamId(500));  // its drive is absent: nothing to delete, the game stays listed
    CHECK(Installed(service.Snapshot(), SteamId(500)));
    service.Uninstall(SteamId(600));
    AwaitAt(__LINE__, service, [&](const InstallSnapshot& s) {
      std::lock_guard<std::mutex> lock(multi.mutex);
      return !Installed(s, SteamId(600)) && !multi.removed.empty();
    });
    {
      std::lock_guard<std::mutex> lock(multi.mutex);
      CHECK(multi.removed.back() == (second / "600").string());
    }
  }
  {
    // The default volume and every game's volume survive a restart.
    Runner multi(sessions);
    InstallService again(multi, volumes);
    const auto snapshot = again.Snapshot();
    CHECK(snapshot.default_volume_id == "m2");
    CHECK(Installed(snapshot, SteamId(800)) && Installed(snapshot, SteamId(500)) && Installed(snapshot, SteamId(100)) && !Installed(snapshot, SteamId(600)));
    for (const auto& game : snapshot.installed) {
      if (game.id == SteamId(800)) CHECK(game.volume_id == "m2" && game.available);
      if (game.id == SteamId(500)) CHECK(game.volume_id == "usb0" && !game.available && game.install_bytes == 1234);
    }
  }
  {
    // A game whose folder is missing from a present drive stays listed, unavailable, and is
    // saved again; it is available once its folder is back, and Uninstall can forget it.
    std::filesystem::rename(second / "800", second / "800.aside");
    {
      Runner multi(sessions);
      InstallService missing(multi, volumes);
      bool listed = false;
      for (const auto& game : missing.Snapshot().installed)
        if (game.id == SteamId(800)) listed = !game.available && game.volume_id == "m2" && game.install_bytes > 0;
      CHECK(listed);
      missing.SetDefaultVolume("internal");  // any save writes the registry again
      missing.SetDefaultVolume("m2");
      missing.Install(SteamId(900));
      AwaitAt(__LINE__, missing, [](const InstallSnapshot& s) { return Installed(s, SteamId(900)); });
    }
    std::filesystem::rename(second / "800.aside", second / "800");
    {
      Runner multi(sessions);
      InstallService back(multi, volumes);
      bool available = false;
      for (const auto& game : back.Snapshot().installed)
        if (game.id == SteamId(800)) available = game.available;
      CHECK(available);
    }
    std::filesystem::rename(second / "800", second / "800.aside");
    {
      Runner multi(sessions);
      InstallService forget(multi, volumes);
      forget.Uninstall(SteamId(800));
      AwaitAt(__LINE__, forget, [](const InstallSnapshot& s) { return !Installed(s, SteamId(800)); });
      // Its path names no install now, so nothing is removed.
      std::lock_guard<std::mutex> lock(multi.mutex);
      CHECK(multi.removed.empty());
    }
    {
      Runner multi(sessions);
      InstallService after(multi, volumes);
      CHECK(!Installed(after.Snapshot(), SteamId(800)));
    }
  }
  {
    // A remembered default whose drive is now absent falls back to the primary volume.
    auto without_m2 = volumes;
    without_m2[1].available = false;
    Runner multi(sessions);
    InstallService fallback(multi, without_m2);
    CHECK(fallback.Snapshot().default_volume_id == "internal");
    for (const auto& game : fallback.Snapshot().installed)
      if (game.id == SteamId(800)) CHECK(!game.available);
  }
  std::filesystem::remove_all(primary);
  std::filesystem::remove_all(second);
  std::puts("install service tests passed");
}
