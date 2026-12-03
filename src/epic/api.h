// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Epic Games Store library, catalog, manifest location and ownership-token endpoints.

#include "epic/art_url.h"
#include "epic/client_config.h"
#include "epic/http.h"
#include "platform/storage.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace playden::epic {

struct Asset {
  std::string app_name;
  std::string label_name;
  std::string build_version;
  std::string catalog_item_id;  // 32 lowercase hex
  std::string namespace_id;
  std::string asset_id;
  int sidecar_rvn = 0;
};

struct LibraryRecord {
  std::string namespace_id;
  std::string catalog_item_id;
  std::string app_name;
  std::string sandbox_type;
};

// How many program names a catalog item keeps, and how long one may be.
inline constexpr std::size_t kMaxProcessNames = 32;
inline constexpr std::size_t kMaxProcessNameBytes = 260;

struct CatalogItem {
  std::string id;
  std::string namespace_id;
  std::string title;
  std::string description;
  std::string developer;
  std::string cover_url;  // portrait artwork on an allowed Epic image host
  std::string hero_url;   // landscape artwork on an allowed Epic image host
  std::string main_game_catalog_id;
  std::vector<std::string> dlc_catalog_ids;
  std::vector<std::string> categories;
  std::string folder_name;
  std::string third_party_store;
  std::string additional_command_line;
  // The programs the game runs as (ProcessNames and MainWindowProcessName), file names only, lower case. A build
  // that has none of them only installs the game's own installer or launcher.
  std::vector<std::string> process_names;
  bool can_run_offline = true;  // true unless CanRunOffline == "false"
  bool requires_ownership_token = false;

  bool is_dlc() const { return !main_game_catalog_id.empty(); }
  bool has_category(std::string_view path) const;
};

struct ManifestLocation {
  std::vector<std::string> manifest_urls;  // full URLs with short-lived CDN query tokens (never persisted/logged)
  std::vector<std::string> base_urls;      // chunk base URLs without query strings
  std::string sha1;                        // 40 lowercase hex of raw manifest bytes
  std::string build_version;
  std::map<std::string, std::string> secrets;  // upper-hex secret GUID -> hex AES key (memory only)
  std::string deployment_id;                   // from sidecar.config JSON when present

  void WipeSecrets();
  ~ManifestLocation() { WipeSecrets(); }
};

enum class ApiStatus { kOk, kNotFound, kUnauthorized, kNetwork, kProtocol };

struct AssetsResult {
  ApiStatus status = ApiStatus::kNetwork;
  long http_status = 0;
  std::vector<Asset> assets;
};

struct LibraryRecordsResult {
  ApiStatus status = ApiStatus::kNetwork;
  long http_status = 0;
  std::vector<LibraryRecord> records;
};

struct CatalogResult {
  ApiStatus status = ApiStatus::kNetwork;
  long http_status = 0;
  CatalogItem item;
};

struct ManifestLocationResult {
  ApiStatus status = ApiStatus::kNetwork;
  long http_status = 0;
  ManifestLocation location;
};

struct DownloadBytesResult {
  ApiStatus status = ApiStatus::kNetwork;
  long http_status = 0;
  Bytes bytes;
};

// Only Epic's HTTPS image CDN hosts are accepted for artwork URLs.
bool IsAllowedEpicImageUrl(std::string_view url);

AssetsResult FetchWindowsAssets(Transport& transport, const ClientConfig& config, std::string_view access_token,
                                const std::atomic<bool>& cancel);

LibraryRecordsResult FetchLibraryRecords(Transport& transport, const ClientConfig& config,
                                         std::string_view access_token, const std::atomic<bool>& cancel);

CatalogResult FetchCatalogItem(Transport& transport, const ClientConfig& config, std::string_view namespace_id,
                               std::string_view catalog_item_id, std::string_view access_token,
                               std::string_view country, std::string_view locale, const std::atomic<bool>& cancel);

CatalogResult ParseCatalogResponse(std::string_view body, std::string_view catalog_item_id);

ManifestLocationResult FetchManifestLocation(Transport& transport, const ClientConfig& config,
                                             std::string_view namespace_id, std::string_view catalog_item_id,
                                             std::string_view app_name, std::string_view access_token,
                                             const std::atomic<bool>& cancel);

// Downloads raw manifest bytes from the first working CDN URL in `location` whose SHA-1 matches `location.sha1`.
DownloadBytesResult DownloadVerifiedManifest(Transport& transport, const ClientConfig& config,
                                             const ManifestLocation& location, const std::atomic<bool>& cancel);

DownloadBytesResult FetchOwnershipToken(Transport& transport, const ClientConfig& config, std::string_view account_id,
                                        std::string_view namespace_id, std::string_view catalog_item_id,
                                        std::string_view access_token, const std::atomic<bool>& cancel);

}  // namespace playden::epic
