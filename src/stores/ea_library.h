// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "ea/api.h"
#include "library/cache.h"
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

// The EA account's access token, from the EA publisher account's sign-in (runtime/publisher_account.h): the store
// only reads it. account names the signed-in account (a hash, never EA's user ID); 0 when nobody is signed in.
struct EaAccessToken {
  enum class Status { kOk, kSignedOut, kExpired, kNetwork, kCanceled };
  Status status = Status::kSignedOut;
  std::string token;
  std::uint64_t account = 0;
};
// renew: EA refused the last token; renew the sign-in once and give the new one (kExpired when EA refuses that too).
using EaTokenSource = std::function<EaAccessToken(bool renew, const std::atomic<bool>& cancel)>;

// One owned offer of a listed game: what its download is asked for by (ea::AvailableBuildsBody), and the program the
// EA app starts, below the game's folder with '/' (ea::InstallRelativePath; empty when the catalog names none).
struct EaGameOffer {
  std::string offer_id;
  std::string program;
  std::string arguments;
  bool operator==(const EaGameOffer& other) const {
    return offer_id == other.offer_id && program == other.program && arguments == other.arguments;
  }
};

// EA's library on its own worker thread: the account's games (ea::OwnedGamesBody, page by page), then their catalog
// definitions (ea::LegacyOffersBody, kMaxOffersPerCall at a time), one game per content ID: the editions of a game
// (Standard and Deluxe, an old and a new offer) are one game, named by its shortest title. Only active, downloadable
// Windows games whose content ID makes a key (playden::EaValueFromContentId) are listed.
//
// Refresh answers kLoading, kCached with the saved library when there is one, then kComplete with every game, saved
// as library-ea-<account>.cache. A refused token (401, or a GraphQL error that says so) renews the sign-in once; a
// second refusal answers kCredentialsRevoked. Clear is an ordered barrier, as LibraryService's.
//
// ea.log gets counts and failure kinds only ("library owned=N offers=N games=N skipped=N"): never a token, an ID, a
// title or the account.
class EaLibrarySource final : public LibrarySource {
 public:
  using LogSink = std::function<void(const std::string&)>;

  // transport belongs to this source's worker (ea::ClientTransport). ea_cache is a LibraryCache with the
  // "library-ea-" prefix.
  EaLibrarySource(EaTokenSource tokens, ea::Transport transport, LibraryCache& ea_cache, LogSink log = {},
                  std::function<std::uint64_t()> unix_seconds = {});
  ~EaLibrarySource() override;
  EaLibrarySource(const EaLibrarySource&) = delete;
  EaLibrarySource& operator=(const EaLibrarySource&) = delete;

  Store store() const override { return Store::kEa; }
  std::uint64_t Refresh(std::uint64_t account, std::uint64_t generation) override;
  std::uint64_t LoadCached(std::uint64_t account, std::uint64_t generation) override;
  std::uint64_t Clear(std::uint64_t account, std::uint64_t generation) override;
  void Invalidate(std::uint64_t generation) override;
  void Shutdown() override;
  std::vector<LibraryEvent> Pump(std::size_t max_events) override;

  // EA's pages are 100 games: a library of more than kMaxOwnedPages pages fails the refresh (the saved one stays).
  static constexpr std::size_t kMaxOwnedPages = 50;

  // The EA game slug of a listed game (its EA value), from this run's last refresh: what its page asks EA for.
  std::optional<std::string> SlugOf(const std::string& value) const;
  // The owned offers of a listed game (its EA value), from this run's last refresh: the one it is named by first.
  // Empty before a refresh has listed it.
  std::vector<EaGameOffer> OffersOf(const std::string& value) const;

 private:
  enum class Command { kRefresh, kLoadCached, kClear };
  struct Job {
    Command command = Command::kRefresh;
    std::uint64_t request = 0;
    std::uint64_t account = 0;
    std::uint64_t generation = 0;
    std::shared_ptr<std::atomic<bool>> cancel;
  };
  // How a call with the account's token went.
  enum class Outcome { kOk, kRevoked, kNoSession, kNetwork, kProtocol, kCanceled };

  std::uint64_t Submit(Command command, std::uint64_t account, std::uint64_t generation);
  bool Current(const Job& job) const;
  bool CurrentLocked(const Job& job) const;
  void Run();
  void ExecuteRefresh(const Job& job);
  void ExecuteLoadCached(const Job& job);
  void ExecuteClear(const Job& job);
  // One GraphQL call with the account's token. EA refusing it renews the sign-in and asks again, once per refresh
  // (*renewed says it happened).
  Outcome Call(const Job& job, const std::string& body, std::string* answer, bool* renewed);
  LibraryEvent Event(const Job& job, LibraryEventKind kind) const;
  void Emit(const Job& job, LibraryEvent event);
  void EmitFailure(const Job& job, LibraryError error, StorageError cache_error = StorageError::kNone,
                   bool cache_available = false);
  void PushLocked(LibraryEvent event);
  bool DestructiveLocked(std::uint64_t request) const;
  void DropEventsLocked();
  std::uint64_t Now() const;
  void Log(const std::string& line) const;

  EaTokenSource tokens_;
  ea::Transport transport_;
  LibraryCache& cache_;
  LogSink log_;
  std::function<std::uint64_t()> unix_seconds_;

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
  // value -> slug, from the last refresh (guarded by mutex_).
  std::map<std::string, std::string> slugs_;
  // value -> its offers, from the last refresh (guarded by mutex_).
  std::map<std::string, std::vector<EaGameOffer>> offers_;
  std::thread worker_;
};

// The games an account's products and their catalog definitions make (EaLibrarySource's grouping, for tests): one
// per content ID, active, downloadable Windows games only, named by the shortest title among its offers. *skipped
// counts the products left out.
// *slugs (when given) receives each game's EA slug, from the product it is named by (another of its products when that
// one has none). *game_offers (when given) receives each game's offers, the one it is named by first, each once.
std::vector<GameSummary> EaGamesOf(const std::vector<ea::OwnedProduct>& owned,
                                   const std::vector<ea::LegacyOffer>& offers, std::size_t* skipped = nullptr,
                                   std::map<std::string, std::string>* slugs = nullptr,
                                   std::map<std::string, std::vector<EaGameOffer>>* game_offers = nullptr);

// Fills a game from its EA page (ea::ParseGameDetails): its cover and hero addresses when they are EA's image server's
// (ea/art_url.h), its description and studio. Nothing for a slug EA didn't know.
void ApplyEaGameDetails(GameSummary& game, const ea::GameDetails& details);

}  // namespace playden::stores
