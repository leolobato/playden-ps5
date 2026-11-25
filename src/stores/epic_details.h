// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Epic's game details on its own 1 MiB-stack worker thread: computes unique-chunk download bytes, installed file
// bytes, relative launch executable and eligibility (Windows build present, no partner launcher, no unsupported
// ownership token) from Epic's catalog and BuildPatch manifest.

#include "epic/catalog_cache.h"
#include "epic/http.h"
#include "epic/session.h"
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
#include <pthread.h>
#include <set>
#include <string>
#include <vector>

namespace playden::stores {

class EpicDetailsSource final : public DetailsSource {
 public:
  using LogSink = std::function<void(const std::string&)>;

  static constexpr const char* kNoWindowsReason = "Epic has no Windows version of this game to install.";
  static constexpr const char* kPartnerLauncherReason =
      "This Epic game uses a separate launcher and can't be installed here.";
  static constexpr const char* kOwnershipTokenUnsupportedReason =
      "Epic games that use an ownership token aren't supported yet.";
  static constexpr std::size_t kMaximumPending = 64;
  static constexpr std::size_t kMaximumEvents = 64;
  static constexpr std::size_t kWorkerStackBytes = 1024 * 1024;

  EpicDetailsSource(epic::Session& session, std::function<epic::Transport()> make_transport, std::string user_root,
                    LogSink log = {});
  ~EpicDetailsSource() override;
  EpicDetailsSource(const EpicDetailsSource&) = delete;
  EpicDetailsSource& operator=(const EpicDetailsSource&) = delete;

  Store store() const override { return Store::kEpic; }
  void Request(const GameId& id, std::uint64_t generation) override;
  void RequestFirst(const GameId& id, std::uint64_t generation) override;
  void Refresh(const GameId& id, std::uint64_t generation, bool first = false) override;
  void Invalidate(std::uint64_t generation) override;
  std::vector<GameDetails> Pump(std::size_t maximum) override;
  void Shutdown() override;

 private:
  void Queue(const GameId& id, std::uint64_t generation, bool first, bool again);
  void ResetLocked(std::uint64_t generation);
  void PushLocked(GameDetails details);
  void Run();
  GameDetails Fetch(const GameId& id, std::uint64_t generation, const std::atomic<bool>& cancel);
  bool EnsureOwnedAssets(std::string_view access_token, std::uint64_t session_gen, const std::atomic<bool>& cancel,
                         epic::ApiStatus* out_status);
  void Log(const std::string& line) const;

  epic::Session& session_;
  std::function<epic::Transport()> make_transport_;
  epic::CatalogCache catalog_cache_;
  LogSink log_;

  mutable std::mutex mutex_;
  std::condition_variable wake_;
  std::deque<GameId> pending_;
  std::set<GameId> requested_;
  std::deque<GameDetails> events_;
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
};

}  // namespace playden::stores
