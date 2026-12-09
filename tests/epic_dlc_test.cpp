// SPDX-License-Identifier: GPL-3.0-or-later
// Owned Epic DLC (#1483), host and PLAYDEN_PLATFORM_PS5=1 _native_policy, against a stub Epic with a base game and DLC,
// each DLC its own catalog item, asset, build and manifest, served from its own CDN folder:
// - an install takes every owned DLC with a build (one Epic has no build for is skipped, an entitlement without an asset
//   and an owned item another game lists are not taken), each chunk from its own source's links; a later DLC's file
//   replaces the base game's at the same path; the plan names each DLC build, the record the DLC, their builds and the
//   ones left out; an install can leave DLC out;
// - the details list the owned DLC with names and sizes, count them in the game's sizes, and for an installed game say
//   New DLC for one bought since and an update for a DLC with a new build, which Measure sizes (its files only);
// - Manage DLC (dlc_choice) turns one off (its files go, the base game's file it replaced comes back, nothing else is
//   downloaded) and on again; a staging finished for another choice is planned again; a plain update keeps a DLC that
//   was turned off off and installs a DLC bought since; a DLC's new build stages only its files;
// - Epic not answering for a DLC stops an update before anything is deleted;
// - the plan's `S` lines and the record's dlc_builds read back; a plan without DLC is written as before.

#include "epic/api.h"
#include "epic/catalog_cache.h"
#include "epic/chunk.h"
#include "epic/hash.h"
#include "epic/manifest.h"
#include "epic/plan_file.h"
#include "epic/session.h"
#include "epic/session_store.h"
#include "epic/update_diff.h"
#include "installs/install_record.h"
#include "installs/install_service.h"
#include "stores/epic_details.h"
#include "stores/epic_install.h"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace playden;
using namespace playden::epic;
namespace fs = std::filesystem;

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

namespace {

constexpr char kAccountId[] = "0f8fad5bd9cb469fa16570867728950e";
constexpr char kCatalogId[] = "54ff4322184a4c3086ee6da0a2d20f79";
constexpr char kDlcA[] = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
constexpr char kDlcB[] = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
constexpr char kDlcC[] = "cccccccccccccccccccccccccccccccc";  // listed, no asset: nothing to download
constexpr char kDlcD[] = "dddddddddddddddddddddddddddddddd";  // owned, but Epic has no live build (404)
constexpr char kDlcE[] = "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee";  // owned, but not this game's
constexpr char kDlcF[] = "ffffffffffffffffffffffffffffffff";  // bought later
constexpr char kDlcG[] = "abababababababababababababababab";  // not in the game's list, names it as main game
constexpr char kOtherGame[] = "99999999999999999999999999999999";
constexpr char kSecretQueryToken[] = "verify_token_SUPER_SECRET_CDN_QUERY_999";

std::string Pattern(std::size_t n, std::uint8_t seed) {
  std::string out(n, '\0');
  for (std::size_t i = 0; i < n; ++i) out[i] = static_cast<char>((i * 31u + seed * 7u + (i >> 5)) & 0xffu);
  return out;
}

std::string ReadAll(const fs::path& p) {
  std::FILE* f = std::fopen(p.c_str(), "rb");
  if (!f) return "<missing>";
  std::string out;
  char buf[4096];
  std::size_t n = 0;
  while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
  std::fclose(f);
  return out;
}

// A file by its path compared without case (the folder keeps the spelling it was made with, the file the winning
// source's), so the checks hold on a case-sensitive volume too.
std::string ReadFolded(const fs::path& root, const std::string& rel) {
  fs::path at = root;
  std::size_t from = 0;
  while (from <= rel.size()) {
    const auto slash = rel.find('/', from);
    const std::string part = rel.substr(from, slash == std::string::npos ? std::string::npos : slash - from);
    bool found = false;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(at, ec)) {
      const std::string name = entry.path().filename().string();
      if (name.size() == part.size() &&
          std::equal(name.begin(), name.end(), part.begin(), [](char a, char b) { return std::tolower(a) == std::tolower(b); })) {
        at = entry.path();
        found = true;
        break;
      }
    }
    if (!found) return "<missing>";
    if (slash == std::string::npos) break;
    from = slash + 1;
  }
  return ReadAll(at);
}

std::string Blob(const void* data, std::size_t n) {
  const auto* p = static_cast<const std::uint8_t*>(data);
  std::string out;
  char t[4];
  for (std::size_t i = 0; i < n; ++i) {
    std::snprintf(t, sizeof(t), "%03u", static_cast<unsigned>(p[i]));
    out += t;
  }
  return out;
}

std::string U64Blob(std::uint64_t value, std::size_t bytes = 4) {
  std::uint8_t b[8];
  for (int i = 0; i < 8; ++i) b[i] = static_cast<std::uint8_t>((value >> (8 * i)) & 0xffu);
  return Blob(b, bytes);
}

struct FileSpec {
  std::string path;
  std::string bytes;
  std::uint32_t chunk_seed = 0;
  std::vector<std::string> tags;  // its InstallTags
};

struct Build {
  std::string version;
  std::string manifest;
  std::string sha1;
  std::map<std::string, Bytes> chunks;       // CDN-relative path -> encoded chunk
  std::map<std::string, std::string> files;  // path -> bytes
  std::map<std::string, std::string> chunk_of;
};

Build MakeBuild(const std::string& version, const std::vector<FileSpec>& specs, const std::string& launch_exe) {
  Build b;
  b.version = version;
  std::string files_json, hashes, shas, groups, sizes, windows;
  const auto sep = [](std::string& list) {
    if (!list.empty()) list += ", ";
  };
  for (const auto& spec : specs) {
    b.files[spec.path] = spec.bytes;
    const Sha1Digest file_sha = Sha1Of(spec.bytes.data(), spec.bytes.size());
    if (!files_json.empty()) files_json += ",\n";
    files_json += "{\"Filename\": \"" + spec.path + "\", \"FileHash\": \"" + Blob(file_sha.data(), 20) + "\", ";
    if (!spec.tags.empty()) {
      files_json += "\"InstallTags\": [";
      for (std::size_t i = 0; i < spec.tags.size(); ++i) files_json += std::string(i ? ", " : "") + "\"" + spec.tags[i] + "\"";
      files_json += "], ";
    }
    const Guid guid{0x10000000u + spec.chunk_seed, 0x20000000u + spec.chunk_seed, 0x30000000u, 0x40000000u};
    Bytes raw;
    CHECK(EncodeTestChunk(guid, spec.bytes.data(), spec.bytes.size(), 500ull + spec.chunk_seed,
                          /*compress=*/spec.chunk_seed % 2 == 0, nullptr, nullptr, &raw));
    ChunkInfo info;
    info.guid = guid;
    info.rolling_hash = 500ull + spec.chunk_seed;
    info.sha1 = Sha1Of(spec.bytes.data(), spec.bytes.size());
    info.group_number = JsonChunkGroupNumber(guid);
    info.window_size = static_cast<std::uint32_t>(spec.bytes.size());
    info.file_size = raw.size();
    const auto rel = ChunkRelativePath(info, 13);
    b.chunks[rel] = raw;
    b.chunk_of[spec.path] = rel;
    files_json += "\"FileChunkParts\": [{\"Guid\": \"" + guid.ToUpperHex() + "\", \"Offset\": \"" + U64Blob(0) +
                  "\", \"Size\": \"" + U64Blob(spec.bytes.size()) + "\"}]}";
    char group[4];
    std::snprintf(group, sizeof(group), "%03u", static_cast<unsigned>(info.group_number));
    sep(hashes);
    hashes += "\"" + guid.ToUpperHex() + "\": \"" + U64Blob(info.rolling_hash, 8) + "\"";
    sep(shas);
    shas += "\"" + guid.ToUpperHex() + "\": \"" + HexLower(info.sha1.data(), 20) + "\"";
    sep(groups);
    groups += "\"" + guid.ToUpperHex() + "\": \"" + std::string(group, 3) + "\"";
    sep(sizes);
    sizes += "\"" + guid.ToUpperHex() + "\": \"" + U64Blob(raw.size(), 8) + "\"";
    sep(windows);
    windows += "\"" + guid.ToUpperHex() + "\": \"" + U64Blob(spec.bytes.size(), 4) + "\"";
  }
  b.manifest = "{\n  \"ManifestFileVersion\": \"013000000000\",\n  \"bIsFileData\": false,\n  \"AppID\": \"000000000000\",\n"
               "  \"AppNameString\": \"Game\",\n  \"BuildVersionString\": \"" + version + "\",\n"
               "  \"LaunchExeString\": \"" + launch_exe + "\",\n  \"LaunchCommand\": \"\",\n"
               "  \"FileManifestList\": [\n" + files_json + "\n  ],\n"
               "  \"ChunkHashList\": {" + hashes + "},\n  \"ChunkShaList\": {" + shas + "},\n"
               "  \"DataGroupList\": {" + groups + "},\n  \"ChunkFilesizeList\": {" + sizes + "},\n"
               "  \"ChunkWindowSizeList\": {" + windows + "}\n}\n";
  b.sha1 = Sha1HexOf(b.manifest.data(), b.manifest.size());
  return b;
}

std::uint64_t ChunkBytes(const Build& b, std::initializer_list<const char*> paths) {
  std::uint64_t total = 0;
  for (const char* p : paths) total += b.chunks.at(b.chunk_of.at(p)).size();
  return total;
}

std::uint64_t AllChunkBytes(const Build& b) {
  std::uint64_t total = 0;
  for (const auto& [rel, raw] : b.chunks) total += raw.size();
  return total;
}

std::uint64_t FileBytes(const Build& b) {
  std::uint64_t total = 0;
  for (const auto& [path, bytes] : b.files) total += bytes.size();
  return total;
}

steam::HttpResponse Resp(long status, std::string_view body) {
  steam::HttpResponse r;
  r.error = steam::HttpError::kNone;
  r.status_code = status;
  r.body.assign(reinterpret_cast<const std::uint8_t*>(body.data()),
                reinterpret_cast<const std::uint8_t*>(body.data()) + body.size());
  return r;
}

// One source Epic serves: the base game or a DLC, from CDN folder Builds/<app>.
struct Source {
  std::string app;
  std::string title;
  Build build;
  bool owned = true;        // an asset in the account's Windows assets
  bool has_build = true;    // a live build (otherwise 404)
  std::string main_game = kCatalogId;  // its catalog item's mainGameItem (a DLC's)
  long location_status = 0;            // Epic refuses its ManifestLocation with this status (0: answers)
};

struct Stub {
  std::mutex mu;
  std::map<std::string, Source> sources;  // catalog item ID -> source (the base game too)
  std::vector<std::string> dlc_list;      // the base game's dlcItemList
  bool dlc_location_down = false;         // a DLC's ManifestLocation fails (503)
  std::map<std::string, int> gets;        // "<app>/<chunk path>" -> GETs
};

std::string Between(const std::string& text, const std::string& before, char end) {
  const auto at = text.find(before);
  if (at == std::string::npos) return {};
  const auto from = at + before.size();
  return text.substr(from, text.find(end, from) - from);
}

Transport StubTransport(Stub& st) {
  return [&st](const steam::HttpRequest& req, const std::atomic<bool>&) -> steam::HttpResponse {
    std::lock_guard<std::mutex> lk(st.mu);
    const std::string& url = req.url;
    if (url.find("/account/api/oauth/token") != std::string::npos)
      return Resp(200, R"({"access_token":"eg1~stub_tok","expires_in":7200,"refresh_token":"eg1~stub_ref","refresh_expires":28800,"account_id":"0f8fad5bd9cb469fa16570867728950e","displayName":"Leo"})");
    if (url.find("/launcher/api/public/assets/Windows") != std::string::npos) {
      std::string body = "[";
      for (const auto& [id, s] : st.sources) {
        if (!s.owned) continue;
        if (body.size() > 1) body += ",";
        body += R"({"appName":")" + s.app + R"(","labelName":"Live-Windows","buildVersion":")" + s.build.version +
                R"(","catalogItemId":")" + id + R"(","namespace":"hct_ns"})";
      }
      return Resp(200, body + "]");
    }
    if (url.find("/library/api/public/items") != std::string::npos) return Resp(200, R"({"records":[]})");
    if (url.find("/catalog/api/shared/namespace/hct_ns/") != std::string::npos) {
      const std::string id = Between(url, "id=", '&');
      const auto found = st.sources.find(id);
      if (found == st.sources.end()) return Resp(404, "{}");
      std::string item = R"({")" + id + R"(":{"id":")" + id + R"(","namespace":"hct_ns","title":")" + found->second.title +
                         R"(")";
      if (id == kCatalogId) {
        item += R"(,"dlcItemList":[)";
        for (std::size_t i = 0; i < st.dlc_list.size(); ++i)
          item += std::string(i ? "," : "") + R"({"id":")" + st.dlc_list[i] + R"("})";
        item += "]";
      } else {
        item += R"(,"mainGameItem":{"id":")" + found->second.main_game + R"("})";
      }
      return Resp(200, item + "}}");
    }
    if (url.find("/launcher/api/public/assets/v2/platform/Windows/") != std::string::npos) {
      const std::string id = Between(url, "/catalogItem/", '/');
      const auto found = st.sources.find(id);
      if (found == st.sources.end() || !found->second.has_build) return Resp(404, "{}");
      if (id != kCatalogId && st.dlc_location_down) return Resp(503, "down");
      if (found->second.location_status) return Resp(found->second.location_status, "{}");
      const auto& s = found->second;
      return Resp(200, R"({"elements":[{"appName":")" + s.app + R"(","labelName":"Live-Windows","buildVersion":")" +
                           s.build.version + R"(","hash":")" + s.build.sha1 +
                           R"(","manifests":[{"uri":"https://fastly-download.epicgames.com/Builds/)" + s.app +
                           R"(/default.manifest","queryParams":[{"name":"f_token","value":")" + kSecretQueryToken +
                           R"("}]}]}]})");
    }
    for (const auto& [id, s] : st.sources) {
      const std::string folder = "/Builds/" + s.app + "/";
      if (url.find(folder) == std::string::npos) continue;
      if (url.find("default.manifest") != std::string::npos) return Resp(200, s.build.manifest);
      // A chunk only from its own source's folder: one asked from another source's links is missing.
      for (const auto& [rel, raw] : s.build.chunks) {
        if (url.find(folder + rel) == std::string::npos) continue;
        ++st.gets[s.app + "/" + rel];
        steam::HttpResponse r;
        r.error = steam::HttpError::kNone;
        r.status_code = 200;
        r.body = raw;
        return r;
      }
      return Resp(404, "missing chunk");
    }
    return Resp(404, "unknown url");
  };
}

std::optional<installs::InstalledRecord> Record(const fs::path& root) {
  return installs::ReadInstallRecord((root / installs::kInstallRecordName).string());
}

template <typename Predicate>
void WaitUntil(const Predicate& done) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (!done()) {
    CHECK(std::chrono::steady_clock::now() < deadline);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

int Gets(Stub& st, const std::string& app, const Build& b, const char* path) {
  std::lock_guard<std::mutex> lk(st.mu);
  const auto found = st.gets.find(app + "/" + b.chunk_of.at(path));
  return found == st.gets.end() ? 0 : found->second;
}

int TotalGets(Stub& st) {
  std::lock_guard<std::mutex> lk(st.mu);
  int total = 0;
  for (const auto& [k, n] : st.gets) total += n;
  return total;
}

void ClearGets(Stub& st) {
  std::lock_guard<std::mutex> lk(st.mu);
  st.gets.clear();
}

}  // namespace

int main(int argc, char** argv) {
  CHECK(argc == 3);
  const fs::path bundled_exe(argv[1]);
  const fs::path scratch(argv[2]);
  fs::remove_all(scratch);
  fs::create_directories(scratch);
  const fs::path user_root = scratch / "user";
  const fs::path games = scratch / "games";
  fs::create_directories(user_root);
  fs::create_directories(games);

  // The base game, then DLC A (its own files), DLC B (its own file, and its own copy of a base game file).
  const Build base = MakeBuild("1.0.0",
                               {{"Bin/Game.exe", Pattern(6000, 1), 1},
                                {"Data/shared.bin", Pattern(3000, 2), 2},
                                {"Data/base.bin", Pattern(2000, 3), 3}},
                               "bin\\\\game.exe");
  const Build dlc_a = MakeBuild("a-1", {{"DLC/A/pack.dat", Pattern(4000, 11), 11}}, "");
  const Build dlc_a2 = MakeBuild("a-2", {{"DLC/A/pack.dat", Pattern(4100, 12), 12}}, "");
  const Build dlc_b = MakeBuild("b-1",
                                {{"DLC/B/pack.dat", Pattern(2500, 21), 21}, {"data/Shared.bin", Pattern(3300, 22), 22}},
                                "");
  const Build dlc_d = MakeBuild("d-1", {{"DLC/D/pack.dat", Pattern(900, 31), 31}}, "");
  const Build dlc_e = MakeBuild("e-1", {{"Other/e.dat", Pattern(800, 41), 41}}, "");
  const Build dlc_f = MakeBuild("f-1", {{"DLC/F/pack.dat", Pattern(1700, 51), 51}}, "");

  Stub stub;
  stub.sources[kCatalogId] = {"Game", "The Game", base, true, true};
  stub.sources[kDlcA] = {"GameDlcA", "Pack A", dlc_a, true, true};
  stub.sources[kDlcB] = {"GameDlcB", "Pack B", dlc_b, true, true};
  stub.sources[kDlcC] = {"GameDlcC", "Bonus C", MakeBuild("c-1", {{"x", "y", 61}}, ""), false, true};
  stub.sources[kDlcD] = {"GameDlcD", "Pack D", dlc_d, true, false};
  stub.sources[kDlcE] = {"OtherDlcE", "Other E", dlc_e, true, true, kOtherGame};
  stub.dlc_list = {kDlcA, kDlcB, kDlcC, kDlcD};

  // 0. The plan's `S` lines read back, and a plan without DLC is written as before (no `S` line).
  {
    PlanHeader header;
    header.build_version = "1.0";
    header.manifest_sha1 = std::string(40, 'a');
    header.app_name = "Game";
    header.namespace_id = "hct_ns";
    header.catalog_item_id = kCatalogId;
    CHECK(FormatSourceLines(header).empty());
    header.dlc.push_back({kDlcA, "GameDlcA", "hct_ns", "a-1", std::string(40, 'b')});
    header.dlc.push_back({kDlcB, "GameDlcB", "hct_ns", "b-1", std::string(40, 'c')});
    const fs::path dir = scratch / "plan-roundtrip";
    fs::create_directories(dir / ".playden-epic");
    const auto layout = InstallLayout(dir.string());
    PlanEntry file;
    file.path = "Bin/Game.exe";
    file.size = 0;
    file.sha1 = Sha1Of(nullptr, 0);
    file.source_id = kDlcA;
    CHECK(WritePlanAtomically(layout, header, {file}));
    PlanHeader read;
    std::vector<PlanEntry> entries;
    CHECK(ReadPlan(layout.plan, &read, &entries));
    CHECK(read.dlc == header.dlc && entries.size() == 1 && entries[0].source_id == kDlcA);
    const auto only_header = ReadPlanHeader(layout.plan);
    CHECK(only_header && only_header->dlc == header.dlc);
    std::size_t files = 0;
    CHECK(ReadPlanFiles(layout.plan, &read, [&](const std::string&, std::uint64_t, const Sha1Digest&) { ++files; }));
    CHECK(files == 1 && read.dlc.size() == 2);
    // Out of order, the base game, or after a file: not a plan.
    PlanHeader bad = header;
    std::swap(bad.dlc[0], bad.dlc[1]);
    CHECK(WritePlanAtomically(layout, bad, {file}));
    CHECK(!ReadPlan(layout.plan, &read, &entries) && !ReadPlanHeader(layout.plan));
  }

  // 0b. The record's DLC builds read back; an older record without them still reads.
  {
    installs::EpicRecord epic;
    epic.build_version = "1.0";
    epic.manifest_sha1 = std::string(40, 'a');
    epic.namespace_id = "hct_ns";
    epic.catalog_item_id = kCatalogId;
    epic.app_name = "Game";
    epic.selected_dlc = {kDlcA};
    epic.excluded_dlc = {kDlcB};
    epic.dlc_builds = {{kDlcA, "a-1", std::string(40, 'b')}};
    const fs::path file = scratch / "record.json";
    {
      std::FILE* f = std::fopen(file.c_str(), "wb");
      const auto text = installs::FormatEpicInstallRecord(GameId::Epic(kCatalogId), 10, 1, "english", epic, {});
      std::fwrite(text.data(), 1, text.size(), f);
      std::fclose(f);
    }
    const auto record = installs::ReadInstallRecord(file.string());
    CHECK(record && record->epic && *record->epic == epic);
  }

  epic::SessionStore session_store({user_root.string(), true, {}});
  epic::StoredSession seed;
  seed.account_id = kAccountId;
  seed.display_name = "Leo";
  seed.refresh_token = "eg1~seed_refresh";
  seed.refresh_expires_at = 1'900'000'000;
  seed.generation = 1;
  seed.kept = true;
  CHECK(session_store.Save(seed).ok);
  epic::Session::Options options;
  options.user_root = user_root.string();
  options.fetch_remote_config = false;
  epic::Session session(session_store, StubTransport(stub), std::move(options));
  std::atomic<bool> no_cancel{false};
  CHECK(session.Restore(no_cancel).kind == RestoreOutcome::Kind::kSignedIn);

  std::mutex log_mu;
  std::string logs;
  const auto take_logs = [&] {
    std::lock_guard<std::mutex> lk(log_mu);
    return std::exchange(logs, {});
  };
  stores::EpicInstallRunner runner(
      session, [&] { return StubTransport(stub); }, [] { return std::string("english"); }, bundled_exe.string(),
      [&](const std::string& line) {
        std::lock_guard<std::mutex> lk(log_mu);
        logs += line + "\n";
      },
      [](const std::string&) { return std::optional<std::uint64_t>(10ull * 1024 * 1024 * 1024); });
  stores::EpicInstallRunner::Tuning tuning;
  tuning.parallel = 2;
  tuning.pause = [](std::uint32_t, const std::atomic<bool>&) {};
  runner.SetTuning(tuning);
  runner.SetSettleTimeout(std::chrono::milliseconds(50));

  const GameId id = GameId::Epic(kCatalogId);
  const fs::path root = games / "game";
  const auto always = [] { return true; };
  const auto never = [] { return false; };
  const auto dlc_choice = [](std::vector<GameId> excluded) {
    installs::InstallOptions o;
    o.excluded_dlc = std::move(excluded);
    std::sort(o.excluded_dlc.begin(), o.excluded_dlc.end());
    o.dlc_choice = true;
    return o;
  };

  // 1. An install takes the owned DLC with a build, each from its own CDN folder; B's copy of the shared file wins.
  CHECK(runner.Install(id, root.string(), {}, no_cancel, {}, {}).ok);
  CHECK(ReadAll(root / "Bin/Game.exe") == base.files.at("Bin/Game.exe"));
  CHECK(ReadAll(root / "Data/base.bin") == base.files.at("Data/base.bin"));
  CHECK(ReadAll(root / "DLC/A/pack.dat") == dlc_a.files.at("DLC/A/pack.dat"));
  CHECK(ReadAll(root / "DLC/B/pack.dat") == dlc_b.files.at("DLC/B/pack.dat"));
  CHECK(ReadFolded(root, "Data/shared.bin") == dlc_b.files.at("data/Shared.bin"));
  CHECK(!fs::exists(root / "DLC/D") && !fs::exists(root / "Other"));
  CHECK(Gets(stub, "GameDlcA", dlc_a, "DLC/A/pack.dat") == 1 && Gets(stub, "Game", base, "Data/shared.bin") == 0);
  {
    const auto record = Record(root);
    CHECK(record && record->epic);
    CHECK(!record->epic->selected_dlc.empty() && record->epic->selected_dlc[0] == kDlcA);
    CHECK(record->epic->excluded_dlc.empty());
    CHECK(record->epic->dlc_builds.size() == 2 && record->epic->dlc_builds[0].build_version == "a-1" &&
          record->epic->dlc_builds[1].manifest_sha1 == dlc_b.sha1);
    CHECK(record->launches.size() == 1 && record->launches[0].executable == "Bin/Game.exe");
    CHECK(record->install_bytes == FileBytes(base) - 3000 + FileBytes(dlc_a) + FileBytes(dlc_b));
    const auto header = ReadPlanHeader((root / kPlanPath).string());
    CHECK(header && header->dlc.size() == 2 && header->dlc[0].catalog_item_id == kDlcA &&
          header->dlc[1].manifest_sha1 == dlc_b.sha1);
    // Every source's manifest is kept, by its SHA-1.
    for (const auto* b : {&base, &dlc_a, &dlc_b}) CHECK(fs::exists(root / ".playden-epic/manifests" / b->sha1));
  }
  {
    const auto text = take_logs();
    CHECK(text.find("dlc=2 dlc_skipped=1") != std::string::npos);
    CHECK(text.find(kSecretQueryToken) == std::string::npos);
  }

  // 2. The details list the owned DLC with their names and sizes and count them in the game's sizes; nothing new.
  // The details read the owned assets once per sign-in and the game's catalog item from the cache the library refreshes:
  // `relist` stands for the library's refresh and a new sign-in.
  std::unique_ptr<stores::EpicDetailsSource> details;
  fs::path details_root = root;  // where the details find the installed game
  const auto relist = [&] {
    if (details) details->Shutdown();
    details = std::make_unique<stores::EpicDetailsSource>(session, [&] { return StubTransport(stub); },
                                                          user_root.string());
    details->SetInstalled([&](const GameId& game) -> std::optional<installs::InstalledRecord> {
      if (game == id) return Record(details_root);
      return std::nullopt;
    });
    details->SetInstallRoot([&](const GameId& game) -> std::optional<std::string> {
      if (game == id) return details_root.string();
      return std::nullopt;
    });
    // The library's refresh: the game's catalog item as Epic has it now.
    epic::CatalogCache cache(user_root.string());
    if (auto cached = cache.Load("hct_ns", kCatalogId)) {
      std::lock_guard<std::mutex> lk(stub.mu);
      cached->item.dlc_catalog_ids = stub.dlc_list;
      CHECK(cache.Save(*cached));
    }
  };
  relist();
  std::uint64_t generation = 1;
  const auto ask = [&]() {
    details->Refresh(id, generation, true);
    std::optional<stores::GameDetails> answer;
    WaitUntil([&] {
      for (auto& d : details->Pump(8)) answer = std::move(d);
      return answer.has_value();
    });
    return *answer;
  };
  const auto measure = [&]() {
    // A new generation: the measure isn't answered from an earlier one's cache.
    details->Invalidate(++generation);
    (void)ask();
    CHECK(details->Measure({id, {}, {}, true}, generation));
    std::vector<steam::MeasuredSize> sizes;
    WaitUntil([&] {
      for (auto& s : details->PumpMeasured()) sizes.push_back(std::move(s));
      return !sizes.empty();
    });
    return sizes.front();
  };
  {
    const auto answer = ask();
    CHECK(answer.available && answer.windows_installable && !answer.failed);
    CHECK(answer.dlc.size() == 2);
    CHECK(answer.dlc[0].id == GameId::Epic(kDlcA) && answer.dlc[0].name == "Pack A" &&
          answer.dlc[0].install_bytes == FileBytes(dlc_a) && answer.dlc[0].download_bytes == AllChunkBytes(dlc_a));
    CHECK(answer.dlc[1].id == GameId::Epic(kDlcB) && answer.dlc[1].name == "Pack B" && !answer.dlc[1].free &&
          !answer.dlc[1].optional);
    CHECK(*answer.install_bytes == FileBytes(base) + FileBytes(dlc_a) + FileBytes(dlc_b));
    CHECK(*answer.download_bytes == AllChunkBytes(base) + AllChunkBytes(dlc_a) + AllChunkBytes(dlc_b));
    CHECK(!answer.update.available());
  }

  // 3. Manage DLC turns B off: staged for that choice while the game runs, then the choice changes to A off before it
  //    is put in place: the staging is planned again for the new choice, A's file goes, nothing is downloaded.
  ClearGets(stub);
  {
    const auto waiting = runner.Update(id, root.string(), dlc_choice({GameId::Epic(kDlcB)}), no_cancel, {}, {}, never);
    CHECK(waiting.retry_later && !waiting.ok);
    CHECK(Gets(stub, "Game", base, "Data/shared.bin") == 1);  // the base game's copy comes back with B off
    take_logs();
    const auto done = runner.Update(id, root.string(), dlc_choice({GameId::Epic(kDlcA)}), no_cancel, {}, {}, always);
    CHECK(done.ok);
    CHECK(take_logs().find("step=plan result=dlc_changed") != std::string::npos);
    CHECK(!fs::exists(root / "DLC/A/pack.dat"));
    CHECK(ReadAll(root / "DLC/B/pack.dat") == dlc_b.files.at("DLC/B/pack.dat"));
    CHECK(ReadFolded(root, "Data/shared.bin") == dlc_b.files.at("data/Shared.bin"));
    const auto record = Record(root);
    CHECK((record->epic->selected_dlc == std::vector<std::string>{kDlcB}));
    CHECK((record->epic->excluded_dlc == std::vector<std::string>{kDlcA}));
    CHECK(!fs::exists(root / installs::kUpdateDirName));
  }
  // 3b. Then B off and A on again: A downloads, B's files go and the base game's shared file comes back.
  ClearGets(stub);
  CHECK(runner.Update(id, root.string(), dlc_choice({GameId::Epic(kDlcB)}), no_cancel, {}, {}, always).ok);
  CHECK(ReadAll(root / "DLC/A/pack.dat") == dlc_a.files.at("DLC/A/pack.dat"));
  CHECK(!fs::exists(root / "DLC/B/pack.dat"));
  CHECK(ReadFolded(root, "Data/shared.bin") == base.files.at("Data/shared.bin"));
  CHECK(Gets(stub, "GameDlcA", dlc_a, "DLC/A/pack.dat") == 1 && Gets(stub, "Game", base, "Bin/Game.exe") == 0);
  CHECK(Gets(stub, "GameDlcB", dlc_b, "DLC/B/pack.dat") == 0);
  {
    const auto record = Record(root);
    CHECK((record->epic->selected_dlc == std::vector<std::string>{kDlcA}));
    CHECK((record->epic->excluded_dlc == std::vector<std::string>{kDlcB}));
    CHECK(!fs::exists(root / ".playden-epic/manifests" / dlc_b.sha1));
    CHECK(fs::exists(root / ".playden-epic/manifests" / dlc_a.sha1));
    const auto answer = ask();
    CHECK(answer.dlc.size() == 2 && !answer.update.available());
    CHECK(*answer.install_bytes == FileBytes(base) + FileBytes(dlc_a));  // B is off
  }

  // 4. DLC F is bought: New DLC (not an update of the game), sized as F's files only. An update installs it and keeps
  //    B off.
  {
    std::lock_guard<std::mutex> lk(stub.mu);
    stub.sources[kDlcF] = {"GameDlcF", "Pack F", dlc_f, true, true};
    stub.dlc_list.push_back(kDlcF);
  }
  relist();
  {
    const auto answer = ask();
    CHECK(answer.update.new_dlc && !answer.update.newer && answer.update.target != 0);
    const auto size = measure();
    CHECK(size.measured && size.target == answer.update.target);
    CHECK(size.download_bytes == AllChunkBytes(dlc_f) && size.staged_bytes == FileBytes(dlc_f));
  }
  ClearGets(stub);
  CHECK(runner.Update(id, root.string(), {}, no_cancel, {}, {}, always).ok);
  CHECK(ReadAll(root / "DLC/F/pack.dat") == dlc_f.files.at("DLC/F/pack.dat"));
  CHECK(!fs::exists(root / "DLC/B/pack.dat"));
  CHECK(TotalGets(stub) == 1);
  {
    const auto record = Record(root);
    CHECK((record->epic->selected_dlc == std::vector<std::string>{kDlcA, kDlcF}));
    CHECK((record->epic->excluded_dlc == std::vector<std::string>{kDlcB}));
    CHECK(!ask().update.available());
  }

  // 5. A new build of DLC A: an update of the game, sized and staged as A's changed file only.
  {
    std::lock_guard<std::mutex> lk(stub.mu);
    stub.sources[kDlcA].build = dlc_a2;
  }
  {
    const auto answer = ask();
    CHECK(answer.update.newer && !answer.update.new_dlc);
    const auto size = measure();
    CHECK(size.measured && size.download_bytes == AllChunkBytes(dlc_a2) && size.staged_bytes == FileBytes(dlc_a2));
  }

  // 6. Epic doesn't answer for a DLC: the update waits for Epic and nothing is deleted or changed.
  {
    std::lock_guard<std::mutex> lk(stub.mu);
    stub.dlc_location_down = true;
  }
  {
    const auto result = runner.Update(id, root.string(), {}, no_cancel, {}, {}, always);
    CHECK(!result.ok && result.retry_later);
    CHECK(ReadAll(root / "DLC/A/pack.dat") == dlc_a.files.at("DLC/A/pack.dat"));
    CHECK(ReadAll(root / "DLC/F/pack.dat") == dlc_f.files.at("DLC/F/pack.dat"));
    CHECK(Record(root)->epic->dlc_builds[0].build_version == "a-1");
    CHECK(take_logs().find("result=dlc_location_failed") != std::string::npos);
    // The details give no answer (the update list keeps what it had) rather than saying the DLC are current.
    const auto answer = ask();
    CHECK(answer.failed && !answer.available && !answer.update.available());
  }
  {
    std::lock_guard<std::mutex> lk(stub.mu);
    stub.dlc_location_down = false;
  }
  ClearGets(stub);
  CHECK(runner.Update(id, root.string(), {}, no_cancel, {}, {}, always).ok);
  CHECK(ReadAll(root / "DLC/A/pack.dat") == dlc_a2.files.at("DLC/A/pack.dat"));
  CHECK(TotalGets(stub) == 1 && Gets(stub, "GameDlcA", dlc_a2, "DLC/A/pack.dat") == 1);
  CHECK(Record(root)->epic->dlc_builds[0].build_version == "a-2");

  // 7. A DLC the game holds that the catalog's list no longer names is still its DLC while owned: an update keeps it.
  {
    std::lock_guard<std::mutex> lk(stub.mu);
    stub.dlc_list = {kDlcA, kDlcB};  // F dropped from the list
    stub.sources[kCatalogId].build = MakeBuild("1.0.1",
                                               {{"Bin/Game.exe", Pattern(6000, 1), 1},
                                                {"Data/shared.bin", Pattern(3000, 2), 2},
                                                {"Data/base.bin", Pattern(2100, 4), 4}},
                                               "bin\\\\game.exe");
  }
  CHECK(runner.Update(id, root.string(), {}, no_cancel, {}, {}, always).ok);
  CHECK(ReadAll(root / "DLC/F/pack.dat") == dlc_f.files.at("DLC/F/pack.dat"));
  CHECK((Record(root)->epic->selected_dlc == std::vector<std::string>{kDlcA, kDlcF}));

  // 8. Epic's list of the game's DLC leaves some out (F, dropped above, and G, never in it): an owned item in the game's
  //    namespace whose own catalog item names the game as its main game is its DLC too, one naming another game isn't.
  //    The details say New DLC for G; an install takes F and G and can leave DLC out: the record says so.
  const Build dlc_g = MakeBuild("g-1", {{"DLC/G/pack.dat", Pattern(1300, 71), 71}}, "");
  {
    std::lock_guard<std::mutex> lk(stub.mu);
    stub.sources[kDlcG] = {"GameDlcG", "Pack G", dlc_g, true, true};
  }
  {
    // Bought during this sign-in: a check reads the owned assets again (the same details source).
    CHECK(details->CheckInstalled({id}, generation));
    std::optional<stores::GameDetails> checked;
    WaitUntil([&] {
      for (auto& d : details->Pump(8)) checked = std::move(d);
      return checked.has_value() && details->CheckProgress().done();
    });
    const auto answer = *checked;
    CHECK(answer.update.new_dlc);
    CHECK(std::any_of(answer.dlc.begin(), answer.dlc.end(),
                      [&](const stores::DlcChoice& d) { return d.id == GameId::Epic(kDlcG) && d.name == "Pack G"; }));
    CHECK(std::none_of(answer.dlc.begin(), answer.dlc.end(),
                       [&](const stores::DlcChoice& d) { return d.id == GameId::Epic(kDlcE); }));
  }
  // A DLC Epic refuses to this account (403) that the install doesn't hold yet is left out: the game still installs.
  constexpr char kDlcH[] = "acacacacacacacacacacacacacacacac";
  {
    std::lock_guard<std::mutex> lk(stub.mu);
    stub.sources[kDlcH] = {"GameDlcH", "Pack H", MakeBuild("h-1", {{"DLC/H/pack.dat", "h", 81}}, ""), true, true};
    stub.sources[kDlcH].location_status = 403;
  }
  {
    const fs::path root2 = games / "game2";
    installs::InstallOptions o;
    o.excluded_dlc = {GameId::Epic(kDlcA)};
    CHECK(runner.Install(id, root2.string(), o, no_cancel, {}, {}).ok);
    CHECK(!fs::exists(root2 / "DLC/A") && fs::exists(root2 / "DLC/B/pack.dat"));
    CHECK(ReadAll(root2 / "DLC/G/pack.dat") == dlc_g.files.at("DLC/G/pack.dat"));
    CHECK(ReadAll(root2 / "DLC/F/pack.dat") == dlc_f.files.at("DLC/F/pack.dat"));
    CHECK(!fs::exists(root2 / "Other") && !fs::exists(root2 / "DLC/H"));
    const auto record = Record(root2);
    CHECK((record->epic->selected_dlc == std::vector<std::string>{kDlcG, kDlcB, kDlcF}));
    CHECK((record->epic->excluded_dlc == std::vector<std::string>{kDlcA}));
  }
  {
    std::lock_guard<std::mutex> lk(stub.mu);
    stub.sources.erase(kDlcH);
  }

  // 8b. A DLC the game holds that Epic has no build of for this account (another account installed it): an update stops
  //     before anything is deleted, the details still list it (no sizes) for Manage DLC, which turns it off.
  {
    std::lock_guard<std::mutex> lk(stub.mu);
    stub.sources[kDlcA].has_build = false;
  }
  take_logs();
  {
    const auto result = runner.Update(id, root.string(), {}, no_cancel, {}, {}, always);
    CHECK(!result.ok && !result.retry_later && result.failure == stores::EpicInstallRunner::kDlcUnavailable);
    CHECK(take_logs().find("result=dlc_unavailable") != std::string::npos);
    CHECK(ReadAll(root / "DLC/A/pack.dat") == dlc_a2.files.at("DLC/A/pack.dat"));
    CHECK((Record(root)->epic->selected_dlc == std::vector<std::string>{kDlcA, kDlcF}));
    const auto answer = ask();
    const auto held = std::find_if(answer.dlc.begin(), answer.dlc.end(),
                                   [&](const stores::DlcChoice& d) { return d.id == GameId::Epic(kDlcA); });
    CHECK(held != answer.dlc.end() && held->name == "Pack A" && held->install_bytes == 0);
  }
  CHECK(runner.Update(id, root.string(), dlc_choice({GameId::Epic(kDlcA), GameId::Epic(kDlcB)}), no_cancel, {}, {},
                      always)
            .ok);
  CHECK(!fs::exists(root / "DLC/A/pack.dat") && fs::exists(root / "DLC/F/pack.dat"));
  CHECK((Record(root)->epic->selected_dlc == std::vector<std::string>{kDlcG, kDlcF}));

  // 9. The owned DLC an install takes: only listed items with an asset, once each, without the ones left out.
  {
    CatalogItem catalog;
    catalog.id = kCatalogId;
    catalog.dlc_catalog_ids = {kDlcB, kDlcA, kDlcC};
    std::vector<Asset> assets;
    for (const char* dlc_id : {kDlcB, kDlcA, kDlcA, kDlcE, kCatalogId}) {
      Asset a;
      a.catalog_item_id = dlc_id;
      a.namespace_id = "hct_ns";
      a.app_name = std::string("App") + dlc_id[0];
      assets.push_back(a);
    }
    auto owned = OwnedDlcAssets(catalog, assets);
    CHECK(owned.size() == 2 && owned[0].catalog_item_id == kDlcA && owned[1].catalog_item_id == kDlcB);
    owned = OwnedDlcAssets(catalog, assets, {kDlcA});
    CHECK(owned.size() == 1 && owned[0].catalog_item_id == kDlcB);
    owned = OwnedDlcAssets(catalog, assets, {}, {kDlcE});
    CHECK(owned.size() == 3 && owned[2].catalog_item_id == kDlcE);
    // The ones to ask about: the game's namespace only, not the game, not the listed DLC.
    Asset elsewhere;
    elsewhere.catalog_item_id = kDlcF;
    elsewhere.namespace_id = "other_ns";
    elsewhere.app_name = "AppF";
    assets.push_back(elsewhere);
    const auto unlisted = UnlistedDlcCandidates(catalog, "hct_ns", assets);
    CHECK(unlisted.size() == 1 && unlisted[0].catalog_item_id == kDlcE);
    CatalogItem dlc_item;
    dlc_item.id = kDlcE;
    dlc_item.main_game_catalog_id = "54FF4322184A4C3086EE6DA0A2D20F79";
    CHECK(IsDlcOf(dlc_item, catalog));
    dlc_item.main_game_catalog_id = kOtherGame;
    CHECK(!IsDlcOf(dlc_item, catalog));
  }

  // 10. A game whose install tags name languages (#1484): the base game's files are the chosen language's, a DLC's are
  // all of them (its tags are its own), and the game starts from the language's folder.
  {
    const Build base_lang = MakeBuild("2.0.0",
                                      {{"English/Game.exe", Pattern(1500, 71), 71, {"English"}},
                                       {"Deutsch/Game.exe", Pattern(1600, 72), 72, {"Deutsch"}},
                                       {"Data/common.bin", Pattern(1200, 73), 73}},
                                      "English\\\\Game.exe");
    const Build dlc_lang = MakeBuild("a-lang",
                                     {{"DLC/A/en.dat", Pattern(700, 74), 74, {"English"}},
                                      {"DLC/A/de.dat", Pattern(800, 75), 75, {"Deutsch"}}},
                                     "");
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.sources[kCatalogId].build = base_lang;
      stub.sources[kDlcA].build = dlc_lang;
      stub.sources[kDlcA].has_build = true;
    }
    const fs::path lang_root = games / "game-lang";
    installs::InstallOptions german;
    german.language = "german";
    CHECK(runner.Install(id, lang_root.string(), german, no_cancel, {}, {}).ok);
    CHECK(ReadAll(lang_root / "Deutsch/Game.exe") == base_lang.files.at("Deutsch/Game.exe"));
    CHECK(!fs::exists(lang_root / "English"));
    CHECK(ReadAll(lang_root / "Data/common.bin") == base_lang.files.at("Data/common.bin"));
    CHECK(ReadAll(lang_root / "DLC/A/en.dat") == dlc_lang.files.at("DLC/A/en.dat"));
    CHECK(ReadAll(lang_root / "DLC/A/de.dat") == dlc_lang.files.at("DLC/A/de.dat"));
    const auto record = Record(lang_root);
    CHECK(record && record->epic && record->epic->by_language && record->language == "german");
    CHECK((record->epic->install_tags == std::vector<std::string>{"Deutsch"}));
    CHECK(!record->epic->selected_dlc.empty() && record->epic->selected_dlc[0] == kDlcA);
    CHECK(record->launches.size() == 1 && record->launches[0].executable == "Deutsch/Game.exe");
    CHECK(ReadAll(lang_root / (std::string(kPlanPath) + ".language")) == "language german\n");
    const auto dlc_held = record->epic->selected_dlc;

    // The details: each Language row's sizes take the same DLC as the game's sizes.
    details_root = lang_root;
    relist();
    {
      const auto answer = ask();
      CHECK(answer.install_bytes.has_value());
      const std::uint64_t total = answer.install_bytes.value_or(0);
      CHECK(total > 1600 + 1200);
      CHECK(answer.versions.size() == 1 && answer.versions[0].install_bytes == total);
      std::uint64_t english_bytes = 0, german_bytes = 0;
      for (const auto& each : answer.versions[0].languages) {
        if (each.language == "english") english_bytes = each.install_bytes;
        if (each.language == "german") german_bytes = each.install_bytes;
      }
      CHECK(german_bytes == total && english_bytes == total - 1600 + 1500);
    }

    // Manage DLC on a game installed in one language: A goes, the language and its files stay.
    CHECK(runner.Update(id, lang_root.string(), dlc_choice({GameId::Epic(kDlcA)}), no_cancel, {}, {}, always).ok);
    CHECK(!fs::exists(lang_root / "DLC/A") && !fs::exists(lang_root / "English"));
    CHECK(ReadAll(lang_root / "Deutsch/Game.exe") == base_lang.files.at("Deutsch/Game.exe"));
    auto after = Record(lang_root);
    CHECK(after && after->epic->by_language && after->language == "german");
    CHECK((after->epic->install_tags == std::vector<std::string>{"Deutsch"}));
    CHECK((after->epic->excluded_dlc == std::vector<std::string>{kDlcA}));

    // A language change: English's base files come, German's go, the DLC choice and the other DLC stay.
    installs::InstallOptions to_english;
    to_english.language = "english";
    to_english.language_choice = true;
    CHECK(runner.Update(id, lang_root.string(), to_english, no_cancel, {}, {}, always).ok);
    CHECK(ReadAll(lang_root / "English/Game.exe") == base_lang.files.at("English/Game.exe"));
    CHECK(!fs::exists(lang_root / "Deutsch") && !fs::exists(lang_root / "DLC/A"));
    after = Record(lang_root);
    CHECK(after && after->epic->by_language && after->language == "english");
    CHECK((after->epic->install_tags == std::vector<std::string>{"English"}));
    CHECK(after->launches.size() == 1 && after->launches[0].executable == "English/Game.exe");
    CHECK((after->epic->excluded_dlc == std::vector<std::string>{kDlcA}));
    std::vector<std::string> others(dlc_held.begin() + 1, dlc_held.end());
    CHECK(after->epic->selected_dlc == others && after->epic->dlc_builds.size() == others.size());
    (void)take_logs();
  }

  details->Shutdown();
  std::printf("epic_dlc: ok\n");
  return 0;
}
