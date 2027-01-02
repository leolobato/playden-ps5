// SPDX-License-Identifier: GPL-3.0-or-later
#include "runtime/achievement_schema.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

#define CHECK(cond)                                                                   \
  do {                                                                                \
    if (!(cond)) {                                                                    \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);   \
      std::exit(1);                                                                   \
    }                                                                                 \
  } while (0)

namespace fs = std::filesystem;
using namespace playden::runtime;

namespace {

fs::path FreshTempRoot(const char* tag) {
  const auto base = fs::canonical(fs::temp_directory_path());
  const auto root = base / (std::string("playden-") + tag + "-" + std::to_string(::getpid()));
  std::error_code ec;
  fs::remove_all(root, ec);
  fs::create_directories(root);
  return root;
}

void WriteFile(const fs::path& path, const std::string& content) {
  fs::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary);
  CHECK(out.good());
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
  CHECK(out.good());
}

void TestUrls() {
  CHECK(AchievementSchemaUrl(524220, "") ==
        "https://api.steampowered.com/IPlayerService/GetGameAchievements/v1/?appid=524220&language=english");
  CHECK(AchievementSchemaUrl(524220, "French") ==
        "https://api.steampowered.com/IPlayerService/GetGameAchievements/v1/?appid=524220&language=french");
  CHECK(AchievementSchemaUrl(524220, "brazilian") ==
        "https://api.steampowered.com/IPlayerService/GetGameAchievements/v1/?appid=524220&language=brazilian");
  CHECK(AchievementBadgeUrl(524220, "abc123.jpg") ==
        "https://shared.fastly.steamstatic.com/community_assets/images/apps/524220/abc123.jpg");
  CHECK(AchievementBadgeUrl(524220, "../evil.jpg").empty());
  CHECK(AchievementBadgeUrl(524220, "a/b.jpg").empty());
  CHECK(AchievementBadgeUrl(0, "abc.jpg").empty());
}

void TestSchemaJsonAndCommunityHtml() {
  const std::string body = R"({
    "response": {
      "achievements": [
        {
          "internal_name": "ACH_FIRST",
          "localized_name": "First Step",
          "localized_desc": "Finish the tutorial.",
          "icon": "icon1.jpg",
          "hidden": false,
          "player_percent_unlocked": "42.5"
        },
        {
          "internal_name": "ACH_SECRET",
          "localized_name": "Hidden Boss",
          "localized_desc": "Defeat the secret boss.",
          "icon": "icon2.jpg",
          "hidden": true,
          "player_percent_unlocked": "3.2"
        }
      ]
    }
  })";
  const auto parsed = ParseAchievementSchemaJson(524220, body);
  CHECK(parsed.has_value() && parsed->size() == 2);
  CHECK((*parsed)[0].api_name == "ACH_FIRST");
  CHECK((*parsed)[0].display_name == "First Step");
  CHECK(!(*parsed)[0].hidden);
  CHECK(std::fabs((*parsed)[0].global_percent - 42.5) < 0.01);
  CHECK((*parsed)[1].api_name == "ACH_SECRET");
  CHECK((*parsed)[1].hidden);
  CHECK(std::fabs((*parsed)[1].global_percent - 3.2) < 0.01);

  CHECK(!ParseAchievementSchemaJson(524220, "not json").has_value());
  const auto empty = ParseAchievementSchemaJson(524220, R"({"response":{}})");
  CHECK(empty.has_value() && empty->empty());

  const std::string html =
      "<script id=\"valve-ssr-data\" type=\"application/json\">{\"loaderData\":[\"{"
      "\\\"achievements\\\":{\\\"256\\\":{\\\"internal_key\\\":256,\\\"unlocked\\\":true,\\\"unlock_time\\\":1700001234},"
      "\\\"257\\\":{\\\"internal_key\\\":257,\\\"unlocked\\\":false}},"
      "\\\"groups\\\":[{\\\"achievements\\\":["
      "{\\\"internal_key\\\":256,\\\"api_name\\\":\\\"ACH_FIRST\\\"},"
      "{\\\"internal_key\\\":257,\\\"api_name\\\":\\\"ACH_SECRET\\\"}"
      "]}]}\"]}</script>";
  const auto unlocks = ParseSteamCommunityUnlocksHtml(html);
  CHECK(unlocks.size() == 1);
  CHECK(unlocks.at("ACH_FIRST") == 1700001234);
  CHECK(unlocks.find("ACH_SECRET") == unlocks.end());
}

void TestOfflineGbeUnlocksIgnoresInProgress() {
  const auto root = FreshTempRoot("ach-gbe");
  const auto prefix = root / "prefix";
  const auto json_path =
      prefix / "drive_c" / "users" / "prospero" / "AppData" / "Roaming" / "GSE Saves" / "367520" / "achievements.json";
  WriteFile(json_path, R"({
    "ACH_IN_PROGRESS_BOOL": { "earned": false, "progress": 1, "max_progress": 10, "earned_time": 0 },
    "ACH_IN_PROGRESS_INT":  { "earned": 0, "progress": 1, "max_progress": 1, "earned_time": 0 },
    "ACH_EARNED_BOOL":      { "earned": true, "earned_time": 1700000100 },
    "ACH_EARNED_INT":       { "earned": 1, "earned_time": 1700000200 },
    "ACH_EARNED_NO_TS":     { "earned": true }
  })");

  const auto unlocks = ReadOfflineGbeUnlocks(prefix, 367520);
  CHECK(unlocks.find("ACH_IN_PROGRESS_BOOL") == unlocks.end());
  CHECK(unlocks.find("ACH_IN_PROGRESS_INT") == unlocks.end());
  CHECK(unlocks.at("ACH_EARNED_BOOL") == 1700000100);
  CHECK(unlocks.at("ACH_EARNED_INT") == 1700000200);
  CHECK(unlocks.at("ACH_EARNED_NO_TS") == 1);

  std::error_code ec;
  fs::remove_all(root, ec);
}

void TestPlatinumRequiresAllAchievementsPast127() {
  std::vector<AchievementSchemaEntry> schema;
  std::map<std::string, std::int64_t> unlocks;
  for (int i = 0; i < 137; ++i) {
    AchievementSchemaEntry e;
    e.api_name = "ACH_" + std::to_string(i);
    e.display_name = "Achievement " + std::to_string(i);
    e.global_percent = (i == 0) ? 4.0 : (i == 1 ? 15.0 : 50.0);
    schema.push_back(e);
    if (i < 127) unlocks[e.api_name] = 1700000000 + i;
  }

  // Only the first 127 of 137 are unlocked: all 137 must be listed and Platinum must remain locked.
  const auto partial = BuildSteamTrophySet(schema, unlocks);
  CHECK(partial.size() == 138);
  CHECK(partial[0].id == 0 && partial[0].grade == 'P' && !partial[0].unlocked);
  CHECK(partial[1].grade == 'G' && partial[1].unlocked);
  CHECK(partial[2].grade == 'S' && partial[2].unlocked);
  CHECK(partial[3].grade == 'B' && partial[3].unlocked);
  CHECK(!partial[137].unlocked);

  // Unlock the remaining 10: now Platinum unlocks.
  for (int i = 127; i < 137; ++i) unlocks["ACH_" + std::to_string(i)] = 1700001000 + i;
  const auto full = BuildSteamTrophySet(schema, unlocks);
  CHECK(full.size() == 138);
  CHECK(full[0].unlocked && full[0].unlock_time == 1700001136);
}

void TestManagedCachePreservesHiddenAndRarity() {
  const auto root = FreshTempRoot("ach-cache");
  const auto prefix = root / "prefix";
  fs::create_directories(prefix / "drive_c");

  std::vector<AchievementSchemaEntry> schema;
  schema.push_back({"ACH_VISIBLE", "Visible", "Desc 1",
                    "https://shared.fastly.steamstatic.com/community_assets/images/apps/524220/a.jpg", false, 64.3});
  schema.push_back({"ACH_HIDDEN", "Secret Ending", "True ending",
                    "https://shared.fastly.steamstatic.com/community_assets/images/apps/524220/b.jpg", true, 4.7});

  CHECK(!AchievementMetaExists(prefix));
  CHECK(WriteAchievementMeta(prefix, schema));
  CHECK(AchievementMetaExists(prefix));

  // Add an offline unlock for ACH_VISIBLE only.
  WriteFile(prefix / "drive_c" / "Program Files (x86)" / "Steam" / "userdata" / "0" / "524220" / "achievements.json",
            R"({"ACH_VISIBLE":{"earned":true,"earned_time":1700005000},"ACH_HIDDEN":{"earned":false,"progress":1}})");

  const auto loaded = LoadCachedTrophiesForPrefix(prefix, 524220);
  CHECK(loaded.size() == 3);
  CHECK(!loaded[0].unlocked);
  CHECK(loaded[1].api_name == "ACH_VISIBLE" && !loaded[1].hidden && loaded[1].unlocked && loaded[1].grade == 'B');
  CHECK(std::fabs(loaded[1].global_percent - 64.3) < 0.05);
  CHECK(loaded[2].api_name == "ACH_HIDDEN" && loaded[2].hidden && !loaded[2].unlocked && loaded[2].grade == 'G');
  CHECK(std::fabs(loaded[2].global_percent - 4.7) < 0.05);

  // Legacy 4-column TSV still parses without crashing.
  const auto legacy = ParseAchievementMetaTsv("A1\tName 1\tDesc 1\thttps://example/a.jpg\n");
  CHECK(legacy.size() == 1 && legacy[0].api_name == "A1" && !legacy[0].hidden);

  // Symlinked drive_c is refused by ManagedDirectory.
  const auto link_prefix = root / "link_prefix";
  fs::create_directories(link_prefix);
  fs::create_directory_symlink(prefix / "drive_c", link_prefix / "drive_c");
  CHECK(!WriteAchievementMeta(link_prefix, schema));
  CHECK(LoadCachedTrophiesForPrefix(link_prefix, 524220).empty());

  std::error_code ec;
  fs::remove_all(root, ec);
}

}  // namespace

int main() {
  TestUrls();
  TestSchemaJsonAndCommunityHtml();
  TestOfflineGbeUnlocksIgnoresInProgress();
  TestPlatinumRequiresAllAchievementsPast127();
  TestManagedCachePreservesHiddenAndRarity();
  std::printf("runtime_achievement_schema_test passed\n");
  return 0;
}
