// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Epic's game details on its own 1 MiB-stack worker thread: computes unique-chunk download bytes, installed file
// bytes, relative launch executable and eligibility (Windows build present, no partner launcher, no unsupported
// ownership token) from Epic's catalog and BuildPatch manifest.
//
// An installed game (SetInstalled) whose record has `epic`: update.newer when the build Epic names now (its build
// version or its manifest's SHA-1) differs from the record's; builds are compared as opaque strings. update.target is
// epic::UpdateTarget of that build. No update when the game is not installed, its record has no `epic`, or it isn't
// installable now.
//
// CheckInstalled asks again for installed games, behind every page's request, and CheckProgress counts them as
// GogDetailsSource's check does: asked when the worker takes one, answered when Pump hands its answer out, failed when
// that answer is. The check's answers are never dropped: the worker takes no more of the check while kMaximumEvents
// of them wait.
//
// Measure sizes an installed game's update (SizeRequest::update), behind the check: the live build's manifest against
// the installed plan (epic/update_diff.h, as the update's staging decides what to download). A game with an update
// under way (.playden-update/update.json) is not measured. Answers are kept on the worker by the folder, the record's
// build and the new one, so measuring again asks Epic nothing.
//
// The catalog item cache is read and written without waiting for the effective UID (CatalogCache::LoadIfFree): while
// the runtime worker holds it for a batch, a page asks Epic for the item instead ("details catalog cache=busy").
//
// epic.log gets "details result=<kind>", "details update result=newer|current|none" and "details size result=
// measured|skipped|failed changed=N removed=N" lines with counts only: never an ID, a URL or a token.

#include "epic/catalog_cache.h"
#include "epic/http.h"
#include "epic/session.h"
#include "installs/install_record.h"
#include "stores/details_source.h"

#include <atomic>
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

class EpicDetailsSource final : public DetailsSource {
 public:
  using LogSink = std::function<void(const std::string&)>;
  using InstalledLookup = std::function<std::optional<installs::InstalledRecord>(const GameId&)>;
  using RootLookup = std::function<std::optional<std::string>(const GameId&)>;

  static constexpr const char* kNoWindowsReason = "Epic has no Windows version of this game to install.";
  static constexpr const char* kPartnerLauncherReason =
      "This Epic game uses a separate launcher and can't be installed here.";
  static constexpr std::size_t kMaximumPending = 64;
  static constexpr std::size_t kMaximumEvents = 64;
  static constexpr std::size_t kWorkerStackBytes = 1024 * 1024;

  EpicDetailsSource(epic::Session& session, std::function<epic::Transport()> make_transport, std::string user_root,
                    LogSink log = {});
  ~EpicDetailsSource() override;
  EpicDetailsSource(const EpicDetailsSource&) = delete;
  EpicDetailsSource& operator=(const EpicDetailsSource&) = delete;

  // Set before the first request; called on the worker. An installed game's record (none: not installed), for its
  // update; an installed game's folder, for its update's size.
  void SetInstalled(InstalledLookup installed);
  void SetInstallRoot(RootLookup root);
  // Settings › Game language as a Steam code, for the sizes of a game that isn't installed (#1484): an installed game's
  // are its record's language. Set before the first request; called on the worker.
  void SetContentLanguage(std::function<std::string()> language);

  Store store() const override { return Store::kEpic; }
  void Request(const GameId& id, std::uint64_t generation) override;
  void RequestFirst(const GameId& id, std::uint64_t generation) override;
  void Refresh(const GameId& id, std::uint64_t generation, bool first = false) override;
  void Invalidate(std::uint64_t generation) override;
  std::vector<GameDetails> Pump(std::size_t maximum) override;
  // Epic ids only, each once. False when stopping, the ids hold no Epic game, or a check of this generation runs.
  bool CheckInstalled(const std::vector<GameId>& ids, std::uint64_t generation) override;
  steam::InstalledCheck CheckProgress() override;
  // An update's size only (request.update, an Epic id); false for anything else, when stopping, or when
  // kMaximumPending wait.
  bool Measure(const steam::SizeRequest& request, std::uint64_t generation) override;
  std::vector<steam::MeasuredSize> PumpMeasured() override;
  void Shutdown() override;

 private:
  // An answer and the check that asked for it (its serial), 0 for a page's.
  struct Event {
    GameDetails details;
    std::uint64_t check = 0;
  };
  void Queue(const GameId& id, std::uint64_t generation, bool first, bool again);
  void ResetLocked(std::uint64_t generation);
  bool CheckRoomLocked() const;
  void PushLocked(GameDetails details, std::uint64_t check);
  void Run();
  void EnsureTransport();
  GameDetails Fetch(const GameId& id, std::uint64_t generation, const std::atomic<bool>& cancel);
  steam::MeasuredSize MeasureUpdate(const steam::SizeRequest& request, std::uint64_t generation,
                                    const std::atomic<bool>& cancel);
  // A token, with the owned assets read for it (one retry after a 401); `status` says why not.
  bool Ready(const std::atomic<bool>& cancel, epic::AccessToken* token, epic::ApiStatus* status);
  bool EnsureOwnedAssets(std::string_view access_token, std::uint64_t session_gen, const std::atomic<bool>& cancel,
                         epic::ApiStatus* out_status);
  void Log(const std::string& line) const;

  epic::Session& session_;
  std::function<epic::Transport()> make_transport_;
  epic::CatalogCache catalog_cache_;
  LogSink log_;
  InstalledLookup installed_;
  RootLookup install_root_;
  std::function<std::string()> content_language_;

  mutable std::mutex mutex_;
  std::condition_variable wake_;
  std::deque<GameId> pending_;
  std::set<GameId> requested_;
  std::deque<Event> events_;
  std::deque<GameId> check_pending_;  // the check's games not yet asked
  std::set<GameId> check_waiting_;    // asked by the check, not yet handed out by Pump
  steam::InstalledCheck check_;
  std::uint64_t check_serial_ = 0;
  std::deque<steam::SizeRequest> measure_pending_;
  std::set<steam::SizeRequest> measure_requested_;  // queued or being measured
  std::deque<steam::MeasuredSize> measured_;
  std::shared_ptr<std::atomic<bool>> active_cancel_;
  std::uint64_t generation_ = 0;
  bool stopping_ = false;
  bool started_ = false;
  bool joined_ = false;
  pthread_t worker_{};

  epic::Transport transport_;
  bool transport_made_ = false;
  std::uint64_t assets_session_gen_ = 0;
  std::map<std::string, epic::Asset> assets_by_catalog_;
  // The build Epic last named for each game (by catalog item ID), by a fetch or a measure.
  std::map<std::string, std::string> latest_builds_;
  // Measured updates, by the folder, the record's build and the new one; for measured_generation_ only.
  struct Measured {
    std::uint64_t download_bytes = 0;
    std::uint64_t staged_bytes = 0;
    std::uint64_t install_bytes = 0;
    std::uint64_t target = 0;
    std::uint64_t changed = 0;
    std::uint64_t removed = 0;
  };
  std::map<std::string, Measured> measured_updates_;
  std::uint64_t measured_generation_ = 0;
};

}  // namespace playden::stores
