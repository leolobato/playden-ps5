// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/client_config.h"

#include "platform/secret.h"
#include "steam/backend/json.h"

namespace playden::epic {
namespace {

namespace json = steam::json;

constexpr std::size_t kMaxConfigJsonBytes = 16 * 1024;
constexpr std::size_t kMaxFieldBytes = 128;

bool ValidTokenField(std::string_view text) {
  if (text.empty() || text.size() > kMaxFieldBytes) return false;
  for (const char c : text) {
    if (c <= ' ' || c > '~' || c == ':') return false;
  }
  return true;
}

bool ValidVersionField(std::string_view text) {
  if (text.empty() || text.size() > kMaxFieldBytes) return false;
  for (const char c : text) {
    if (c < ' ' || c > '~') return false;
  }
  return true;
}

bool ReadOptionalString(const json::Value& root, std::string_view key, bool (*valid)(std::string_view),
                        std::string* out, bool* present) {
  *present = false;
  const auto* field = root.Find(key);
  if (!field || field->is_null()) return true;
  if (!field->is_string() || !valid(field->text())) return false;
  *out = field->text();
  *present = true;
  return true;
}

}  // namespace

void ClientCredentials::Wipe() {
  platform::ZeroizeSecret(id);
  platform::ZeroizeSecret(secret);
}

ClientConfig ClientConfig::Default() {
  ClientConfig config;
  config.launcher = {kDefaultLauncherClientId, kDefaultLauncherClientSecret};
  config.device_code = {kDefaultDeviceClientId, kDefaultDeviceClientSecret};
  config.fallback_device_code = {kFallbackDeviceClientId, kFallbackDeviceClientSecret};
  config.egl_version = kDefaultEglVersion;
  config.account_host = kAccountHost;
  config.launcher_host = kLauncherHost;
  config.library_host = kLibraryHost;
  config.catalog_host = kCatalogHost;
  config.ecommerce_host = kEcommerceHost;
  config.store_host = kStoreHost;
  config.remote_config_url = kRemoteConfigUrl;
  return config;
}

std::string ClientConfig::UserAgent() const {
  return "UELauncher/" + (egl_version.empty() ? std::string(kDefaultEglVersion) : egl_version) +
         " Windows/10.0.19041.1.256.64bit";
}

std::string ClientConfig::StoreUserAgent() const {
  return "EpicGamesLauncher/" + (egl_version.empty() ? std::string(kDefaultEglVersion) : egl_version) +
         " Windows/10.0.19041.1.256.64bit";
}

void ClientConfig::Wipe() {
  launcher.Wipe();
  device_code.Wipe();
  fallback_device_code.Wipe();
}

bool MergeClientConfigOverride(std::string_view json_text, ClientConfig* config) {
  if (!config || json_text.empty() || json_text.size() > kMaxConfigJsonBytes) return false;
  json::Limits limits;
  limits.max_bytes = kMaxConfigJsonBytes;
  limits.max_values = 64;
  limits.max_string_bytes = kMaxFieldBytes * 2;
  const auto parsed = json::Parse(json_text, limits);
  if (!parsed || !parsed->is_object()) return false;

  const auto* format = parsed->Find("format");
  if (!format || !format->is_number()) return false;
  const auto format_num = format->AsUint64();
  if (!format_num || *format_num != 1) return false;

  std::string egl_version;
  std::string launcher_id, launcher_secret;
  std::string device_id, device_secret;
  bool has_version = false, has_lid = false, has_lsec = false, has_did = false, has_dsec = false;

  if (!ReadOptionalString(*parsed, "egl_version", ValidVersionField, &egl_version, &has_version) ||
      !ReadOptionalString(*parsed, "launcher_client_id", ValidTokenField, &launcher_id, &has_lid) ||
      !ReadOptionalString(*parsed, "launcher_client_secret", ValidTokenField, &launcher_secret, &has_lsec) ||
      !ReadOptionalString(*parsed, "device_client_id", ValidTokenField, &device_id, &has_did) ||
      !ReadOptionalString(*parsed, "device_client_secret", ValidTokenField, &device_secret, &has_dsec)) {
    platform::ZeroizeSecret(launcher_secret);
    platform::ZeroizeSecret(device_secret);
    return false;
  }

  // A rotated client needs both halves of the Basic pair together.
  if (has_lid != has_lsec || has_did != has_dsec) {
    platform::ZeroizeSecret(launcher_secret);
    platform::ZeroizeSecret(device_secret);
    return false;
  }

  if (has_version) config->egl_version = std::move(egl_version);
  if (has_lid) {
    config->launcher.Wipe();
    config->launcher = {std::move(launcher_id), std::move(launcher_secret)};
  }
  if (has_did) {
    config->device_code.Wipe();
    config->device_code = {std::move(device_id), std::move(device_secret)};
  }
  return true;
}

}  // namespace playden::epic
