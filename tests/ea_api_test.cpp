// SPDX-License-Identifier: GPL-3.0-or-later
#include "ea/account_key.h"
#include "ea/art_url.h"
#include "ea/api.h"

#include "steam/backend/json.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>

using namespace playden;
using namespace playden::ea;

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

namespace {

std::string VariablesOf(const std::string& body) {
  const auto root = steam::json::Parse(body);
  CHECK(root && root->is_object());
  const auto* operation = root->Find("operationName");
  const auto* query = root->Find("query");
  CHECK(operation && operation->is_string() && !operation->text().empty());
  CHECK(query && query->is_string() && query->text().find(operation->text()) != std::string::npos);
  const auto* variables = root->Find("variables");
  CHECK(variables && variables->is_object());
  return body.substr(body.find("\"variables\":") + 12);
}

void TestRequestBodies() {
  const auto first = OwnedGamesBody("");
  CHECK(VariablesOf(first).find("\"next\"") == std::string::npos);
  CHECK(first.find("\"storefronts\":[\"EA\",\"STEAM\",\"EPIC\"]") != std::string::npos);
  CHECK(first.find("\"limit\":100") != std::string::npos);
  const auto second = OwnedGamesBody("cursor \"2\"", 50);
  CHECK(second.find("\"next\":\"cursor \\\"2\\\"\"") != std::string::npos);
  CHECK(second.find("\"limit\":50") != std::string::npos);

  const auto offers = LegacyOffersBody({"Origin.OFR.50.0001452", "Origin.OFR.50.0000001"});
  VariablesOf(offers);
  CHECK(offers.find("\"offerIds\":[\"Origin.OFR.50.0001452\",\"Origin.OFR.50.0000001\"]") != std::string::npos);
}

void TestOwnedGames() {
  const auto page = ParseOwnedGames(R"({"data":{"me":{"id":"x","ownedGameProducts":{"next":"100","totalCount":2,
    "items":[{"originOfferId":"Origin.OFR.50.0001452","status":"ACTIVE","product":{"id":"p1","name":"Titanfall 2",
    "downloadable":true,"gameSlug":"titanfall-2","baseItem":{"title":"Titanfall 2","gameType":"BASE_GAME"}}},
    {"originOfferId":"","status":"ACTIVE","product":{"name":"no offer"}},
    {"originOfferId":"Origin.OFR.50.0000002","status":"ACTIVE","product":{"name":"Not downloadable",
    "downloadable":false,"gameSlug":"x","baseItem":null}}]}}}})");
  CHECK(page.status == ApiStatus::kOk);
  CHECK(page.next == "100");
  CHECK(page.total == 2);
  CHECK(page.items.size() == 2);
  CHECK(page.items[0].offer_id == "Origin.OFR.50.0001452");
  CHECK(page.items[0].name == "Titanfall 2");
  CHECK(page.items[0].slug == "titanfall-2");
  CHECK(page.items[0].base_title == "Titanfall 2");
  CHECK(page.items[0].downloadable);
  CHECK(!page.items[1].downloadable);

  const auto last = ParseOwnedGames(R"({"data":{"me":{"ownedGameProducts":{"next":null,"items":[]}}}})");
  CHECK(last.status == ApiStatus::kOk && last.next.empty() && last.items.empty());

  CHECK(ParseOwnedGames(R"({"data":null,"errors":[{"message":"Invalid access token"}]})").status ==
        ApiStatus::kUnauthorized);
  CHECK(ParseOwnedGames(R"({"errors":[{"message":"x","extensions":{"code":"UNAUTHENTICATED"}}]})").status ==
        ApiStatus::kUnauthorized);
  CHECK(ParseOwnedGames(R"({"errors":[{"message":"Cannot query field"}]})").status == ApiStatus::kGraphql);
  CHECK(ParseOwnedGames("not json").status == ApiStatus::kMalformed);
  CHECK(ParseOwnedGames(R"({"data":{"me":{}}})").status == ApiStatus::kMalformed);
}

void TestLegacyOffers() {
  const auto result = ParseLegacyOffers(R"({"data":{"legacyOffers":[{"offerId":"Origin.OFR.50.0001452",
    "contentId":"1039093","displayName":"Titanfall\u2122 2","installationDirectory":"Titanfall2",
    "executePathOverride":"[HKEY_LOCAL_MACHINE\\SOFTWARE\\Respawn\\Titanfall2\\Install Dir]Titanfall2.exe",
    "installCheckOverride":"[HKEY_LOCAL_MACHINE\\SOFTWARE\\Respawn\\Titanfall2\\Install Dir]Titanfall2.exe",
    "executeParameters":null,"softwareId":"Origin.SFT.50.0000781","softwarePlatform":"PCWIN",
    "downloadPackageType":"DownloadInPlace","dipManifestRelativePath":"__Installer/installerdata.xml",
    "processorArchitecture":"X64","isDownloadable":true,
    "downloads":[{"downloadType":"LIVE","version":"1.0.1.3","gameVersion":"v2.0.11.0"}]},{"contentId":"orphan"}]}})");
  CHECK(result.status == ApiStatus::kOk);
  CHECK(result.offers.size() == 1);
  const auto& offer = result.offers[0];
  CHECK(offer.content_id == "1039093");
  CHECK(offer.installation_directory == "Titanfall2");
  CHECK(offer.downloadable);
  CHECK(offer.downloads.size() == 1 && offer.downloads[0].game_version == "v2.0.11.0");
  CHECK(InstallRelativePath(offer.execute_path_override) == "Titanfall2.exe");
  CHECK(offer.execute_parameters.empty());
}

void TestInstallRelativePath() {
  CHECK(InstallRelativePath("Game\\Bin\\x.exe") == "Game/Bin/x.exe");
  CHECK(InstallRelativePath("[HKEY_LOCAL_MACHINE\\SOFTWARE\\X\\Install Dir]\\bin\\x.exe") == "bin/x.exe");
  CHECK(InstallRelativePath("[NOT_A_KEY]x.exe").empty());
  CHECK(InstallRelativePath("C:\\Games\\x.exe").empty());
  CHECK(InstallRelativePath("..\\x.exe").empty());
  CHECK(InstallRelativePath("").empty());
}

void TestCallServiceLayer() {
  std::string seen_auth, seen_url;
  Transport transport = [&](const steam::HttpRequest& request, const std::atomic<bool>&) {
    seen_url = request.url;
    for (const auto& [name, value] : request.headers)
      if (name == "Authorization") seen_auth = value;
    steam::HttpResponse response;
    response.status_code = seen_auth == "Bearer good" ? 200 : 401;
    const std::string body = "{\"data\":{}}";
    response.body.assign(body.begin(), body.end());
    return response;
  };
  const std::atomic<bool> cancel{false};
  auto ok = CallServiceLayer(transport, "good", "{}", cancel);
  CHECK(ok.status == ApiStatus::kOk && ok.http_status == 200 && ok.body == "{\"data\":{}}");
  CHECK(seen_url == kServiceLayerUrl);
  CHECK(CallServiceLayer(transport, "bad", "{}", cancel).status == ApiStatus::kUnauthorized);

  Transport down = [](const steam::HttpRequest&, const std::atomic<bool>&) {
    steam::HttpResponse response;
    response.error = steam::HttpError::kConnectionFailed;
    return response;
  };
  CHECK(CallServiceLayer(down, "good", "{}", cancel).status == ApiStatus::kNetwork);
}

void TestTokenInfo() {
  // The shape EA answers with; synthetic values.
  auto info = ParseTokenInfo(R"({"client_id":"JUNO_PC_CLIENT","scope":"basic.identity","expires_in":259000,)"
                             R"("pid_id":"1000000000001","pid_type":"NUCLEUS","user_id":"1000000000001","persona_id":null})");
  CHECK(info.status == ApiStatus::kOk && info.user_id == "1000000000001" && info.expires_in == 259000);
  CHECK(ParseTokenInfo(R"({"user_id":1000000000002})").user_id == "1000000000002");
  CHECK(ParseTokenInfo(R"({"user_id":""})").status == ApiStatus::kMalformed);
  CHECK(ParseTokenInfo(R"({"user_id":"12/../3"})").status == ApiStatus::kMalformed);
  CHECK(ParseTokenInfo(R"({"pid_id":"1"})").status == ApiStatus::kMalformed);
  CHECK(ParseTokenInfo("not json").status == ApiStatus::kMalformed);

  std::string seen_url, seen_token;
  bool authorization = false;
  long status = 200;
  Transport transport = [&](const steam::HttpRequest& request, const std::atomic<bool>&) {
    seen_url = request.url;
    for (const auto& [name, value] : request.headers) {
      if (name == "access_token") seen_token = value;
      if (name == "Authorization") authorization = true;
    }
    CHECK(request.method == steam::HttpMethod::kGet && request.body.empty());
    steam::HttpResponse response;
    response.status_code = status;
    const std::string body = R"({"user_id":"1000000000001","expires_in":60})";
    response.body.assign(body.begin(), body.end());
    return response;
  };
  const std::atomic<bool> cancel{false};
  info = FetchTokenInfo(transport, "synthetic", cancel);
  CHECK(info.status == ApiStatus::kOk && info.user_id == "1000000000001" && info.http_status == 200);
  // The token goes in a header only, never in the URL.
  CHECK(seen_url == kTokenInfoUrl && seen_token == "synthetic" && !authorization);
  for (const long refused : {400L, 401L, 403L}) {
    status = refused;
    CHECK(FetchTokenInfo(transport, "synthetic", cancel).status == ApiStatus::kUnauthorized);
  }
  status = 503;
  CHECK(FetchTokenInfo(transport, "synthetic", cancel).status == ApiStatus::kHttp);

  // The account key: stable, never 0, different per user ID, 0 without one.
  CHECK(AccountKey("1000000000001") != 0 && AccountKey("1000000000001") == AccountKey("1000000000001"));
  CHECK(AccountKey("1000000000001") != AccountKey("1000000000002"));
  CHECK(AccountKey("") == 0);
}

void TestGameDetails() {
  // One alias per slug, the slugs as variables (never in the query text).
  const auto body = GameDetailsBody({"titanfall-2", "bad\"slug"});
  CHECK(body.find("\"operationName\":\"getGameDetails\"") != std::string::npos);
  CHECK(body.find("g0: game(slug: $s0, locale: $locale)") != std::string::npos);
  CHECK(body.find("g1: game(slug: $s1, locale: $locale)") != std::string::npos);
  CHECK(body.find("\"s0\":\"titanfall-2\"") != std::string::npos && body.find("\"s1\":\"bad\\\"slug\"") != std::string::npos);
  CHECK(body.find("titanfall-2", body.find("\"query\"")) > body.find("\"variables\""));
  std::vector<std::string> many(kMaxGamesPerCall + 5, "x");
  CHECK(GameDetailsBody(many).find("g" + std::to_string(kMaxGamesPerCall) + ":") == std::string::npos);

  // EA's answer shape (synthetic values): the second slug unknown, with an error beside it.
  const auto parsed = ParseGameDetails(R"({"data":{"g0":{"title":"Synthetic Game","shortDescription":"A game.",
    "genres":[{"name":"Shooter"},{"name":""},{"name":"Action"}],"publisher":{"name":"Publisher"},"studio":{"name":"Studio"},
    "keyArt":{"aspect16x9Image":{"path":"https://app-images.ea.com/a/b/c/hero.jpg"}},
    "packArt":{"aspect9x16Image":{"path":"https://app-images.ea.com/a/b/c/cover.jpg"}}},"g1":null},
    "errors":[{"message":"Game not found","path":["g1"]}]})", 2);
  CHECK(parsed.status == ApiStatus::kOk && parsed.games.size() == 2);
  const auto& game = parsed.games[0];
  CHECK(game.found && game.title == "Synthetic Game" && game.description == "A game." && game.studio == "Studio" &&
        game.publisher == "Publisher");
  CHECK((game.genres == std::vector<std::string>{"Shooter", "Action"}));
  CHECK(game.cover == "https://app-images.ea.com/a/b/c/cover.jpg" && game.hero == "https://app-images.ea.com/a/b/c/hero.jpg");
  CHECK(!parsed.games[1].found);
  // No pictures: found, without them.
  const auto bare = ParseGameDetails(R"({"data":{"g0":{"title":"Bare","keyArt":null,"packArt":{"aspect9x16Image":null}}}})", 1);
  CHECK(bare.status == ApiStatus::kOk && bare.games[0].found && bare.games[0].cover.empty() && bare.games[0].hero.empty());
  // No data: the errors say why.
  CHECK(ParseGameDetails(R"({"errors":[{"message":"Unauthorized"}]})", 1).status == ApiStatus::kUnauthorized);
  CHECK(ParseGameDetails(R"({"errors":[{"message":"Cannot query field"}]})", 1).status == ApiStatus::kGraphql);
  CHECK(ParseGameDetails("nope", 1).status == ApiStatus::kMalformed);
}

void TestArtUrls() {
  const std::string raw = "https://app-images.ea.com/ps9x41qn6x3c/abc/def/titanfall-2-packart-9x16-en.jpg";
  CHECK(IsAllowedEaImageUrl(raw));
  const auto cover = MakeEaArtUrl(raw, EaArtKind::kCover);
  const auto hero = MakeEaArtUrl(raw + "?w=99", EaArtKind::kHero);
  CHECK(cover == raw + "?w=600&h=900&fm=jpg&fit=fill" && hero == raw + "?w=1280&h=720&fm=jpg&fit=fill");
  CHECK(IsEaArtUrl(cover, EaArtKind::kCover) && IsEaArtUrl(hero, EaArtKind::kHero) && !IsEaArtUrl(cover, EaArtKind::kHero));
  CHECK(!IsEaArtUrl(raw) && !IsEaArtUrl(raw + "?w=4000"));
  for (const char* bad : {"http://app-images.ea.com/a.jpg", "https://app-images.ea.com.evil.test/a.jpg",
                          "https://evil.test/app-images.ea.com/a.jpg", "https://app-images.ea.com/", "https://app-images.ea.com/a b.jpg",
                          "https://app-images.ea.com/../a.jpg", "https://app-images.ea.com/a.jpg#x", "https://user@app-images.ea.com/a.jpg"}) {
    CHECK(!IsAllowedEaImageUrl(bad));
    CHECK(MakeEaArtUrl(bad, EaArtKind::kCover).empty());
  }
  CHECK(MakeEaArtUrl("https://app-images.ea.com/" + std::string(kMaxEaArtUrlBytes, 'a'), EaArtKind::kCover).empty());
}

}  // namespace

int main() {
  TestRequestBodies();
  TestOwnedGames();
  TestLegacyOffers();
  TestInstallRelativePath();
  TestCallServiceLayer();
  TestTokenInfo();
  TestGameDetails();
  TestArtUrls();
  std::puts("ea_api: ok");
  return 0;
}
