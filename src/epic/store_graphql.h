// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The Epic Games Store's GraphQL endpoint (https://<store_host>/graphql), which the Epic Games Launcher's store and
// library pages read: a game's store content (public, no token) and the player's collections (the account's token).

#include "epic/api.h"
#include "epic/client_config.h"
#include "epic/http.h"

#include <atomic>
#include <string>
#include <string_view>
#include <vector>

namespace playden::epic {

// Epic's feature tag "Controller Support". Epic has no partial level: a game has the tag or doesn't.
inline constexpr char kControllerSupportTagId[] = "9549";

// What the store page says about a game: its base-game offer's short description, its genre tags' names in Epic's
// order, and whether it has the "Controller Support" feature tag.
struct StoreContent {
  std::string description;
  std::vector<std::string> genres;
  bool controller_support = false;
};

struct StoreContentResult {
  ApiStatus status = ApiStatus::kNetwork;
  long http_status = 0;
  StoreContent content;
};

// The request body (JSON) asking for the offers of a namespace and the tag table, in `locale` ("en-US") for
// `country` ("US").
std::string StoreContentRequest(std::string_view namespace_id, std::string_view locale, std::string_view country);
// Parses an answer to StoreContentRequest for one game: the offer whose items include `catalog_item_id`, else the
// offer named as the game (`title`; letters and digits compared, case ignored: an offer often sells another catalog
// item than the one the player owns, as BioShock Infinite's does), else kNotFound. Never just any offer: a namespace
// can sell several games (Thimbleweed Park and Delores share one). Genre tags are named through the answer's tag
// table. A description equal to the offer's title or only blanks counts as none.
StoreContentResult ParseStoreContent(std::string_view body, std::string_view catalog_item_id, std::string_view title);
// Fetches a game's store content. No token: the store's catalog is public.
StoreContentResult FetchStoreContent(Transport& transport, const ClientConfig& config, std::string_view namespace_id,
                                     std::string_view catalog_item_id, std::string_view title,
                                     std::string_view locale, std::string_view country,
                                     const std::atomic<bool>& cancel);

// One of the player's Epic collections ("Favorites" has the fixed ID kFavoritesCollectionId, the player's own are
// UUIDs): its name and its games' catalog item IDs (lowercase), in Epic's order. Read-only: Playden never edits them.
inline constexpr char kFavoritesCollectionId[] = "EGS_STATIC_FAV_COLLECTION";
struct StoreCollection {
  std::string id;
  std::string name;
  std::vector<std::string> catalog_item_ids;
};

struct CollectionsResult {
  ApiStatus status = ApiStatus::kNetwork;
  long http_status = 0;
  std::size_t pages = 0;  // item pages read, all collections together
  std::vector<StoreCollection> collections;
};

// Request bodies (JSON) for the account's collections and one page of a collection's items (`cursor` empty: the
// first page).
std::string CollectionsRequest(std::string_view account_id);
std::string CollectionItemsRequest(std::string_view account_id, std::string_view collection_id,
                                   std::string_view cursor);
// Parses the answers: the collections (ID and name; an invalid ID or an empty name is skipped), and a page's catalog
// item IDs plus the next page's cursor (empty: the last page). A GraphQL error ("Authentication failed…") with no data
// is kUnauthorized.
CollectionsResult ParseCollections(std::string_view body);
struct CollectionItemsPage {
  ApiStatus status = ApiStatus::kNetwork;
  std::vector<std::string> catalog_item_ids;
  std::string next_cursor;
};
CollectionItemsPage ParseCollectionItems(std::string_view body);
// Fetches the account's collections with their items, every page (at most kMaxCollectionPages in all). A collection
// with no items is left out. Any failure fails the whole read: a partial list would drop games from the rail.
inline constexpr std::size_t kMaxCollectionPages = 200;
CollectionsResult FetchCollections(Transport& transport, const ClientConfig& config, std::string_view account_id,
                                   std::string_view access_token, const std::atomic<bool>& cancel);

// A description worth showing: not empty, not only blanks, and not just the game's title again (Epic's catalog item
// often has description = title). Case and surrounding blanks are ignored in the comparison.
bool MeaningfulDescription(std::string_view description, std::string_view title);

}  // namespace playden::epic
