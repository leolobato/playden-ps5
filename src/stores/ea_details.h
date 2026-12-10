// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// EA's game details on their own worker thread, for the game's page: what installing the live build takes in each
// language its installerdata.xml names (EaInstallRunner::Measure, read from the build's ZIP directory with range
// requests), for the install sheet's Language row and an installed game's Language action.
//
// - languages: the Steam codes the build can be installed in, when there are two or more; versions: one "public"
//   entry with each language's sizes. download_bytes and install_bytes are the chosen language's: an installed game's
//   record's, else Settings › Game language's, else English.
// - What EA said is kept by game for kKeepSeconds (Jade Empire's directory is 17 MB): opening the page again, Refresh
//   after an install or a language change, or another language asks EA nothing. The sizes are the build's; the chosen
//   language is read again for each answer. A new sign-in forgets them.
// - Signed out, EA out of reach: `failed`, so the page asks again later; a game no offer of which has a live build
//   (or that isn't listed yet) is answered as not installable here.
// - No updates: the page's update state is "none" (EaInstallRunner doesn't update games yet).
//
// ea.log gets "details result=<ok|failed|no_build> languages=N" lines: never an ID, an address or a token.

#include "ea/installer.h"
#include "installs/install_record.h"
#include "stores/details_source.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <set>
#include <string>
#include <vector>

namespace playden::stores {

class EaDetailsSource final : public DetailsSource {
 public:
  using LogSink = std::function<void(const std::string&)>;
  // EaInstallRunner::Measure: the game, an installed game's offer (or empty), cancel.
  using Measure = std::function<ea::EaInstaller::Survey(const GameId&, const std::string&, const std::atomic<bool>&)>;
  using InstalledLookup = std::function<std::optional<installs::InstalledRecord>(const GameId&)>;
  using Clock = std::function<std::chrono::steady_clock::time_point()>;

  static constexpr const char* kNoBuildReason = "EA has no build of this game to install.";
  static constexpr std::size_t kMaximumPending = 64;
  static constexpr std::size_t kMaximumEvents = 64;
  static constexpr std::size_t kWorkerStackBytes = 1024 * 1024;
  static constexpr int kKeepSeconds = 30 * 60;

  EaDetailsSource(Measure measure, std::function<std::string()> content_language, InstalledLookup installed,
                  LogSink log = {}, Clock clock = {});
  ~EaDetailsSource() override;
  EaDetailsSource(const EaDetailsSource&) = delete;
  EaDetailsSource& operator=(const EaDetailsSource&) = delete;

  Store store() const override { return Store::kEa; }
  void Request(const GameId& id, std::uint64_t generation) override;
  void RequestFirst(const GameId& id, std::uint64_t generation) override;
  void Refresh(const GameId& id, std::uint64_t generation, bool first = false) override;
  void Invalidate(std::uint64_t generation) override;
  std::vector<GameDetails> Pump(std::size_t maximum) override;
  void Shutdown() override;

  // The details for a survey, in `language` (a Steam code; empty: English). Public for tests.
  static GameDetails DetailsFor(const GameId& id, std::uint64_t generation, const ea::EaInstaller::Survey& survey,
                                const std::string& language);

 private:
  struct Kept {
    ea::EaInstaller::Survey survey;
    std::chrono::steady_clock::time_point at;
  };
  void Queue(const GameId& id, std::uint64_t generation, bool first, bool again);
  void ResetLocked(std::uint64_t generation);
  void Run();
  GameDetails Fetch(const GameId& id, std::uint64_t generation, const std::atomic<bool>& cancel);
  std::chrono::steady_clock::time_point Now() const;
  void Log(const std::string& line) const;

  Measure measure_;
  std::function<std::string()> content_language_;
  InstalledLookup installed_;
  LogSink log_;
  Clock clock_;

  mutable std::mutex mutex_;
  std::condition_variable wake_;
  std::deque<GameId> pending_;
  std::set<GameId> requested_;
  std::deque<GameDetails> events_;
  std::map<GameId, Kept> kept_;
  std::uint64_t generation_ = 0;
  std::shared_ptr<std::atomic<bool>> active_cancel_;
  bool stopping_ = false;
  bool started_ = false;
  bool joined_ = false;
  pthread_t worker_{};
};

}  // namespace playden::stores
