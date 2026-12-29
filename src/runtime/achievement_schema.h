// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playden::runtime {

// Metadata for one Steam achievement, fetched from Valve's public
// IPlayerService/GetGameAchievements/v1/ endpoint and cached in the bottle's
// C:\playden\achievements-meta.tsv so Playden can still show the trophy list
// (including hidden-trophy masking and global rarity) offline.
struct AchievementSchemaEntry {
  std::string api_name;
  std::string display_name;
  std::string description;
  std::string icon_url;
  bool hidden = false;
  double global_percent = 50.0;
};

// One entry in Playden's in-app Trophies view (id 0 is the synthetic Platinum
// unlocked when every Steam achievement in the game is earned; ids 1..N mirror
// the game's Steam achievements).
struct SteamTrophyEntry {
  int id = 0;
  char grade = 'B';  // 'P', 'G', 'S', 'B'
  bool hidden = false;
  bool unlocked = false;
  std::int64_t unlock_time = 0;
  double global_percent = -1.0;  // -1 when unknown (e.g. Platinum or legacy cache)
  std::string api_name;
  std::string name;
  std::string detail;
  std::string icon_url;

  bool operator==(const SteamTrophyEntry& other) const {
    return id == other.id && grade == other.grade && hidden == other.hidden &&
           unlocked == other.unlocked && unlock_time == other.unlock_time &&
           global_percent == other.global_percent && api_name == other.api_name &&
           name == other.name && detail == other.detail && icon_url == other.icon_url;
  }
  bool operator!=(const SteamTrophyEntry& other) const { return !(*this == other); }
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

// Parses public Steam Community /stats/appid/<app>/achievements HTML into
// api_name -> unix_unlock_seconds (only unlocked entries are returned).
std::map<std::string, std::int64_t> ParseSteamCommunityUnlocksHtml(std::string_view html);

// Reads offline achievement unlocks written by gbe_fork's achievements.json
// inside the game's Wine prefix, accessed strictly through ManagedDirectory.
std::map<std::string, std::int64_t> ReadOfflineGbeUnlocks(const std::filesystem::path& prefix,
                                                          std::uint32_t app_id);

// Builds the display trophy list (synthetic Platinum at id 0 + every schema
// achievement at ids 1..N) from schema metadata and unlocked timestamps.
// Platinum is marked unlocked only when every achievement in `schema` is unlocked.
std::vector<SteamTrophyEntry> BuildSteamTrophySet(
    const std::vector<AchievementSchemaEntry>& schema,
    const std::map<std::string, std::int64_t>& unlocked_unix_by_api);

// Formats entries as tab-separated lines
// (<api_name>\t<display_name>\t<description>\t<icon_url>\t<hidden>\t<global_percent>\n).
std::string FormatAchievementMetaTsv(const std::vector<AchievementSchemaEntry>& entries);

// Parses achievements-meta.tsv (accepting both 4-column legacy lines and 6-column
// lines that carry hidden and global_percent).
std::vector<AchievementSchemaEntry> ParseAchievementMetaTsv(std::string_view text);

// True when <prefix>/drive_c/playden/achievements-meta.tsv already exists as a regular file.
bool AchievementMetaExists(const std::filesystem::path& prefix);

// Atomically writes <prefix>/drive_c/playden/achievements-meta.tsv through ManagedDirectory.
bool WriteAchievementMeta(const std::filesystem::path& prefix,
                          const std::vector<AchievementSchemaEntry>& entries);

// Loads cached schema metadata from <prefix>/drive_c/playden/achievements-meta.tsv
// merged with offline gbe_fork unlocks, accessed strictly through ManagedDirectory.
std::vector<SteamTrophyEntry> LoadCachedTrophiesForPrefix(const std::filesystem::path& prefix,
                                                          std::uint32_t app_id);

}  // namespace playden::runtime
