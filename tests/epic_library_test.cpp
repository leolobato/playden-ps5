// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/account_key.h"
#include "epic/hash.h"
#include "stores/epic_details.h"
#include "stores/epic_library.h"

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
using namespace playden::stores;

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

namespace {

constexpr char kAccountA[] = "0f8fad5bd9cb469fa16570867728950e";
constexpr char kGame1[] = "11111111111111111111111111111111";
constexpr char kGame2Ovt[] = "22222222222222222222222222222222";
constexpr char kDlcHidden[] = "33333333333333333333333333333333";

steam::HttpResponse Json(long status, std::string_view body) {
  steam::HttpResponse r;
  r.error = steam::HttpError::kNone;
  r.status_code = status;
  r.body.assign(reinterpret_cast<const std::uint8_t*>(body.data()),
                reinterpret_cast<const std::uint8_t*>(body.data()) + body.size());
  return r;
}

LibraryEvent WaitKind(EpicLibrarySource& src, LibraryEventKind kind) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline) {
    for (auto& ev : src.Pump(16))
      if (ev.kind == kind || ev.kind == LibraryEventKind::kFailure) return ev;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(false && "timed out waiting for EpicLibrarySource event");
  return {};
}

LibraryEvent WaitTerminal(EpicLibrarySource& src) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline) {
    for (auto& ev : src.Pump(16)) {
      if (ev.kind == LibraryEventKind::kComplete || ev.kind == LibraryEventKind::kFailure ||
          ev.kind == LibraryEventKind::kCleared) {
        return ev;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(false && "timed out waiting for EpicLibrarySource event");
  return {};
}

GameDetails WaitDetails(EpicDetailsSource& src) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline) {
    auto got = src.Pump(8);
    if (!got.empty()) return std::move(got.front());
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(false && "timed out waiting for EpicDetailsSource event");
  return {};
}

}  // namespace

int main(int argc, char** argv) {
  CHECK(argc == 2);
  const std::filesystem::path root = std::filesystem::path(argv[1]);
  std::filesystem::remove_all(root);
  std::filesystem::create_directories(root);

  const std::filesystem::path user_root = root / "user";
  const std::filesystem::path lib_root = root / "lib";
  std::filesystem::create_directories(user_root);
  std::filesystem::create_directories(lib_root);

  epic::SessionStore session_store({user_root.string(), true, {}});
  {
    epic::StoredSession s;
    s.account_id = kAccountA;
    s.display_name = "PlayerA";
    s.refresh_token = "ref_1";
    s.refresh_expires_at = 1'900'000'000;
    s.generation = 1;
    s.kept = true;
    CHECK(session_store.Save(s).ok);
  }

  std::mutex mu;
  bool assets_first_401 = true;
  bool outage = false;
  bool collections_down = false;
  int catalog_fetches = 0;
  // When the account got Game1 (a repeated record: the earliest counts); Game2's record has no date.
  std::string library_records =
      R"({"records":[{"namespace":"ns1","catalogItemId":"11111111111111111111111111111111","appName":"Game1App","acquisitionDate":"2026-12-28T17:00:05.123Z"},{"namespace":"ns1","catalogItemId":"11111111111111111111111111111111","appName":"Game1App","acquisitionDate":"2026-12-27T00:00:00Z"},{"namespace":"ns2","catalogItemId":"22222222222222222222222222222222","appName":"Game2Ovt"}],"responseMetadata":{}})";
  std::string game1_process_names;  // Game1's catalog ProcessNames, when set

  // Build a JSON BuildPatch manifest (UE 3-digit little-endian byte blobs) where TWO files share ONE 4096-byte chunk
  // (compressed size 1024) -> download_bytes (1024) != install_bytes (8192)!
  const std::string manifest_json = R"({
    "ManifestFileVersion": "013000000000",
    "bIsFileData": false,
    "AppID": "001000000000",
    "AppNameString": "Game1App",
    "BuildVersionString": "1.2.3",
    "LaunchExeString": "/Binaries/Win64/Game1.exe",
    "LaunchCommand": "-windowed",
    "FileManifestList": [
      {
        "Filename": "Binaries/Win64/Game1.exe",
        "FileHash": "000000000000000000000000000000000000000000000000000000000000",
        "FileChunkParts": [{"Guid": "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", "Offset": "000000000000", "Size": "000016000000"}]
      },
      {
        "Filename": "Data/Copy.bin",
        "FileHash": "000000000000000000000000000000000000000000000000000000000000",
        "FileChunkParts": [{"Guid": "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", "Offset": "000000000000", "Size": "000016000000"}]
      }
    ],
    "ChunkHashList": {"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA": "001000000000000000000000"},
    "DataGroupList": {"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA": "001"},
    "ChunkFilesizeList": {"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA": "000004000000000000000000"}
  })";
  const std::string manifest_sha1 = epic::Sha1HexOf(manifest_json.data(), manifest_json.size());

  epic::Transport tx = [&](const steam::HttpRequest& req, const std::atomic<bool>&) {
    std::lock_guard<std::mutex> lk(mu);
    if (outage) {
      steam::HttpResponse down;
      down.error = steam::HttpError::kInitializationFailed;
      return down;
    }
    const std::string_view body(reinterpret_cast<const char*>(req.body.data()), req.body.size());
    if (body.find("grant_type=refresh_token") != std::string::npos) {
      return Json(200,
                  R"({"access_token":"tok_good","expires_in":7200,"refresh_token":"ref_2","refresh_expires":28800,"account_id":"0f8fad5bd9cb469fa16570867728950e","displayName":"PlayerA"})");
    }
    if (req.url.find("/launcher/api/public/assets/Windows") != std::string::npos) {
      if (assets_first_401) {
        assets_first_401 = false;
        return Json(401, R"({"errorCode":"errors.com.epicgames.common.oauth.invalid_token"})");
      }
      return Json(200,
                  R"([{"appName":"Game1App","labelName":"Live-Windows","buildVersion":"1.2.3","catalogItemId":"11111111111111111111111111111111","namespace":"ns1"},{"appName":"Game2Ovt","labelName":"Live-Windows","buildVersion":"2.0","catalogItemId":"22222222222222222222222222222222","namespace":"ns2"},{"appName":"DlcApp","labelName":"Live-Windows","buildVersion":"1.0","catalogItemId":"33333333333333333333333333333333","namespace":"ns1"}])");
    }
    if (req.url == "https://launcher.store.epicgames.com/graphql") {
      bool bearer = false;
      for (const auto& h : req.headers) bearer = bearer || (h.first == "Authorization" && h.second == "bearer tok_good");
      if (!bearer) return Json(200, R"({"errors":[{"message":"Authentication failed"}],"data":null})");
      if (collections_down) return Json(503, "");
      if (body.find("playdenCollections") != std::string::npos)
        return Json(200, R"({"data":{"Library":{"collection":{"collections":[{"name":"Favorites","collectionId":"EGS_STATIC_FAV_COLLECTION"},{"name":"Oldies","collectionId":"0b1c2d3e-4f50-4617-8899-aabbccddeeff"},{"name":"Empty","collectionId":"empty"}]}}}})");
      if (body.find("EGS_STATIC_FAV_COLLECTION") != std::string::npos)
        return Json(200, R"({"data":{"Library":{"collection":{"items":{"records":[{"catalogId":"11111111111111111111111111111111","sandbox":"ns1"}],"responseMetadata":{"nextCursor":null}}}}}})");
      if (body.find("0b1c2d3e") != std::string::npos)
        return Json(200, R"({"data":{"Library":{"collection":{"items":{"records":[{"catalogId":"22222222222222222222222222222222","sandbox":"ns2"},{"catalogId":"44444444444444444444444444444444","sandbox":"ns4"}],"responseMetadata":{"nextCursor":null}}}}}})");
      return Json(200, R"({"data":{"Library":{"collection":{"items":{"records":[],"responseMetadata":{}}}}}})");
    }
    if (req.url.find("/library/api/public/items") != std::string::npos) {
      return Json(200, library_records);
    }
    if (req.url.find("/catalog/api/shared/namespace/ns1/bulk/items") != std::string::npos) {
      ++catalog_fetches;
      if (req.url.find(kGame1) != std::string::npos) {
        return Json(200,
                    R"({"11111111111111111111111111111111":{"id":"11111111111111111111111111111111","namespace":"ns1","title":"Delores","description":" delores ","keyImages":[{"type":"DieselGameBoxTall","url":"https://cdn1.epicgames.com/offer/ns1/tall.jpg"},{"type":"DieselGameBox","url":"https://cdn1.epicgames.com/offer/ns1/wide.jpg"}],"categories":[{"path":"games"}],"customAttributes":{"FolderName":{"value":"Delores"},"AdditionalCommandLine":{"value":"-epicextra"})" +
                        (game1_process_names.empty()
                             ? std::string()
                             : R"(,"ProcessNames":{"value":")" + game1_process_names + R"("})") +
                        "}}}");
      }
      return Json(200,
                  R"({"33333333333333333333333333333333":{"id":"33333333333333333333333333333333","namespace":"ns1","title":"Delores DLC","mainGameItem":{"id":"11111111111111111111111111111111"},"categories":[{"path":"addons"}]}})");
    }
    if (req.url.find("/catalog/api/shared/namespace/ns2/bulk/items") != std::string::npos) {
      ++catalog_fetches;
      return Json(200,
                  R"({"22222222222222222222222222222222":{"id":"22222222222222222222222222222222","namespace":"ns2","title":"Maneater","description":"Eat, explore and evolve.","categories":[{"path":"games"}],"customAttributes":{"OwnershipToken":{"value":"true"}}}})");
    }
    // The DLC (its catalog item names Game1 as main game) has no build to install: Game1's sizes are its own.
    if (req.url.find("/catalogItem/33333333333333333333333333333333/") != std::string::npos) return Json(404, "{}");
    if (req.url.find("/launcher/api/public/assets/v2/platform/Windows/namespace/ns1/") != std::string::npos ||
        req.url.find("/launcher/api/public/assets/v2/platform/Windows/namespace/ns2/") != std::string::npos) {
      return Json(200, std::string(R"({"elements":[{"appName":"Game1App","buildVersion":"1.2.3","hash":")") +
                           manifest_sha1 +
                           R"(","manifests":[{"uri":"https://epicgames-download1.akamaized.net/Builds/test.manifest","queryParams":[{"name":"f_token","value":"secret"}]}]}]})");
    }
    if (req.url.find("epicgames-download1.akamaized.net/Builds/test.manifest") != std::string::npos) {
      return Json(200, manifest_json);
    }
    return Json(404, "{}");
  };

  epic::Session session(session_store, tx);
  const std::atomic<bool> no_cancel{false};
  const auto restored = session.Restore(no_cancel);
  CHECK(restored.kind == epic::RestoreOutcome::Kind::kSignedIn);
  const std::uint64_t key = epic::AccountKey(kAccountA);

  Storage lib_storage(lib_root.string());
  LibraryCache lib_cache(lib_storage, "library-epic-");
  std::uint64_t now_unix = 1'700'000'000;
  CollectionsCache collections_cache(lib_storage, "collections-epic-");
  EpicLibrarySource lib(session, tx, lib_cache, user_root.string(), {}, [&] { return now_unix; }, {},
                        &collections_cache);

  // First refresh: retries once after 401 on assets, hides standalone DLC, returns 2 base games.
  CHECK(lib.Refresh(key, 1) != 0);
  const auto complete = WaitTerminal(lib);
  CHECK(complete.kind == LibraryEventKind::kComplete && complete.games.size() == 2);
  CHECK(complete.games[0].id == (GameId{Store::kEpic, kGame1}) && complete.games[0].title == "Delores");
  CHECK(complete.games[1].id == (GameId{Store::kEpic, kGame2Ovt}) && complete.games[1].title == "Maneater");
  // Each game is dated by when the account got it, for "Recently added"; one Epic gives no date for has none.
  constexpr std::uint64_t kAcquired = 1'798'329'600;  // 2026-12-27T00:00:00Z
  CHECK(complete.games[0].added_at_unix_seconds == kAcquired && !complete.games[1].added_at_unix_seconds);
  {
    const auto saved = lib_cache.Load(key);
    CHECK(saved.ok() && saved.value().games[0].added_at_unix_seconds == kAcquired);
    CHECK(!saved.value().games[1].added_at_unix_seconds);
  }
  // A catalog description that only repeats the title is no description: the page says "Description unavailable."
  CHECK(complete.games[0].description.empty());
  CHECK(complete.games[1].description == "Eat, explore and evolve.");
  // The store content is asked by namespace and title: each listed game's are known after the refresh, a DLC's or a
  // stranger's not.
  const auto key1 = lib.StoreKeyOf(kGame1);
  CHECK(key1 && key1->namespace_id == "ns1" && key1->title == "Delores");
  const auto key2 = lib.StoreKeyOf(kGame2Ovt);
  CHECK(key2 && key2->namespace_id == "ns2" && key2->title == "Maneater");
  CHECK(!lib.StoreKeyOf("33333333333333333333333333333333"));
  CHECK(!lib.StoreKeyOf("44444444444444444444444444444444"));
  CHECK(catalog_fetches == 3);

  // The player's Epic collections come with the library, read-only: Epic's Favorites named apart from Playden's, a
  // collection with no games left out, a member the library doesn't list kept (the rail shows only listed games).
  CHECK(complete.collections_known && complete.collections.size() == 2);
  CHECK(complete.collections[0].id == "EGS_STATIC_FAV_COLLECTION" && complete.collections[0].name == "Epic favorites");
  CHECK((complete.collections[0].members == std::vector<GameId>{GameId{Store::kEpic, kGame1}}));
  CHECK(complete.collections[1].name == "Oldies");
  CHECK((complete.collections[1].members ==
         std::vector<GameId>{GameId{Store::kEpic, kGame2Ovt}, GameId{Store::kEpic, "44444444444444444444444444444444"}}));
  {
    const auto saved = collections_cache.Load(key);
    CHECK(saved.ok() && saved.value() == complete.collections);
    // Another account has none of them.
    CHECK(!collections_cache.Load(epic::AccountKey("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa")).ok());
  }

  // Epic can't give the collections: the saved copy stands.
  {
    std::lock_guard<std::mutex> lk(mu);
    collections_down = true;
  }
  now_unix += 30;
  CHECK(lib.Refresh(key, 1) != 0);
  const auto kept = WaitTerminal(lib);
  CHECK(kept.kind == LibraryEventKind::kComplete && kept.collections_known && kept.collections == complete.collections);
  {
    std::lock_guard<std::mutex> lk(mu);
    collections_down = false;
  }

  // Second refresh within TTL reuses CatalogCache (0 new catalog HTTP calls!). Epic's records name no date this time:
  // the saved one stays.
  {
    std::lock_guard<std::mutex> lk(mu);
    library_records = R"({"records":[],"responseMetadata":{}})";
  }
  now_unix += 60;
  CHECK(lib.Refresh(key, 1) != 0);
  const auto complete2 = WaitTerminal(lib);
  CHECK(complete2.kind == LibraryEventKind::kComplete && complete2.games.size() == 2);
  CHECK(complete2.games[0].added_at_unix_seconds == kAcquired && !complete2.games[1].added_at_unix_seconds);
  CHECK(catalog_fetches == 3);

  // Outage preserves cached snapshot!
  {
    std::lock_guard<std::mutex> lk(mu);
    outage = true;
  }
  CHECK(lib.Refresh(key, 1) != 0);
  const auto failed = WaitTerminal(lib);
  CHECK(failed.kind == LibraryEventKind::kFailure && failed.cache_available);
  const auto disk_snap = lib_cache.Load(key);
  CHECK(disk_snap.ok() && disk_snap.value().games.size() == 2);
  // Offline, the saved library comes with the saved collections.
  CHECK(lib.LoadCached(key, 1) != 0);
  const auto offline = WaitKind(lib, LibraryEventKind::kCached);
  CHECK(offline.kind == LibraryEventKind::kCached && offline.collections_known);
  CHECK(offline.collections == complete.collections);

  // Details: Game1 computes unique-chunk download (1024) vs file install (8192) and strips leading '/';
  // Game2Ovt needs an ownership token at each start and installs like any other game.
  {
    std::lock_guard<std::mutex> lk(mu);
    outage = false;
  }
  EpicDetailsSource details(session, [&] { return tx; }, user_root.string());
  details.RequestFirst(GameId{Store::kEpic, kGame1}, 1);
  const auto d1 = WaitDetails(details);
  CHECK(d1.available && d1.windows_installable);
  CHECK(d1.download_bytes == 1024u && d1.install_bytes == 8192u);
  CHECK(d1.launches.size() == 1 && d1.launches[0].executable == "Binaries/Win64/Game1.exe");
  CHECK(d1.launches[0].arguments == "-windowed -epicextra");

  // A game that runs as programs its build doesn't have (League of Legends: the build is Riot's installer) has no
  // size: the build's is the installer's, not the game's. A build with one of the programs keeps its sizes.
  for (const auto& [names, sized] : {std::pair<std::string, bool>{"LeagueClientUx.exe", false},
                                     std::pair<std::string, bool>{"Helper.exe, GAME1.EXE", true}}) {
    {
      std::lock_guard<std::mutex> lk(mu);
      game1_process_names = names;
    }
    const auto fresh_root = root / ("details-" + std::to_string(sized));  // no cached catalog item
    std::filesystem::create_directories(fresh_root);
    EpicDetailsSource fresh(session, [&] { return tx; }, fresh_root.string());
    fresh.RequestFirst(GameId{Store::kEpic, kGame1}, 1);
    const auto d = WaitDetails(fresh);
    CHECK(d.available && d.windows_installable);
    CHECK(d.download_bytes.has_value() == sized && d.install_bytes.has_value() == sized);
    if (sized) CHECK(d.download_bytes == 1024u && d.install_bytes == 8192u);
    fresh.Shutdown();
  }
  {
    std::lock_guard<std::mutex> lk(mu);
    game1_process_names.clear();
  }

  details.RequestFirst(GameId{Store::kEpic, kGame2Ovt}, 1);
  const auto d2 = WaitDetails(details);
  CHECK(d2.available && d2.windows_installable && d2.reason.empty());
  CHECK(d2.download_bytes == 1024u && d2.install_bytes == 8192u);

  details.Shutdown();

  // Sign-out clears the saved collections with the saved library.
  CHECK(lib.Clear(key, 1) != 0);
  CHECK(WaitTerminal(lib).kind == LibraryEventKind::kCleared);
  CHECK(!collections_cache.Load(key).ok());
  lib.Shutdown();
  std::filesystem::remove_all(root);
  std::puts("epic_library: ok");
  return 0;
}
