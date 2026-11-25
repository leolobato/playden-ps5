// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/store_graphql.h"

#include "library/model.h"
#include "platform/secret.h"
#include "steam/backend/json.h"

#include <map>
#include <set>
#include <utility>

namespace playden::epic {
namespace {

namespace json = steam::json;

constexpr std::size_t kMaxStoreBytes = 1024 * 1024;
constexpr std::size_t kMaxDescriptionBytes = 4096;
constexpr std::size_t kMaxGenres = 8;
constexpr std::uint32_t kStoreTimeoutMs = 15'000;
constexpr std::uint32_t kStoreConnectTimeoutMs = 5'000;

// The launcher's searchStore query (offers of every category: Delores is filed as a demo, which catalogOffers leaves
// out) and its tag table (IDs to names and groups), trimmed to what Playden shows.
constexpr char kContentQuery[] =
    "query playdenStoreContent($namespace: String!, $locale: String, $country: String!) { Catalog { "
    "searchStore(namespace: $namespace, locale: $locale, country: $country, count: 40) { elements { id title "
    "description offerType items { id } tags { id } } } "
    "tags(namespace: $namespace, locale: $locale, start: 0, count: 999) { elements { id name groupName } } } }";

// The launcher's getCollections and getCollectionItems queries, trimmed.
constexpr char kCollectionsQuery[] =
    "query playdenCollections($accountId: String!) { Library { collection { collections(accountId: $accountId) "
    "{ name collectionId } } } }";
constexpr char kCollectionItemsQuery[] =
    "query playdenCollectionItems($accountId: String!, $collectionId: String!, $cursor: String) { Library { "
    "collection { items(accountId: $accountId, collectionId: $collectionId, cursor: $cursor) { records { catalogId "
    "sandbox } responseMetadata { nextCursor } } } } }";
constexpr std::size_t kMaxCursorBytes = 512;

bool SafeToken(std::string_view text) {
  if (text.empty() || text.size() > 128) return false;
  for (const char c : text) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
                    c == '_' || c == '.';
    if (!ok) return false;
  }
  return true;
}

std::string_view Trim(std::string_view text) {
  const auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
  while (!text.empty() && blank(text.front())) text.remove_prefix(1);
  while (!text.empty() && blank(text.back())) text.remove_suffix(1);
  return text;
}

char Lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

std::string Text(const json::Value* value) { return value && value->is_string() ? value->text() : std::string{}; }

bool HasItem(const json::Value& offer, std::string_view catalog_item_id) {
  const auto* items = offer.Find("items");
  if (!items || !items->is_array()) return false;
  for (const auto& item : items->array()) {
    const auto id = Text(item.Find("id"));
    if (id.size() != catalog_item_id.size()) continue;
    bool same = true;
    for (std::size_t i = 0; i < id.size() && same; ++i) same = Lower(id[i]) == Lower(catalog_item_id[i]);
    if (same) return true;
  }
  return false;
}

// Letters and digits only, lowercased: "Rocket League®" and "rocket league" name the same game.
std::string TitleKey(std::string_view title) {
  std::string key;
  for (const char c : title) {
    const char lower = Lower(c);
    if ((lower >= 'a' && lower <= 'z') || (lower >= '0' && lower <= '9')) key += lower;
  }
  return key;
}

// A cursor goes back as a JSON string: printable ASCII without '"' or '\\', so it needs no escaping.
bool SafeCursor(std::string_view text) {
  if (text.size() > kMaxCursorBytes) return false;
  for (const char c : text)
    if (c < 0x21 || c > 0x7e || c == '"' || c == '\\') return false;
  return true;
}

// The value at data.Library.collection.<field>, or nothing.
const json::Value* LibraryCollectionField(const json::Value& root, std::string_view field) {
  const auto* data = root.Find("data");
  if (!data || !data->is_object()) return nullptr;
  const auto* library = data->Find("Library");
  if (!library || !library->is_object()) return nullptr;
  const auto* collection = library->Find("collection");
  if (!collection || !collection->is_object()) return nullptr;
  return collection->Find(field);
}

// A GraphQL answer with errors and no usable data: an authentication error is the token's, anything else the
// protocol's.
ApiStatus ErrorStatus(const json::Value& root) {
  if (const auto* errors = root.Find("errors"); errors && errors->is_array())
    for (const auto& error : errors->array())
      if (const auto message = Text(error.Find("message")); message.find("Authentication") != std::string::npos ||
                                                            message.find("authorization") != std::string::npos)
        return ApiStatus::kUnauthorized;
  return ApiStatus::kProtocol;
}

std::string LowerText(std::string_view text) {
  std::string out(text);
  for (auto& c : out) c = Lower(c);
  return out;
}

steam::HttpResponse PostGraphql(Transport& transport, const ClientConfig& config, const std::string& body,
                                std::string_view access_token, const std::atomic<bool>& cancel) {
  steam::HttpRequest req;
  req.method = steam::HttpMethod::kPost;
  req.url = "https://" + config.store_host + "/graphql";
  req.timeout_ms = kStoreTimeoutMs;
  req.connect_timeout_ms = kStoreConnectTimeoutMs;
  req.max_response_bytes = kMaxStoreBytes;
  req.headers.emplace_back("User-Agent", config.StoreUserAgent());
  req.headers.emplace_back("Content-Type", "application/json");
  if (!access_token.empty()) req.headers.emplace_back("Authorization", BearerAuthorization(access_token));
  req.body.assign(body.begin(), body.end());
  auto resp = transport(req, cancel);
  for (auto& h : req.headers) platform::ZeroizeSecret(h.second);
  return resp;
}

ApiStatus HttpStatus(const steam::HttpResponse& resp) {
  if (!resp.ok()) return ApiStatus::kNetwork;
  if (resp.status_code == 200) return ApiStatus::kOk;
  if (resp.status_code == 401 || resp.status_code == 403) return ApiStatus::kUnauthorized;
  if (resp.status_code == 404) return ApiStatus::kNotFound;
  if (resp.status_code == 429 || resp.status_code >= 500) return ApiStatus::kNetwork;
  return ApiStatus::kProtocol;
}

}  // namespace

std::string CollectionsRequest(std::string_view account_id) {
  std::string body = "{\"query\":\"";
  body += kCollectionsQuery;
  body += "\",\"variables\":{\"accountId\":\"";
  body.append(account_id);
  body += "\"}}";
  return body;
}

std::string CollectionItemsRequest(std::string_view account_id, std::string_view collection_id,
                                   std::string_view cursor) {
  std::string body = "{\"query\":\"";
  body += kCollectionItemsQuery;
  body += "\",\"variables\":{\"accountId\":\"";
  body.append(account_id);
  body += "\",\"collectionId\":\"";
  body.append(collection_id);
  body += "\",\"cursor\":";
  if (cursor.empty()) {
    body += "null";
  } else {
    body += '"';
    body.append(cursor);
    body += '"';
  }
  body += "}}";
  return body;
}

CollectionsResult ParseCollections(std::string_view body) {
  CollectionsResult out;
  json::Limits limits;
  limits.max_bytes = kMaxStoreBytes;
  limits.max_values = 50'000;
  const auto parsed = json::Parse(body, limits);
  if (!parsed || !parsed->is_object()) {
    out.status = ApiStatus::kProtocol;
    return out;
  }
  const auto* list = LibraryCollectionField(*parsed, "collections");
  if (!list || !list->is_array()) {
    out.status = ErrorStatus(*parsed);
    return out;
  }
  out.status = ApiStatus::kOk;
  for (const auto& entry : list->array()) {
    if (!entry.is_object()) continue;
    StoreCollection collection;
    collection.id = Text(entry.Find("collectionId"));
    collection.name = std::string(Trim(Text(entry.Find("name"))));
    if (!ValidLibraryCollectionId(collection.id) || collection.name.empty() || collection.name.size() > 1024) continue;
    out.collections.push_back(std::move(collection));
  }
  return out;
}

CollectionItemsPage ParseCollectionItems(std::string_view body) {
  CollectionItemsPage out;
  json::Limits limits;
  limits.max_bytes = kMaxStoreBytes;
  limits.max_values = 50'000;
  const auto parsed = json::Parse(body, limits);
  if (!parsed || !parsed->is_object()) {
    out.status = ApiStatus::kProtocol;
    return out;
  }
  const auto* items = LibraryCollectionField(*parsed, "items");
  const json::Value* records = items && items->is_object() ? items->Find("records") : nullptr;
  if (!records || !records->is_array()) {
    out.status = ErrorStatus(*parsed);
    return out;
  }
  out.status = ApiStatus::kOk;
  for (const auto& record : records->array()) {
    const auto id = Text(record.Find("catalogId"));
    if (SafeToken(id)) out.catalog_item_ids.push_back(LowerText(id));
  }
  if (const auto* meta = items->Find("responseMetadata"); meta && meta->is_object())
    out.next_cursor = Text(meta->Find("nextCursor"));
  if (!SafeCursor(out.next_cursor)) out.status = ApiStatus::kProtocol;
  return out;
}

CollectionsResult FetchCollections(Transport& transport, const ClientConfig& config, std::string_view account_id,
                                   std::string_view access_token, const std::atomic<bool>& cancel) {
  CollectionsResult out;
  if (!SafeToken(account_id) || access_token.empty() || config.store_host.empty()) {
    out.status = ApiStatus::kProtocol;
    return out;
  }
  const auto listed = PostGraphql(transport, config, CollectionsRequest(account_id), access_token, cancel);
  out.http_status = listed.status_code;
  if (out.status = HttpStatus(listed); out.status != ApiStatus::kOk) return out;
  auto collections = ParseCollections(
      std::string_view(reinterpret_cast<const char*>(listed.body.data()), listed.body.size()));
  if (collections.status != ApiStatus::kOk) {
    out.status = collections.status;
    return out;
  }
  for (auto& collection : collections.collections) {
    std::string cursor;
    for (;;) {
      if (cancel.load()) {
        out.status = ApiStatus::kNetwork;
        return out;
      }
      if (out.pages >= kMaxCollectionPages) {
        out.status = ApiStatus::kProtocol;
        return out;
      }
      const auto resp =
          PostGraphql(transport, config, CollectionItemsRequest(account_id, collection.id, cursor), access_token, cancel);
      out.http_status = resp.status_code;
      ++out.pages;
      if (out.status = HttpStatus(resp); out.status != ApiStatus::kOk) return out;
      auto page = ParseCollectionItems(std::string_view(reinterpret_cast<const char*>(resp.body.data()), resp.body.size()));
      if (page.status != ApiStatus::kOk) {
        out.status = page.status;
        return out;
      }
      for (auto& id : page.catalog_item_ids) collection.catalog_item_ids.push_back(std::move(id));
      if (page.next_cursor.empty() || page.next_cursor == cursor) break;
      cursor = std::move(page.next_cursor);
    }
    if (!collection.catalog_item_ids.empty()) out.collections.push_back(std::move(collection));
  }
  out.status = ApiStatus::kOk;
  return out;
}

bool MeaningfulDescription(std::string_view description, std::string_view title) {
  description = Trim(description);
  title = Trim(title);
  if (description.empty()) return false;
  if (description.size() != title.size()) return true;
  for (std::size_t i = 0; i < description.size(); ++i)
    if (Lower(description[i]) != Lower(title[i])) return true;
  return false;
}

std::string StoreContentRequest(std::string_view namespace_id, std::string_view locale, std::string_view country) {
  // The namespace, locale and country are checked tokens (letters, digits, '-', '_', '.'): no JSON escaping needed.
  std::string body = "{\"query\":\"";
  body += kContentQuery;
  body += "\",\"variables\":{\"namespace\":\"";
  body.append(namespace_id);
  body += "\",\"locale\":\"";
  body.append(locale);
  body += "\",\"country\":\"";
  body.append(country);
  body += "\"}}";
  return body;
}

StoreContentResult ParseStoreContent(std::string_view body, std::string_view catalog_item_id, std::string_view title) {
  StoreContentResult out;
  json::Limits limits;
  limits.max_bytes = kMaxStoreBytes;
  limits.max_values = 50'000;
  const auto parsed = json::Parse(body, limits);
  const json::Value* catalog = nullptr;
  if (parsed && parsed->is_object())
    if (const auto* data = parsed->Find("data"); data && data->is_object()) catalog = data->Find("Catalog");
  const json::Value* offers = nullptr;
  if (catalog && catalog->is_object())
    if (const auto* search = catalog->Find("searchStore"); search && search->is_object()) offers = search->Find("elements");
  if (!offers || !offers->is_array()) {
    out.status = ApiStatus::kProtocol;
    return out;
  }

  // The offer that sells this catalog item, else the one named as the game; never just any: a namespace can hold
  // several games (Thimbleweed Park and Delores).
  const json::Value* chosen = nullptr;
  for (const auto& offer : offers->array())
    if (offer.is_object() && HasItem(offer, catalog_item_id)) {
      chosen = &offer;
      break;
    }
  const auto wanted = TitleKey(title);
  if (!chosen && !wanted.empty())
    for (const auto& offer : offers->array())
      if (offer.is_object() && TitleKey(Text(offer.Find("title"))) == wanted) {
        chosen = &offer;
        break;
      }
  if (!chosen) {
    out.status = ApiStatus::kNotFound;
    return out;
  }

  std::map<std::string, std::pair<std::string, std::string>> table;  // tag ID -> (name, group)
  if (const auto* tags = catalog->Find("tags"); tags && tags->is_object())
    if (const auto* elements = tags->Find("elements"); elements && elements->is_array())
      for (const auto& tag : elements->array())
        if (tag.is_object())
          table.emplace(Text(tag.Find("id")), std::make_pair(Text(tag.Find("name")), Text(tag.Find("groupName"))));

  out.status = ApiStatus::kOk;
  const auto description = Text(chosen->Find("description"));
  if (MeaningfulDescription(description, Text(chosen->Find("title"))) && description.size() <= kMaxDescriptionBytes)
    out.content.description = std::string(Trim(description));

  if (const auto* tags = chosen->Find("tags"); tags && tags->is_array()) {
    std::set<std::string> seen;
    for (const auto& tag : tags->array()) {
      if (!tag.is_object()) continue;
      const auto id = Text(tag.Find("id"));
      if (id == kControllerSupportTagId) out.content.controller_support = true;
      const auto known = table.find(id);
      if (known == table.end() || known->second.second != "genre") continue;
      auto name = std::string(Trim(known->second.first));
      if (name.empty() || name.size() > 64 || out.content.genres.size() >= kMaxGenres || !seen.insert(name).second)
        continue;
      out.content.genres.push_back(std::move(name));
    }
  }
  return out;
}

StoreContentResult FetchStoreContent(Transport& transport, const ClientConfig& config, std::string_view namespace_id,
                                     std::string_view catalog_item_id, std::string_view title,
                                     std::string_view locale, std::string_view country,
                                     const std::atomic<bool>& cancel) {
  StoreContentResult out;
  if (locale.empty()) locale = "en-US";
  if (country.empty()) country = "US";
  if (!SafeToken(namespace_id) || !SafeToken(catalog_item_id) || !SafeToken(locale) || !SafeToken(country) ||
      config.store_host.empty()) {
    out.status = ApiStatus::kProtocol;
    return out;
  }
  const auto request_body = StoreContentRequest(namespace_id, locale, country);
  steam::HttpRequest req;
  req.method = steam::HttpMethod::kPost;
  req.url = "https://" + config.store_host + "/graphql";
  req.timeout_ms = kStoreTimeoutMs;
  req.connect_timeout_ms = kStoreConnectTimeoutMs;
  req.max_response_bytes = kMaxStoreBytes;
  req.headers.emplace_back("User-Agent", config.StoreUserAgent());
  req.headers.emplace_back("Content-Type", "application/json");
  req.body.assign(request_body.begin(), request_body.end());
  const auto resp = transport(req, cancel);
  out.http_status = resp.status_code;
  if (!resp.ok()) {
    out.status = ApiStatus::kNetwork;
    return out;
  }
  if (resp.status_code != 200) {
    out.status = resp.status_code == 404                                ? ApiStatus::kNotFound
                 : resp.status_code == 429 || resp.status_code >= 500 ? ApiStatus::kNetwork
                                                                       : ApiStatus::kProtocol;
    return out;
  }
  const std::string_view body(reinterpret_cast<const char*>(resp.body.data()), resp.body.size());
  out = ParseStoreContent(body, catalog_item_id, title);
  out.http_status = resp.status_code;
  return out;
}

}  // namespace playden::epic
