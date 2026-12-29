// SPDX-License-Identifier: GPL-3.0-or-later
#include "runtime/achievement_schema.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include <unistd.h>

namespace {

using namespace playden::runtime;

void TestUrls() {
  assert(AchievementSchemaUrl(620, "brazilian") ==
         "https://api.steampowered.com/IPlayerService/GetGameAchievements/v1/?appid=620&language=brazilian");
  assert(AchievementSchemaUrl(620, "PT_BR!") ==
         "https://api.steampowered.com/IPlayerService/GetGameAchievements/v1/?appid=620&language=pt_br");
  assert(AchievementSchemaUrl(620, "") ==
         "https://api.steampowered.com/IPlayerService/GetGameAchievements/v1/?appid=620&language=english");

  assert(AchievementBadgeUrl(620, "SURVIVE_CONTAINER_RIDE.jpg") ==
         "https://shared.fastly.steamstatic.com/community_assets/images/apps/620/SURVIVE_CONTAINER_RIDE.jpg");
  assert(AchievementBadgeUrl(620, "../evil.jpg").empty());
  assert(AchievementBadgeUrl(620, "a/b.jpg").empty());
  assert(AchievementBadgeUrl(620, "").empty());
}

void TestParseAndFormat() {
  const std::string json =
      R"({"response":{"achievements":[)"
      R"({"internal_name":"ACH.SURVIVE","localized_name":"Wake Up Call","localized_desc":"Survive\tthe\noverride","icon":"SURVIVE.jpg","hidden":false,"player_percent_unlocked":"73.9"},)"
      R"({"internal_name":"ACH.UTF8","localized_name":"Caf\u00e9","localized_desc":"Hidden","icon":"CAFE.jpg","hidden":true})"
      R"(]}})";
  const auto parsed = ParseAchievementSchemaJson(620, json);
  assert(parsed.has_value() && parsed->size() == 2);
  assert((*parsed)[0].api_name == "ACH.SURVIVE");
  assert((*parsed)[0].display_name == "Wake Up Call");
  assert((*parsed)[0].icon_url == "https://shared.fastly.steamstatic.com/community_assets/images/apps/620/SURVIVE.jpg");
  assert(!(*parsed)[0].hidden);
  assert((*parsed)[1].display_name == "Caf\xc3\xa9");
  assert((*parsed)[1].hidden);

  const std::string tsv = FormatAchievementMetaTsv(*parsed);
  assert(tsv ==
         "ACH.SURVIVE\tWake Up Call\tSurvive the override\thttps://shared.fastly.steamstatic.com/community_assets/images/apps/620/SURVIVE.jpg\n"
         "ACH.UTF8\tCaf\xc3\xa9\tHidden\thttps://shared.fastly.steamstatic.com/community_assets/images/apps/620/CAFE.jpg\n");

  // Empty response (game with no achievements) succeeds with 0 entries.
  const auto empty = ParseAchievementSchemaJson(620, R"({"response":{}})");
  assert(empty.has_value() && empty->empty());

  // Malformed JSON is rejected.
  assert(!ParseAchievementSchemaJson(620, "not json").has_value());
  assert(!ParseAchievementSchemaJson(620, R"({"other":1})").has_value());
}

void TestWriteMeta() {
  char tmpl[] = "/tmp/playden-ach-schema-XXXXXX";
  char* dir = ::mkdtemp(tmpl);
  assert(dir != nullptr);
  const std::filesystem::path prefix(dir);
  std::filesystem::create_directories(prefix / "drive_c");

  assert(!AchievementMetaExists(prefix));
  std::vector<AchievementSchemaEntry> entries = {
      {"ACH_1", "First Trophy", "Beat level 1",
       "https://shared.fastly.steamstatic.com/community_assets/images/apps/620/1.jpg", false},
  };
  assert(WriteAchievementMeta(prefix, entries));
  assert(AchievementMetaExists(prefix));

  std::ifstream in(prefix / "drive_c/playden/achievements-meta.tsv");
  std::ostringstream ss;
  ss << in.rdbuf();
  assert(ss.str() ==
         "ACH_1\tFirst Trophy\tBeat level 1\thttps://shared.fastly.steamstatic.com/community_assets/images/apps/620/1.jpg\n");

  std::filesystem::remove_all(prefix);
}

}  // namespace

int main() {
  TestUrls();
  TestParseAndFormat();
  TestWriteMeta();
  std::puts("runtime_achievement_schema_test: ok");
  return 0;
}
