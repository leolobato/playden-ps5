// SPDX-License-Identifier: GPL-3.0-or-later
#include "runtime/ps5_trophy_sync.h"

#include <sqlite3.h>

#include <cassert>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <unistd.h>

namespace {

using namespace playden::runtime;

std::filesystem::path MakeTempDir(const char* name) {
  auto dir = std::filesystem::temp_directory_path() / (std::string(name) + "-" + std::to_string(getpid()));
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir / "drive_c", ec);
  return dir;
}

void TestNpwrId() {
  const auto a = NpwrIdForSteamApp(524220);
  const auto b = NpwrIdForSteamApp(774361);
  assert(a.size() == 12);
  assert(a.rfind("NPWR9", 0) == 0);
  assert(a.substr(9) == "_00");
  assert(a == NpwrIdForSteamApp(524220));
  assert(a != b);
}

void TestUcpAndTrpTitleRoundTrip() {
  std::vector<AchievementSchemaEntry> schema = {
      {"ACH_RARE", "Rare Gold", "Very rare", "", false, 3.2},
      {"ACH_MID", "Mid Silver", "Medium", "", true, 15.0},
      {"ACH_COMMON", "Common Bronze", "Easy", "", false, 65.0},
  };
  std::map<std::string, std::int64_t> unlocks = {
      {"ACH_COMMON", 1798500000},
  };
  const auto trophies = BuildPs5TrophySet(schema, unlocks);
  assert(trophies.size() == 4);
  assert(trophies[0].grade == 'P' && !trophies[0].unlocked);
  assert(trophies[1].grade == 'G' && !trophies[1].unlocked);
  assert(trophies[2].grade == 'S' && trophies[2].hidden);
  assert(trophies[3].grade == 'B' && trophies[3].unlocked && trophies[3].unlock_time == 1798500000);

  const std::vector<std::uint8_t> fake_png = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a, 0, 0, 0, 0};
  std::array<std::uint8_t, 20> ucp_sha1{};
  const auto npwr = NpwrIdForSteamApp(774361);
  const auto ucp = BuildTrophyUcp(npwr, "Blasphemous", trophies, fake_png, {}, &ucp_sha1);
  assert(ucp.size() > 0x60);
  assert(ucp[0] == 0xB2 && ucp[1] == 0x28 && ucp[2] == 0xC6 && ucp[3] == 0x0A);
  assert(std::memcmp(ucp.data() + 0x1C, ucp_sha1.data(), 20) == 0);

  Ps5T2pdIdentity id{};
  id.account_id = {0x06, 0x66, 0x54, 0x1E, 0xEC, 0xA7, 0x53, 0xB3};
  id.user_id = {0x16, 0x33, 0x6F, 0x54};
  const auto dat = BuildTrpTitleDat(npwr, ucp_sha1, trophies, id, 1798500500);
  assert(VerifyTrpTitleDat(dat));

  const auto extracted = ExtractT2pdIdentity(dat);
  assert(extracted.has_value());
  assert(extracted->account_id == id.account_id);
  assert(extracted->user_id == id.user_id);

  // Flipping one bit must invalidate VerifyTrpTitleDat.
  auto bad = dat;
  bad[0x40 + 5] ^= 0x01;
  assert(!VerifyTrpTitleDat(bad));

  // ExtractEarnedFromTrpTitleDat must read back trophy 3's exact unlock timestamp.
  const auto earned = ExtractEarnedFromTrpTitleDat(dat);
  assert(earned.size() == 1 && earned.at(3) == 1798500000);
}

void TestSteamAndOfflineUnlockParsers() {
  const std::string html =
      R"(<script type="application/json" id="valve-ssr-data">{"renderContext":{"queryData":"{\"queries\":[{\"state\":{\"data\":{\"achievements\":{\"256\":{\"internal_key\":256,\"unlocked\":true,\"unlock_time\":1769039747},\"257\":{\"internal_key\":257,\"unlocked\":false,\"unlock_time\":0}}}}},{\"state\":{\"data\":{\"groups\":[{\"achievements\":[{\"internal_key\":256,\"api_name\":\"ACH_A\"},{\"internal_key\":257,\"api_name\":\"ACH_B\"}]}]}}}]}"}}</script>)";
  const auto online = ParseSteamCommunityUnlocksHtml(html);
  assert(online.size() == 1 && online.at("ACH_A") == 1769039747);

  const auto dir = MakeTempDir("playden-ps5-gbe-unlocks");
  const auto gbe_dir = dir / "drive_c" / "Program Files (x86)" / "Steam" / "userdata" / "0" / "774361";
  std::filesystem::create_directories(gbe_dir);
  {
    std::ofstream out(gbe_dir / "achievements.json");
    out << R"({"ACH_1":{"earned":true,"earned_time":1798500999},"ACH_2":{"earned":false,"earned_time":0}})";
  }
  const auto offline = ReadOfflineGbeUnlocks(dir, 774361);
  assert(offline.size() == 1 && offline.at("ACH_1") == 1798500999);
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

void TestTsvAndTrackerDb() {
  const auto dir = MakeTempDir("playden-ps5-trophy-sync");
  std::vector<AchievementSchemaEntry> schema = {
      {"ACH_ONE", "First Step", "Begin", "", false, 80.0},
      {"ACH_TWO", "Master", "Finish", "", false, 5.0},
  };
  const auto trophies = BuildPs5TrophySet(schema, {{"ACH_ONE", 1798500000}, {"ACH_TWO", 1798500100}});
  assert(trophies[0].unlocked);  // 100% auto-unlocks Platinum

  const auto npwr = NpwrIdForSteamApp(774361);
  assert(WriteTrophySyncTsv(dir, npwr, "16336f54", trophies));
  std::ifstream in(dir / "drive_c" / "playden" / kTrophySyncTsvFile);
  std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  assert(content.find("#npwr=" + npwr + "\tuid=16336f54\n") == 0);
  assert(content.find("0\t__PLATINUM__\tP\t1\tAll Achievements\n") != std::string::npos);

  const auto db_path = dir / "trophy_tracker.db";
  sqlite3* db = nullptr;
  assert(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK);
  const char* init_sql =
      "CREATE TABLE titles (titleid TEXT PRIMARY KEY, platform_set INTEGER NOT NULL, platinum_num INTEGER NOT NULL, "
      "gold_num INTEGER NOT NULL, silver_num INTEGER NOT NULL, bronze_num INTEGER NOT NULL, has_group INTEGER, "
      "name TEXT NOT NULL, icon_uri TEXT);"
      "CREATE TABLE title_records (titleid TEXT PRIMARY KEY, unlocked_platinum_num INTEGER NOT NULL, "
      "unlocked_gold_num INTEGER NOT NULL, unlocked_silver_num INTEGER NOT NULL, unlocked_bronze_num INTEGER NOT NULL, "
      "progress INTEGER NOT NULL, time_last_update TEXT NOT NULL);"
      "CREATE TABLE id_bindings (nptitleid TEXT PRIMARY KEY, titleid TEXT NOT NULL);";
  assert(sqlite3_exec(db, init_sql, nullptr, nullptr, nullptr) == SQLITE_OK);
  sqlite3_close(db);

  assert(UpdateTrophyTrackerDb(db_path, npwr, "FAKE78002", "Blasphemous", trophies, 1798500200));

  assert(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK);
  sqlite3_stmt* st = nullptr;
  assert(sqlite3_prepare_v2(db, "SELECT unlocked_platinum_num, progress FROM title_records WHERE titleid=?;", -1, &st, nullptr) == SQLITE_OK);
  const std::string key = "20:" + npwr;
  sqlite3_bind_text(st, 1, key.c_str(), -1, SQLITE_TRANSIENT);
  assert(sqlite3_step(st) == SQLITE_ROW);
  assert(sqlite3_column_int(st, 0) == 1);
  assert(sqlite3_column_int(st, 1) == 100);
  sqlite3_finalize(st);
  sqlite3_close(db);

  // Also test offline cached reconstruction via LoadCachedTrophiesForPrefix.
  assert(WriteAchievementMeta(dir, schema));
  const auto cached = LoadCachedTrophiesForPrefix(dir, 774361);
  assert(cached.size() == 3);
  assert(cached[0].grade == 'P' && cached[0].unlocked);
  assert(cached[1].api_name == "ACH_ONE" && cached[1].unlocked);
  assert(cached[1].name == "First Step" && cached[1].detail == "Begin");
  assert(cached[2].api_name == "ACH_TWO" && cached[2].unlocked);
  assert(trophies[1].global_percent > 79.9 && trophies[1].global_percent < 80.1);
  assert(trophies[2].global_percent > 4.9 && trophies[2].global_percent < 5.1);

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

}  // namespace

int main() {
  TestNpwrId();
  TestUcpAndTrpTitleRoundTrip();
  TestSteamAndOfflineUnlockParsers();
  TestTsvAndTrackerDb();
  std::cout << "runtime_ps5_trophy_sync_test: ok\n";
  return 0;
}
