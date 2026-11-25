// SPDX-License-Identifier: GPL-3.0-or-later
// Epic store GraphQL: a game's store content (description, genres, controller support) from real answers
// (fixtures/epic-store, recorded 2026-11-25 with the tag table trimmed), and the request Playden sends.
#include "epic/store_graphql.h"
#include "steam/backend/json.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

namespace {

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

using namespace playden::epic;
namespace steam = playden::steam;

std::string ReadFile(const std::filesystem::path& path) {
  std::string text;
  if (FILE* file = std::fopen(path.string().c_str(), "rb")) {
    char buffer[4096];
    std::size_t got = 0;
    while ((got = std::fread(buffer, 1, sizeof(buffer), file)) > 0) text.append(buffer, got);
    std::fclose(file);
  }
  CHECK(!text.empty());
  return text;
}

steam::HttpResponse Answer(long status, const std::string& body) {
  steam::HttpResponse response;
  response.status_code = status;
  response.body.assign(body.begin(), body.end());
  return response;
}

}  // namespace

int main(int argc, char** argv) {
  CHECK(argc == 2);
  const std::filesystem::path fixtures(argv[1]);
  const auto tulip = ReadFile(fixtures / "content-tulip.json");
  const auto woods = ReadFile(fixtures / "content-night-in-the-woods.json");

  // Delores shares the "tulip" namespace with Thimbleweed Park: each catalog item gets its own offer's content.
  {
    const auto delores = ParseStoreContent(tulip, "c8e0e6a355a244dfba4ba3f0a24f0607", "Delores");
    CHECK(delores.status == ApiStatus::kOk);
    CHECK(delores.content.description.rfind("Delores is back home", 0) == 0);
    CHECK((delores.content.genres == std::vector<std::string>{"Puzzle", "Adventure", "Indie"}));
    CHECK(delores.content.controller_support);

    const auto park = ParseStoreContent(tulip, "225D21A7E8374B00B0FD093930CEF001", "");  // case doesn't matter
    CHECK(park.status == ApiStatus::kOk);
    CHECK(park.content.description.rfind("A haunted hotel", 0) == 0);
    CHECK(park.content.controller_support);

    // An item no offer sells, under a title no offer has: nothing, never another game's text.
    CHECK(ParseStoreContent(tulip, "00000000000000000000000000000000", "Return to Monkey Island").status ==
          ApiStatus::kNotFound);
    // The same item under an offer's title gets that offer (letters and digits compared, case ignored).
    const auto by_title =
        ParseStoreContent(tulip, "00000000000000000000000000000000", "delores: a thimbleweed park MINI adventure");
    CHECK(by_title.status == ApiStatus::kOk && by_title.content.description.rfind("Delores is back home", 0) == 0);

    // An offer whose description is its title has none.
    const auto audience = ParseStoreContent(tulip, "97111475af31449b83aaeb2aa0692804", "");
    CHECK(audience.status == ApiStatus::kOk && audience.content.description.empty());
    CHECK(audience.content.genres.empty() && !audience.content.controller_support);
  }

  // Night in the Woods: genres in the offer's order, no "Controller Support" tag.
  {
    const auto result = ParseStoreContent(woods, "2ba194d11eb24831b69c9de7a9706945", "Night in the Woods");
    CHECK(result.status == ApiStatus::kOk);
    CHECK(result.content.description.rfind("Night In The Woods is an adventure game", 0) == 0);
    CHECK((result.content.genres == std::vector<std::string>{"Narration", "Adventure", "Platformer"}));
    CHECK(!result.content.controller_support);
  }

  // BioShock Infinite: the offer sells another catalog item than the owned one (e13c…), so the title decides.
  {
    const auto bioshock = ReadFile(fixtures / "content-bioshock-infinite.json");
    const auto result =
        ParseStoreContent(bioshock, "e13c3bbb1bcb4d58b70013c2f9996285", "BioShock Infinite: Complete Edition");
    CHECK(result.status == ApiStatus::kOk && !result.content.description.empty());
    CHECK((result.content.genres == std::vector<std::string>{"Action", "Horror"}) && result.content.controller_support);
    CHECK(ParseStoreContent(bioshock, "e13c3bbb1bcb4d58b70013c2f9996285", "BioShock 2").status == ApiStatus::kNotFound);
  }

  // Answers that aren't store content.
  CHECK(ParseStoreContent("not json", "2ba194d11eb24831b69c9de7a9706945", "").status == ApiStatus::kProtocol);
  CHECK(ParseStoreContent(R"({"errors":[{"message":"x"}],"data":null})", "a", "").status == ApiStatus::kProtocol);

  // A description is worth showing unless it is empty, blank or the title again.
  CHECK(!MeaningfulDescription("", "Delores"));
  CHECK(!MeaningfulDescription("  \n ", "Delores"));
  CHECK(!MeaningfulDescription(" night in the woods ", "Night in the Woods"));
  CHECK(MeaningfulDescription("Night in the Woods: the game", "Night in the Woods"));

  // The request: valid JSON naming the namespace, locale and country.
  {
    const auto body = StoreContentRequest("tulip", "en-US", "US");
    steam::json::Limits limits;
    const auto parsed = steam::json::Parse(body, limits);
    CHECK(parsed && parsed->is_object());
    const auto* query = parsed->Find("query");
    CHECK(query && query->is_string() && query->text().find("searchStore(namespace: $namespace") != std::string::npos);
    const auto* variables = parsed->Find("variables");
    CHECK(variables && variables->is_object());
    CHECK(variables->Find("namespace")->text() == "tulip");
    CHECK(variables->Find("locale")->text() == "en-US");
    CHECK(variables->Find("country")->text() == "US");
  }

  // Fetching: one POST to the store host, without a token; failures map as the other Epic calls do.
  {
    const auto config = ClientConfig::Default();
    std::atomic<bool> cancel{false};
    std::vector<steam::HttpRequest> sent;
    long status = 200;
    std::string answer = tulip;
    Transport transport = [&](const steam::HttpRequest& request, const std::atomic<bool>&) {
      sent.push_back(request);
      return Answer(status, answer);
    };
    const auto ok = FetchStoreContent(transport, config, "tulip", "c8e0e6a355a244dfba4ba3f0a24f0607", "", "", "", cancel);
    CHECK(ok.status == ApiStatus::kOk && ok.content.controller_support);
    CHECK(sent.size() == 1);
    CHECK(sent[0].method == steam::HttpMethod::kPost);
    CHECK(sent[0].url == "https://launcher.store.epicgames.com/graphql");
    bool launcher_agent = false;
    for (const auto& [name, value] : sent[0].headers) {
      CHECK(name != "Authorization");
      // The store sends "UELauncher/…" to a captcha page (checked 2026-11-25); the launcher's own name gets answers.
      if (name == "User-Agent") launcher_agent = value.rfind("EpicGamesLauncher/", 0) == 0;
    }
    CHECK(launcher_agent);
    const std::string sent_body(sent[0].body.begin(), sent[0].body.end());
    CHECK(sent_body.find("\"locale\":\"en-US\"") != std::string::npos);

    status = 503;
    CHECK(FetchStoreContent(transport, config, "tulip", "c8e0e6a355a244dfba4ba3f0a24f0607", "", "en-US", "US", cancel)
              .status == ApiStatus::kNetwork);
    status = 400;
    CHECK(FetchStoreContent(transport, config, "tulip", "c8e0e6a355a244dfba4ba3f0a24f0607", "", "en-US", "US", cancel)
              .status == ApiStatus::kProtocol);

    // A namespace or ID that isn't a plain token is refused before anything is sent.
    sent.clear();
    CHECK(FetchStoreContent(transport, config, "tu\"lip", "c8e0e6a355a244dfba4ba3f0a24f0607", "", "en-US", "US", cancel)
              .status == ApiStatus::kProtocol);
    CHECK(sent.empty());
  }

  // Collections (shapes as the store answered Playden's launcher token, 2026-11-25).
  {
    const auto listed = ParseCollections(
        R"({"data":{"Library":{"collection":{"collections":[{"name":"Favorites","collectionId":"EGS_STATIC_FAV_COLLECTION"},{"name":"Oldies","collectionId":"0b1c2d3e-4f50-4617-8899-aabbccddeeff"},{"name":"Empty","collectionId":"11111111-2222-4333-8444-555555555555"},{"name":"  ","collectionId":"blank-name"},{"name":"Bad","collectionId":"has space"}]}}}})");
    CHECK(listed.status == ApiStatus::kOk && listed.collections.size() == 3);
    CHECK(listed.collections[0].id == kFavoritesCollectionId && listed.collections[0].name == "Favorites");
    CHECK(listed.collections[1].name == "Oldies");

    const auto page = ParseCollectionItems(
        R"({"data":{"Library":{"collection":{"items":{"records":[{"catalogId":"AD210330AA424A0F843D501CA26F8488","sandbox":"2e412cfcbd954e7180930e9784a47e18"},{"catalogId":"bad id","sandbox":"x"}],"responseMetadata":{"nextCursor":"c2"}}}}}})");
    CHECK(page.status == ApiStatus::kOk && page.next_cursor == "c2");
    CHECK((page.catalog_item_ids == std::vector<std::string>{"ad210330aa424a0f843d501ca26f8488"}));

    // Without a token the store refuses: an error and no data.
    const auto refused = ParseCollections(
        R"({"errors":[{"message":"Authentication failed for /library/api/public/collection/account/x"}],"data":{"Library":{"collection":{"collections":null}}}})");
    CHECK(refused.status == ApiStatus::kUnauthorized);
    CHECK(ParseCollectionItems(R"({"data":{"Library":{"collection":{"items":{"records":[],"responseMetadata":{"nextCursor":"a\"b"}}}}}})")
              .status == ApiStatus::kProtocol);  // a cursor that would need escaping

    // Fetching: the collections, then every page of each; an empty collection is left out; the token goes along.
    const auto config = ClientConfig::Default();
    std::atomic<bool> cancel{false};
    std::vector<std::string> bodies;
    bool refuse_second_page = false;
    Transport transport = [&](const steam::HttpRequest& request, const std::atomic<bool>&) {
      bool bearer = false;
      for (const auto& [name, value] : request.headers) {
        bearer = bearer || (name == "Authorization" && value == "bearer tok");
        if (name == "User-Agent") CHECK(value.rfind("EpicGamesLauncher/", 0) == 0);
      }
      CHECK(bearer && request.url == "https://launcher.store.epicgames.com/graphql");
      const std::string body(request.body.begin(), request.body.end());
      bodies.push_back(body);
      if (body.find("playdenCollections") != std::string::npos)
        return Answer(200, R"({"data":{"Library":{"collection":{"collections":[{"name":"Favorites","collectionId":"EGS_STATIC_FAV_COLLECTION"},{"name":"Oldies","collectionId":"oldies"},{"name":"Empty","collectionId":"empty"}]}}}})");
      if (body.find("\"collectionId\":\"EGS_STATIC_FAV_COLLECTION\"") != std::string::npos)
        return Answer(200, R"({"data":{"Library":{"collection":{"items":{"records":[{"catalogId":"e13c3bbb1bcb4d58b70013c2f9996285"}],"responseMetadata":{"nextCursor":null}}}}}})");
      if (body.find("\"collectionId\":\"oldies\"") != std::string::npos) {
        if (body.find("\"cursor\":null") != std::string::npos)
          return Answer(200, R"({"data":{"Library":{"collection":{"items":{"records":[{"catalogId":"ad210330aa424a0f843d501ca26f8488"}],"responseMetadata":{"nextCursor":"p2"}}}}}})");
        if (refuse_second_page) return Answer(503, "");
        CHECK(body.find("\"cursor\":\"p2\"") != std::string::npos);
        return Answer(200, R"({"data":{"Library":{"collection":{"items":{"records":[{"catalogId":"87e1c4c8fcbd47fba99e57a8b52defca"}],"responseMetadata":{}}}}}})");
      }
      return Answer(200, R"({"data":{"Library":{"collection":{"items":{"records":[],"responseMetadata":{"nextCursor":""}}}}}})");
    };
    const auto all = FetchCollections(transport, config, "0f8fad5bd9cb469fa16570867728950e", "tok", cancel);
    CHECK(all.status == ApiStatus::kOk && all.pages == 4 && bodies.size() == 5);
    CHECK(all.collections.size() == 2);  // "Empty" has no games
    CHECK(all.collections[0].id == kFavoritesCollectionId && all.collections[0].catalog_item_ids.size() == 1);
    CHECK((all.collections[1].catalog_item_ids ==
           std::vector<std::string>{"ad210330aa424a0f843d501ca26f8488", "87e1c4c8fcbd47fba99e57a8b52defca"}));
    CHECK(bodies[0].find("\"accountId\":\"0f8fad5bd9cb469fa16570867728950e\"") != std::string::npos);

    // A page Epic can't give fails the whole read: a partial list would drop games from the rail.
    refuse_second_page = true;
    CHECK(FetchCollections(transport, config, "0f8fad5bd9cb469fa16570867728950e", "tok", cancel).status ==
          ApiStatus::kNetwork);
    // No token, no request.
    bodies.clear();
    CHECK(FetchCollections(transport, config, "0f8fad5bd9cb469fa16570867728950e", "", cancel).status ==
          ApiStatus::kProtocol);
    CHECK(bodies.empty());
  }

  std::puts("epic_store_graphql: ok");
  return 0;
}
