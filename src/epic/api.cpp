// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/api.h"

#include "epic/auth.h"
#include "epic/hash.h"
#include "platform/secret.h"
#include "platform/utc_time.h"
#include "steam/backend/json.h"

#include <algorithm>
#include <set>

namespace playden::epic {
namespace {

namespace json = steam::json;

constexpr std::uint32_t kApiTimeoutMs = 20'000;
constexpr std::uint32_t kApiConnectTimeoutMs = 10'000;
constexpr std::size_t kMaxAssetsBytes = 8 * 1024 * 1024;
constexpr std::size_t kMaxCatalogBytes = 2 * 1024 * 1024;
constexpr std::size_t kMaxManifestApiBytes = 512 * 1024;
constexpr std::size_t kMaxManifestFileBytes = 64 * 1024 * 1024;
constexpr std::size_t kMaxLibraryPages = 64;

bool SafePathToken(std::string_view text) {
  if (text.empty() || text.size() > 128) return false;
  for (const char c : text) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
                    c == '_' || c == '.';
    if (!ok) return false;
  }
  return text != "." && text != "..";
}

std::string LowerAscii(std::string_view text) {
  std::string out(text);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

ApiStatus MapHttpError(const steam::HttpResponse& resp) {
  if (!resp.ok()) return ApiStatus::kNetwork;
  if (resp.status_code == 401 || resp.status_code == 403) return ApiStatus::kUnauthorized;
  if (resp.status_code == 404) return ApiStatus::kNotFound;
  if (resp.status_code == 429 || resp.status_code >= 500) return ApiStatus::kNetwork;
  return ApiStatus::kProtocol;
}

steam::HttpResponse GetBearer(Transport& transport, const ClientConfig& config, const std::string& url,
                              std::string_view access_token, std::size_t max_bytes, const std::atomic<bool>& cancel) {
  steam::HttpRequest req;
  req.method = steam::HttpMethod::kGet;
  req.url = url;
  req.timeout_ms = kApiTimeoutMs;
  req.connect_timeout_ms = kApiConnectTimeoutMs;
  req.max_response_bytes = max_bytes;
  req.headers.emplace_back("User-Agent", config.UserAgent());
  req.headers.emplace_back("Authorization", BearerAuthorization(access_token));
  auto resp = transport(req, cancel);
  for (auto& h : req.headers) platform::ZeroizeSecret(h.second);
  return resp;
}

std::string AttributeValue(const json::Value& attrs, std::string_view key) {
  const auto* entry = attrs.Find(key);
  if (!entry || !entry->is_object()) return {};
  const auto* val = entry->Find("value");
  return val && val->is_string() ? val->text() : std::string{};
}

// The programs a catalog item names (ProcessNames, MainWindowProcessName): file names, lower case, each once. A
// list that doesn't fit (too many names, one too long) comes back empty: it can't say a build lacks them all.
std::vector<std::string> ProcessNames(const json::Value& attrs) {
  std::vector<std::string> out;
  for (const char* key : {"ProcessNames", "MainWindowProcessName"}) {
    const std::string names = AttributeValue(attrs, key);
    std::string_view rest(names);
    while (!rest.empty()) {
      const auto end = rest.find_first_of(",;");
      std::string_view name = rest.substr(0, end);
      rest = end == std::string_view::npos ? std::string_view() : rest.substr(end + 1);
      const auto first = name.find_first_not_of(" \t\r\n");
      if (first == std::string_view::npos) continue;
      name = name.substr(first, name.find_last_not_of(" \t\r\n") - first + 1);
      if (const auto slash = name.find_last_of("/\\"); slash != std::string_view::npos) name.remove_prefix(slash + 1);
      if (name.empty()) continue;
      if (name.size() > kMaxProcessNameBytes) return {};
      std::string lower = LowerAscii(name);
      if (std::find(out.begin(), out.end(), lower) != out.end()) continue;
      if (out.size() == kMaxProcessNames) return {};
      out.push_back(std::move(lower));
    }
  }
  return out;
}

std::string PickImage(const json::Value* key_images, const std::vector<std::string_view>& preferred_types) {
  if (!key_images || !key_images->is_array()) return {};
  for (const auto wanted : preferred_types) {
    for (const auto& img : key_images->array()) {
      if (!img.is_object()) continue;
      const auto* type = img.Find("type");
      const auto* url = img.Find("url");
      if (type && type->is_string() && type->text() == wanted && url && url->is_string() &&
          IsAllowedEpicImageUrl(url->text())) {
        return url->text();
      }
    }
  }
  return {};
}

bool ValidHttpsUrl(std::string_view url) {
  constexpr std::string_view kScheme = "https://";
  if (url.size() <= kScheme.size() || url.size() > 4096 || url.substr(0, kScheme.size()) != kScheme) return false;
  for (const char c : url) {
    if (c <= ' ' || c > '~') return false;
  }
  const auto rest = url.substr(kScheme.size());
  const auto slash = rest.find_first_of("/?#");
  const auto host = slash == std::string_view::npos ? rest : rest.substr(0, slash);
  return !host.empty() && host.find('@') == std::string_view::npos;
}

}  // namespace

bool CatalogItem::has_category(std::string_view path) const {
  return std::find(categories.begin(), categories.end(), path) != categories.end();
}

void ManifestLocation::WipeSecrets() {
  for (auto& url : manifest_urls) platform::ZeroizeSecret(url);
  manifest_urls.clear();
  for (auto& url : base_urls) platform::ZeroizeSecret(url);
  base_urls.clear();
  for (auto& [k, v] : secrets) platform::ZeroizeSecret(v);
  secrets.clear();
}

AssetsResult FetchWindowsAssets(Transport& transport, const ClientConfig& config, std::string_view access_token,
                                const std::atomic<bool>& cancel) {
  AssetsResult out;
  const std::string url = "https://" + config.launcher_host + "/launcher/api/public/assets/Windows?label=Live";
  const auto resp = GetBearer(transport, config, url, access_token, kMaxAssetsBytes, cancel);
  out.http_status = resp.status_code;
  if (!resp.ok() || resp.status_code != 200) {
    out.status = MapHttpError(resp);
    return out;
  }

  json::Limits limits;
  limits.max_bytes = kMaxAssetsBytes;
  limits.max_values = 200'000;
  limits.max_string_bytes = kMaxAssetsBytes;
  const std::string_view body(reinterpret_cast<const char*>(resp.body.data()), resp.body.size());
  const auto parsed = json::Parse(body, limits);
  if (!parsed || !parsed->is_array()) {
    out.status = ApiStatus::kProtocol;
    return out;
  }

  out.status = ApiStatus::kOk;
  out.assets.reserve(parsed->array().size());
  for (const auto& entry : parsed->array()) {
    if (!entry.is_object()) continue;
    const auto* app = entry.Find("appName");
    const auto* ver = entry.Find("buildVersion");
    const auto* cid = entry.Find("catalogItemId");
    const auto* ns = entry.Find("namespace");
    if (!app || !app->is_string() || !ver || !ver->is_string() || !cid || !cid->is_string() || !ns ||
        !ns->is_string()) {
      continue;
    }
    if (!SafePathToken(app->text()) || !SafePathToken(ns->text())) continue;
    Asset asset;
    asset.app_name = app->text();
    asset.build_version = ver->text();
    asset.catalog_item_id = LowerAscii(cid->text());
    asset.namespace_id = ns->text();
    if (const auto* lbl = entry.Find("labelName"); lbl && lbl->is_string()) asset.label_name = lbl->text();
    if (const auto* aid = entry.Find("assetId"); aid && aid->is_string()) asset.asset_id = aid->text();
    if (const auto* rvn = entry.Find("sidecarRvn"); rvn && rvn->is_number()) {
      if (const auto v = rvn->AsUint64()) asset.sidecar_rvn = static_cast<int>(std::min<std::uint64_t>(*v, 1'000'000));
    }
    out.assets.push_back(std::move(asset));
  }
  return out;
}

LibraryRecordsResult FetchLibraryRecords(Transport& transport, const ClientConfig& config,
                                         std::string_view access_token, const std::atomic<bool>& cancel) {
  LibraryRecordsResult out;
  std::string cursor;
  std::set<std::string> seen_cursors;

  for (std::size_t page = 0; page < kMaxLibraryPages; ++page) {
    std::string url = "https://" + config.library_host + "/library/api/public/items?includeMetadata=true";
    if (!cursor.empty()) {
      url += "&cursor=";
      AppendUrlEncoded(url, cursor);
    }
    const auto resp = GetBearer(transport, config, url, access_token, kMaxAssetsBytes, cancel);
    out.http_status = resp.status_code;
    if (!resp.ok() || resp.status_code != 200) {
      out.status = MapHttpError(resp);
      out.records.clear();
      return out;
    }

    json::Limits limits;
    limits.max_bytes = kMaxAssetsBytes;
    limits.max_values = 200'000;
    limits.max_string_bytes = kMaxAssetsBytes;
    const std::string_view body(reinterpret_cast<const char*>(resp.body.data()), resp.body.size());
    const auto parsed = json::Parse(body, limits);
    const auto* records = parsed && parsed->is_object() ? parsed->Find("records") : nullptr;
    if (!records || !records->is_array()) {
      out.status = ApiStatus::kProtocol;
      out.records.clear();
      return out;
    }

    for (const auto& r : records->array()) {
      if (!r.is_object()) continue;
      const auto* ns = r.Find("namespace");
      const auto* cid = r.Find("catalogItemId");
      if (!ns || !ns->is_string() || !cid || !cid->is_string() || !SafePathToken(ns->text())) continue;
      LibraryRecord rec;
      rec.namespace_id = ns->text();
      rec.catalog_item_id = LowerAscii(cid->text());
      if (const auto* app = r.Find("appName"); app && app->is_string()) rec.app_name = app->text();
      if (const auto* sb = r.Find("sandboxType"); sb && sb->is_string()) rec.sandbox_type = sb->text();
      if (const auto* date = r.Find("acquisitionDate"); date && date->is_string())
        rec.acquired_at = platform::ParseIsoTime(date->text());
      out.records.push_back(std::move(rec));
    }

    std::string next;
    if (const auto* meta = parsed->Find("responseMetadata"); meta && meta->is_object()) {
      if (const auto* nc = meta->Find("nextCursor"); nc && nc->is_string()) next = nc->text();
    }
    if (next.empty() || !seen_cursors.insert(next).second) {
      out.status = ApiStatus::kOk;
      return out;
    }
    cursor = std::move(next);
  }
  out.status = ApiStatus::kProtocol;
  out.records.clear();
  return out;
}

CatalogResult ParseCatalogResponse(std::string_view body, std::string_view catalog_item_id) {
  CatalogResult out;
  json::Limits limits;
  limits.max_bytes = kMaxCatalogBytes;
  limits.max_values = 65536;
  limits.max_string_bytes = kMaxCatalogBytes;
  const auto parsed = json::Parse(body, limits);
  if (!parsed || !parsed->is_object()) {
    out.status = ApiStatus::kProtocol;
    return out;
  }

  const json::Value* entry = parsed->Find(catalog_item_id);
  if (!entry) {
    for (const auto& [key, val] : parsed->object()) {
      if (LowerAscii(key) == LowerAscii(catalog_item_id)) {
        entry = &val;
        break;
      }
    }
  }
  if (!entry || entry->is_null()) {
    out.status = ApiStatus::kNotFound;
    return out;
  }
  if (!entry->is_object()) {
    out.status = ApiStatus::kProtocol;
    return out;
  }

  const auto* title = entry->Find("title");
  if (!title || !title->is_string() || title->text().empty()) {
    out.status = ApiStatus::kProtocol;
    return out;
  }

  CatalogItem item;
  item.id = LowerAscii(catalog_item_id);
  item.title = title->text();
  if (const auto* ns = entry->Find("namespace"); ns && ns->is_string()) item.namespace_id = ns->text();
  if (const auto* desc = entry->Find("description"); desc && desc->is_string()) item.description = desc->text();
  if (const auto* dev = entry->Find("developer"); dev && dev->is_string()) item.developer = dev->text();

  const auto* images = entry->Find("keyImages");
  item.cover_url = PickImage(images, {"DieselGameBoxTall", "OfferImageTall", "CodeRedemption_340x440", "Thumbnail"});
  item.hero_url = PickImage(images, {"DieselGameBox", "OfferImageWide", "DieselStoreFrontWide"});

  if (const auto* main_game = entry->Find("mainGameItem"); main_game && main_game->is_object()) {
    if (const auto* mid = main_game->Find("id"); mid && mid->is_string() && !mid->text().empty()) {
      item.main_game_catalog_id = LowerAscii(mid->text());
    }
  }
  if (const auto* dlcs = entry->Find("dlcItemList"); dlcs && dlcs->is_array()) {
    for (const auto& dlc : dlcs->array()) {
      if (!dlc.is_object()) continue;
      if (const auto* did = dlc.Find("id"); did && did->is_string()) {
        const auto norm = LowerAscii(did->text());
        if (IsCatalogItemId(norm)) item.dlc_catalog_ids.push_back(norm);
      }
    }
  }
  if (const auto* cats = entry->Find("categories"); cats && cats->is_array()) {
    for (const auto& c : cats->array()) {
      if (c.is_object()) {
        if (const auto* path = c.Find("path"); path && path->is_string() && !path->text().empty()) {
          item.categories.push_back(path->text());
        }
      }
    }
  }
  if (const auto* attrs = entry->Find("customAttributes"); attrs && attrs->is_object()) {
    item.folder_name = AttributeValue(*attrs, "FolderName");
    item.third_party_store = AttributeValue(*attrs, "ThirdPartyManagedApp");
    if (item.third_party_store.empty()) item.third_party_store = AttributeValue(*attrs, "ThirdPartyManagedProvider");
    if (item.third_party_store.empty() && LowerAscii(AttributeValue(*attrs, "partnerLinkType")) == "ubisoft") {
      item.third_party_store = "Ubisoft Connect";
    }
    item.additional_command_line = AttributeValue(*attrs, "AdditionalCommandLine");
    if (item.additional_command_line.empty()) {
      item.additional_command_line = AttributeValue(*attrs, "AdditionalCommandline");
    }
    item.process_names = ProcessNames(*attrs);
    const std::string offline = LowerAscii(AttributeValue(*attrs, "CanRunOffline"));
    item.can_run_offline = (offline != "false");
    item.requires_ownership_token = (LowerAscii(AttributeValue(*attrs, "OwnershipToken")) == "true");
  }

  out.status = ApiStatus::kOk;
  out.item = std::move(item);
  return out;
}

std::vector<Asset> UnlistedDlcCandidates(const CatalogItem& catalog, std::string_view namespace_id,
                                         const std::vector<Asset>& assets) {
  std::map<std::string, Asset> by_item;
  const std::string base = LowerAscii(catalog.id);
  for (const auto& raw : assets) {
    const std::string id = LowerAscii(raw.catalog_item_id);
    if (!IsCatalogItemId(id) || id == base || raw.app_name.empty() || raw.namespace_id.empty() ||
        raw.namespace_id != namespace_id)
      continue;
    if (std::find(catalog.dlc_catalog_ids.begin(), catalog.dlc_catalog_ids.end(), id) != catalog.dlc_catalog_ids.end())
      continue;
    auto asset = raw;
    asset.catalog_item_id = id;
    const auto found = by_item.find(id);
    if (found == by_item.end() || asset.app_name < found->second.app_name) by_item[id] = std::move(asset);
  }
  std::vector<Asset> out;
  for (auto& [id, asset] : by_item) {
    if (out.size() >= kMaxOwnedDlc) break;
    out.push_back(std::move(asset));
  }
  return out;
}

bool IsDlcOf(const CatalogItem& item, const CatalogItem& game) {
  const std::string base = LowerAscii(game.id);
  return !base.empty() && LowerAscii(item.id) != base && LowerAscii(item.main_game_catalog_id) == base;
}

std::vector<Asset> OwnedDlcAssets(const CatalogItem& catalog, const std::vector<Asset>& assets,
                                  const std::vector<std::string>& excluded,
                                  const std::vector<std::string>& known) {
  std::map<std::string, Asset> by_item;
  const std::string base = LowerAscii(catalog.id);
  for (const auto& raw : assets) {
    const std::string id = LowerAscii(raw.catalog_item_id);
    if (!IsCatalogItemId(id) || id == base || raw.app_name.empty() || raw.namespace_id.empty()) continue;
    if (std::find(catalog.dlc_catalog_ids.begin(), catalog.dlc_catalog_ids.end(), id) == catalog.dlc_catalog_ids.end() &&
        std::find(known.begin(), known.end(), id) == known.end())
      continue;
    if (std::find(excluded.begin(), excluded.end(), id) != excluded.end()) continue;
    auto asset = raw;
    asset.catalog_item_id = id;
    const auto found = by_item.find(id);
    if (found == by_item.end() || asset.app_name < found->second.app_name) by_item[id] = std::move(asset);
  }
  std::vector<Asset> out;
  for (auto& [id, asset] : by_item) {
    if (out.size() >= kMaxOwnedDlc) break;
    out.push_back(std::move(asset));
  }
  return out;
}

CatalogResult FetchCatalogItem(Transport& transport, const ClientConfig& config, std::string_view namespace_id,
                               std::string_view catalog_item_id, std::string_view access_token,
                               std::string_view country, std::string_view locale, const std::atomic<bool>& cancel) {
  CatalogResult out;
  if (!SafePathToken(namespace_id) || !SafePathToken(catalog_item_id)) {
    out.status = ApiStatus::kProtocol;
    return out;
  }
  std::string url = "https://" + config.catalog_host + "/catalog/api/shared/namespace/";
  AppendUrlEncoded(url, namespace_id);
  url += "/bulk/items?";
  url += EncodeForm({{"id", catalog_item_id},
                     {"includeDLCDetails", "true"},
                     {"includeMainGameDetails", "true"},
                     {"country", country.empty() ? "US" : country},
                     {"locale", locale.empty() ? "en-US" : locale}});
  const auto resp = GetBearer(transport, config, url, access_token, kMaxCatalogBytes, cancel);
  out.http_status = resp.status_code;
  if (!resp.ok() || resp.status_code != 200) {
    out.status = MapHttpError(resp);
    return out;
  }
  const std::string_view body(reinterpret_cast<const char*>(resp.body.data()), resp.body.size());
  out = ParseCatalogResponse(body, catalog_item_id);
  out.http_status = resp.status_code;
  return out;
}

ManifestLocationResult FetchManifestLocation(Transport& transport, const ClientConfig& config,
                                             std::string_view namespace_id, std::string_view catalog_item_id,
                                             std::string_view app_name, std::string_view access_token,
                                             const std::atomic<bool>& cancel) {
  ManifestLocationResult out;
  if (!SafePathToken(namespace_id) || !SafePathToken(catalog_item_id) || !SafePathToken(app_name)) {
    out.status = ApiStatus::kProtocol;
    return out;
  }
  std::string url = "https://" + config.launcher_host + "/launcher/api/public/assets/v2/platform/Windows/namespace/";
  AppendUrlEncoded(url, namespace_id);
  url += "/catalogItem/";
  AppendUrlEncoded(url, catalog_item_id);
  url += "/app/";
  AppendUrlEncoded(url, app_name);
  url += "/label/Live";

  auto resp = GetBearer(transport, config, url, access_token, kMaxManifestApiBytes, cancel);
  out.http_status = resp.status_code;
  if (!resp.ok() || resp.status_code != 200) {
    platform::ZeroizeSecret(resp.body);
    out.status = MapHttpError(resp);
    return out;
  }

  json::Limits limits;
  limits.max_bytes = kMaxManifestApiBytes;
  limits.max_values = 16384;
  limits.max_string_bytes = kMaxManifestApiBytes;
  const std::string_view text(reinterpret_cast<const char*>(resp.body.data()), resp.body.size());
  const auto parsed = json::Parse(text, limits);
  const auto* elements = parsed && parsed->is_object() ? parsed->Find("elements") : nullptr;
  if (!elements || !elements->is_array() || elements->array().size() != 1 || !elements->array()[0].is_object()) {
    platform::ZeroizeSecret(resp.body);
    out.status = ApiStatus::kProtocol;
    return out;
  }

  const auto& elem = elements->array()[0];
  const auto* hash = elem.Find("hash");
  const auto* manifests = elem.Find("manifests");
  if (!hash || !hash->is_string() || !manifests || !manifests->is_array()) {
    platform::ZeroizeSecret(resp.body);
    out.status = ApiStatus::kProtocol;
    return out;
  }
  const std::string sha1 = LowerAscii(hash->text());
  if (!IsSha1Hex(sha1)) {
    platform::ZeroizeSecret(resp.body);
    out.status = ApiStatus::kProtocol;
    return out;
  }

  ManifestLocation loc;
  loc.sha1 = sha1;
  if (const auto* bv = elem.Find("buildVersion"); bv && bv->is_string()) loc.build_version = bv->text();

  for (const auto& m : manifests->array()) {
    if (!m.is_object()) continue;
    const auto* uri_field = m.Find("uri");
    if (!uri_field || !uri_field->is_string()) continue;
    std::string uri = uri_field->text();
    if (uri.rfind("http://", 0) == 0) uri.replace(0, 7, "https://");
    if (!ValidHttpsUrl(uri)) continue;

    // Strip any query string from uri before computing base_url and appending queryParams.
    const auto qpos = uri.find('?');
    const std::string clean_uri = qpos == std::string::npos ? uri : uri.substr(0, qpos);
    const auto slash = clean_uri.rfind('/');
    if (slash == std::string::npos || slash <= 8) continue;
    const std::string base = clean_uri.substr(0, slash);

    std::string query_suffix;
    if (const auto* params = m.Find("queryParams"); params && params->is_array() && !params->array().empty()) {
      bool first = true;
      for (const auto& p : params->array()) {
        if (!p.is_object()) continue;
        const auto* name = p.Find("name");
        const auto* val = p.Find("value");
        if (!name || !name->is_string() || !val || !val->is_string() || name->text().empty()) continue;
        query_suffix.push_back(first ? '?' : '&');
        first = false;
        AppendUrlEncoded(query_suffix, name->text());
        query_suffix.push_back('=');
        AppendUrlEncoded(query_suffix, val->text());
      }
    }
    std::string signed_base = base + query_suffix;
    if (std::find(loc.base_urls.begin(), loc.base_urls.end(), signed_base) == loc.base_urls.end()) {
      loc.base_urls.push_back(std::move(signed_base));
    }
    std::string full = clean_uri + query_suffix;
    platform::ZeroizeSecret(query_suffix);
    loc.manifest_urls.push_back(std::move(full));
  }

  if (loc.manifest_urls.empty() || loc.base_urls.empty()) {
    loc.WipeSecrets();
    platform::ZeroizeSecret(resp.body);
    out.status = ApiStatus::kProtocol;
    return out;
  }

  if (const auto* secrets = elem.Find("secrets"); secrets && secrets->is_object()) {
    for (const auto& [k, v] : secrets->object()) {
      if (v.is_string() && k.size() == 32 && !v.text().empty() && v.text().size() <= 128) {
        std::string upper_key = k;
        for (char& c : upper_key) {
          if (c >= 'a' && c <= 'f') c = static_cast<char>(c - 'a' + 'A');
        }
        loc.secrets.emplace(std::move(upper_key), v.text());
      }
    }
  }

  if (const auto* sidecar = elem.Find("sidecar"); sidecar && sidecar->is_object()) {
    if (const auto* cfg = sidecar->Find("config"); cfg && cfg->is_string() && cfg->text().size() <= 64 * 1024) {
      json::Limits sc_limits;
      sc_limits.max_bytes = 64 * 1024;
      sc_limits.max_values = 256;
      sc_limits.max_string_bytes = 4096;
      if (const auto sc_json = json::Parse(cfg->text(), sc_limits); sc_json && sc_json->is_object()) {
        if (const auto* dep = sc_json->Find("deploymentId"); dep && dep->is_string() && SafePathToken(dep->text())) {
          loc.deployment_id = dep->text();
        }
      }
    }
  }

  platform::ZeroizeSecret(resp.body);
  out.status = ApiStatus::kOk;
  out.location = std::move(loc);
  return out;
}

DownloadBytesResult DownloadVerifiedManifest(Transport& transport, const ClientConfig& config,
                                             const ManifestLocation& location, const std::atomic<bool>& cancel) {
  DownloadBytesResult out;
  if (location.manifest_urls.empty() || !IsSha1Hex(location.sha1)) {
    out.status = ApiStatus::kProtocol;
    return out;
  }

  bool saw_network = false;
  for (const auto& url : location.manifest_urls) {
    if (cancel.load(std::memory_order_acquire)) {
      out.status = ApiStatus::kNetwork;
      return out;
    }
    steam::HttpRequest req;
    req.method = steam::HttpMethod::kGet;
    req.url = url;
    req.timeout_ms = 30'000;
    req.connect_timeout_ms = 10'000;
    req.max_response_bytes = kMaxManifestFileBytes;
    req.depot_manifest = true;
    req.headers.emplace_back("User-Agent", config.UserAgent());
    auto resp = transport(req, cancel);
    platform::ZeroizeSecret(req.url);
    out.http_status = resp.status_code;
    if (resp.error == steam::HttpError::kResponseTooLarge) {
      out.status = ApiStatus::kProtocol;
      return out;
    }
    if (!resp.ok() || resp.status_code == 429 || resp.status_code >= 500) {
      saw_network = true;
      continue;
    }
    if (resp.status_code != 200) continue;
    if (Sha1HexOf(resp.body.data(), resp.body.size()) != location.sha1) continue;
    out.status = ApiStatus::kOk;
    out.bytes = std::move(resp.body);
    return out;
  }

  out.status = saw_network ? ApiStatus::kNetwork : ApiStatus::kProtocol;
  return out;
}

DownloadBytesResult FetchOwnershipToken(Transport& transport, const ClientConfig& config, std::string_view account_id,
                                        std::string_view namespace_id, std::string_view catalog_item_id,
                                        std::string_view access_token, const std::atomic<bool>& cancel) {
  DownloadBytesResult out;
  if (!ValidAccountId(account_id) || !SafePathToken(namespace_id) || !SafePathToken(catalog_item_id)) {
    out.status = ApiStatus::kProtocol;
    return out;
  }
  std::string url = "https://" + config.ecommerce_host + "/ecommerceintegration/api/public/platforms/EPIC/identities/";
  AppendUrlEncoded(url, account_id);
  url += "/ownershipToken";

  std::string item_pair;
  item_pair.reserve(namespace_id.size() + 1 + catalog_item_id.size());
  item_pair.append(namespace_id);
  item_pair.push_back(':');
  item_pair.append(catalog_item_id);
  const std::string encoded = EncodeForm({{"nsCatalogItemId", item_pair}});

  steam::HttpRequest req;
  req.method = steam::HttpMethod::kPost;
  req.url = std::move(url);
  req.timeout_ms = kApiTimeoutMs;
  req.connect_timeout_ms = kApiConnectTimeoutMs;
  req.max_response_bytes = 256 * 1024;
  req.headers.emplace_back("User-Agent", config.UserAgent());
  req.headers.emplace_back("Content-Type", "application/x-www-form-urlencoded");
  req.headers.emplace_back("Authorization", BearerAuthorization(access_token));
  req.body.assign(reinterpret_cast<const std::uint8_t*>(encoded.data()),
                  reinterpret_cast<const std::uint8_t*>(encoded.data()) + encoded.size());

  auto resp = transport(req, cancel);
  platform::ZeroizeSecret(req.url);
  for (auto& h : req.headers) platform::ZeroizeSecret(h.second);

  out.http_status = resp.status_code;
  if (!resp.ok() || resp.status_code != 200 || resp.body.empty()) {
    platform::ZeroizeSecret(resp.body);
    out.status = resp.status_code == 200 ? ApiStatus::kProtocol : MapHttpError(resp);
    return out;
  }
  out.status = ApiStatus::kOk;
  out.bytes = std::move(resp.body);
  return out;
}

}  // namespace playden::epic
