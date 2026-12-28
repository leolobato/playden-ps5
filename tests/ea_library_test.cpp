// SPDX-License-Identifier: GPL-3.0-or-later
// The EA library worker over a stub transport: the account's games in pages, their catalog definitions, one game per
// content ID; the library is saved and shown first on the next refresh; a refused token renews the sign-in once; a
// second refusal, another account, a signed-out account and a network failure; Clear. Synthetic tokens, accounts and
// games only.
#include "library/cache.h"
#include "platform/storage.h"
#include "stores/ea_library.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace playden;
using playden::stores::EaAccessToken;
using playden::stores::EaGamesOf;
using playden::stores::EaLibrarySource;
namespace fs = std::filesystem;

namespace {

int g_failures = 0;
#define CHECK(x)                                                         \
  do {                                                                   \
    if (!(x)) {                                                          \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x); \
      ++g_failures;                                                      \
    }                                                                    \
  } while (0)

constexpr std::uint64_t kAccount = 0x5eed;

ea::OwnedProduct Owned(std::string offer, std::string name, std::string base = {}, bool downloadable = true,
                       std::string status = "ACTIVE") {
  ea::OwnedProduct product;
  product.offer_id = std::move(offer);
  product.name = std::move(name);
  product.base_title = std::move(base);
  product.downloadable = downloadable;
  product.status = std::move(status);
  return product;
}

ea::LegacyOffer Offer(std::string offer, std::string content, std::string platform = "PCWIN", bool downloadable = true) {
  ea::LegacyOffer value;
  value.offer_id = std::move(offer);
  value.content_id = std::move(content);
  value.software_platform = std::move(platform);
  value.downloadable = downloadable;
  return value;
}

void TestGrouping() {
  const std::vector<ea::OwnedProduct> owned = {
      Owned("OFR.1", "Battlefield V Definitive Edition"),
      Owned("OFR.2", "Battlefield V"),
      Owned("OFR.3", "Titanfall™ 2 Ultimate Edition", "Titanfall 2"),
      Owned("OFR.4", "Bejeweled 3"),
      Owned("OFR.5", "Inactive", {}, true, "EXPIRED"),
      Owned("OFR.6", "Not downloadable", {}, false),
      Owned("OFR.7", "Mac only"),
      Owned("OFR.8", "No definition"),
      Owned("OFR.9", "Bad content ID"),
  };
  const std::vector<ea::LegacyOffer> offers = {
      Offer("OFR.1", "196216"), Offer("OFR.2", "196216"),   Offer("OFR.3", "1039093"),
      Offer("OFR.4", "71715_pc"), Offer("OFR.5", "5"),      Offer("OFR.6", "6"),
      Offer("OFR.7", "7", "MAC"), Offer("OFR.9", "OFB-EAST:1")};
  std::size_t skipped = 0;
  auto dated = owned;
  dated[0].acquired_at = 1600000000;  // two editions of one game: the date of the first one the account got
  dated[1].acquired_at = 1500000000;
  dated[4].acquired_at = 1400000000;  // not listed
  const auto games = EaGamesOf(dated, offers, &skipped);
  CHECK(games.size() == 3);
  CHECK(skipped == 5);
  if (games.size() != 3) return;
  // Sorted by key: "1039093", "196216", "71715-pc".
  CHECK(games[0].id == GameId::Ea("1039093") && games[0].title == "Titanfall 2");
  CHECK(games[1].id == GameId::Ea("196216") && games[1].title == "Battlefield V");
  CHECK(games[2].id == GameId::Ea("71715-pc") && games[2].title == "Bejeweled 3");
  CHECK(games[1].added_at_unix_seconds == 1500000000u && !games[0].added_at_unix_seconds);
}

// Each game's offers, the one it is named by first, with the program the catalog names.
void TestGameOffers() {
  const std::vector<ea::OwnedProduct> owned = {
      Owned("OFR.1", "Battlefield V Definitive Edition"),
      Owned("OFR.2", "Battlefield V"),
      Owned("OFR.3", "Mass Effect 2 (2010)"),
      Owned("OFR.4", "Mass Effect 2 (2010) Deluxe"),
  };
  std::vector<ea::LegacyOffer> offers = {Offer("OFR.1", "196216"), Offer("OFR.2", "196216"),
                                         Offer("OFR.3", "1005288"), Offer("OFR.4", "1005288")};
  offers[0].execute_path_override = "[HKEY_LOCAL_MACHINE\\SOFTWARE\\EA Games\\BFV\\Install Dir]bfv.exe";
  offers[1].execute_path_override = "[HKEY_LOCAL_MACHINE\\SOFTWARE\\EA Games\\BFV\\Install Dir]bfv.exe";
  offers[2].execute_path_override = "Binaries/MassEffect2.exe";
  offers[2].execute_parameters = "-nostartupmovies";
  std::map<std::string, std::vector<stores::EaGameOffer>> game_offers;
  const auto games = EaGamesOf(owned, offers, nullptr, nullptr, &game_offers);
  CHECK(games.size() == 2 && game_offers.size() == 2);
  const auto& bfv = game_offers["196216"];
  CHECK(bfv.size() == 2 && bfv[0].offer_id == "OFR.2" && bfv[1].offer_id == "OFR.1");
  CHECK(!bfv.empty() && bfv[0].program == "bfv.exe");
  const auto& me2 = game_offers["1005288"];
  CHECK(me2.size() == 2 && me2[0].offer_id == "OFR.3" && me2[0].program == "Binaries/MassEffect2.exe" &&
        me2[0].arguments == "-nostartupmovies" && me2[1].program.empty());
}

// The service layer as the worker sees it: answers by operation, counting tokens and calls.
struct StubServer {
  std::mutex mutex;
  std::vector<std::string> tokens_sent;
  int unauthorized = 0;  // answer this many calls with 401
  int graphql_refusals = 0;  // answer this many calls 200 with a GraphQL UNAUTHENTICATED error and no data
  bool cursor_stuck = false;  // the owned games' second page names the first's cursor again
  bool cursor_loop = false;   // p2 -> p3 -> p2, and the second p2 is the last page
  int loop_p2 = 0;
  int endless_last = 0;       // >0: pages p2..pN each name the next; page N is the last (no cursor)
  bool dates = true;      // products say when the account got them
  bool slugs = false;     // products name their slug, and game pages answer
  bool details_down = false;  // the game pages' call fails
  int details_calls = 0;
  bool network_down = false;
  int calls = 0;

  steam::HttpResponse Answer(const steam::HttpRequest& request) {
    std::lock_guard<std::mutex> lock(mutex);
    ++calls;
    for (const auto& [name, value] : request.headers)
      if (name == "Authorization") tokens_sent.push_back(value);
    steam::HttpResponse response;
    if (network_down) {
      response.error = steam::HttpError::kConnectionFailed;
      return response;
    }
    if (unauthorized > 0) {
      --unauthorized;
      response.status_code = 401;
      return response;
    }
    if (graphql_refusals > 0) {
      --graphql_refusals;
      const std::string refused =
          R"({"errors":[{"message":"Unauthorized","extensions":{"code":"UNAUTHENTICATED"}}],"data":null})";
      response.status_code = 200;
      response.body.assign(refused.begin(), refused.end());
      return response;
    }
    const std::string body(request.body.begin(), request.body.end());
    std::string answer;
    if (body.find("\"getGameDetails\"") != std::string::npos) {
      ++details_calls;
      if (details_down) {
        response.status_code = 500;
        return response;
      }
      // battlefield-v has no page; the others have pictures.
      answer = R"({"data":{)";
      for (int i = 0; i < 3; ++i) {
        const auto alias = "\"s" + std::to_string(i) + "\":\"";
        const auto at = body.find(alias);
        if (at == std::string::npos) break;
        const auto slug = body.substr(at + alias.size(), body.find('"', at + alias.size()) - at - alias.size());
        if (i) answer += ",";
        answer += "\"g" + std::to_string(i) + "\":";
        answer += slug == "battlefield-v" ? std::string("null")
            : R"({"title":"T","shortDescription":"About )" + slug + R"(","studio":{"name":"Studio )" + slug +
              R"("},"genres":[{"name":"Shooter"}],"keyArt":{"aspect16x9Image":{"path":"https://app-images.ea.com/x/)" +
              slug + R"(-hero.jpg","width":1536,"height":864}},"packArt":{"aspect9x16Image":{"path":"https://app-images.ea.com/x/)" +
              slug + R"(-cover.jpg","width":360,"height":640}}})";
      }
      answer += "}}";
    } else if (body.find("\"getOwnedGames\"") != std::string::npos) {
      if (endless_last > 0) {
        const auto at = body.find("\"next\":\"p");
        const int page = at == std::string::npos ? 1 : std::atoi(body.c_str() + at + 9);
        const std::string next = page >= endless_last ? std::string("null") : "\"p" + std::to_string(page + 1) + "\"";
        answer = R"({"data":{"me":{"ownedGameProducts":{"next":)" + next + R"(,"totalCount":3,"items":[
          {"originOfferId":"OFR.3","status":"ACTIVE","product":{"name":"Titanfall 2","downloadable":true}}]}}}})";
      }
      // p2 -> p3 -> p2.
      else if (cursor_loop && body.find("\"next\":\"p3\"") != std::string::npos)
        answer = R"({"data":{"me":{"ownedGameProducts":{"next":"p2","totalCount":3,"items":[]}}}})";
      // Two pages: the second asked with the first's cursor.
      else if (body.find("\"next\":\"p2\"") == std::string::npos)
        answer = R"({"data":{"me":{"ownedGameProducts":{"next":"p2","totalCount":3,"items":[
          {"originOfferId":"OFR.1","status":"ACTIVE","product":{"name":"Battlefield V Definitive Edition","downloadable":true}},
          {"originOfferId":"OFR.2","status":"ACTIVE","product":{"name":"Battlefield V","downloadable":true}}]}}}})";
      else if (cursor_stuck)
        answer = R"({"data":{"me":{"ownedGameProducts":{"next":"p2","totalCount":3,"items":[]}}}})";
      else if (cursor_loop)
        answer = ++loop_p2 == 1 ? R"({"data":{"me":{"ownedGameProducts":{"next":"p3","totalCount":3,"items":[]}}}})"
                                : R"({"data":{"me":{"ownedGameProducts":{"next":null,"totalCount":3,"items":[]}}}})";
      else
        answer = R"({"data":{"me":{"ownedGameProducts":{"next":null,"totalCount":3,"items":[
          {"originOfferId":"OFR.3","status":"ACTIVE","product":{"name":"Titanfall 2","downloadable":true}}]}}}})";
    } else if (body.find("\"getLegacyCatalogDefs\"") != std::string::npos) {
      answer = R"({"data":{"legacyOffers":[
        {"offerId":"OFR.1","contentId":"196216","softwarePlatform":"PCWIN","isDownloadable":true},
        {"offerId":"OFR.2","contentId":"196216","softwarePlatform":"PCWIN","isDownloadable":true},
        {"offerId":"OFR.3","contentId":"1039093","softwarePlatform":"PCWIN","isDownloadable":true}]}})";
    } else {
      response.status_code = 400;
      return response;
    }
    if (slugs) {
      for (const auto& [name, slug] : {std::pair<std::string, std::string>{"\"name\":\"Battlefield V Definitive Edition\"", "battlefield-v"},
                                       {"\"name\":\"Battlefield V\"", "battlefield-v"},
                                       {"\"name\":\"Titanfall 2\"", "titanfall-2"}}) {
        const auto at = answer.find(name);
        if (at != std::string::npos) answer.insert(at + name.size(), ",\"gameSlug\":\"" + slug + "\"");
      }
    }
    if (dates) {
      const std::string name = "\"name\":\"Titanfall 2\"";
      if (const auto at = answer.find(name); at != std::string::npos)
        answer.insert(at + name.size(), R"(,"gameProductUser":{"initialEntitlementDate":"2026-12-27T00:00:00Z"})");
    }
    response.status_code = 200;
    response.body.assign(answer.begin(), answer.end());
    return response;
  }
};

struct Tokens {
  std::mutex mutex;
  std::uint64_t account = kAccount;
  EaAccessToken::Status status = EaAccessToken::Status::kOk;
  EaAccessToken::Status renewed_status = EaAccessToken::Status::kOk;
  int renewals = 0;
  int generation = 1;

  EaAccessToken Get(bool renew) {
    std::lock_guard<std::mutex> lock(mutex);
    EaAccessToken token;
    if (renew) {
      ++renewals;
      ++generation;
      token.status = renewed_status;
    } else {
      token.status = status;
    }
    if (token.status == EaAccessToken::Status::kOk) {
      token.token = "synthetic-token-" + std::to_string(generation);
      token.account = account;
    }
    return token;
  }
};

struct Fixture {
  fs::path root;
  Storage storage;
  LibraryCache cache;
  StubServer server;
  Tokens tokens;
  std::mutex log_mutex;
  std::vector<std::string> log;
  EaLibrarySource source;

  explicit Fixture(const fs::path& directory)
      : root(directory),
        storage(directory.string()),
        cache(storage, "library-ea-"),
        source([this](bool renew, const std::atomic<bool>&) { return tokens.Get(renew); },
               [this](const steam::HttpRequest& request, const std::atomic<bool>&) { return server.Answer(request); },
               cache,
               [this](const std::string& line) {
                 std::lock_guard<std::mutex> lock(log_mutex);
                 log.push_back(line);
               },
               [] { return std::uint64_t{1760000000}; }) {}

  bool Logged(const std::string& text) {
    std::lock_guard<std::mutex> lock(log_mutex);
    for (const auto& line : log)
      if (line.find(text) != std::string::npos) return true;
    return false;
  }

  // The events of one request, up to its last (kComplete, kFailure or kCleared).
  std::vector<LibraryEvent> Await(std::uint64_t request, LibraryEventKind until = LibraryEventKind::kComplete) {
    std::vector<LibraryEvent> events;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
      for (auto& event : source.Pump(64)) {
        if (event.request_id != request) continue;
        const bool last = event.kind == until || event.kind == LibraryEventKind::kComplete || event.kind == LibraryEventKind::kFailure ||
                          event.kind == LibraryEventKind::kCleared;
        events.push_back(std::move(event));
        if (last) return events;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    for (const auto& e : events) std::fprintf(stderr, "  kind=%d error=%d\n", int(e.kind), int(e.error));
    std::fprintf(stderr, "timed out waiting for request %llu\n", static_cast<unsigned long long>(request));
    ++g_failures;
    return events;
  }
};

fs::path g_base;  // ctest's scratch folder: never a symlinked path such as macOS /tmp

fs::path FreshRoot(const char* tag) {
  const auto root = g_base / tag;
  fs::remove_all(root);
  fs::create_directories(root);
  return root;
}

const LibraryEvent* Last(const std::vector<LibraryEvent>& events) { return events.empty() ? nullptr : &events.back(); }

void TestRefreshSavesAndShowsTheSavedLibraryFirst() {
  Fixture f(FreshRoot("refresh"));
  CHECK(f.storage.EnsureRootDirectory().ok());
  auto events = f.Await(f.source.Refresh(kAccount, 1));
  const auto* last = Last(events);
  CHECK(last && last->kind == LibraryEventKind::kComplete && last->cache_available);
  if (last) {
    CHECK(last->games.size() == 2);
    CHECK(last->games.size() == 2 && last->games[0].id == GameId::Ea("1039093") && last->games[1].title == "Battlefield V");
  }
  // Dated by when the account got it, for "Recently added"; a game EA gives no date for has none.
  if (last && last->games.size() == 2)
    CHECK(last->games[0].added_at_unix_seconds == 1798329600u && !last->games[1].added_at_unix_seconds);
  // Both pages and one definitions call, each with the account's token; no title or ID in the log.
  CHECK(f.server.calls == 3);
  CHECK(f.Logged("library owned=3 offers=3 games=2 skipped=0"));
  for (const auto& line : f.log)
    CHECK(line.find("Titanfall") == std::string::npos && line.find("OFR.") == std::string::npos &&
          line.find("synthetic-token") == std::string::npos);
  // Saved: the next refresh shows it before asking EA; LoadCached reads it. A date EA no longer gives stays.
  f.server.dates = false;
  events = f.Await(f.source.Refresh(kAccount, 2));
  CHECK(Last(events) && Last(events)->games.size() == 2 && Last(events)->games[0].added_at_unix_seconds == 1798329600u);
  CHECK(events.size() >= 3 && events[0].kind == LibraryEventKind::kLoading &&
        events[1].kind == LibraryEventKind::kCached && events[1].games.size() == 2);
  events = f.Await(f.source.LoadCached(kAccount, 3), LibraryEventKind::kCached);
  CHECK(!events.empty() && events.back().kind == LibraryEventKind::kCached && events.back().games.size() == 2);
  f.source.Shutdown();
}

void TestRefusedTokenRenewsOnce() {
  {
    Fixture f(FreshRoot("renew"));
    CHECK(f.storage.EnsureRootDirectory().ok());
    f.server.unauthorized = 1;
    const auto events = f.Await(f.source.Refresh(kAccount, 1));
    const auto* last = Last(events);
    CHECK(last && last->kind == LibraryEventKind::kComplete);
    // Renewed once, and the later calls use the renewed token without renewing again.
    CHECK(f.tokens.renewals == 1);
    CHECK(f.server.tokens_sent.size() == 4 && f.server.tokens_sent[0] == "Bearer synthetic-token-1" &&
          f.server.tokens_sent[3] == "Bearer synthetic-token-2");
    CHECK(f.Logged("renewed=1"));
    f.source.Shutdown();
  }
  {
    // Refused again with a renewed sign-in: the account's sign-in is gone.
    Fixture f(FreshRoot("revoked"));
    CHECK(f.storage.EnsureRootDirectory().ok());
    f.server.unauthorized = 2;
    const auto events = f.Await(f.source.Refresh(kAccount, 1));
    const auto* last = Last(events);
    CHECK(last && last->kind == LibraryEventKind::kFailure && last->error == LibraryError::kCredentialsRevoked);
    CHECK(f.tokens.renewals == 1);
    f.source.Shutdown();
  }
  {
    // EA refuses to renew the sign-in.
    Fixture f(FreshRoot("expired"));
    CHECK(f.storage.EnsureRootDirectory().ok());
    f.server.unauthorized = 1;
    f.tokens.renewed_status = EaAccessToken::Status::kExpired;
    const auto events = f.Await(f.source.Refresh(kAccount, 1));
    const auto* last = Last(events);
    CHECK(last && last->kind == LibraryEventKind::kFailure && last->error == LibraryError::kCredentialsRevoked);
    f.source.Shutdown();
  }
}

// EA may refuse a token in a GraphQL error of an HTTP 200 answer: renewed once, as a 401.
void TestGraphqlRefusalRenewsOnce() {
  {
    Fixture f(FreshRoot("graphql-renew"));
    CHECK(f.storage.EnsureRootDirectory().ok());
    f.server.graphql_refusals = 1;
    const auto events = f.Await(f.source.Refresh(kAccount, 1));
    const auto* last = Last(events);
    CHECK(last && last->kind == LibraryEventKind::kComplete && last->games.size() == 2);
    CHECK(f.tokens.renewals == 1);
    CHECK(f.Logged("status=200 refused retry=renew"));
    f.source.Shutdown();
  }
  {
    Fixture f(FreshRoot("graphql-revoked"));
    CHECK(f.storage.EnsureRootDirectory().ok());
    f.server.graphql_refusals = 2;
    const auto events = f.Await(f.source.Refresh(kAccount, 1));
    const auto* last = Last(events);
    CHECK(last && last->kind == LibraryEventKind::kFailure && last->error == LibraryError::kCredentialsRevoked);
    CHECK(f.tokens.renewals == 1);
    f.source.Shutdown();
  }
}

// A cursor EA gives again ends the refresh as a failure: the pages read so far aren't saved over the whole library.
void TestRepeatedCursorKeepsTheSavedLibrary() {
  Fixture f(FreshRoot("cursor"));
  CHECK(f.storage.EnsureRootDirectory().ok());
  auto events = f.Await(f.source.Refresh(kAccount, 1));
  CHECK(Last(events) && Last(events)->kind == LibraryEventKind::kComplete && Last(events)->games.size() == 2);
  f.server.cursor_stuck = true;
  events = f.Await(f.source.Refresh(kAccount, 2));
  const auto* last = Last(events);
  CHECK(last && last->kind == LibraryEventKind::kFailure && last->error == LibraryError::kProtocol &&
        last->cache_available);
  CHECK(f.Logged("library owned result=cursor_repeated"));
  events = f.Await(f.source.LoadCached(kAccount, 3), LibraryEventKind::kCached);
  CHECK(!events.empty() && events.back().kind == LibraryEventKind::kCached && events.back().games.size() == 2);
  // A cursor given again after another.
  f.server.cursor_stuck = false;
  f.server.cursor_loop = true;
  events = f.Await(f.source.Refresh(kAccount, 4));
  CHECK(Last(events) && Last(events)->kind == LibraryEventKind::kFailure && Last(events)->error == LibraryError::kProtocol);
  f.source.Shutdown();
}

// A library of as many pages as Playden reads is read whole; one with more fails, keeping the saved library.
void TestPageLimit() {
  Fixture f(FreshRoot("pages"));
  CHECK(f.storage.EnsureRootDirectory().ok());
  auto events = f.Await(f.source.Refresh(kAccount, 1));
  CHECK(Last(events) && Last(events)->kind == LibraryEventKind::kComplete && Last(events)->games.size() == 2);
  f.server.endless_last = static_cast<int>(EaLibrarySource::kMaxOwnedPages);
  events = f.Await(f.source.Refresh(kAccount, 2));
  CHECK(Last(events) && Last(events)->kind == LibraryEventKind::kComplete);
  CHECK(!f.Logged("result=too_many_pages"));
  f.server.endless_last = static_cast<int>(EaLibrarySource::kMaxOwnedPages) + 1;
  events = f.Await(f.source.Refresh(kAccount, 3));
  CHECK(Last(events) && Last(events)->kind == LibraryEventKind::kFailure && Last(events)->error == LibraryError::kProtocol &&
        Last(events)->cache_available);
  CHECK(f.Logged("library owned result=too_many_pages"));
  f.source.Shutdown();
}

void TestOtherAccountsSignedOutAndOffline() {
  {
    Fixture f(FreshRoot("other"));
    CHECK(f.storage.EnsureRootDirectory().ok());
    f.tokens.account = kAccount + 1;  // someone else signed in since
    const auto events = f.Await(f.source.Refresh(kAccount, 1));
    const auto* last = Last(events);
    CHECK(last && last->kind == LibraryEventKind::kFailure && last->error == LibraryError::kNoSession);
    CHECK(f.server.calls == 0);
    f.source.Shutdown();
  }
  {
    Fixture f(FreshRoot("signed-out"));
    CHECK(f.storage.EnsureRootDirectory().ok());
    f.tokens.status = EaAccessToken::Status::kSignedOut;
    const auto events = f.Await(f.source.Refresh(kAccount, 1));
    const auto* last = Last(events);
    CHECK(last && last->kind == LibraryEventKind::kFailure && last->error == LibraryError::kNoSession);
    f.source.Shutdown();
  }
  {
    // Offline after a refresh: the saved library is shown and the failure says it is there.
    Fixture f(FreshRoot("offline"));
    CHECK(f.storage.EnsureRootDirectory().ok());
    CHECK(Last(f.Await(f.source.Refresh(kAccount, 1)))->kind == LibraryEventKind::kComplete);
    f.server.network_down = true;
    const auto events = f.Await(f.source.Refresh(kAccount, 2));
    const auto* last = Last(events);
    CHECK(events.size() == 3 && events[1].kind == LibraryEventKind::kCached && events[1].games.size() == 2);
    CHECK(last && last->kind == LibraryEventKind::kFailure && last->error == LibraryError::kNetwork &&
          last->cache_available);
    f.source.Shutdown();
  }
}

void TestGamePages() {
  Fixture f(FreshRoot("pages"));
  CHECK(f.storage.EnsureRootDirectory().ok());
  f.server.slugs = true;
  auto events = f.Await(f.source.Refresh(kAccount, 1));
  const auto* last = Last(events);
  CHECK(last && last->kind == LibraryEventKind::kComplete && last->games.size() == 2);
  if (last && last->games.size() == 2) {
    const auto& titanfall = last->games[0];
    CHECK(titanfall.id == GameId::Ea("1039093"));
    CHECK(titanfall.artwork_source == "https://app-images.ea.com/x/titanfall-2-cover.jpg");
    CHECK(titanfall.hero_source == "https://app-images.ea.com/x/titanfall-2-hero.jpg?w=1280&h=720&fm=jpg&fit=fill");
    CHECK(titanfall.description == "About titanfall-2" && titanfall.developer == "Studio titanfall-2");
    // No page for Battlefield V: listed as before, without pictures.
    CHECK(last->games[1].artwork_source.empty() && last->games[1].title == "Battlefield V");
  }
  // One call for both games; the slugs stay for their pages.
  CHECK(f.server.details_calls == 1);
  CHECK(f.source.SlugOf("1039093") == std::optional<std::string>("titanfall-2"));
  CHECK(f.source.SlugOf("196216") == std::optional<std::string>("battlefield-v"));
  CHECK(!f.source.SlugOf("71715-pc"));
  CHECK(f.Logged("details_asked=2 pictured=1 details=ok"));

  // Saved with its pictures, Titanfall 2 isn't asked for again; Battlefield V is.
  events = f.Await(f.source.Refresh(kAccount, 2));
  last = Last(events);
  CHECK(last && last->kind == LibraryEventKind::kComplete && last->games.size() == 2 &&
        last->games[0].hero_source == "https://app-images.ea.com/x/titanfall-2-hero.jpg?w=1280&h=720&fm=jpg&fit=fill");
  CHECK(f.server.details_calls == 2 && f.Logged("details_asked=1 pictured=0 details=ok"));

  // The pages' call fails: the library still loads, the saved pictures kept.
  f.server.details_down = true;
  events = f.Await(f.source.Refresh(kAccount, 3));
  last = Last(events);
  CHECK(last && last->kind == LibraryEventKind::kComplete && last->games.size() == 2 &&
        last->games[0].artwork_source == "https://app-images.ea.com/x/titanfall-2-cover.jpg");
  CHECK(f.Logged("details_asked=1 pictured=0 details=failed"));
  f.source.Shutdown();

  // A page's pictures elsewhere than EA's image server are left out.
  GameSummary game;
  ea::GameDetails details;
  details.found = true;
  details.cover = "https://evil.test/cover.jpg";
  details.hero = "https://app-images.ea.com/x/hero.jpg";
  details.description = "About";
  playden::stores::ApplyEaGameDetails(game, details);
  // Without EA's size for it, the picture is resized on EA's server; with a size that fits, fetched as it is.
  CHECK(game.artwork_source.empty() && game.hero_source == details.hero + "?w=1280&h=720&fm=jpg&fit=fill" &&
        game.description == "About");
  details.cover = "https://app-images.ea.com/x/cover.jpg";
  details.cover_width = 360;
  details.cover_height = 640;
  playden::stores::ApplyEaGameDetails(game, details);
  CHECK(game.artwork_source == details.cover);
}

void TestClear() {
  Fixture f(FreshRoot("clear"));
  CHECK(f.storage.EnsureRootDirectory().ok());
  CHECK(Last(f.Await(f.source.Refresh(kAccount, 1)))->kind == LibraryEventKind::kComplete);
  CHECK(f.cache.Load(kAccount).ok());
  const auto events = f.Await(f.source.Clear(kAccount, 2));
  const auto* last = Last(events);
  CHECK(last && last->kind == LibraryEventKind::kCleared);
  CHECK(!f.cache.Load(kAccount).ok());
  f.source.Shutdown();
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: ea_library_test <scratch folder>\n");
    return 2;
  }
  const fs::path parent(argv[1]);
  fs::remove_all(parent);
  fs::create_directories(parent);
  g_base = fs::canonical(parent);
  TestGrouping();
  TestGameOffers();
  TestRefreshSavesAndShowsTheSavedLibraryFirst();
  TestRefusedTokenRenewsOnce();
  TestGraphqlRefusalRenewsOnce();
  TestRepeatedCursorKeepsTheSavedLibrary();
  TestPageLimit();
  TestOtherAccountsSignedOutAndOffline();
  TestGamePages();
  TestClear();
  fs::remove_all(g_base);
  if (g_failures) {
    std::fprintf(stderr, "ea_library: %d failure(s)\n", g_failures);
    return 1;
  }
  std::puts("ea_library: ok");
  return 0;
}
