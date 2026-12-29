// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "runtime/achievement_schema.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playden::runtime {

struct Ps5TrophyEntry {
  int id = 0;                 // 0 = Platinum, 1..N = Steam achievements
  char grade = 'B';           // 'P', 'G', 'S', 'B'
  bool hidden = false;
  bool unlocked = false;
  std::int64_t unlock_time = 0;  // Unix seconds (0 if locked)
  double global_percent = -1.0;  // 0..100 Steam global rarity, <0 if unknown/platinum
  std::string api_name;
  std::string name;
  std::string detail;
  std::string icon_url;
};

struct Ps5T2pdIdentity {
  std::array<std::uint8_t, 8> account_id{};
  std::array<std::uint8_t, 4> user_id{};
  std::array<std::uint8_t, 16> unk_id{};
  std::array<std::uint8_t, 160> sec3_blob{};
};

inline constexpr const char* kTrophySyncTsvFile = "trophy-sync.tsv";

// Deterministic NPWR ID in the reserved 90000..99999 range for a Steam App ID.
std::string NpwrIdForSteamApp(std::uint32_t app_id);

// Builds a PS5 trophy list (0000 = Platinum + 0001..NNNN = Steam achievements).
// unlocked_unix_by_api maps Steam api_name -> Unix unlock timestamp (>0).
std::vector<Ps5TrophyEntry> BuildPs5TrophySet(
    const std::vector<AchievementSchemaEntry>& schema,
    const std::map<std::string, std::int64_t>& unlocked_unix_by_api);

// Extracts account_id/user_id/template bytes from an existing console TRPTITLE.DAT.
std::optional<Ps5T2pdIdentity> ExtractT2pdIdentity(const std::vector<std::uint8_t>& trptitle_dat);

// Extracts currently unlocked trophy IDs -> Unix timestamps from a console TRPTITLE.DAT.
std::map<int, std::int64_t> ExtractEarnedFromTrpTitleDat(const std::vector<std::uint8_t>& trptitle_dat);

// Parses Steam Community SSR achievements HTML (<script id="valve-ssr-data">) into
// unlocked api_name -> Unix timestamp.
std::map<std::string, std::int64_t> ParseSteamCommunityUnlocksHtml(std::string_view html);

// Reads offline gbe_fork achievements.json in a game prefix into api_name -> Unix timestamp.
std::map<std::string, std::int64_t> ReadOfflineGbeUnlocks(const std::filesystem::path& prefix,
                                                          std::uint32_t app_id);

// Builds an unencrypted PS5 NpTrophy v2 TROPHY.UCP archive with valid SHA-1.
// game_icon_png is used for icon0_en-US.png and as fallback for missing badge PNGs.
std::vector<std::uint8_t> BuildTrophyUcp(
    std::string_view npwr_id,
    std::string_view game_name,
    const std::vector<Ps5TrophyEntry>& trophies,
    const std::vector<std::uint8_t>& game_icon_png,
    const std::map<int, std::vector<std::uint8_t>>& badge_pngs,
    std::array<std::uint8_t, 20>* out_sha1 = nullptr);

// Builds a valid PS5 TRPTITLE.DAT (T2PD/T2TD with per-0x400-block SHA-256).
std::vector<std::uint8_t> BuildTrpTitleDat(
    std::string_view npwr_id,
    const std::array<std::uint8_t, 20>& ucp_sha1,
    const std::vector<Ps5TrophyEntry>& trophies,
    const Ps5T2pdIdentity& identity,
    std::int64_t now_unix_seconds = 0);

// Verifies magic, framing and every 0x400-byte block SHA-256 of a TRPTITLE.DAT.
bool VerifyTrpTitleDat(const std::vector<std::uint8_t>& data);

// Formats trophy-sync.tsv consumed by prospero-win (in-game L3+R3 viewer + live TRPTITLE.DAT updater).
std::string FormatTrophySyncTsv(std::string_view npwr_id,
                                std::string_view user_uid,
                                const std::vector<Ps5TrophyEntry>& trophies);

// Atomically writes <prefix>/drive_c/playden/trophy-sync.tsv through ManagedDirectory.
bool WriteTrophySyncTsv(const std::filesystem::path& prefix,
                        std::string_view npwr_id,
                        std::string_view user_uid,
                        const std::vector<Ps5TrophyEntry>& trophies);

// Updates a local SQLite trophy_tracker.db with the game's title, record and id_binding.
bool UpdateTrophyTrackerDb(const std::filesystem::path& db_path,
                           std::string_view npwr_id,
                           std::string_view title_id,
                           std::string_view game_name,
                           const std::vector<Ps5TrophyEntry>& trophies,
                           std::int64_t now_unix_seconds = 0);

struct Ps5TrophySyncRequest {
  std::uint32_t app_id = 0;
  std::string title_id;
  std::string game_name;
  std::filesystem::path prefix;
  std::filesystem::path title_icon_png_path;
  std::vector<AchievementSchemaEntry> schema;
  std::map<std::string, std::int64_t> unlocked_unix_by_api;
  std::string ftp_host = "127.0.0.1";
  std::uint16_t ftp_port = 2121;
  // Optional badge downloader (returns raw PNG/JPG bytes for an icon URL).
  std::function<std::optional<std::vector<std::uint8_t>>(const std::string& url)> fetch_bytes;
  bool force_rebuild_ucp = false;
  std::int64_t now_unix_seconds = 0;
};

struct Ps5TrophySyncResult {
  bool tsv_written = false;
  bool console_synced = false;
  std::string npwr_id;
  std::string user_uid;
  std::string detail;
  std::vector<Ps5TrophyEntry> trophies;
};

// Offline fallback: reconstructs a game's trophy list from cached trophy-sync.tsv,
// achievements-meta.tsv, and offline gbe_fork achievements.json in its prefix.
std::vector<Ps5TrophyEntry> LoadCachedTrophiesForPrefix(const std::filesystem::path& prefix,
                                                        std::uint32_t app_id);

// Synchronizes a Steam game's trophy list to trophy-sync.tsv and (when the console's
// local trophy2 store is reachable directly or via loopback FTP 127.0.0.1:2121) to
// /user/trophy2/nobackup/conf/<NPWR>/TROPHY.UCP, TRPTITLE.DAT and trophy_tracker.db.
Ps5TrophySyncResult SyncSteamGameToPs5(const Ps5TrophySyncRequest& request);

}  // namespace playden::runtime
