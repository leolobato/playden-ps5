// SPDX-License-Identifier: GPL-3.0-or-later
#include "ea/api.h"

#include <algorithm>
#include <cctype>

#include "platform/utc_time.h"
#include "steam/backend/json.h"
#include "steam/secret.h"

#include <cstdio>
#include <memory>
#include <utility>

namespace playden::ea {
namespace {

namespace json = steam::json;

constexpr json::Limits kAnswerLimits{8 * 1024 * 1024, 32, 400'000, 256 * 1024};

void AppendJsonString(std::string& out, std::string_view text) {
  out.push_back('"');
  for (const char c : text) {
    const auto u = static_cast<unsigned char>(c);
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (u < 0x20) {
          char escaped[8];
          std::snprintf(escaped, sizeof(escaped), "\\u%04x", u);
          out += escaped;
        } else {
          out.push_back(c);
        }
    }
  }
  out.push_back('"');
}

std::string Text(const json::Value* object, std::string_view key) {
  if (!object || !object->is_object()) return {};
  const auto* value = object->Find(key);
  return value && value->is_string() ? value->text() : std::string();
}

bool Bool(const json::Value* object, std::string_view key) {
  if (!object || !object->is_object()) return false;
  const auto* value = object->Find(key);
  return value && value->is_bool() && value->boolean();
}

std::string LowerAscii(std::string_view text) {
  std::string out(text);
  for (auto& c : out)
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  return out;
}

// Whether one GraphQL error says the token is missing or no good.
bool AuthError(const json::Value& error) {
  const auto message = LowerAscii(Text(&error, "message"));
  const auto* extensions = error.is_object() ? error.Find("extensions") : nullptr;
  const auto code = LowerAscii(Text(extensions, "code"));
  return message.find("unauthor") != std::string::npos || message.find("authenticat") != std::string::npos ||
         message.find("token") != std::string::npos || code.find("unauthor") != std::string::npos ||
         code.find("unauthenticated") != std::string::npos;
}

// The answer's data.<field>, or a status when there is none: GraphQL errors with no data are kGraphql, or
// kUnauthorized when one says the token is missing or no good.
ApiStatus DataField(const std::optional<json::Value>& root, std::string_view field, const json::Value** out) {
  *out = nullptr;
  if (!root || !root->is_object()) return ApiStatus::kMalformed;
  const auto* data = root->Find("data");
  if (data && data->is_object()) {
    const auto* value = data->Find(field);
    if (value && !value->is_null()) {
      *out = value;
      return ApiStatus::kOk;
    }
  }
  const auto* errors = root->Find("errors");
  if (errors && errors->is_array() && !errors->array().empty()) {
    for (const auto& error : errors->array())
      if (AuthError(error)) return ApiStatus::kUnauthorized;
    return ApiStatus::kGraphql;
  }
  return ApiStatus::kMalformed;
}

const char kOwnedGamesQuery[] =
    "query getOwnedGames($next: String, $limit: Int, $type: [GameProductType!]!, $storefronts: "
    "[UserGameProductStorefront!], $platforms: [GamePlatform!]!) { me { ownedGameProducts(storefronts: $storefronts, "
    "paging: {limit: $limit, next: $next}, productFound: true, orderBy: {field: NAME, direction: ASC}, type: $type, "
    "downloadableOnly: false, platforms: $platforms) { next totalCount items { originOfferId status product { id name "
    "downloadable gameSlug baseItem(availabilities: [VISIBLE]) { title gameType } gameProductUser { initialEntitlementDate } } } } } }";

const char kLegacyOffersQuery[] =
    "query getLegacyCatalogDefs($offerIds: [String!]!) { legacyOffers(offerIds: $offerIds) { offerId: id contentId "
    "displayName installationDirectory executePathOverride installCheckOverride executeParameters softwareId "
    "softwarePlatform downloadPackageType dipManifestRelativePath processorArchitecture isDownloadable downloads { "
    "downloadType version gameVersion } } }";

// One game's page fields, repeated under an alias per slug (GameDetailsBody).
const char kGameDetailsFields[] =
    "{ title shortDescription genres { name } publisher { name } studio { name } keyArt { aspect16x9Image { path "
    "width height } } packArt { aspect9x16Image { path width height } } systemRequirements { platform minimum "
    "recommended } }";

const char kAvailableBuildsQuery[] =
    "query availableBuilds($offerId: String!) { availableBuilds(offerId: $offerId) { buildId downloadType "
    "gameVersion buildLiveDate } }";

const char kDownloadUrlQuery[] =
    "query downloadUrl($offerId: String!, $buildId: String) { downloadUrl(offerId: $offerId, buildId: $buildId) { "
    "url syncUrl } }";

}  // namespace

Transport ClientTransport(std::string ca_bundle) {
  auto client = std::make_shared<steam::HttpClient>(std::move(ca_bundle));
  return [client](const steam::HttpRequest& request, const std::atomic<bool>& cancel) {
    return client->Perform(request, cancel);
  };
}

const char* ApiStatusName(ApiStatus status) {
  switch (status) {
    case ApiStatus::kOk: return "ok";
    case ApiStatus::kNetwork: return "network";
    case ApiStatus::kUnauthorized: return "unauthorized";
    case ApiStatus::kHttp: return "http";
    case ApiStatus::kGraphql: return "graphql";
    case ApiStatus::kMalformed: return "malformed";
    case ApiStatus::kCanceled: return "canceled";
  }
  return "malformed";
}

std::string GraphqlBody(std::string_view operation, std::string_view query, std::string_view variables_json) {
  std::string body = "{\"operationName\":";
  AppendJsonString(body, operation);
  body += ",\"query\":";
  AppendJsonString(body, query);
  body += ",\"variables\":";
  body += variables_json.empty() ? std::string_view("{}") : variables_json;
  body += "}";
  return body;
}

CallResult CallServiceLayer(Transport& transport, std::string_view access_token, std::string_view body,
                            const std::atomic<bool>& cancel) {
  CallResult result;
  steam::HttpRequest request;
  request.method = steam::HttpMethod::kPost;
  request.url = kServiceLayerUrl;
  request.headers.emplace_back("Authorization", "Bearer " + std::string(access_token));
  request.headers.emplace_back("Content-Type", "application/json");
  request.headers.emplace_back("Accept", "application/json");
  request.body.assign(body.begin(), body.end());
  request.timeout_ms = 30'000;
  request.connect_timeout_ms = 10'000;
  request.max_response_bytes = 8 * 1024 * 1024;
  auto response = transport(request, cancel);
  for (auto& [name, value] : request.headers) steam::ZeroizeSecret(value);
  if (cancel.load()) {
    result.status = ApiStatus::kCanceled;
    return result;
  }
  if (!response.ok()) {
    result.status = response.error == steam::HttpError::kCanceled ? ApiStatus::kCanceled : ApiStatus::kNetwork;
    return result;
  }
  result.http_status = response.status_code;
  result.body.assign(response.body.begin(), response.body.end());
  if (response.status_code == 401) {
    result.status = ApiStatus::kUnauthorized;
  } else if (response.status_code != 200) {
    result.status = ApiStatus::kHttp;
  } else {
    result.status = ApiStatus::kOk;
  }
  return result;
}

bool RefusesToken(std::string_view body) {
  const auto root = json::Parse(body, kAnswerLimits);
  const auto* errors = root && root->is_object() ? root->Find("errors") : nullptr;
  if (!errors || !errors->is_array()) return false;
  // Narrower than AuthError: an answer EA gave with 200 renews the token only when an error says it is refused, not
  // for any message naming a token (a paging cursor's, say), which renewing again would take as a revoked sign-in.
  for (const auto& error : errors->array()) {
    const auto message = LowerAscii(Text(&error, "message"));
    const auto* extensions = error.is_object() ? error.Find("extensions") : nullptr;
    const auto code = LowerAscii(Text(extensions, "code"));
    if (message.find("unauthor") != std::string::npos || message.find("unauthenticated") != std::string::npos ||
        code.find("unauthor") != std::string::npos || code.find("unauthenticated") != std::string::npos)
      return true;
  }
  return false;
}

bool HasErrors(std::string_view body) {
  const auto root = json::Parse(body, kAnswerLimits);
  const auto* errors = root && root->is_object() ? root->Find("errors") : nullptr;
  return errors && errors->is_array() && !errors->array().empty();
}

TokenInfo FetchTokenInfo(Transport& transport, std::string_view access_token, const std::atomic<bool>& cancel) {
  TokenInfo info;
  steam::HttpRequest request;
  request.method = steam::HttpMethod::kGet;
  request.url = kTokenInfoUrl;
  request.headers.emplace_back("access_token", std::string(access_token));
  request.headers.emplace_back("Accept", "application/json");
  request.timeout_ms = 15'000;
  request.connect_timeout_ms = 10'000;
  request.max_response_bytes = 64 * 1024;
  auto response = transport(request, cancel);
  for (auto& [name, value] : request.headers) steam::ZeroizeSecret(value);
  if (cancel.load()) {
    info.status = ApiStatus::kCanceled;
    return info;
  }
  if (!response.ok()) {
    info.status = response.error == steam::HttpError::kCanceled ? ApiStatus::kCanceled : ApiStatus::kNetwork;
    return info;
  }
  info.http_status = response.status_code;
  if (response.status_code == 400 || response.status_code == 401 || response.status_code == 403) {
    info.status = ApiStatus::kUnauthorized;
    return info;
  }
  if (response.status_code != 200) {
    info.status = ApiStatus::kHttp;
    return info;
  }
  const std::string body(response.body.begin(), response.body.end());
  auto parsed = ParseTokenInfo(body);
  parsed.http_status = info.http_status;
  return parsed;
}

TokenInfo ParseTokenInfo(std::string_view body) {
  TokenInfo info;
  info.status = ApiStatus::kMalformed;
  const auto root = json::Parse(body, kAnswerLimits);
  if (!root || !root->is_object()) return info;
  // EA writes it as a string of digits; a number is read the same way.
  std::string user_id = Text(&*root, "user_id");
  if (user_id.empty())
    if (const auto* number = root->Find("user_id"); number && number->AsUint64()) user_id = std::to_string(*number->AsUint64());
  if (user_id.empty() || user_id.size() > 32) return info;
  for (const char c : user_id)
    if (c < '0' || c > '9') return info;
  if (const auto* expires = root->Find("expires_in"); expires && expires->AsUint64()) info.expires_in = *expires->AsUint64();
  info.user_id = std::move(user_id);
  info.status = ApiStatus::kOk;
  return info;
}

std::optional<std::uint64_t> EaStorageBytes(std::string_view requirements) {
  // One line at a time: "<br>" (any case, with or without '/') or a line break ends one.
  std::string lower(requirements.substr(0, 64 * 1024));
  for (auto& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  std::size_t start = 0;
  while (start < lower.size()) {
    std::size_t end = lower.size();
    for (const std::string_view stop : {std::string_view("<br"), std::string_view("</li"), std::string_view("\n")})
      if (const auto at = lower.find(stop, start); at != std::string::npos) end = std::min(end, at);
    // The line without its tags.
    std::string text;
    bool tag = false;
    for (std::size_t i = start; i < end; ++i) {
      if (lower[i] == '<') tag = true;
      else if (lower[i] == '>') tag = false;
      else if (!tag) text.push_back(lower[i]);
    }
    // Past the tag that ended the line, or its line break.
    if (end == lower.size()) start = end;
    else if (lower[end] != '<') start = end + 1;
    else if (const auto close = lower.find('>', end); close != std::string::npos) start = close + 1;
    else start = lower.size();
    const auto colon = text.find(':');
    if (colon == std::string::npos) continue;
    const std::string label = text.substr(0, colon);
    if (label.find("storage") == std::string::npos && label.find("hard drive") == std::string::npos &&
        label.find("hard-drive") == std::string::npos && label.find("disk") == std::string::npos &&
        label.find("hdd") == std::string::npos)
      continue;
    // The first number with a unit after it.
    for (std::size_t i = colon + 1; i < text.size(); ++i) {
      if (!std::isdigit(static_cast<unsigned char>(text[i]))) continue;
      std::size_t j = i;
      double whole = 0, scale = 0;
      while (j < text.size() && (std::isdigit(static_cast<unsigned char>(text[j])) || text[j] == '.' || text[j] == ',')) {
        if (text[j] == '.' || text[j] == ',') {
          if (scale != 0) break;
          scale = 1;
        } else if (scale == 0) {
          whole = whole * 10 + (text[j] - '0');
        } else {
          scale /= 10;
          whole += (text[j] - '0') * scale;
        }
        if (whole > 1'000'000) break;
        ++j;
      }
      while (j < text.size() && text[j] == ' ') ++j;
      const auto unit = text.substr(j, 2);
      const double factor = unit == "tb" ? 1e12 : unit == "gb" ? 1e9 : unit == "mb" ? 1e6 : 0;
      if (factor == 0 || whole <= 0 || whole > 100'000) {
        i = j;
        continue;
      }
      return static_cast<std::uint64_t>(whole * factor);
    }
  }
  return std::nullopt;
}

std::string GameDetailsBody(const std::vector<std::string>& slugs) {
  std::string parameters = "$locale: Locale!";
  std::string selections;
  std::string variables = "{\"locale\":\"en\"";
  for (std::size_t i = 0; i < slugs.size() && i < kMaxGamesPerCall; ++i) {
    const auto n = std::to_string(i);
    parameters += ", $s" + n + ": String!";
    selections += " g" + n + ": game(slug: $s" + n + ", locale: $locale) " + kGameDetailsFields;
    variables += ",\"s" + n + "\":";
    AppendJsonString(variables, slugs[i]);
  }
  variables += "}";
  const std::string query = "query getGameDetails(" + parameters + ") {" + selections + " }";
  return GraphqlBody("getGameDetails", query, variables);
}

GameDetailsResult ParseGameDetails(std::string_view body, std::size_t count) {
  GameDetailsResult result;
  const auto root = json::Parse(body, kAnswerLimits);
  const auto* data = root && root->is_object() ? root->Find("data") : nullptr;
  if (!data || !data->is_object()) {
    // No data at all: the errors say why (a refused token, or a query EA no longer takes).
    const json::Value* ignored = nullptr;
    result.status = DataField(root, "g0", &ignored);
    if (result.status == ApiStatus::kOk) result.status = ApiStatus::kMalformed;
    return result;
  }
  const auto path = [](const json::Value* object, std::string_view rendition, std::string_view image) {
    const auto* outer = object && object->is_object() ? object->Find(rendition) : nullptr;
    const auto* inner = outer && outer->is_object() ? outer->Find(image) : nullptr;
    return Text(inner, "path");
  };
  const auto size = [](const json::Value* object, std::string_view rendition, std::string_view image,
                       std::uint32_t* width, std::uint32_t* height) {
    const auto* outer = object && object->is_object() ? object->Find(rendition) : nullptr;
    const auto* inner = outer && outer->is_object() ? outer->Find(image) : nullptr;
    const auto dimension = [inner](std::string_view key) -> std::uint32_t {
      const auto* value = inner && inner->is_object() ? inner->Find(key) : nullptr;
      const auto number = value ? value->AsUint64() : std::nullopt;
      return number && *number <= 1'000'000 ? static_cast<std::uint32_t>(*number) : 0;
    };
    *width = dimension("width");
    *height = dimension("height");
  };
  const auto name = [](const json::Value* object, std::string_view key) {
    const auto* value = object && object->is_object() ? object->Find(key) : nullptr;
    return Text(value, "name");
  };
  result.games.resize(count);
  for (std::size_t i = 0; i < count; ++i) {
    // A slug EA doesn't know is null, with an error beside it: that game alone has no page.
    const auto* game = data->Find("g" + std::to_string(i));
    if (!game || !game->is_object()) continue;
    auto& details = result.games[i];
    details.found = true;
    details.title = Text(game, "title");
    details.description = Text(game, "shortDescription");
    details.studio = name(game, "studio");
    details.publisher = name(game, "publisher");
    if (const auto* genres = game->Find("genres"); genres && genres->is_array())
      for (const auto& genre : genres->array())
        if (auto text = Text(&genre, "name"); !text.empty()) details.genres.push_back(std::move(text));
    details.cover = path(game, "packArt", "aspect9x16Image");
    details.hero = path(game, "keyArt", "aspect16x9Image");
    size(game, "packArt", "aspect9x16Image", &details.cover_width, &details.cover_height);
    size(game, "keyArt", "aspect16x9Image", &details.hero_width, &details.hero_height);
    // The PC requirements: the larger of the minimum and recommended sizes (a game's recommended one is often the
    // installed size, its minimum an older one).
    if (const auto* requirements = game->Find("systemRequirements"); requirements && requirements->is_array())
      for (const auto& platform : requirements->array()) {
        if (Text(&platform, "platform").find("PC") == std::string::npos) continue;
        for (const char* level : {"minimum", "recommended"})
          if (const auto bytes = EaStorageBytes(Text(&platform, level)))
            details.storage_bytes = std::max(details.storage_bytes.value_or(0), *bytes);
      }
  }
  result.status = ApiStatus::kOk;
  return result;
}

std::string OwnedGamesBody(std::string_view next, std::uint32_t limit) {
  std::string variables = "{\"limit\":" + std::to_string(limit);
  if (!next.empty()) {
    variables += ",\"next\":";
    AppendJsonString(variables, next);
  }
  variables +=
      ",\"type\":[\"DIGITAL_FULL_GAME\",\"PACKAGED_FULL_GAME\"],\"storefronts\":[\"EA\",\"STEAM\",\"EPIC\"],"
      "\"platforms\":[\"PC\"]}";
  return GraphqlBody("getOwnedGames", kOwnedGamesQuery, variables);
}

OwnedGamesPage ParseOwnedGames(std::string_view body) {
  OwnedGamesPage page;
  const auto root = json::Parse(body, kAnswerLimits);
  const json::Value* me = nullptr;
  page.status = DataField(root, "me", &me);
  if (page.status != ApiStatus::kOk) return page;
  const auto* products = me->is_object() ? me->Find("ownedGameProducts") : nullptr;
  if (!products || !products->is_object()) {
    page.status = ApiStatus::kMalformed;
    return page;
  }
  page.next = Text(products, "next");
  if (const auto* total = products->Find("totalCount"); total && total->AsUint64()) page.total = *total->AsUint64();
  const auto* items = products->Find("items");
  if (!items || !items->is_array()) {
    page.status = ApiStatus::kMalformed;
    return page;
  }
  for (const auto& item : items->array()) {
    OwnedProduct owned;
    owned.offer_id = Text(&item, "originOfferId");
    owned.status = Text(&item, "status");
    const auto* product = item.is_object() ? item.Find("product") : nullptr;
    owned.name = Text(product, "name");
    owned.slug = Text(product, "gameSlug");
    owned.downloadable = Bool(product, "downloadable");
    const auto* base = product && product->is_object() ? product->Find("baseItem") : nullptr;
    owned.base_title = Text(base, "title");
    const auto* user = product && product->is_object() ? product->Find("gameProductUser") : nullptr;
    owned.acquired_at = platform::ParseIsoTime(Text(user, "initialEntitlementDate"));
    if (owned.offer_id.empty()) continue;  // a product with no Origin offer can't be downloaded
    page.items.push_back(std::move(owned));
  }
  return page;
}

std::string LegacyOffersBody(const std::vector<std::string>& offer_ids) {
  std::string variables = "{\"offerIds\":[";
  for (std::size_t i = 0; i < offer_ids.size(); ++i) {
    if (i) variables.push_back(',');
    AppendJsonString(variables, offer_ids[i]);
  }
  variables += "]}";
  return GraphqlBody("getLegacyCatalogDefs", kLegacyOffersQuery, variables);
}

LegacyOffersResult ParseLegacyOffers(std::string_view body) {
  LegacyOffersResult result;
  const auto root = json::Parse(body, kAnswerLimits);
  const json::Value* offers = nullptr;
  result.status = DataField(root, "legacyOffers", &offers);
  if (result.status != ApiStatus::kOk) return result;
  if (!offers->is_array()) {
    result.status = ApiStatus::kMalformed;
    return result;
  }
  for (const auto& value : offers->array()) {
    if (!value.is_object()) continue;
    LegacyOffer offer;
    offer.offer_id = Text(&value, "offerId");
    offer.content_id = Text(&value, "contentId");
    offer.display_name = Text(&value, "displayName");
    offer.installation_directory = Text(&value, "installationDirectory");
    offer.execute_path_override = Text(&value, "executePathOverride");
    offer.install_check_override = Text(&value, "installCheckOverride");
    offer.execute_parameters = Text(&value, "executeParameters");
    offer.software_id = Text(&value, "softwareId");
    offer.software_platform = Text(&value, "softwarePlatform");
    offer.download_package_type = Text(&value, "downloadPackageType");
    offer.dip_manifest_relative_path = Text(&value, "dipManifestRelativePath");
    offer.processor_architecture = Text(&value, "processorArchitecture");
    offer.downloadable = Bool(&value, "isDownloadable");
    if (const auto* downloads = value.Find("downloads"); downloads && downloads->is_array()) {
      for (const auto& download : downloads->array()) {
        OfferBuild build;
        build.version = Text(&download, "version");
        build.game_version = Text(&download, "gameVersion");
        build.download_type = Text(&download, "downloadType");
        offer.downloads.push_back(std::move(build));
      }
    }
    if (offer.offer_id.empty()) continue;
    result.offers.push_back(std::move(offer));
  }
  return result;
}

std::string AvailableBuildsBody(std::string_view offer_id) {
  std::string variables = "{\"offerId\":";
  AppendJsonString(variables, offer_id);
  variables += "}";
  return GraphqlBody("availableBuilds", kAvailableBuildsQuery, variables);
}

AvailableBuildsResult ParseAvailableBuilds(std::string_view body) {
  AvailableBuildsResult result;
  const auto root = json::Parse(body, kAnswerLimits);
  const json::Value* builds = nullptr;
  result.status = DataField(root, "availableBuilds", &builds);
  if (result.status != ApiStatus::kOk) return result;
  if (!builds->is_array()) {
    result.status = ApiStatus::kMalformed;
    return result;
  }
  for (const auto& value : builds->array()) {
    AvailableBuild build;
    build.build_id = Text(&value, "buildId");
    build.download_type = Text(&value, "downloadType");
    build.game_version = Text(&value, "gameVersion");
    build.live_date = Text(&value, "buildLiveDate");
    if (!build.build_id.empty()) result.builds.push_back(std::move(build));
  }
  return result;
}

std::string DownloadUrlBody(std::string_view offer_id, std::string_view build_id) {
  std::string variables = "{\"offerId\":";
  AppendJsonString(variables, offer_id);
  if (!build_id.empty()) {
    variables += ",\"buildId\":";
    AppendJsonString(variables, build_id);
  }
  variables += "}";
  return GraphqlBody("downloadUrl", kDownloadUrlQuery, variables);
}

DownloadUrlResult ParseDownloadUrl(std::string_view body) {
  DownloadUrlResult result;
  const auto root = json::Parse(body, kAnswerLimits);
  const json::Value* download = nullptr;
  result.status = DataField(root, "downloadUrl", &download);
  if (result.status != ApiStatus::kOk) return result;
  result.url = Text(download, "url");
  result.sync_url = Text(download, "syncUrl");
  if (!IsAllowedDownloadUrl(result.url)) {
    steam::ZeroizeSecret(result.url);
    result.url.clear();
    result.status = ApiStatus::kMalformed;
  }
  if (!result.sync_url.empty() && !IsAllowedDownloadUrl(result.sync_url)) result.sync_url.clear();
  return result;
}

bool IsAllowedDownloadUrl(std::string_view url) {
  constexpr std::string_view kScheme = "https://";
  if (url.size() <= kScheme.size() || url.size() > 8192 || url.substr(0, kScheme.size()) != kScheme) return false;
  for (const char c : url) {
    const auto u = static_cast<unsigned char>(c);
    if (u <= 0x20 || u == 0x7f || c == '\\') return false;
  }
  const auto rest = url.substr(kScheme.size());
  const auto host_end = rest.find_first_of("/?#");
  const auto authority = rest.substr(0, host_end);
  return !authority.empty() && authority.find('@') == std::string_view::npos && authority.front() != '.' &&
         authority.front() != ':';
}

std::string InstallRelativePath(std::string_view ea_path) {
  std::string_view rest = ea_path;
  if (!rest.empty() && rest.front() == '[') {
    // "[<registry value that holds the install folder>]<path below it>"
    const auto close = rest.find(']');
    if (close == std::string_view::npos) return {};
    const auto key = LowerAscii(rest.substr(1, close - 1));
    if (key.rfind("hkey_", 0) != 0) return {};
    rest = rest.substr(close + 1);
  }
  std::string out;
  out.reserve(rest.size());
  for (const char c : rest) out.push_back(c == '\\' ? '/' : c);
  while (!out.empty() && out.front() == '/') out.erase(out.begin());
  if (out.empty() || out.find(':') != std::string::npos) return {};
  std::size_t start = 0;
  while (start <= out.size()) {
    auto slash = out.find('/', start);
    if (slash == std::string::npos) slash = out.size();
    const auto part = std::string_view(out).substr(start, slash - start);
    if (part.empty() || part == "." || part == "..") return {};
    start = slash + 1;
  }
  return out;
}

}  // namespace playden::ea
