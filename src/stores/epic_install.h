// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Epic's install runner: the install service's runner for Store::kEpic. Downloads a Windows BuildPatch build with
// epic::EpicInstaller, stages Playden's pinned epic-launch.exe into <root>/.playden-epic/epic-launch.exe, writes
// .playden-install.json (FormatEpicInstallRecord) atomically last, and deletes .playden-download.

#include "epic/http.h"
#include "epic/installer.h"
#include "epic/session.h"
#include "installs/install_service.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>

namespace playden::stores {

class EpicInstallRunner final : public installs::InstallRunner {
 public:
  static constexpr const char* kWaitingForSignIn = "Downloads paused · Sign in to Epic";
  static constexpr const char* kWaitingForEpic = "Waiting to reach Epic. It tries again by itself.";
  static constexpr const char* kOwnershipTokenUnsupported =
      "Epic games that use an ownership token aren't supported yet.";
  static constexpr const char* kPartnerLauncherUnsupported =
      "Requires a third-party launcher that Playden can't run.";
  static constexpr const char* kChunkUnavailable = "Epic's download for this game is incomplete. Try again later.";

  using FreeBytes = std::function<std::optional<std::uint64_t>(const std::string& path)>;

  struct Tuning {
    int parallel = epic::kDefaultParallel;
    epic::ChunkPause pause;
    bool allow_ownership_token = false;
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

  std::string Remove(const std::string& root) override;
  std::string DownloadServerName() const override;

 private:
  Result Run(const GameId& id, const std::string& root, const installs::InstallOptions& options,
             const std::atomic<bool>& cancel,
             const std::function<void(std::uint64_t, std::uint64_t, std::uint64_t)>& progress);
  Result Finish(const GameId& id, const std::string& root, const std::string& steam_language,
                const epic::EpicInstaller::Outcome& outcome);
  bool SessionReady(const std::atomic<bool>& cancel, const std::string& game, Result* result);
  bool Stopped(epic::EpicInstaller::Outcome::Error error, const std::atomic<bool>& cancel, Result* result);
  epic::EpicInstaller MakeInstaller();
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
};

}  // namespace playden::stores
