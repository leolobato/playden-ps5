// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Epic's install runner: the install service's runner for Store::kEpic. Downloads a Windows BuildPatch build with
// epic::EpicInstaller, stages Playden's pinned epic-launch.exe into <root>/.playden-epic/epic-launch.exe, writes
// .playden-install.json (FormatEpicInstallRecord) atomically last, and deletes .playden-download.
//
// An update (Update) brings an installed game to the build Epic names now, in its work folder <root>/.playden-update/
// (stores/epic_update.h describes it), while the game stays installed and playable:
// (a) an update.json past staging (also after a restart) is put in place at once, signed out and offline too, once
//     `may_apply` lets it: asked before anything else, false waits with kWaitingForGame;
// (b) otherwise it reads the install record (without its "epic" object the game can't be updated; an ownership-token
//     game is refused as its install is). An update staged in full already (EpicUpdateStaged: the game was running
//     when its files finished) goes on at (d) with no session. Otherwise it needs a session as an install does,
//     writes update.json {phase staging}, deletes .playden-update/record and stages the changed files with
//     EpicInstaller (Target::update) (kDownloading);
// (c) once staged, writes the new record to .playden-update/record (synced: the new build, size, file count and
//     launch; the installed language, DLC and install tags kept) before the phase leaves staging, so an interrupted
//     apply finishes from it;
// (d) checks every folder the new build needs can be made (a file the game wrote in the way fails the update while
//     the game is still playable), then asks `may_apply`: false waits with kWaitingForGame, everything staged;
// (e) sets the phase to replacing, reports kApplying and ApplyEpicUpdate puts the files in place.
// A game whose folder is gone (its drive unplugged) fails at once and nothing is made where it was. DiscardUpdate
// deletes a canceled update's work folder (DiscardEpicUpdate), refused once replacing has started.
//
// install.log gets "epic update game=epic-<id> step=<plan|stage|record|apply|finish> result=<..>" lines with counts
// and "epic update-discard result=<..>": never the account, a token, a path or an address.

#include "epic/http.h"
#include "epic/installer.h"
#include "epic/session.h"
#include "installs/install_service.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace playden::stores {

class EpicInstallRunner final : public installs::InstallRunner {
 public:
  static constexpr const char* kWaitingForSignIn = "Downloads paused · Sign in to Epic";
  static constexpr const char* kWaitingForEpic = "Waiting to reach Epic. It tries again by itself.";
  static constexpr const char* kPartnerLauncherUnsupported =
      "Requires a third-party launcher that Playden can't run.";
  static constexpr const char* kChunkUnavailable = "Epic's download for this game is incomplete. Try again later.";
  // After kNetworkStopsBeforeFailing runs in a row stopped by the network with nothing downloaded between them, the
  // job stops waiting and says what was out of reach (#1476): the console's DNS, or Epic.
  static constexpr int kNetworkStopsBeforeFailing = 8;
  static constexpr const char* kCantFindEpic =
      "The PS5 couldn't find Epic's servers. Check its DNS settings, then retry the download.";
  static constexpr const char* kCantReachEpic =
      "Can't reach Epic. Check the PS5's internet connection, then retry the download.";

  using FreeBytes = std::function<std::optional<std::uint64_t>(const std::string& path)>;

  struct Tuning {
    int parallel = epic::kDefaultParallel;
    epic::ChunkPause pause;
  };

  EpicInstallRunner(epic::Session& session, std::function<epic::Transport()> make_transport,
                    std::function<std::string()> content_language, std::string launcher_exe_path,
                    std::function<void(const std::string&)> log, FreeBytes free_bytes = {});

  void SetTuning(Tuning tuning) { tuning_ = std::move(tuning); }
  void SetExpectedLauncherSha256(std::string sha256) { expected_launcher_sha256_ = std::move(sha256); }
  // How long a job waits for the saved Epic session to be restored before deciding it is signed out (tests: shorter).
  void SetSettleTimeout(std::chrono::milliseconds timeout) { settle_timeout_ = timeout; }
  static constexpr std::chrono::milliseconds kSettleTimeout{30000};

  Result Install(const GameId& id, const std::string& root, const installs::InstallOptions& options,
                 const std::atomic<bool>& cancel,
                 const std::function<void(std::uint64_t done, std::uint64_t total, std::uint64_t held)>& progress,
                 const std::function<void(installs::InstallStep)>& step) override;

  // The update described at the top. It keeps the installed language; `options` choose nothing (Epic updates have no
  // choices yet).
  Result Update(const GameId& id, const std::string& root, const installs::InstallOptions& options,
                const std::atomic<bool>& cancel,
                const std::function<void(std::uint64_t done, std::uint64_t total, std::uint64_t held)>& progress,
                const std::function<void(installs::InstallStep)>& step, const std::function<bool()>& may_apply) override;
  // DiscardEpicUpdate: empty, or why not.
  std::string DiscardUpdate(const std::string& root) override;
  std::string Remove(const std::string& root) override;
  std::string DownloadServerName() const override;
  // A new job for the game starts its own count of network stops.
  void Queued(const GameId& id) override;

 private:
  // What a run's requests last failed with, for its log line and the player's message.
  struct NetworkTrace {
    std::mutex mutex;
    std::string last_failure;  // steam::HttpFailureName, or "status=<code>" for a 429 or 5xx answer
    bool lookup_failed = false;
    std::atomic<std::uint64_t> chunks{0};  // chunks downloaded: the run got somewhere
  };

  Result Run(const GameId& id, const std::string& root, const installs::InstallOptions& options,
             const std::atomic<bool>& cancel,
             const std::function<void(std::uint64_t, std::uint64_t, std::uint64_t)>& progress);
  Result Finish(const GameId& id, const std::string& root, const std::string& steam_language,
                const epic::EpicInstaller::Outcome& outcome);
  Result RunUpdate(const GameId& id, const std::string& root, const std::atomic<bool>& cancel,
                   const std::function<void(std::uint64_t, std::uint64_t, std::uint64_t)>& progress,
                   const std::function<void(installs::InstallStep)>& step, const std::function<bool()>& may_apply);
  // ApplyEpicUpdate, its outcome as a Result.
  Result Apply(const GameId& id, const std::string& root, const std::atomic<bool>& cancel);
  bool SessionReady(const std::atomic<bool>& cancel, const std::string& game, Result* result);
  bool Stopped(epic::EpicInstaller::Outcome::Error error, const std::atomic<bool>& cancel, Result* result);
  // After a run of the game `key` ends with `result`: counts a network wait (retry_later with kWaitingForEpic) unless
  // the run downloaded a chunk, and turns the kNetworkStopsBeforeFailing-th one in a row into a failure; any other end
  // starts the count again.
  void CountNetworkStop(const std::string& key, const std::string& game, NetworkTrace& trace, Result* result);
  // The last failure the run's requests met, " last=<...>", or empty.
  static std::string LastFailure(NetworkTrace& trace);
  epic::EpicInstaller MakeInstaller(std::shared_ptr<NetworkTrace> trace);
  std::uint64_t Free(const std::string& path) const;
  void Log(const std::string& line) const;

  epic::Session& session_;
  std::function<epic::Transport()> make_transport_;
  std::function<std::string()> content_language_;
  std::string launcher_exe_path_;
  std::string expected_launcher_sha256_;
  std::function<void(const std::string&)> log_;
  FreeBytes free_bytes_;
  Tuning tuning_;
  std::chrono::milliseconds settle_timeout_ = kSettleTimeout;

  mutable std::mutex endpoint_mutex_;
  std::string endpoint_;

  std::mutex network_mutex_;
  std::map<std::string, int> network_stops_;  // per game key: network stops in a row
};

}  // namespace playden::stores
