// SPDX-License-Identifier: GPL-3.0-or-later
#include "stores/ea_library.h"

#include "ea/art_url.h"
#include "platform/secret.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <map>
#include <set>
#include <utility>

namespace playden::stores {
namespace {

constexpr std::size_t kMaximumPending = 16;
constexpr std::size_t kMaximumEvents = 64;
constexpr std::uint64_t kMaximumTimestamp = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
// LibraryCache writes 7 when no game has a hero picture.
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

// The title a player knows a product by: the base game's, else the product's.
const std::string& TitleOf(const ea::OwnedProduct& product) {
  return product.base_title.empty() ? product.name : product.base_title;
}

}  // namespace

std::vector<GameSummary> EaGamesOf(const std::vector<ea::OwnedProduct>& owned,
                                   const std::vector<ea::LegacyOffer>& offers, std::size_t* skipped,
                                   std::map<std::string, std::string>* slugs,
                                   std::map<std::string, std::vector<EaGameOffer>>* game_offers) {
  std::map<std::string, const ea::LegacyOffer*> by_offer;
  for (const auto& offer : offers) by_offer.emplace(offer.offer_id, &offer);
  std::map<std::string, std::string> titles;  // value -> shortest title among its offers
  std::map<std::string, std::uint64_t> acquired;  // value -> earliest date among its offers
  std::size_t left_out = 0;
  for (const auto& product : owned) {
    const auto found = by_offer.find(product.offer_id);
    const ea::LegacyOffer* offer = found == by_offer.end() ? nullptr : found->second;
    const auto value = offer ? EaValueFromContentId(offer->content_id) : std::nullopt;
    const bool windows = offer && (offer->software_platform.empty() || offer->software_platform == "PCWIN");
    const auto& title = TitleOf(product);
    if (product.status != "ACTIVE" || !product.downloadable || !offer || !offer->downloadable || !windows || !value ||
        title.empty()) {
      ++left_out;
      continue;
    }
    auto [slot, inserted] = titles.emplace(*value, title);
    const bool named = inserted || title.size() < slot->second.size() ||
                       (title.size() == slot->second.size() && title < slot->second);
    if (named) slot->second = title;
    if (product.acquired_at) {
      const auto [date, first] = acquired.emplace(*value, *product.acquired_at);
      if (!first) date->second = std::min(date->second, *product.acquired_at);
    }
    if (game_offers) {
      auto& list = (*game_offers)[*value];
      EaGameOffer entry{product.offer_id, ea::InstallRelativePath(offer->execute_path_override),
                        offer->execute_parameters};
      if (std::find(list.begin(), list.end(), entry) == list.end()) {
        // The offer the game is named by leads: its program is the one the EA app shows.
        if (named) list.insert(list.begin(), std::move(entry));
        else list.push_back(std::move(entry));
      }
    }
    // The slug of the product the game is named by; another of its products' when that one has none.
    if (slugs && !product.slug.empty()) {
      auto [slug, first] = slugs->emplace(*value, product.slug);
      if (!first && named) slug->second = product.slug;
    }
  }
  std::vector<GameSummary> games;
  games.reserve(titles.size());
  for (auto& [value, title] : titles) {
    GameSummary game;
    game.id = GameId::Ea(value);
    game.title = std::move(title);
    if (const auto date = acquired.find(value); date != acquired.end()) game.added_at_unix_seconds = date->second;
    games.push_back(std::move(game));
  }
  if (skipped) *skipped = left_out;
  return games;
}

void ApplyEaGameDetails(GameSummary& game, const ea::GameDetails& details) {
  if (!details.found) return;
  // The address to fetch: the picture as it is when EA's size for it fits, else resized (ea/art_url.h).
  if (auto cover = ea::MakeEaArtUrl(details.cover, ea::EaArtKind::kCover, details.cover_width, details.cover_height);
      !cover.empty())
    game.artwork_source = std::move(cover);
  if (auto hero = ea::MakeEaArtUrl(details.hero, ea::EaArtKind::kHero, details.hero_width, details.hero_height);
      !hero.empty())
    game.hero_source = std::move(hero);
  // Within the saved library's limits (LibraryCache).
  if (details.description.size() <= 65536) game.description = details.description;
  if (details.studio.size() <= 4096) game.developer = details.studio;
}

std::vector<EaGameOffer> EaLibrarySource::OffersOf(const std::string& value) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto found = offers_.find(value);
  return found == offers_.end() ? std::vector<EaGameOffer>{} : found->second;
}

std::optional<std::string> EaLibrarySource::SlugOf(const std::string& value) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto found = slugs_.find(value);
  if (found == slugs_.end()) return std::nullopt;
  return found->second;
}

EaLibrarySource::EaLibrarySource(EaTokenSource tokens, ea::Transport transport, LibraryCache& ea_cache, LogSink log,
                                 std::function<std::uint64_t()> unix_seconds)
    : tokens_(std::move(tokens)),
      transport_(std::move(transport)),
      cache_(ea_cache),
      log_(std::move(log)),
      unix_seconds_(std::move(unix_seconds)),
      worker_([this] { Run(); }) {}

EaLibrarySource::~EaLibrarySource() { Shutdown(); }

void EaLibrarySource::Log(const std::string& line) const {
  if (log_) log_(line);
}

std::uint64_t EaLibrarySource::Now() const {
  std::uint64_t value = 0;
  if (unix_seconds_) {
    value = unix_seconds_();
  } else {
    value = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
  }
  return std::min(value, kMaximumTimestamp);
}

std::uint64_t EaLibrarySource::Refresh(std::uint64_t account, std::uint64_t generation) {
  return Submit(Command::kRefresh, account, generation);
}

std::uint64_t EaLibrarySource::LoadCached(std::uint64_t account, std::uint64_t generation) {
  return Submit(Command::kLoadCached, account, generation);
}

std::uint64_t EaLibrarySource::Clear(std::uint64_t account, std::uint64_t generation) {
  return Submit(Command::kClear, account, generation);
}

bool EaLibrarySource::DestructiveLocked(std::uint64_t request) const {
  return std::find(destructive_requests_.begin(), destructive_requests_.end(), request) !=
         destructive_requests_.end();
}

void EaLibrarySource::DropEventsLocked() {
  events_.erase(std::remove_if(events_.begin(), events_.end(),
                               [this](const LibraryEvent& event) { return !DestructiveLocked(event.request_id); }),
                events_.end());
}

std::uint64_t EaLibrarySource::Submit(Command command, std::uint64_t account, std::uint64_t generation) {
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

void EaLibrarySource::Invalidate(std::uint64_t generation) {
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

void EaLibrarySource::Shutdown() {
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

std::vector<LibraryEvent> EaLibrarySource::Pump(std::size_t max_events) {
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

void EaLibrarySource::PushLocked(LibraryEvent event) {
  if (events_.size() >= kMaximumEvents) {
    const auto disposable = std::find_if(events_.begin(), events_.end(), [this](const LibraryEvent& existing) {
      return !DestructiveLocked(existing.request_id);
    });
    // Submit keeps room for an accepted destructive command's answer.
    if (disposable == events_.end()) return;
    events_.erase(disposable);
  }
  events_.push_back(std::move(event));
}

bool EaLibrarySource::CurrentLocked(const Job& job) const {
  return !stopping_ && job.command != Command::kClear && job.request == request_ && job.generation == generation_ &&
         !job.cancel->load();
}

bool EaLibrarySource::Current(const Job& job) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return CurrentLocked(job);
}

LibraryEvent EaLibrarySource::Event(const Job& job, LibraryEventKind kind) const {
  LibraryEvent event;
  event.kind = kind;
  event.request_id = job.request;
  event.account_id = job.account;
  event.account_generation = job.generation;
  return event;
}

void EaLibrarySource::Emit(const Job& job, LibraryEvent event) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!CurrentLocked(job)) return;
  if (event.kind == LibraryEventKind::kCached)
    events_.erase(std::remove_if(events_.begin(), events_.end(),
                                 [&](const LibraryEvent& queued) {
                                   return queued.kind == LibraryEventKind::kCached && queued.request_id == job.request;
                                 }),
                  events_.end());
  PushLocked(std::move(event));
}

void EaLibrarySource::EmitFailure(const Job& job, LibraryError error, StorageError cache_error, bool cache_available) {
  Log(std::string("library result=") + ErrorName(error));
  std::lock_guard<std::mutex> lock(mutex_);
  if (job.command != Command::kClear && !CurrentLocked(job)) return;
  if (job.command == Command::kClear) clear_barrier_ = false;
  LibraryEvent event = Event(job, LibraryEventKind::kFailure);
  event.error = error;
  event.cache_error = cache_error;
  event.cache_available = cache_available;
  PushLocked(std::move(event));
}

void EaLibrarySource::Run() {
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

void EaLibrarySource::ExecuteLoadCached(const Job& job) {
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
  Emit(job, std::move(event));
}

void EaLibrarySource::ExecuteClear(const Job& job) {
  const auto cleared = cache_.Clear(job.account);
  Log(std::string("library clear result=") + (cleared.ok() ? "ok" : "failed"));
  std::lock_guard<std::mutex> lock(mutex_);
  clear_barrier_ = false;
  LibraryEvent event = Event(job, LibraryEventKind::kCleared);
  if (!cleared.ok()) {
    event.kind = LibraryEventKind::kFailure;
    event.error = LibraryError::kPersistence;
    event.cache_error = cleared.error();
    event.cache_available = true;  // some of the saved library may remain
  }
  PushLocked(std::move(event));
}

EaLibrarySource::Outcome EaLibrarySource::Call(const Job& job, const std::string& body, std::string* answer,
                                               bool* renewed) {
  bool renew = false;  // this call's token was refused: ask with a renewed sign-in
  for (;;) {
    auto token = tokens_(renew, *job.cancel);
    if (!Current(job)) {
      platform::ZeroizeSecret(token.token);
      return Outcome::kCanceled;
    }
    switch (token.status) {
      case EaAccessToken::Status::kOk: break;
      case EaAccessToken::Status::kSignedOut: return Outcome::kNoSession;
      case EaAccessToken::Status::kExpired: return Outcome::kRevoked;
      case EaAccessToken::Status::kNetwork: return Outcome::kNetwork;
      case EaAccessToken::Status::kCanceled: return Outcome::kCanceled;
    }
    // Only the account the refresh was asked for: another sign-in in the meantime is another library.
    if (token.account != job.account) {
      platform::ZeroizeSecret(token.token);
      return Outcome::kNoSession;
    }
    auto result = ea::CallServiceLayer(transport_, token.token, body, *job.cancel);
    platform::ZeroizeSecret(token.token);
    if (!Current(job)) return Outcome::kCanceled;
    switch (result.status) {
      case ea::ApiStatus::kOk:
        if (!ea::RefusesToken(result.body)) {
          *answer = std::move(result.body);
          return Outcome::kOk;
        }
        // EA refused the token in a GraphQL error: as a 401.
        [[fallthrough]];
      case ea::ApiStatus::kUnauthorized:
        Log("library call status=" + std::to_string(result.http_status) + " refused" + (*renewed ? "" : " retry=renew"));
        // The sign-in is renewed once per refresh: a token refused right after is the account's.
        if (*renewed) return Outcome::kRevoked;
        *renewed = renew = true;
        continue;
      case ea::ApiStatus::kNetwork: return Outcome::kNetwork;
      case ea::ApiStatus::kCanceled: return Outcome::kCanceled;
      case ea::ApiStatus::kHttp:
      case ea::ApiStatus::kGraphql:
      case ea::ApiStatus::kMalformed:
        Log(std::string("library call status=") + std::to_string(result.http_status) + " result=" +
            ea::ApiStatusName(result.status));
        return Outcome::kProtocol;
    }
    return Outcome::kProtocol;
  }
}

void EaLibrarySource::ExecuteRefresh(const Job& job) {
  if (!Current(job)) return;
  bool cache_available = false;
  std::map<GameId, GameSummary> known;  // the saved games: their pictures and facts are kept
  {
    auto saved = cache_.Load(job.account);
    if (!Current(job)) return;
    if (saved.ok() && saved.value().retrieved_at_unix_seconds <= kMaximumTimestamp) {
      cache_available = true;
      for (const auto& game : saved.value().games) known.emplace(game.id, game);
      auto cached = Event(job, LibraryEventKind::kCached);
      cached.games = std::move(saved.value().games);
      cached.retrieved_at_unix_seconds = saved.value().retrieved_at_unix_seconds;
      cached.cache_available = true;
      Emit(job, std::move(cached));
    }
  }
  const auto fail = [&](Outcome outcome) {
    switch (outcome) {
      case Outcome::kOk:
      case Outcome::kCanceled: return;
      case Outcome::kRevoked: EmitFailure(job, LibraryError::kCredentialsRevoked, StorageError::kNone, cache_available); return;
      case Outcome::kNoSession: EmitFailure(job, LibraryError::kNoSession, StorageError::kNone, cache_available); return;
      case Outcome::kNetwork: EmitFailure(job, LibraryError::kNetwork, StorageError::kNone, cache_available); return;
      case Outcome::kProtocol: EmitFailure(job, LibraryError::kProtocol, StorageError::kNone, cache_available); return;
    }
  };

  bool renewed = false;
  std::vector<ea::OwnedProduct> owned;
  std::string next;
  std::set<std::string> cursors;  // every cursor EA gave: one given again would go round for ever
  std::size_t pages = 0;
  do {
    std::string answer;
    if (const auto outcome = Call(job, ea::OwnedGamesBody(next), &answer, &renewed); outcome != Outcome::kOk)
      return fail(outcome);
    auto page = ea::ParseOwnedGames(answer);
    if (page.status != ea::ApiStatus::kOk) {
      Log(std::string("library owned result=") + ea::ApiStatusName(page.status));
      return fail(page.status == ea::ApiStatus::kUnauthorized ? Outcome::kRevoked : Outcome::kProtocol);
    }
    for (auto& item : page.items) owned.push_back(std::move(item));
    // A cursor that doesn't move would never end. The pages read so far aren't the library: saving them would drop
    // the saved games of the pages after.
    if (!page.next.empty() && !cursors.insert(page.next).second) {
      Log("library owned result=cursor_repeated");
      return fail(Outcome::kProtocol);
    }
    next = std::move(page.next);
  } while (!next.empty() && ++pages < kMaxOwnedPages);
  if (!next.empty()) {
    Log("library owned result=too_many_pages");
    return fail(Outcome::kProtocol);
  }

  std::vector<std::string> offer_ids;
  {
    std::set<std::string> seen;
    for (const auto& product : owned)
      if (product.status == "ACTIVE" && product.downloadable && seen.insert(product.offer_id).second)
        offer_ids.push_back(product.offer_id);
  }
  std::vector<ea::LegacyOffer> offers;
  for (std::size_t start = 0; start < offer_ids.size(); start += ea::kMaxOffersPerCall) {
    const auto end = std::min(offer_ids.size(), start + ea::kMaxOffersPerCall);
    const std::vector<std::string> batch(offer_ids.begin() + static_cast<std::ptrdiff_t>(start),
                                         offer_ids.begin() + static_cast<std::ptrdiff_t>(end));
    std::string answer;
    if (const auto outcome = Call(job, ea::LegacyOffersBody(batch), &answer, &renewed); outcome != Outcome::kOk)
      return fail(outcome);
    auto result = ea::ParseLegacyOffers(answer);
    if (result.status != ea::ApiStatus::kOk) {
      Log(std::string("library offers result=") + ea::ApiStatusName(result.status));
      return fail(result.status == ea::ApiStatus::kUnauthorized ? Outcome::kRevoked : Outcome::kProtocol);
    }
    for (auto& offer : result.offers) offers.push_back(std::move(offer));
  }

  std::size_t skipped = 0;
  std::map<std::string, std::string> slugs;
  LibrarySnapshot snapshot;
  snapshot.schema_version = kSchema;
  snapshot.retrieved_at_unix_seconds = Now();
  std::map<std::string, std::vector<EaGameOffer>> game_offers;
  snapshot.games = EaGamesOf(owned, offers, &skipped, &slugs, &game_offers);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    slugs_ = slugs;
    offers_ = std::move(game_offers);
  }

  // Each game's pictures, description and studio, from its EA page: a game saved with them keeps them; the others are
  // asked for, kMaxGamesPerCall at a time. A game EA has no page for, or a call that fails, leaves the game as it is:
  // it is asked for again at the next refresh, and the library still loads.
  std::vector<std::size_t> missing;
  std::size_t dated = 0;
  for (std::size_t index = 0; index < snapshot.games.size(); ++index) {
    auto& game = snapshot.games[index];
    const auto saved = known.find(game.id);
    // The date the account got the game: the saved one when EA gives none this time.
    if (game.added_at_unix_seconds) ++dated;
    else if (saved != known.end()) game.added_at_unix_seconds = saved->second.added_at_unix_seconds;
    if (saved != known.end() && !saved->second.artwork_source.empty()) {
      game.artwork_source = saved->second.artwork_source;
      game.hero_source = saved->second.hero_source;
      game.description = saved->second.description;
      game.developer = saved->second.developer;
    } else if (slugs.count(game.id.value)) {
      missing.push_back(index);
    }
  }
  std::size_t pictured = 0;
  std::string details_result = missing.empty() ? "none" : "ok";
  for (std::size_t start = 0; start < missing.size(); start += ea::kMaxGamesPerCall) {
    const auto end = std::min(missing.size(), start + ea::kMaxGamesPerCall);
    std::vector<std::string> batch;
    for (auto at = start; at < end; ++at) batch.push_back(slugs[snapshot.games[missing[at]].id.value]);
    std::string answer;
    const auto outcome = Call(job, ea::GameDetailsBody(batch), &answer, &renewed);
    if (outcome == Outcome::kCanceled) return;
    if (outcome != Outcome::kOk) {
      details_result = "failed";
      break;
    }
    const auto result = ea::ParseGameDetails(answer, batch.size());
    if (result.status != ea::ApiStatus::kOk) {
      details_result = ea::ApiStatusName(result.status);
      break;
    }
    for (auto at = start; at < end; ++at) {
      auto& game = snapshot.games[missing[at]];
      ApplyEaGameDetails(game, result.games[at - start]);
      if (!game.artwork_source.empty()) ++pictured;
    }
  }
  Log("library owned=" + std::to_string(owned.size()) + " offers=" + std::to_string(offers.size()) +
      " games=" + std::to_string(snapshot.games.size()) + " skipped=" + std::to_string(skipped) +
      " details_asked=" + std::to_string(missing.size()) + " pictured=" + std::to_string(pictured) +
      " details=" + details_result + " dated=" + std::to_string(dated) + (renewed ? " renewed=1" : ""));
  if (!Current(job)) return;
  StorageError cache_error = StorageError::kNone;
  const auto saved = cache_.Save(job.account, snapshot);
  if (saved.ok()) cache_available = true;
  else cache_error = saved.error();
  if (!saved.ok()) Log("library save result=failed");
  if (!Current(job)) return;

  auto complete = Event(job, LibraryEventKind::kComplete);
  complete.games = std::move(snapshot.games);
  complete.retrieved_at_unix_seconds = snapshot.retrieved_at_unix_seconds;
  complete.cache_available = cache_available;
  complete.cache_error = cache_error;
  Emit(job, std::move(complete));
}

}  // namespace playden::stores
