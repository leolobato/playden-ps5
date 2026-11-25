// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Epic Games Store client identities, User-Agent and hosts, in one place.
//
// The launcher and Switch console client pairs are public protocol constants (EPIC_PROTOCOL.md §1a/1b). With a
// sign-in code or refresh token they request account credentials, so neither IDs nor secrets ever go into logs.
// Playden can also merge an optional override from its own remote JSON (builds.playden.club/epic-config.json) so a
// rotated client ID or launcher User-Agent does not require a new Playden release.

#include <string>
#include <string_view>

namespace playden::epic {

struct ClientCredentials {
  std::string id;
  std::string secret;

  void Wipe();
};

struct ClientConfig {
  ClientCredentials launcher;
  ClientCredentials device_code;
  ClientCredentials fallback_device_code;
  std::string egl_version;
  std::string account_host;
  std::string launcher_host;
  std::string library_host;
  std::string catalog_host;
  std::string ecommerce_host;
  std::string store_host;  // the store's GraphQL endpoint (store content, collections)
  std::string remote_config_url;

  static ClientConfig Default();
  std::string UserAgent() const;
  // The store's GraphQL host answers the launcher's own name and sends "UELauncher/…" to a captcha page.
  std::string StoreUserAgent() const;
  void Wipe();
};

inline constexpr char kDefaultLauncherClientId[] = "34a02cf8f4414e29b15921876da36f9a";
inline constexpr char kDefaultLauncherClientSecret[] = "daafbccc737745039dffe53d94fc76cf";
inline constexpr char kDefaultDeviceClientId[] = "98f7e42c2e3a4f86a74eb43fbb41ed39";
inline constexpr char kDefaultDeviceClientSecret[] = "0a2449a2-001a-451e-afec-3e812901c4d7";
inline constexpr char kFallbackDeviceClientId[] = "5229dcd3ac3845208b496649092f251b";
inline constexpr char kFallbackDeviceClientSecret[] = "e3bd2d3e-bf8c-4857-9e7d-f3d947d220c7";
inline constexpr char kDefaultEglVersion[] = "15.18.2-29993784+++Portal+Release-Live";

inline constexpr char kAccountHost[] = "account-public-service-prod03.ol.epicgames.com";
inline constexpr char kLauncherHost[] = "launcher-public-service-prod06.ol.epicgames.com";
inline constexpr char kLibraryHost[] = "library-service.live.use1a.on.epicgames.com";
inline constexpr char kCatalogHost[] = "catalog-public-service-prod06.ol.epicgames.com";
inline constexpr char kEcommerceHost[] = "ecommerceintegration-public-service-ecomprod02.ol.epicgames.com";
inline constexpr char kStoreHost[] = "launcher.store.epicgames.com";
inline constexpr char kRemoteConfigUrl[] = "https://builds.playden.club/epic-config.json";

// Public EOS Overlay app, usable with an anonymous launcher client_credentials token for live/fixture checks.
inline constexpr char kEosOverlayNamespace[] = "302e5ede476149b1bc3e4fe6ae45e50e";
inline constexpr char kEosOverlayCatalogItemId[] = "cc15684f44d849e89e9bf4cec0508b68";
inline constexpr char kEosOverlayAppName[] = "98bc04bc842e4906993fd6d6644ffb8d";

// Parses format 1 of epic-config.json and merges any valid fields onto `config`. Returns false on malformed JSON,
// unsupported format, or invalid credential/version strings (leaving `config` untouched).
bool MergeClientConfigOverride(std::string_view json_text, ClientConfig* config);

}  // namespace playden::epic
