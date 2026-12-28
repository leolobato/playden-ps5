// SPDX-License-Identifier: GPL-3.0-or-later
#include "stores/epic_library.h"

#include "epic/api.h"
#include "epic/store_graphql.h"
#include "platform/secret.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <map>
#include <utility>

namespace playden::stores {
namespace {

constexpr std::size_t kMaximumPending = 16;
constexpr std::size_t kMaximumEvents = 64;
constexpr std::uint64_t kMaximumTimestamp = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
constexpr std::uint32_t kSchema = 8;

const char* ErrorName(LibraryError error) {
  switch (error) {
    case LibraryError::kNone: return "none";
    case LibraryError::kCanceled: return "canceled";
    case LibraryError::kNetwork: return "network";
    case LibraryError::kProtocol: return "protocol";
    case LibraryError::kCredentialsRevoked: return "revoked";
    case LibraryError::kNoSession: return "no_session";
    case LibraryError::kPersistence: return "persistence";
  }
  return "failed";
}

GameSummary Summary(const epic::CatalogItem& item) {
  GameSummary game;
  game.id = GameId{Store::kEpic, item.id};
  game.title = item.title;
  // Epic often leaves a catalog item's description as its title: that is none (the store page has the real one).
  if (epic::MeaningfulDescription(item.description, item.title)) game.description = item.description;
  game.developer = item.developer;
  game.artwork_source = item.cover_url;
  game.hero_source = item.hero_url;
  return game;
}

}  // namespace

EpicLibrarySource::EpicLibrarySource(epic::Session& session, epic::Transport transport, LibraryCache& epic_cache,
                                     std::string user_root, LogSink log, std::function<std::uint64_t()> unix_seconds,
                                     InstalledBindingsLookup installed_bindings, CollectionsRepository* collections)
    : session_(session),
      transport_(std::move(transport)),
      cache_(epic_cache),
      catalog_cache_(std::move(user_root)),
      log_(std::move(log)),
      unix_seconds_(std::move(unix_seconds)),
      installed_bindings_(std::move(installed_bindings)),
      collections_(collections),
      worker_([this] { Run(); }) {}

EpicLibrarySource::~EpicLibrarySource() { Shutdown(); }

void EpicLibrarySource::Log(const std::string& line) const {
  if (log_) log_(line);
}

std::uint64_t EpicLibrarySource::Now() const {
  std::uint64_t value = 0;
  if (unix_seconds_) {
    value = unix_seconds_();
  } else {
    value = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
  }
  return std::min(value, kMaximumTimestamp);
}

std::uint64_t EpicLibrarySource::Refresh(std::uint64_t account, std::uint64_t generation) {
  return Submit(Command::kRefresh, account, generation);
}

std::optional<EpicLibrarySource::StoreKey> EpicLibrarySource::StoreKeyOf(const std::string& catalog_item_id) const {
  std::lock_guard<std::mutex> lock(store_keys_mutex_);
  const auto found = store_keys_.find(catalog_item_id);
  if (found == store_keys_.end()) return std::nullopt;
  return found->second;
}

std::uint64_t EpicLibrarySource::LoadCached(std::uint64_t account, std::uint64_t generation) {
  return Submit(Command::kLoadCached, account, generation);
}

std::uint64_t EpicLibrarySource::Clear(std::uint64_t account, std::uint64_t generation) {
  return Submit(Command::kClear, account, generation);
}

bool EpicLibrarySource::DestructiveLocked(std::uint64_t request) const {
  return std::find(destructive_requests_.begin(), destructive_requests_.end(), request) !=
         destructive_requests_.end();
}

void EpicLibrarySource::DropEventsLocked() {
  events_.erase(std::remove_if(events_.begin(), events_.end(),
                               [this](const LibraryEvent& event) { return !DestructiveLocked(event.request_id); }),
                events_.end());
}

std::uint64_t EpicLibrarySource::Submit(Command command, std::uint64_t account, std::uint64_t generation) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (stopping_ || !account || generation < generation_ || clear_barrier_) return 0;
  DropEventsLocked();
  if (events_.size() >= kMaximumEvents) return 0;
  if (active_cancel_ && active_command_ != Command::kClear) active_cancel_->store(true);
  pending_.erase(std::remove_if(pending_.begin(), pending_.end(),
                                [](const Job& job) { return job.command != Command::kClear; }),
                 pending_.end());
  if (pending_.size() >= kMaximumPending) return 0;
  generation_ = generation;
  ++request_;
  pending_.push_back(Job{command, request_, account, generation, std::make_shared<std::atomic<bool>>(false)});
  if (command == Command::kClear) {
    clear_barrier_ = true;
    destructive_requests_.push_back(request_);
  } else {
    LibraryEvent loading;
    loading.kind = LibraryEventKind::kLoading;
    loading.request_id = request_;
    loading.account_id = account;
    loading.account_generation = generation;
    PushLocked(std::move(loading));
  }
  wake_.notify_one();
  return request_;
}

void EpicLibrarySource::Invalidate(std::uint64_t generation) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (generation < generation_) return;
  generation_ = generation;
  ++request_;
  if (active_cancel_ && active_command_ != Command::kClear) active_cancel_->store(true);
  pending_.erase(std::remove_if(pending_.begin(), pending_.end(),
                                [](const Job& job) { return job.command != Command::kClear; }),
                 pending_.end());
  DropEventsLocked();
  wake_.notify_one();
}

void EpicLibrarySource::Shutdown() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (joined_) return;
    stopping_ = true;
    if (active_cancel_ && active_command_ != Command::kClear) active_cancel_->store(true);
    pending_.erase(std::remove_if(pending_.begin(), pending_.end(),
                                  [](const Job& job) { return job.command != Command::kClear; }),
                   pending_.end());
    DropEventsLocked();
  }
  wake_.notify_one();
  if (worker_.joinable()) worker_.join();
  std::lock_guard<std::mutex> lock(mutex_);
  joined_ = true;
}

std::vector<LibraryEvent> EpicLibrarySource::Pump(std::size_t max_events) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<LibraryEvent> result;
  const auto count = std::min(max_events, events_.size());
  result.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    const auto request = events_.front().request_id;
    const auto kind = events_.front().kind;
    result.push_back(std::move(events_.front()));
    events_.pop_front();
    if (kind == LibraryEventKind::kCleared || kind == LibraryEventKind::kFailure) {
      const auto found = std::find(destructive_requests_.begin(), destructive_requests_.end(), request);
      if (found != destructive_requests_.end()) destructive_requests_.erase(found);
    }
  }
  return result;
}

void EpicLibrarySource::PushLocked(LibraryEvent event, bool destructive_terminal) {
  if (events_.size() >= kMaximumEvents) {
    const auto disposable = std::find_if(events_.begin(), events_.end(), [this](const LibraryEvent& existing) {
      return !DestructiveLocked(existing.request_id);
    });
    if (disposable == events_.end()) return;
    events_.erase(disposable);
  }
  (void)destructive_terminal;
  events_.push_back(std::move(event));
}

bool EpicLibrarySource::CurrentLocked(const Job& job) const {
  return !stopping_ && job.command != Command::kClear && job.request == request_ && job.generation == generation_ &&
         !job.cancel->load();
}

bool EpicLibrarySource::Current(const Job& job) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return CurrentLocked(job);
}

LibraryEvent EpicLibrarySource::Event(const Job& job, LibraryEventKind kind) const {
  LibraryEvent event;
  event.kind = kind;
  event.request_id = job.request;
  event.account_id = job.account;
  event.account_generation = job.generation;
  return event;
}

void EpicLibrarySource::Emit(const Job& job, LibraryEvent event) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!CurrentLocked(job)) return;
  if (event.kind == LibraryEventKind::kCached) {
    events_.erase(std::remove_if(events_.begin(), events_.end(),
                                 [&](const LibraryEvent& queued) {
                                   return queued.kind == LibraryEventKind::kCached && queued.request_id == job.request;
                                 }),
                  events_.end());
  }
  PushLocked(std::move(event));
}

void EpicLibrarySource::EmitFailure(const Job& job, LibraryError error, StorageError cache_error,
                                    bool cache_available) {
  Log(std::string("library result=") + ErrorName(error));
  std::lock_guard<std::mutex> lock(mutex_);
  if (job.command != Command::kClear && !CurrentLocked(job)) return;
  if (job.command == Command::kClear) clear_barrier_ = false;
  LibraryEvent event = Event(job, LibraryEventKind::kFailure);
  event.error = error;
  event.cache_error = cache_error;
  event.cache_available = cache_available;
  PushLocked(std::move(event), job.command == Command::kClear);
}

void EpicLibrarySource::Run() {
  for (;;) {
    Job job;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      wake_.wait(lock, [this] { return stopping_ || !pending_.empty(); });
      if (pending_.empty()) {
        if (stopping_) return;
        continue;
      }
      job = std::move(pending_.front());
      pending_.pop_front();
      active_cancel_ = job.cancel;
      active_command_ = job.command;
    }
    switch (job.command) {
      case Command::kRefresh: ExecuteRefresh(job); break;
      case Command::kLoadCached: ExecuteLoadCached(job); break;
      case Command::kClear: ExecuteClear(job); break;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    active_cancel_.reset();
    active_command_.reset();
  }
}

std::optional<std::vector<LibraryCollection>> EpicLibrarySource::SavedCollections(std::uint64_t account) const {
  if (!collections_) return std::nullopt;
  auto loaded = collections_->Load(account);
  if (!loaded.ok()) return std::nullopt;
  return std::move(loaded.value());
}

std::optional<std::vector<LibraryCollection>> EpicLibrarySource::FetchCollections(const Job& job) {
  if (!collections_) return std::nullopt;
  auto token = session_.Token(*job.cancel);
  const auto identity = session_.identity();
  if (token.status != epic::AccessToken::Status::kOk || token.generation != session_.generation() ||
      identity.account_key != job.account) {
    token.Wipe();
    Log("library collections result=no_token");
    return std::nullopt;
  }
  auto cfg = session_.config();
  auto result = epic::FetchCollections(transport_, cfg, identity.account_id, token.token, *job.cancel);
  cfg.Wipe();
  if (result.status == epic::ApiStatus::kUnauthorized) session_.InvalidateAccessToken(token.generation, token.token);
  token.Wipe();
  if (result.status != epic::ApiStatus::kOk) {
    Log("library collections status=" + std::to_string(result.http_status) + " pages=" + std::to_string(result.pages));
    return std::nullopt;
  }
  std::size_t members = 0;
  std::vector<LibraryCollection> collections;
  for (auto& entry : result.collections) {
    LibraryCollection collection;
    // Epic's favorites stay Epic's: named apart from Playden's own Favorites, never merged into them.
    collection.name = entry.id == epic::kFavoritesCollectionId ? std::string("Epic favorites") : std::move(entry.name);
    collection.id = std::move(entry.id);
    for (auto& id : entry.catalog_item_ids) collection.members.push_back(GameId{Store::kEpic, std::move(id)});
    members += collection.members.size();
    collections.push_back(std::move(collection));
  }
  Log("library collections=" + std::to_string(collections.size()) + " members=" + std::to_string(members) +
      " pages=" + std::to_string(result.pages));
  return collections;
}

void EpicLibrarySource::ExecuteLoadCached(const Job& job) {
  if (!Current(job)) return;
  auto loaded = cache_.Load(job.account);
  if (!loaded.ok() || loaded.value().retrieved_at_unix_seconds > kMaximumTimestamp) {
    EmitFailure(job, LibraryError::kPersistence, loaded.ok() ? StorageError::kInvalidData : loaded.error());
    return;
  }
  auto event = Event(job, LibraryEventKind::kCached);
  event.games = std::move(loaded.value().games);
  event.retrieved_at_unix_seconds = loaded.value().retrieved_at_unix_seconds;
  event.cache_available = true;
  if (auto saved = SavedCollections(job.account)) {
    event.collections = std::move(*saved);
    event.collections_known = true;
  }
  Emit(job, std::move(event));
}

void EpicLibrarySource::ExecuteClear(const Job& job) {
  auto cleared = cache_.Clear(job.account);
  // The saved collections go with the saved library.
  if (collections_) {
    const auto collections_cleared = collections_->Clear(job.account);
    if (cleared.ok() && !collections_cleared.ok()) cleared = collections_cleared;
  }
  const bool catalog = catalog_cache_.Clear();
  Log(std::string("library clear result=") + (cleared.ok() && catalog ? "ok" : "failed"));
  std::lock_guard<std::mutex> lock(mutex_);
  clear_barrier_ = false;
  LibraryEvent event = Event(job, LibraryEventKind::kCleared);
  if (!cleared.ok() || !catalog) {
    event.kind = LibraryEventKind::kFailure;
    event.error = LibraryError::kPersistence;
    event.cache_error = cleared.ok() ? StorageError::kRemoveFailed : cleared.error();
    event.cache_available = true;
  }
  PushLocked(std::move(event), true);
}

void EpicLibrarySource::ExecuteRefresh(const Job& job) {
  if (!Current(job)) return;
  if (session_.identity().account_key != job.account) {
    EmitFailure(job, LibraryError::kNoSession);
    return;
  }

  bool cache_available = false;
  // Acquisition dates from the saved library, kept when Epic's records have none for a game.
  std::map<GameId, std::uint64_t> saved_added_at;
  // The collections saved by an earlier refresh: sent with the saved library and every batch, kept if Epic can't give
  // them.
  std::optional<std::vector<LibraryCollection>> collections = SavedCollections(job.account);
  const auto with_collections = [&collections](LibraryEvent& event) {
    if (!collections) return;
    event.collections = *collections;
    event.collections_known = true;
  };
  {
    auto saved = cache_.Load(job.account);
    if (!Current(job)) return;
    if (saved.ok() && saved.value().retrieved_at_unix_seconds <= kMaximumTimestamp) {
      cache_available = true;
      for (const auto& game : saved.value().games)
        if (game.added_at_unix_seconds) saved_added_at.emplace(game.id, *game.added_at_unix_seconds);
      auto cached = Event(job, LibraryEventKind::kCached);
      cached.games = std::move(saved.value().games);
      cached.retrieved_at_unix_seconds = saved.value().retrieved_at_unix_seconds;
      cached.cache_available = true;
      with_collections(cached);
      Emit(job, std::move(cached));
    }
  }

  epic::AssetsResult assets;
  epic::LibraryRecordsResult records;
  epic::ClientConfig cfg;
  std::string active_token;
  std::uint64_t token_generation = 0;

  for (int attempt = 0; attempt < 2; ++attempt) {
    auto token = session_.Token(*job.cancel);
    if (!Current(job)) return;
    switch (token.status) {
      case epic::AccessToken::Status::kOk: break;
      case epic::AccessToken::Status::kRevoked:
        EmitFailure(job, LibraryError::kCredentialsRevoked, StorageError::kNone, cache_available);
        return;
      case epic::AccessToken::Status::kNetwork:
        EmitFailure(job, LibraryError::kNetwork, StorageError::kNone, cache_available);
        return;
      case epic::AccessToken::Status::kSignedOut:
        EmitFailure(job, LibraryError::kNoSession, StorageError::kNone, cache_available);
        return;
      case epic::AccessToken::Status::kCanceled: return;
    }
    if (token.generation != session_.generation() || session_.identity().account_key != job.account) {
      EmitFailure(job, LibraryError::kNoSession, StorageError::kNone, cache_available);
      return;
    }
    cfg = session_.config();
    assets = epic::FetchWindowsAssets(transport_, cfg, token.token, *job.cancel);
    if (!Current(job)) {
      cfg.Wipe();
      return;
    }
    if (assets.status == epic::ApiStatus::kUnauthorized && attempt == 0) {
      Log("library assets status=" + std::to_string(assets.http_status) + " retry=refresh");
      session_.InvalidateAccessToken(token.generation, token.token);
      cfg.Wipe();
      continue;
    }
    if (assets.status == epic::ApiStatus::kOk) {
      records = epic::FetchLibraryRecords(transport_, cfg, token.token, *job.cancel);
      if (!Current(job)) {
        cfg.Wipe();
        return;
      }
      if (records.status == epic::ApiStatus::kUnauthorized && attempt == 0) {
        Log("library records status=" + std::to_string(records.http_status) + " retry=refresh");
        session_.InvalidateAccessToken(token.generation, token.token);
        cfg.Wipe();
        continue;
      }
    }
    active_token = token.token;
    token_generation = token.generation;
    break;
  }

  const auto fail_api = [&](const char* which, epic::ApiStatus status, long http_status) {
    cfg.Wipe();
    platform::ZeroizeSecret(active_token);
    Log(std::string("library ") + which + " status=" + std::to_string(http_status));
    const LibraryError err = status == epic::ApiStatus::kUnauthorized ? LibraryError::kCredentialsRevoked
                             : status == epic::ApiStatus::kProtocol   ? LibraryError::kProtocol
                                                                      : LibraryError::kNetwork;
    EmitFailure(job, err, StorageError::kNone, cache_available);
  };

  if (assets.status != epic::ApiStatus::kOk) {
    fail_api("assets", assets.status, assets.http_status);
    return;
  }
  if (records.status != epic::ApiStatus::kOk) {
    fail_api("records", records.status, records.http_status);
    return;
  }

  const auto bindings = installed_bindings_ ? installed_bindings_()
                                            : std::map<std::string, epic::InstalledAssetBinding>{};
  const auto selection = epic::SelectLibraryAssets(assets.assets, records.records, bindings);
  if (!selection.duplicates.empty()) {
    Log("library duplicates_skipped=" + std::to_string(selection.duplicates.size()));
  }

  const auto& candidates = selection.candidates;
  const std::uint64_t refresh_now = Now();
  std::vector<std::optional<epic::CachedCatalogItem>> known(candidates.size());
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    known[i] = catalog_cache_.Load(candidates[i].asset.namespace_id, candidates[i].asset.catalog_item_id);
    if (job.cancel->load()) {
      cfg.Wipe();
      platform::ZeroizeSecret(active_token);
      return;
    }
  }

  const auto build_games = [&] {
    std::vector<GameSummary> list;
    std::lock_guard<std::mutex> lock(store_keys_mutex_);
    for (std::size_t i = 0; i < candidates.size(); ++i) {
      if (!known[i] || !epic::IsVisibleLibraryGame(known[i]->item)) continue;
      auto game = Summary(known[i]->item);
      if (candidates[i].acquired_at) {
        game.added_at_unix_seconds = candidates[i].acquired_at;
      } else if (const auto saved = saved_added_at.find(game.id); saved != saved_added_at.end()) {
        game.added_at_unix_seconds = saved->second;
      }
      list.push_back(std::move(game));
      if (!known[i]->item.namespace_id.empty())
        store_keys_[known[i]->item.id] = StoreKey{known[i]->item.namespace_id, known[i]->item.title};
    }
    return list;
  };

  std::size_t fetched = 0, cached_fresh = 0, missing = 0, failed = 0, unanswered = 0;
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    if (!Current(job)) {
      cfg.Wipe();
      platform::ZeroizeSecret(active_token);
      return;
    }
    const auto& asset = candidates[i].asset;
    if (known[i] && refresh_now >= known[i]->fetched_at_unix_seconds &&
        refresh_now - known[i]->fetched_at_unix_seconds < epic::kCatalogCacheTtlSeconds) {
      ++cached_fresh;
    } else {
      auto cat = epic::FetchCatalogItem(transport_, cfg, asset.namespace_id, asset.catalog_item_id, active_token,
                                        "US", "en-US", *job.cancel);
      if (!Current(job)) {
        cfg.Wipe();
        platform::ZeroizeSecret(active_token);
        return;
      }
      if (cat.status == epic::ApiStatus::kUnauthorized) {
        session_.InvalidateAccessToken(token_generation, active_token);
        platform::ZeroizeSecret(active_token);
        auto refreshed = session_.Token(*job.cancel);
        if (refreshed.status != epic::AccessToken::Status::kOk) {
          cfg.Wipe();
          EmitFailure(job,
                      refreshed.status == epic::AccessToken::Status::kRevoked ? LibraryError::kCredentialsRevoked
                                                                              : LibraryError::kNetwork,
                      StorageError::kNone, cache_available);
          return;
        }
        active_token = refreshed.token;
        token_generation = refreshed.generation;
        cat = epic::FetchCatalogItem(transport_, cfg, asset.namespace_id, asset.catalog_item_id, active_token, "US",
                                     "en-US", *job.cancel);
      }
      unanswered = cat.http_status == 0 ? unanswered + 1 : 0;
      if (unanswered >= kMaxItemsWithoutAnswer) {
        cfg.Wipe();
        platform::ZeroizeSecret(active_token);
        Log("library catalog result=no_answer asked=" + std::to_string(i + 1));
        EmitFailure(job, LibraryError::kNetwork, StorageError::kNone, cache_available);
        return;
      }
      switch (cat.status) {
        case epic::ApiStatus::kOk: {
          if (cat.item.namespace_id.empty()) cat.item.namespace_id = asset.namespace_id;
          epic::CachedCatalogItem entry{Now(), std::move(cat.item)};
          catalog_cache_.Save(entry);
          known[i] = std::move(entry);
          ++fetched;
          break;
        }
        case epic::ApiStatus::kNotFound:
          ++missing;
          known[i].reset();
          catalog_cache_.Remove(asset.catalog_item_id);
          break;
        case epic::ApiStatus::kUnauthorized:
          cfg.Wipe();
          platform::ZeroizeSecret(active_token);
          EmitFailure(job, LibraryError::kCredentialsRevoked, StorageError::kNone, cache_available);
          return;
        case epic::ApiStatus::kNetwork:
        case epic::ApiStatus::kProtocol:
          ++failed;  // keep any saved catalog entry from an earlier refresh
          break;
      }
    }

    if ((i + 1) % kBatchSize == 0 || i + 1 == candidates.size()) {
      auto batch = Event(job, LibraryEventKind::kCached);
      batch.games = build_games();
      batch.retrieved_at_unix_seconds = Now();
      batch.cache_available = cache_available;
      with_collections(batch);
      Emit(job, std::move(batch));
    }
  }

  cfg.Wipe();
  platform::ZeroizeSecret(active_token);

  std::size_t hidden = 0, dated = 0;
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    if (!known[i]) continue;
    if (!epic::IsVisibleLibraryGame(known[i]->item)) ++hidden;
    else if (candidates[i].acquired_at) ++dated;
  }
  Log("library candidates=" + std::to_string(candidates.size()) + " fetched=" + std::to_string(fetched) +
      " cached=" + std::to_string(cached_fresh) + " missing=" + std::to_string(missing) +
      " hidden=" + std::to_string(hidden) + " failed=" + std::to_string(failed) + " dated=" + std::to_string(dated));

  // Do not overwrite a good saved library snapshot with an incomplete one when catalog fetches failed without cached
  // entries to stand in for them.
  bool uncached_failure = false;
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    if (!known[i] && failed > 0) {
      uncached_failure = true;
      break;
    }
  }
  if (uncached_failure && (cache_available || (fetched == 0 && cached_fresh == 0))) {
    EmitFailure(job, LibraryError::kNetwork, StorageError::kNone, cache_available);
    return;
  }

  LibrarySnapshot snapshot;
  snapshot.schema_version = kSchema;
  snapshot.retrieved_at_unix_seconds = Now();
  snapshot.games = build_games();
  if (!Current(job)) return;

  StorageError cache_error = StorageError::kNone;
  const auto saved = cache_.Save(job.account, snapshot);
  if (saved.ok()) cache_available = true;
  else {
    cache_error = saved.error();
    Log("library save result=failed");
  }

  if (auto fresh = FetchCollections(job)) {
    if (!Current(job)) return;
    if (!collections_->Save(job.account, *fresh).ok()) Log("library collections save result=failed");
    collections = std::move(fresh);
  }
  if (!Current(job)) return;

  auto complete = Event(job, LibraryEventKind::kComplete);
  complete.games = std::move(snapshot.games);
  complete.retrieved_at_unix_seconds = snapshot.retrieved_at_unix_seconds;
  complete.cache_available = cache_available;
  complete.cache_error = cache_error;
  with_collections(complete);
  Emit(job, std::move(complete));
}

}  // namespace playden::stores
