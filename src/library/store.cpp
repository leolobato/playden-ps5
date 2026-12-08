#include "library/store.h"

#include <charconv>
#include <system_error>
#include <utility>

namespace playden {
namespace {

constexpr StoreTraits kSteamTraits{Store::kSteam, "steam", "Steam", true, true, true};
constexpr StoreTraits kGogTraits{Store::kGog, "gog", "GOG", true, false, true};
constexpr StoreTraits kEpicTraits{Store::kEpic, "epic", "Epic", true, false, true};
constexpr StoreTraits kLocalTraits{Store::kLocal, "local", "Imported", false, false, false};
constexpr StoreTraits kEaTraits{Store::kEa, "ea", "EA", true, false, true};

constexpr std::string_view kLocalPrefix = "local-";
constexpr std::string_view kGogPrefix = "gog-";
constexpr std::string_view kEpicPrefix = "epic-";
constexpr std::string_view kEaPrefix = "ea-";
// Keys fit in 48 bytes, like every store's ("ea-" and the value).
constexpr std::size_t kMaxEaValue = 45;

std::optional<std::uint32_t> ParseSteamValue(std::string_view text) {
  if (text.empty() || text.front() == '0') return std::nullopt;
  std::uint32_t value = 0;
  const auto* end = text.data() + text.size();
  const auto result = std::from_chars(text.data(), end, value);
  if (result.ec != std::errc{} || result.ptr != end || value == 0) return std::nullopt;
  return value;
}

bool IsLowerHex(char character) {
  return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f');
}

// 8-4-4-4-12 lower-case hex.
bool IsLocalValue(std::string_view text) {
  if (text.size() != 36) return false;
  for (std::size_t index = 0; index < text.size(); ++index) {
    const bool dash = index == 8 || index == 13 || index == 18 || index == 23;
    if (dash ? text[index] != '-' : !IsLowerHex(text[index])) return false;
  }
  return true;
}

}  // namespace

const StoreTraits& Traits(Store store) {
  switch (store) {
    case Store::kSteam: return kSteamTraits;
    case Store::kGog: return kGogTraits;
    case Store::kEpic: return kEpicTraits;
    case Store::kLocal: return kLocalTraits;
    case Store::kEa: return kEaTraits;
  }
  return kSteamTraits;
}

std::optional<std::uint64_t> ParseGogValue(std::string_view text) {
  if (text.empty() || text.size() > 20 || text.front() < '1' || text.front() > '9') return std::nullopt;
  std::uint64_t value = 0;
  const auto* end = text.data() + text.size();
  const auto result = std::from_chars(text.data(), end, value);
  if (result.ec != std::errc{} || result.ptr != end || value == 0) return std::nullopt;
  return value;
}

bool IsEpicValue(std::string_view text) {
  if (text.size() != 32) return false;
  for (const char character : text)
    if (!IsLowerHex(character)) return false;
  return true;
}

bool IsEaValue(std::string_view text) {
  if (text.empty() || text.size() > kMaxEaValue || text.front() == '-' || text.back() == '-') return false;
  char previous = 0;
  for (const char character : text) {
    const bool alnum = (character >= 'a' && character <= 'z') || (character >= '0' && character <= '9');
    if (!alnum && (character != '-' || previous == '-')) return false;
    previous = character;
  }
  return true;
}

std::optional<std::string> EaValueFromContentId(std::string_view content_id) {
  std::string value(content_id);
  for (auto& character : value) {
    if (character >= 'A' && character <= 'Z') character = static_cast<char>(character - 'A' + 'a');
    else if (character == '_') character = '-';
  }
  if (!IsEaValue(value)) return std::nullopt;
  return value;
}

std::optional<Store> ParseStoreKey(std::string_view key) {
  if (key == kLocalTraits.key) return Store::kLocal;
  if (key == kGogTraits.key) return Store::kGog;
  if (key == kEpicTraits.key) return Store::kEpic;
  if (key == kEaTraits.key) return Store::kEa;
  return std::nullopt;
}

bool IsUnknownStoreKey(std::string_view key) {
  if (key.size() > 64) return false;
  const auto dash = key.find('-');
  if (dash == std::string_view::npos || dash == 0 || dash > 16 || dash + 1 == key.size()) return false;
  const auto prefix = key.substr(0, dash);
  if (prefix.front() < 'a' || prefix.front() > 'z') return false;
  for (const char character : prefix)
    if (!((character >= 'a' && character <= 'z') || (character >= '0' && character <= '9'))) return false;
  if (prefix == kLocalTraits.key || prefix == kGogTraits.key || prefix == kEpicTraits.key ||
      prefix == kEaTraits.key || prefix == kSteamTraits.key)
    return false;
  for (const char character : key.substr(dash + 1))
    if (!((character >= 'a' && character <= 'z') || (character >= '0' && character <= '9') || character == '.' ||
          character == '_' || character == '-'))
      return false;
  return true;
}

bool GameId::valid() const {
  switch (store) {
    case Store::kSteam: return ParseSteamValue(value).has_value();
    case Store::kGog: return ParseGogValue(value).has_value();
    case Store::kEpic: return IsEpicValue(value);
    case Store::kLocal: return IsLocalValue(value);
    case Store::kEa: return IsEaValue(value);
  }
  return false;
}

std::optional<std::uint32_t> GameId::steam_app() const {
  if (store != Store::kSteam) return std::nullopt;
  return ParseSteamValue(value);
}

GameId GameId::Steam(std::uint32_t app) {
  if (app == 0) return {};
  return {Store::kSteam, std::to_string(app)};
}

std::optional<std::uint64_t> GameId::gog_product() const {
  if (store != Store::kGog) return std::nullopt;
  return ParseGogValue(value);
}

GameId GameId::Gog(std::uint64_t product) {
  if (product == 0) return {};
  return {Store::kGog, std::to_string(product)};
}

GameId GameId::Epic(std::string catalog_item_id) {
  if (!IsEpicValue(catalog_item_id)) return {};
  return {Store::kEpic, std::move(catalog_item_id)};
}

GameId GameId::Ea(std::string value) {
  if (!IsEaValue(value)) return {};
  return {Store::kEa, std::move(value)};
}

GameId GameId::Local(std::string uuid) { return {Store::kLocal, std::move(uuid)}; }

bool operator==(const GameId& left, const GameId& right) {
  return left.store == right.store && left.value == right.value;
}

bool operator!=(const GameId& left, const GameId& right) { return !(left == right); }

bool operator<(const GameId& left, const GameId& right) {
  if (left.store != right.store) return left.store < right.store;
  // Canonical decimals: the shorter number is the smaller one.
  if ((left.store == Store::kSteam || left.store == Store::kGog) && left.value.size() != right.value.size())
    return left.value.size() < right.value.size();
  return left.value < right.value;
}

std::string ToKey(const GameId& id) {
  if (id.store == Store::kLocal) return std::string(kLocalPrefix) + id.value;
  if (id.store == Store::kGog) return std::string(kGogPrefix) + id.value;
  if (id.store == Store::kEpic) return std::string(kEpicPrefix) + id.value;
  if (id.store == Store::kEa) return std::string(kEaPrefix) + id.value;
  return id.value;
}

std::optional<GameId> ParseKey(std::string_view key) {
  if (key.substr(0, kLocalPrefix.size()) == kLocalPrefix) {
    const auto value = key.substr(kLocalPrefix.size());
    if (!IsLocalValue(value)) return std::nullopt;
    return GameId::Local(std::string(value));
  }
  if (key.substr(0, kGogPrefix.size()) == kGogPrefix) {
    const auto product = ParseGogValue(key.substr(kGogPrefix.size()));
    if (!product) return std::nullopt;
    return GameId::Gog(*product);
  }
  if (key.substr(0, kEpicPrefix.size()) == kEpicPrefix) {
    const auto value = key.substr(kEpicPrefix.size());
    if (!IsEpicValue(value)) return std::nullopt;
    return GameId::Epic(std::string(value));
  }
  if (key.substr(0, kEaPrefix.size()) == kEaPrefix) {
    const auto value = key.substr(kEaPrefix.size());
    if (!IsEaValue(value)) return std::nullopt;
    return GameId::Ea(std::string(value));
  }
  if (const auto app = ParseSteamValue(key)) return GameId::Steam(*app);
  return std::nullopt;
}

std::string ToInstallId(const GameId& id) {
  if (id.store == Store::kSteam) return "steam-" + id.value;
  return ToKey(id);
}

std::optional<GameId> ParseInstallId(std::string_view install_id) {
  constexpr std::string_view kSteamPrefix = "steam-";
  if (install_id.substr(0, kSteamPrefix.size()) == kSteamPrefix) {
    const auto app = ParseSteamValue(install_id.substr(kSteamPrefix.size()));
    if (!app) return std::nullopt;
    return GameId::Steam(*app);
  }
  if (install_id.substr(0, kLocalPrefix.size()) == kLocalPrefix ||
      install_id.substr(0, kGogPrefix.size()) == kGogPrefix ||
      install_id.substr(0, kEpicPrefix.size()) == kEpicPrefix ||
      install_id.substr(0, kEaPrefix.size()) == kEaPrefix)
    return ParseKey(install_id);
  return std::nullopt;
}

std::string GeneratedRecipeId(const GameId& id) { return ToInstallId(id) + "-auto"; }

std::string ProfileId(const GameId& id) { return "playden-" + ToInstallId(id); }

std::string UnnamedGameTitle(const GameId& id) {
  if (id.store == Store::kSteam) return "Steam app " + ToKey(id);
  return std::string(Traits(id.store).name) + " game";
}

}  // namespace playden
