// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Epic's library source on its own worker thread: fetches Windows Live assets + paged library records, filters out
// Unreal Marketplace / Mods / standalone DLC / digital extras / partner-launcher stubs, resolves duplicate
// catalogItemId claims deterministically (preferring installed bindings), caches catalog metadata per item in
// epic::CatalogCache, and persists the merged snapshot to library-epic-<account_key>.cache.

#include "epic/catalog_cache.h"
#include "epic/http.h"
#include "epic/session.h"
#include "library/cache.h"
#include "library/collections_cache.h"
#include "library/service.h"
#include "stores/library_source.h"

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
#include <string>
#include <thread>
#include <vector>

namespace playden::stores {

class EpicLibrarySource final : public LibrarySource {
 public:
  using LogSink = std::function<void(const std::string&)>;
  using InstalledBindingsLookup = std::function<std::map<std::string, epic::InstalledAssetBinding>()>;

  EpicLibrarySource(epic::Session& session, epic::Transport transport, LibraryCache& epic_cache, std::string user_root,
                    LogSink log = {}, std::function<std::uint64_t()> unix_seconds = {},
                    InstalledBindingsLookup installed_bindings = {}, CollectionsRepository* collections = nullptr);
  ~EpicLibrarySource() override;
  EpicLibrarySource(const EpicLibrarySource&) = delete;
  EpicLibrarySource& operator=(const EpicLibrarySource&) = delete;

  Store store() const override { return Store::kEpic; }
  std::uint64_t Refresh(std::uint64_t account, std::uint64_t generation) override;
  std::uint64_t LoadCached(std::uint64_t account, std::uint64_t generation) override;
  std::uint64_t Clear(std::uint64_t account, std::uint64_t generation) override;
  void Invalidate(std::uint64_t generation) override;
  void Shutdown() override;
  std::vector<LibraryEvent> Pump(std::size_t max_events) override;

  // The Epic namespace and title of a game this run's refreshes listed (any thread): the store's GraphQL content is
  // asked by namespace and matched by item or title. Nothing for a game no refresh has listed yet (a saved library
  // holds no namespaces).
  struct StoreKey {
    std::string namespace_id;
    std::string title;
  };
  std::optional<StoreKey> StoreKeyOf(const std::string& catalog_item_id) const;

  static constexpr std::size_t kBatchSize = 50;
  static constexpr std::size_t kMaxItemsWithoutAnswer = 3;

 private:
  enum class Command { kRefresh, kLoadCached, kClear };
  struct Job {
    Command command = Command::kRefresh;
    std::uint64_t request = 0;
    std::uint64_t account = 0;
    std::uint64_t generation = 0;
    std::shared_ptr<std::atomic<bool>> cancel;
  };

  std::uint64_t Submit(Command command, std::uint64_t account, std::uint64_t generation);
  bool Current(const Job& job) const;
  bool CurrentLocked(const Job& job) const;
  void Run();
  void ExecuteRefresh(const Job& job);
  void ExecuteLoadCached(const Job& job);
  void ExecuteClear(const Job& job);
  LibraryEvent Event(const Job& job, LibraryEventKind kind) const;
  void Emit(const Job& job, LibraryEvent event);
  void EmitFailure(const Job& job, LibraryError error, StorageError cache_error = StorageError::kNone,
                   bool cache_available = false);
  void PushLocked(LibraryEvent event, bool destructive_terminal = false);
  bool DestructiveLocked(std::uint64_t request) const;
  void DropEventsLocked();
  std::uint64_t Now() const;
  void Log(const std::string& line) const;
  // The player's Epic collections (read-only, #536's rail): the copy saved by an earlier refresh, and a fresh read
  // with the account's token (nothing when Epic can't give them: the saved copy stands).
  std::optional<std::vector<LibraryCollection>> SavedCollections(std::uint64_t account) const;
  std::optional<std::vector<LibraryCollection>> FetchCollections(const Job& job);

  epic::Session& session_;
  epic::Transport transport_;
  LibraryCache& cache_;
  epic::CatalogCache catalog_cache_;
  LogSink log_;
  std::function<std::uint64_t()> unix_seconds_;
  InstalledBindingsLookup installed_bindings_;
  CollectionsRepository* collections_ = nullptr;

  mutable std::mutex store_keys_mutex_;
  std::map<std::string, StoreKey> store_keys_;  // catalog item ID -> namespace and title

  mutable std::mutex mutex_;
  std::condition_variable wake_;
  std::deque<Job> pending_;
  std::shared_ptr<std::atomic<bool>> active_cancel_;
  std::optional<Command> active_command_;
  std::deque<LibraryEvent> events_;
  std::deque<std::uint64_t> destructive_requests_;
  std::uint64_t request_ = 0;
  std::uint64_t generation_ = 0;
  bool clear_barrier_ = false;
  bool stopping_ = false;
  bool joined_ = false;
  std::thread worker_;
};

}  // namespace playden::stores
