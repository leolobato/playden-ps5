// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playden::runtime {

// Metadata for one Steam achievement, fetched from Valve's public
// IPlayerService/GetGameAchievements/v1/ endpoint and cached in the bottle's
// C:\playden\achievements-meta.tsv so Offline mode (gbe_fork) can display
// official PS5 trophy notifications with real names, descriptions and badges.
struct AchievementSchemaEntry {
  std::string api_name;
  std::string display_name;
  std::string description;
  std::string icon_url;
  bool hidden = false;
  double global_percent = 50.0;
};

inline constexpr const char* kAchievementMetaFile = "achievements-meta.tsv";

// Public Steam Web API URL for a game's localized achievement schema (no API key required).
std::string AchievementSchemaUrl(std::uint32_t app_id, std::string_view language);

// Public Steam CDN URL for an achievement badge filename (empty when filename is invalid).
std::string AchievementBadgeUrl(std::uint32_t app_id, std::string_view icon_filename);

// Parses the JSON body of IPlayerService/GetGameAchievements/v1/. Returns nullopt on
// malformed JSON, or an empty vector when the game has no achievements.
std::optional<std::vector<AchievementSchemaEntry>> ParseAchievementSchemaJson(std::uint32_t app_id,
                                                                              std::string_view body);

// Formats entries as tab-separated lines (<api_name>\t<display_name>\t<description>\t<icon_url>\n),
// the exact format read by prospero-win's offline gbe_fork achievement watcher.
std::string FormatAchievementMetaTsv(const std::vector<AchievementSchemaEntry>& entries);

// True when <prefix>/drive_c/playden/achievements-meta.tsv already exists as a regular file.
bool AchievementMetaExists(const std::filesystem::path& prefix);

// Atomically writes <prefix>/drive_c/playden/achievements-meta.tsv through ManagedDirectory.
bool WriteAchievementMeta(const std::filesystem::path& prefix,
                          const std::vector<AchievementSchemaEntry>& entries);

}  // namespace playden::runtime
