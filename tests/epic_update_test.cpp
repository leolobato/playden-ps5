// SPDX-License-Identifier: GPL-3.0-or-later
// Epic game updates (host and PLAYDEN_PLATFORM_PS5=1 _native_policy), against a stub Epic with two builds:
// - the details source offers the update (a new build) and sizes it before it is confirmed: only the changed files'
//   chunks count; the installed check answers for the installed games;
// - a page is answered while another thread holds the effective UID (the runtime worker's batch, #1439): the catalog
//   item comes from Epic, the cache isn't written, and a saved item is used once the batch ends if Epic doesn't answer;
// - an unplugged drive fails the update cleanly and nothing is made where the game was;
// - a cancel during staging leaves the installed game as it was, and the next run carries on without fetching again
//   what was staged;
// - the game running (may_apply false) leaves the update staged and the game untouched; it is put in place later,
//   signed out and offline;
// - an interrupted apply carries on where it stopped and finishes the same way;
// - the result: changed and new files in place, unchanged files never downloaded, deleted files gone, a changed
//   launch executable in the record, the files-changed marker, no work folder left;
// - without an installed plan the files on disk are compared instead (a file the player changed is staged);
// - Discard deletes a canceled staging; ownership-token games update as other games do.

#include "epic/catalog_cache.h"
#include "epic/chunk.h"
#include "epic/hash.h"
#include "epic/line_reader.h"
#include "epic/manifest.h"
#include "epic/plan_file.h"
#include "epic/session.h"
#include "epic/session_store.h"
#include "epic/update_diff.h"
#include "installs/install_record.h"
#include "installs/install_service.h"
#include "platform/ps5/title_allow_list.h"
#include "stores/epic_details.h"
#include "stores/epic_install.h"
#include "stores/epic_update.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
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
constexpr char kSecretQueryToken[] = "verify_token_SUPER_SECRET_CDN_QUERY_999";

std::string Pattern(std::size_t n, std::uint8_t seed) {
  std::string s(n, '\0');
  std::uint32_t x = 0x9e3779b9u ^ seed;
  for (std::size_t i = 0; i < n; ++i) {
    x = x * 1664525u + 1013904223u;
    s[i] = static_cast<char>((x >> 16) & 0xffu);
  }
  return s;
}

std::string ReadAll(const fs::path& p) {
  FILE* fp = std::fopen(p.c_str(), "rb");
  CHECK(fp != nullptr);
  std::string out;
  char buf[4096];
  for (std::size_t n = 0; (n = std::fread(buf, 1, sizeof(buf), fp)) > 0;) out.append(buf, n);
  std::fclose(fp);
  return out;
}

void WriteAll(const fs::path& p, const std::string& bytes) {
  FILE* fp = std::fopen(p.c_str(), "wb");
  CHECK(fp != nullptr);
  CHECK(std::fwrite(bytes.data(), 1, bytes.size(), fp) == bytes.size());
  std::fclose(fp);
}

std::string Blob(const void* data, std::size_t n) {
  const auto* b = static_cast<const std::uint8_t*>(data);
  std::string out;
  char tmp[4];
  for (std::size_t i = 0; i < n; ++i) {
    std::snprintf(tmp, sizeof(tmp), "%03u", static_cast<unsigned>(b[i]));
    out.append(tmp, 3);
  }
  return out;
}

std::string U64Blob(std::uint64_t value, std::size_t bytes = 4) {
  std::vector<std::uint8_t> le(bytes, 0);
  for (std::size_t i = 0; i < bytes && i < 8; ++i) le[i] = static_cast<std::uint8_t>((value >> (8 * i)) & 0xffu);
  return Blob(le.data(), le.size());
}

// One file of a build: its path, bytes and the seed of its one chunk (the same seed, the same chunk, in any build).
struct FileSpec {
  std::string path;
  std::string bytes;
  std::uint32_t chunk_seed = 0;
  std::string tag;  // its one install tag; none when empty
};

struct Build {
  std::string version;
  std::string manifest;
  std::string sha1;
  std::map<std::string, Bytes> chunks;          // CDN-relative path -> encoded chunk
  std::map<std::string, std::string> files;     // path -> bytes
  std::map<std::string, std::string> chunk_of;  // path -> its chunk's CDN-relative path (none for an empty file)
};

Build MakeBuild(const std::string& version, const std::vector<FileSpec>& specs, const std::string& launch_exe) {
  Build b;
  b.version = version;
  std::string files_json, hashes, shas, groups, sizes, windows;
  for (const auto& spec : specs) {
    b.files[spec.path] = spec.bytes;
    const Sha1Digest file_sha = Sha1Of(spec.bytes.data(), spec.bytes.size());
    if (!files_json.empty()) files_json += ",\n";
    files_json += "{\"Filename\": \"" + spec.path + "\", \"FileHash\": \"" + Blob(file_sha.data(), 20) + "\", ";
    if (!spec.tag.empty()) files_json += "\"InstallTags\": [\"" + spec.tag + "\"], ";
    if (spec.bytes.empty()) {
      files_json += "\"FileChunkParts\": []}";
      continue;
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
    const auto sep = [](std::string& list) {
      if (!list.empty()) list += ", ";
    };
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
               "  \"AppNameString\": \"HorizonChaseTurbo\",\n  \"BuildVersionString\": \"" + version + "\",\n"
               "  \"LaunchExeString\": \"" + launch_exe + "\",\n  \"LaunchCommand\": \"-epic\",\n"
               "  \"FileManifestList\": [\n" + files_json + "\n  ],\n"
               "  \"ChunkHashList\": {" + hashes + "},\n  \"ChunkShaList\": {" + shas + "},\n"
               "  \"DataGroupList\": {" + groups + "},\n  \"ChunkFilesizeList\": {" + sizes + "},\n"
               "  \"ChunkWindowSizeList\": {" + windows + "}\n}\n";
  b.sha1 = Sha1HexOf(b.manifest.data(), b.manifest.size());
  return b;
}

steam::HttpResponse Resp(long status, std::string_view body) {
  steam::HttpResponse r;
  r.error = steam::HttpError::kNone;
  r.status_code = status;
  r.body.assign(reinterpret_cast<const std::uint8_t*>(body.data()),
                reinterpret_cast<const std::uint8_t*>(body.data()) + body.size());
  return r;
}

struct Stub {
  std::mutex mu;
  Build build;
  bool ownership_token = false;
  bool network_down = false;
  bool catalog_down = false;  // only the catalog item request fails
  std::function<void()> on_catalog;  // called (unlocked) as the catalog item is asked for
  std::map<std::string, int> gets;  // chunk path -> GETs
  int cancel_after = 0;             // a chunk GET count that sets `cancel`
  int chunk_total = 0;
  std::atomic<bool>* cancel = nullptr;
};

Transport StubTransport(Stub& st) {
  return [&st](const steam::HttpRequest& req, const std::atomic<bool>&) -> steam::HttpResponse {
    std::lock_guard<std::mutex> lk(st.mu);
    if (st.network_down) {
      steam::HttpResponse down;
      down.error = steam::HttpError::kConnectionFailed;
      return down;
    }
    if (req.url.find("/account/api/oauth/token") != std::string::npos)
      return Resp(200, R"({"access_token":"eg1~stub_tok","expires_in":7200,"refresh_token":"eg1~stub_ref","refresh_expires":28800,"account_id":"0f8fad5bd9cb469fa16570867728950e","displayName":"Leo"})");
    if (req.url.find("/launcher/api/public/assets/Windows") != std::string::npos)
      return Resp(200, R"([{"appName":"HorizonChaseTurbo","labelName":"Live-Windows","buildVersion":")" + st.build.version +
                           R"(","catalogItemId":")" + std::string(kCatalogId) + R"(","namespace":"hct_ns"}])");
    if (req.url.find("/library/api/public/items") != std::string::npos) return Resp(200, R"({"records":[]})");
    if (req.url.find("/catalog/api/shared/namespace/hct_ns/") != std::string::npos && st.on_catalog) {
      const auto hook = std::exchange(st.on_catalog, {});
      st.mu.unlock();
      hook();
      st.mu.lock();
    }
    if (req.url.find("/catalog/api/shared/namespace/hct_ns/") != std::string::npos && st.catalog_down)
      return Resp(503, "unavailable");
    if (req.url.find("/catalog/api/shared/namespace/hct_ns/") != std::string::npos)
      return Resp(200, std::string(R"({"54ff4322184a4c3086ee6da0a2d20f79":{"id":"54ff4322184a4c3086ee6da0a2d20f79","namespace":"hct_ns","title":"Horizon Chase Turbo","customAttributes":{"FolderName":{"type":"STRING","value":"HorizonChaseTurbo"})") +
                           (st.ownership_token ? R"(,"OwnershipToken":{"type":"STRING","value":"true"})" : "") + "}}}");
    if (req.url.find("/launcher/api/public/assets/v2/platform/Windows/") != std::string::npos)
      return Resp(200, R"({"elements":[{"appName":"HorizonChaseTurbo","labelName":"Live-Windows","buildVersion":")" +
                           st.build.version + R"(","hash":")" + st.build.sha1 +
                           R"(","manifests":[{"uri":"https://fastly-download.epicgames.com/Builds/Org/HCT/default.manifest","queryParams":[{"name":"f_token","value":")" +
                           kSecretQueryToken + R"("}]}]}]})");
    if (req.url.find("default.manifest") != std::string::npos) return Resp(200, st.build.manifest);
    if (req.url.find(".chunk") != std::string::npos) {
      for (const auto& [rel, raw] : st.build.chunks) {
        if (req.url.find(rel) == std::string::npos) continue;
        ++st.gets[rel];
        ++st.chunk_total;
        if (st.cancel && st.cancel_after > 0 && st.chunk_total >= st.cancel_after) st.cancel->store(true);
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

// The first build, and the second: the launch executable moves to a new file, one file changes, one goes, one comes,
// and the rest (an empty file too) stay as they are.
Build BuildOne() {
  return MakeBuild("1.0.0",
                   {{"Bin/Game.exe", Pattern(6000, 1), 1},
                    {"Data/same.bin", Pattern(5000, 2), 2},
                    {"Data/changed.bin", Pattern(3000, 3), 3},
                    {"Data/gone.bin", Pattern(2000, 4), 4},
                    {"Data/Old/only.bin", Pattern(1500, 5), 5},
                    {"Data/empty.txt", "", 0}},
                   "bin\\\\game.exe");
}

Build BuildTwo() {
  return MakeBuild("2.0.0",
                   {{"Data/new/added.bin", Pattern(2500, 14), 14},
                    {"Bin/Game.exe", Pattern(6000, 1), 1},
                    {"Bin/Game2.exe", Pattern(7000, 11), 11},
                    {"Data/same.bin", Pattern(5000, 2), 2},
                    {"Data/changed.bin", Pattern(3500, 13), 13},
                    {"Data/empty.txt", "", 0}},
                   "Bin\\\\Game2.exe");
}

// A third build, published while the second was still staging: the second's new file is dropped again.
Build BuildThree() {
  return MakeBuild("3.0.0",
                   {{"Bin/Game.exe", Pattern(6000, 1), 1},
                    {"Bin/Game2.exe", Pattern(7000, 11), 11},
                    {"Data/same.bin", Pattern(5000, 2), 2},
                    {"Data/changed.bin", Pattern(3700, 23), 23},
                    {"Data/third.bin", Pattern(1800, 24), 24},
                    {"Data/empty.txt", "", 0}},
                   "Bin\\\\Game2.exe");
}

void CheckFiles(const fs::path& root, const Build& build) {
  for (const auto& [rel, bytes] : build.files) CHECK(ReadAll(root / rel) == bytes);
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

  // 00. A list that is a FIFO isn't read, and the open doesn't wait for a writer.
  {
    const fs::path fifo = games / "list-fifo";
    CHECK(::mkfifo(fifo.c_str(), 0666) == 0);
    std::atomic<int> opened{-1};
    std::thread reader([&] { opened = epic::LineReader(fifo.string()).open() ? 1 : 0; });
    for (int i = 0; i < 200 && opened.load() < 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(opened.load() == 0);
    if (opened.load() < 0) {
      // Still blocked: a writer lets the open return, so the test ends instead of hanging.
      const int unblock = ::open(fifo.c_str(), O_WRONLY | O_NONBLOCK);
      if (unblock >= 0) ::close(unblock);
    }
    reader.join();
    fs::remove(fifo);
  }

  // 0. Two spellings of one path: the measure sizes the one the install keeps, the last (as Steam and GOG do).
  {
    Manifest manifest;
    for (const char* name : {"Data.bin", "data.bin"}) {
      ChunkInfo chunk;
      chunk.guid = Guid{static_cast<std::uint32_t>(manifest.chunks.size() + 1), 0, 0, 0};
      chunk.file_size = manifest.chunks.empty() ? 10 : 70;
      chunk.window_size = 1024;
      FileEntry file;
      file.filename = name;
      file.file_size = manifest.chunks.empty() ? 0 : 123;
      if (file.file_size) file.chunk_parts.push_back({chunk.guid, 0, 123, 0});
      manifest.chunks.push_back(chunk);
      manifest.files.push_back(file);
    }
    const InstalledFiles nothing((scratch / "no-install").string(), /*hash_without_plan=*/false);
    const auto measure = MeasureUpdate(manifest, nothing, std::atomic<bool>{false});
    CHECK(measure.changed == 1 && measure.install_bytes == 123 && measure.staged_bytes == 123);
    CHECK(measure.download_bytes == 70);
  }

  Stub stub;
  const Build one = BuildOne();
  const Build two = BuildTwo();
  stub.build = one;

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
  std::string settings_language = "brazilian";  // Settings › Game language
  stores::EpicInstallRunner runner(
      session, [&] { return StubTransport(stub); }, [&] { return settings_language; }, bundled_exe.string(),
      [&](const std::string& line) {
        std::lock_guard<std::mutex> lk(log_mu);
        logs += line + "\n";
      },
      [](const std::string&) { return std::optional<std::uint64_t>(10ull * 1024 * 1024 * 1024); });
  stores::EpicInstallRunner::Tuning tuning;
  tuning.parallel = 1;
  tuning.pause = [](std::uint32_t, const std::atomic<bool>&) {};
  runner.SetTuning(tuning);
  runner.SetSettleTimeout(std::chrono::milliseconds(50));

  const GameId id = GameId::Epic(kCatalogId);
  const fs::path root = games / ("epic-" + std::string(kCatalogId));
  CHECK(runner.Install(id, root.string(), {}, no_cancel, {}, {}).ok);
  CheckFiles(root, one);
  {
    const auto record = Record(root);
    CHECK(record && record->epic && record->epic->build_version == "1.0.0" && record->language == "brazilian");
    CHECK(record->launches.size() == 1 && record->launches[0].executable == "Bin/Game.exe");
  }
  const auto always = [] { return true; };
  const auto never = [] { return false; };

  // Epic publishes the second build.
  {
    std::lock_guard<std::mutex> lk(stub.mu);
    stub.build = two;
    stub.gets.clear();
  }

  // 1. The details source offers it and sizes it before the player confirms: only the changed and new files' chunks.
  {
    stores::EpicDetailsSource details(session, [&] { return StubTransport(stub); }, user_root.string());
    details.SetInstalled([&](const GameId& game) -> std::optional<installs::InstalledRecord> {
      if (game == id) return Record(root);
      return std::nullopt;
    });
    details.SetInstallRoot([&](const GameId& game) -> std::optional<std::string> {
      if (game == id) return root.string();
      return std::nullopt;
    });
    CHECK(details.CheckInstalled({id, GameId::Steam(10)}, 1));
    std::optional<stores::GameDetails> answer;
    WaitUntil([&] {
      for (auto& d : details.Pump(8)) answer = std::move(d);
      return answer.has_value();
    });
    CHECK(answer->available && answer->windows_installable && !answer->failed);
    CHECK(answer->update.newer && answer->update.target == UpdateTarget("2.0.0", two.sha1));
    const auto check = details.CheckProgress();
    CHECK(check.total == 1 && check.answered == 1 && check.failed == 0 && check.done());

    CHECK(details.Measure({id, {}, {}, true}, 1));
    std::vector<steam::MeasuredSize> sizes;
    WaitUntil([&] {
      for (auto& s : details.PumpMeasured()) sizes.push_back(std::move(s));
      return !sizes.empty();
    });
    std::uint64_t download = 0, staged = 0, install = 0;
    for (const char* path : {"Bin/Game2.exe", "Data/changed.bin", "Data/new/added.bin"}) {
      download += two.chunks.at(two.chunk_of.at(path)).size();
      staged += two.files.at(path).size();
    }
    for (const auto& [path, bytes] : two.files) install += bytes.size();
    CHECK(sizes[0].measured && !sizes[0].failed && sizes[0].request.update);
    CHECK(sizes[0].download_bytes == download && sizes[0].staged_bytes == staged && sizes[0].install_bytes == install);
    CHECK(sizes[0].target == answer->update.target);
    // Measuring is not staging: no chunk was fetched and the game's folder has no work folder.
    CHECK(stub.gets.empty() && !fs::exists(root / ".playden-update"));
    details.Shutdown();
  }

  // 1b. The runtime worker holds the effective UID for a batch (a preparation, a delete: minutes) (#1439): a page is
  //     answered meanwhile, from Epic, instead of waiting on the catalog cache for the batch to end; the cache isn't
  //     written while the batch runs, and is once it has ended.
  {
    const epic::CatalogCache cache(user_root.string());
    CHECK(cache.Remove(kCatalogId));
    std::mutex batch_mu;
    std::condition_variable batch_cv;
    bool held = false, release = false;
    std::thread batch([&] {
      const auto hold = ps5::HoldEffectiveUid();
      std::unique_lock<std::mutex> lk(batch_mu);
      held = true;
      batch_cv.notify_all();
      batch_cv.wait(lk, [&] { return release; });
    });
    {
      std::unique_lock<std::mutex> lk(batch_mu);
      batch_cv.wait(lk, [&] { return held; });
    }
    const auto end_batch = [&] {
      {
        std::lock_guard<std::mutex> lk(batch_mu);
        release = true;
      }
      batch_cv.notify_all();
      batch.join();
    };

    std::mutex lines_mu;
    std::string lines;
    stores::EpicDetailsSource details(session, [&] { return StubTransport(stub); }, user_root.string(),
                                      [&](const std::string& line) {
                                        std::lock_guard<std::mutex> lk(lines_mu);
                                        lines += line + "\n";
                                      });
    details.RequestFirst(id, 1);
    std::optional<stores::GameDetails> answer;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!answer && std::chrono::steady_clock::now() < deadline) {
      for (auto& d : details.Pump(8)) answer = std::move(d);
      if (!answer) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (!answer) {
      std::fprintf(stderr, "the page waited for the runtime batch's effective UID hold\n");
      std::_Exit(1);  // the worker is still blocked on the hold: no clean shutdown
    }
    CHECK(answer->available && answer->windows_installable && !answer->failed && answer->download_bytes > 0);
    {
      std::lock_guard<std::mutex> lk(lines_mu);
      CHECK(lines.find("details catalog cache=busy\n") != std::string::npos);
      CHECK(lines.find("details result=ok\n") != std::string::npos);
    }
    end_batch();
    CHECK(!cache.Load("hct_ns", kCatalogId));

    // The batch over, the page asked again saves the item as before.
    details.Refresh(id, 1, true);
    answer.reset();
    WaitUntil([&] {
      for (auto& d : details.Pump(8)) answer = std::move(d);
      return answer.has_value();
    });
    CHECK(answer->available && !answer->failed);
    CHECK(cache.Load("hct_ns", kCatalogId));
    details.Shutdown();
  }

  // 1c. With the item saved (by the library, fresh) and a batch running: a page that asks Epic leaves the saved item as
  //     it was; and when Epic doesn't answer, the page waits for the batch and answers from the saved item instead of
  //     failing.
  {
    const epic::CatalogCache cache(user_root.string());
    auto saved = cache.Load("hct_ns", kCatalogId);
    CHECK(saved);
    saved->fetched_at_unix_seconds = 1'700'000'000;
    CHECK(cache.Save(*saved));
    stores::EpicDetailsSource details(session, [&] { return StubTransport(stub); }, user_root.string());
    for (const bool catalog_down : {false, true}) {
      {
        std::lock_guard<std::mutex> lk(stub.mu);
        stub.catalog_down = catalog_down;
      }
      std::mutex batch_mu;
      std::condition_variable batch_cv;
      bool held = false, release = false, ended = false;
      std::thread batch([&] {
        {
          const auto hold = ps5::HoldEffectiveUid();
          std::unique_lock<std::mutex> lk(batch_mu);
          held = true;
          batch_cv.notify_all();
          batch_cv.wait(lk, [&] { return release; });
        }
        std::lock_guard<std::mutex> lk(batch_mu);
        ended = true;
        batch_cv.notify_all();
      });
      {
        std::unique_lock<std::mutex> lk(batch_mu);
        batch_cv.wait(lk, [&] { return held; });
      }
      const auto end_batch = [&] {
        std::unique_lock<std::mutex> lk(batch_mu);
        release = true;
        batch_cv.notify_all();
        batch_cv.wait(lk, [&] { return ended; });
      };
      // Epic answering: the batch ends while the item is asked for, so the cache is free again when it would be saved.
      if (!catalog_down) {
        std::lock_guard<std::mutex> lk(stub.mu);
        stub.on_catalog = end_batch;
      }
      details.Refresh(id, 1, true);
      std::optional<stores::GameDetails> answer;
      const auto collect = [&] {
        for (auto& d : details.Pump(8)) answer = std::move(d);
        return answer.has_value();
      };
      if (catalog_down) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));  // it waits for the batch
        CHECK(!collect());
        end_batch();
      }
      batch.join();
      WaitUntil(collect);
      CHECK(answer->available && answer->windows_installable && !answer->failed);
      const auto after = cache.Load("hct_ns", kCatalogId);
      CHECK(after && after->fetched_at_unix_seconds == 1'700'000'000);
    }
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.catalog_down = false;
    }
    details.Shutdown();
  }

  // 2. The drive is unplugged: the update fails at once, the game's folder isn't made again, and nothing is fetched.
  {
    const fs::path away = games / "away";
    fs::rename(root, away);
    const auto result = runner.Update(id, root.string(), {}, no_cancel, {}, {}, always);
    CHECK(!result.ok && !result.canceled && !result.retry_later && !result.failure.empty());
    CHECK(!fs::exists(root));
    CHECK(stub.gets.empty());
    fs::rename(away, root);
  }

  // 3. Canceled during staging: the installed game is as it was, and the update.json says staging.
  {
    // An earlier run's paths list (one path neither build has, one both have, a torn last line) is kept in "paths".
    fs::create_directories(root / ".playden-update");
    WriteAll(root / ".playden-update" / epic::kUpdatePathsName, "f\tEarlier/run.bin\nf\tBin/Game.exe\nf\tTorn");
    // A hard link left at a temporary name is replaced, never written through: the file it shares keeps its bytes.
    const fs::path shared = root.parent_path() / "players-file.txt";
    WriteAll(shared, "the player's");
    for (const std::string name : {std::string(epic::kUpdateOldName), std::string(epic::kUpdatePathsName)})
      fs::create_hard_link(shared, root / ".playden-update" / (name + ".tmp"));
    std::atomic<bool> cancel{false};
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.cancel = &cancel;
      stub.cancel_after = 1;
      stub.chunk_total = 0;
    }
    const auto result = runner.Update(id, root.string(), {}, cancel, {}, {}, always);
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.cancel = nullptr;
      stub.cancel_after = 0;
    }
    CHECK(result.canceled);
    CheckFiles(root, one);
    CHECK(Record(root)->epic->build_version == "1.0.0");
    const auto state = installs::ReadUpdateState(root.string());
    CHECK(state && state->phase == installs::UpdatePhase::kStaging);
    CHECK(fs::is_regular_file(root / ".playden-update/staged"));
    CHECK(!fs::exists(root / ".playden-update/record"));
    CHECK(!fs::exists(root / installs::kFilesChangedName));
    // "paths" names every path either build has, and the earlier run's, each once.
    std::vector<std::string> lines;
    {
      const std::string text = ReadAll(root / ".playden-update" / epic::kUpdatePathsName);
      for (std::size_t start = 0, end; (end = text.find('\n', start)) != std::string::npos; start = end + 1)
        lines.push_back(text.substr(start, end - start));
    }
    const std::set<std::string> unique(lines.begin(), lines.end());
    CHECK(unique.size() == lines.size());
    CHECK(unique.count("f\tEarlier/run.bin") && !unique.count("f\tTorn"));
    CHECK(ReadAll(shared) == "the player's");
    fs::remove(shared);
    for (const Build* build : {&one, &two})
      for (const auto& [path, bytes] : build->files) CHECK(unique.count("f\t" + path));
  }

  // 4. Resumed while the game runs: everything is staged, nothing is put in place, and it waits for the game.
  {
    std::vector<installs::InstallStep> steps;
    std::uint64_t last_total = 0, last_done = 0, last_held = 0;
    const auto result = runner.Update(
        id, root.string(), {}, no_cancel,
        [&](std::uint64_t done, std::uint64_t total, std::uint64_t held) {
          last_done = done;
          last_total = total;
          last_held = held;
        },
        [&](installs::InstallStep step) { steps.push_back(step); }, never);
    CHECK(!result.ok && result.retry_later && result.waiting == installs::InstallRunner::kWaitingForGame);
    // Waiting, it holds every file it staged (the changed and new files), which the drive's free space already counts,
    // so the queue doesn't reserve them again; never the game's unchanged files.
    std::uint64_t staged_size = 0;
    for (const auto& [rel, bytes] : two.files)
      if (const auto old = one.files.find(rel); old == one.files.end() || old->second != bytes) staged_size += bytes.size();
    CHECK(staged_size > 0 && last_held == staged_size);
    CheckFiles(root, one);
    CHECK(Record(root)->epic->build_version == "1.0.0");
    CHECK(stores::EpicUpdateStaged(root.string()));
    CHECK(std::find(steps.begin(), steps.end(), installs::InstallStep::kApplying) == steps.end());
    std::uint64_t download = 0;
    for (const char* path : {"Bin/Game2.exe", "Data/changed.bin", "Data/new/added.bin"})
      download += two.chunks.at(two.chunk_of.at(path)).size();
    CHECK(last_total == download && last_done == download);
    // Unchanged files were never downloaded; each changed one once across the canceled run and this one (the chunk
    // whose fetch the cancel cut short, at most twice).
    std::lock_guard<std::mutex> lk(stub.mu);
    CHECK(!stub.gets.count(two.chunk_of.at("Bin/Game.exe")) && !stub.gets.count(two.chunk_of.at("Data/same.bin")));
    int fetched = 0;
    for (const char* path : {"Bin/Game2.exe", "Data/changed.bin", "Data/new/added.bin"}) {
      CHECK(stub.gets.count(two.chunk_of.at(path)) && stub.gets.at(two.chunk_of.at(path)) <= 2);
      fetched += stub.gets.at(two.chunk_of.at(path));
    }
    CHECK(fetched <= 4 && stub.gets.size() == 3);
  }

  // 5. Staged in full, it goes in place with no session and no network once the game is closed; the apply is
  //    interrupted part way (its first file renamed in), and carried on by the next run.
  {
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.network_down = true;
    }
    CHECK(session.SignOut().ok);
    std::atomic<bool> cancel{false};
    const auto stopped = runner.Update(
        id, root.string(), {}, cancel, {},
        [&](installs::InstallStep step) {
          if (step == installs::InstallStep::kApplying) cancel.store(true);
        },
        always);
    CHECK(stopped.canceled);
    auto state = installs::ReadUpdateState(root.string());
    CHECK(state && state->phase == installs::UpdatePhase::kReplacing);
    std::atomic<bool> partway{false};
    stores::EpicUpdateHooks hooks;
    int renamed = 0;
    hooks.replaced = [&](const std::string&) {
      if (++renamed == 1) partway.store(true);
    };
    const auto applied = stores::ApplyEpicUpdate(root.string(), partway, hooks);
    CHECK(applied.error == EpicInstaller::Outcome::Error::kCanceled && applied.replaced == 1);
    state = installs::ReadUpdateState(root.string());
    CHECK(state && state->phase == installs::UpdatePhase::kReplacing);
    // Past staging, the game running still holds it: asked before anything else.
    const auto held = runner.Update(id, root.string(), {}, no_cancel, {}, {}, never);
    CHECK(held.retry_later && held.waiting == installs::InstallRunner::kWaitingForGame);
    const auto finished = runner.Update(id, root.string(), {}, no_cancel, {}, {}, always);
    CHECK(finished.ok);
    std::uint64_t install = 0;
    for (const auto& [path, bytes] : two.files) install += bytes.size();
    CHECK(finished.install_bytes == install);
    // A second run finds nothing to do: no update.json, a record of the new build.
    CHECK(!installs::ReadUpdateState(root.string()));
  }

  // 6. The game is the second build: the new and changed files in place, the dropped ones (and their folder) gone, the
  //    new launch executable in the record, the language kept, the marker for the next preparation, no work folder.
  {
    CheckFiles(root, two);
    CHECK(!fs::exists(root / "Data/gone.bin") && !fs::exists(root / "Data/Old"));
    const auto record = Record(root);
    CHECK(record && record->epic && record->epic->build_version == "2.0.0" && record->epic->manifest_sha1 == two.sha1);
    CHECK(record->language == "brazilian");
    CHECK(record->launches.size() == 1 && record->launches[0].executable == "Bin/Game2.exe" &&
          record->launches[0].working_directory == "Bin");
    CHECK(fs::is_regular_file(root / installs::kFilesChangedName));
    CHECK(!fs::exists(root / ".playden-update"));
    CHECK(fs::is_regular_file(root / ".playden-epic/epic-launch.exe"));
    const auto header = ReadPlanHeader((root / kPlanPath).string());
    CHECK(header && header->build_version == "2.0.0" && header->manifest_sha1 == two.sha1);
    std::set<std::string> manifests;
    for (const auto& entry : fs::directory_iterator(root / ".playden-epic/manifests"))
      manifests.insert(entry.path().filename().string());
    CHECK(manifests == std::set<std::string>{two.sha1});
    const auto list = ReadAll(root / kFileListName);
    CHECK(list.find("f\tBin/Game2.exe\n") != std::string::npos && list.find("gone.bin") == std::string::npos);
    CHECK(list.find("f\t.playden-epic/epic-launch.exe\n") != std::string::npos);
  }

  // Back online and signed in for the rest.
  {
    std::lock_guard<std::mutex> lk(stub.mu);
    stub.network_down = false;
  }
  CHECK(session_store.Save(seed).ok);
  CHECK(session.Restore(no_cancel).kind == RestoreOutcome::Kind::kSignedIn);

  // 7. Without an installed plan that reads, the files on disk decide: a file the player changed is staged (and put
  //    back), unchanged ones are hashed and not downloaded. A canceled staging is discarded with the game untouched.
  {
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.build = one;
    }
    const fs::path other = games / "other";
    CHECK(runner.Install(id, other.string(), {}, no_cancel, {}, {}).ok);
    WriteAll(other / kPlanPath, "epic-plan\tv1\tdamaged\n");
    WriteAll(other / "Data/same.bin", "edited by the player");
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.build = two;
      stub.gets.clear();
    }
    // Before it is confirmed, the details worker sizes it without reading the game: every file counts as changed
    // (an estimate), nothing is hashed. Staging hashes.
    {
      const InstalledFiles installed(other.string());
      CHECK(!installed.from_plan());
      const InstalledFiles estimate(other.string(), /*hash_without_plan=*/false);
      CHECK(!estimate.Unchanged("Data/same.bin", 1, Sha1Digest{}) && estimate.hashed() == 0);
    }
    // Staged and discarded: the game stays as it was.
    std::atomic<bool> cancel{false};
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.cancel = &cancel;
      stub.cancel_after = 1;
      stub.chunk_total = 0;
    }
    CHECK(runner.Update(id, other.string(), {}, cancel, {}, {}, always).canceled);
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.cancel = nullptr;
      stub.cancel_after = 0;
    }
    CHECK(runner.DiscardUpdate(other.string()).empty());
    CHECK(!fs::exists(other / ".playden-update"));
    CHECK(ReadAll(other / "Data/gone.bin") == one.files.at("Data/gone.bin"));
    CHECK(Record(other)->epic->build_version == "1.0.0");

    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.gets.clear();
    }
    CHECK(runner.Update(id, other.string(), {}, no_cancel, {}, {}, always).ok);
    CheckFiles(other, two);
    std::lock_guard<std::mutex> lk(stub.mu);
    CHECK(!stub.gets.count(two.chunk_of.at("Bin/Game.exe")));
    CHECK(stub.gets.count(two.chunk_of.at("Data/same.bin")) == 1);
  }

  // 7b. Epic names another build while the update is staging: what was staged for the old one goes (never the
  //     installed game's files), the new one is staged afresh, and it goes in place as any other. An unchanged file
  //     the player deleted comes back with the update.
  {
    const Build three = BuildThree();
    const fs::path rebuild = games / "rebuild";
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.build = one;
    }
    CHECK(runner.Install(id, rebuild.string(), {}, no_cancel, {}, {}).ok);
    fs::remove(rebuild / "Data/same.bin");
    std::atomic<bool> cancel{false};
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.build = two;
      stub.cancel = &cancel;
      stub.cancel_after = 2;  // the second build's new file (its first) is staged whole
      stub.chunk_total = 0;
    }
    CHECK(runner.Update(id, rebuild.string(), {}, cancel, {}, {}, always).canceled);
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.cancel = nullptr;
      stub.cancel_after = 0;
      stub.build = three;
    }
    CHECK(fs::is_regular_file(rebuild / ".playden-update/staging/Data/new/added.bin"));
    // A staged folder made a link into another folder: dropping the staged files never removes anything through it.
    const fs::path elsewhere = scratch / "elsewhere";
    fs::create_directories(elsewhere);
    WriteAll(elsewhere / "added.bin", "not the update's");
    fs::remove_all(rebuild / ".playden-update/staging/Data/new");
    fs::create_directory_symlink(elsewhere, rebuild / ".playden-update/staging/Data/new");
    const auto held = runner.Update(id, rebuild.string(), {}, no_cancel, {}, {}, never);
    CHECK(ReadAll(elsewhere / "added.bin") == "not the update's");
    CHECK(held.retry_later && held.waiting == installs::InstallRunner::kWaitingForGame);
    for (const auto& [rel, bytes] : one.files)
      if (rel != "Data/same.bin") CHECK(ReadAll(rebuild / rel) == bytes);
    CHECK(Record(rebuild)->epic->build_version == "1.0.0");
    CHECK(stores::EpicUpdateStaged(rebuild.string()));
    const std::set<std::string> staged_three{"Bin/Game2.exe", "Data/same.bin", "Data/changed.bin", "Data/third.bin"};
    std::set<std::string> in_staging;
    for (const auto& entry : fs::recursive_directory_iterator(rebuild / ".playden-update/staging"))
      if (entry.is_regular_file())
        in_staging.insert(fs::relative(entry.path(), rebuild / ".playden-update/staging").generic_string());
    CHECK(in_staging == staged_three);
    CHECK(runner.Update(id, rebuild.string(), {}, no_cancel, {}, {}, always).ok);
    CheckFiles(rebuild, three);
    CHECK(!fs::exists(rebuild / "Data/new") && !fs::exists(rebuild / "Data/gone.bin"));
    CHECK(Record(rebuild)->epic->build_version == "3.0.0");
  }

  // 7c. A game with a very long file list (here padded past 16 MiB with files the game no longer has) still updates.
  {
    const fs::path big = games / "big-list";
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.build = one;
    }
    CHECK(runner.Install(id, big.string(), {}, no_cancel, {}, {}).ok);
    {
      std::FILE* list = std::fopen((big / ".playden-files").c_str(), "ab");
      CHECK(list != nullptr);
      const std::string tail(120, 'x');
      for (int i = 0; i < 140'000; ++i) std::fprintf(list, "f\tOld/%06d-%s.bin\n", i, tail.c_str());
      std::fclose(list);
    }
    CHECK(fs::file_size(big / ".playden-files") > 16u * 1024 * 1024);
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.build = two;
    }
    const auto updated = runner.Update(id, big.string(), {}, no_cancel, {}, {}, always);
    CHECK(updated.ok);
    CheckFiles(big, two);
    CHECK(Record(big)->epic->build_version == "2.0.0");
    fs::remove_all(big);
  }

  // 8. An ownership-token game updates as other games do, and its record still says it needs the token.
  {
    const fs::path token_game = games / "token";
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.build = one;
      stub.ownership_token = true;
    }
    CHECK(runner.Install(id, token_game.string(), {}, no_cancel, {}, {}).ok);
    CHECK(Record(token_game) && Record(token_game)->epic && Record(token_game)->epic->ownership_token);
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.build = two;
    }
    CHECK(runner.Update(id, token_game.string(), {}, no_cancel, {}, {}, always).ok);
    CheckFiles(token_game, two);
    const auto updated = Record(token_game);
    CHECK(updated && updated->epic && updated->epic->ownership_token && updated->epic->build_version == "2.0.0");
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.ownership_token = false;
    }
    fs::remove_all(token_game);
  }

  // 9. Through the install service: an update job runs the runner's Update and the game is listed as updated.
  {
    const fs::path service_games = scratch / "service-games";
    fs::create_directories(service_games);
    installs::InstallService service({{Store::kEpic, &runner}},
                                     std::vector<installs::InstallVolume>{{installs::InstallService::kPrimaryVolumeId,
                                                                           "Console storage", service_games.string(),
                                                                           true}});
    service.SetSpaceQuery([](const std::string&) { return std::optional<std::uint64_t>(10ull * 1024 * 1024 * 1024); });
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.build = one;
    }
    service.Install(id, std::nullopt, installs::InstallService::kPrimaryVolumeId);
    WaitUntil([&] {
      const auto snap = service.Snapshot();
      return snap.jobs.empty() && !snap.installed.empty() && snap.installed[0].available;
    });
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.build = two;
    }
    CHECK(service.Update(id, {}).empty());
    WaitUntil([&] {
      const auto snap = service.Snapshot();
      return snap.jobs.empty() && !snap.installed.empty() && snap.installed[0].updated;
    });
    const auto snap = service.Snapshot();
    CHECK(snap.installed[0].record && snap.installed[0].record->epic &&
          snap.installed[0].record->epic->build_version == "2.0.0");
    CheckFiles(snap.installed[0].root, two);
  }

  {
    std::lock_guard<std::mutex> lk(log_mu);
    CHECK(logs.find("epic update game=epic-") != std::string::npos);
    CHECK(logs.find(kSecretQueryToken) == std::string::npos && logs.find("eg1~") == std::string::npos);
    CHECK(logs.find("f_token") == std::string::npos && logs.find(scratch.string()) == std::string::npos);
    CHECK(logs.find(kAccountId) == std::string::npos);
  }
  // 10. The apply alone, from a hand-made work folder.
  {
    using Error = epic::EpicInstaller::Outcome::Error;
    const auto sha1_of = [](const std::string& bytes) {
      epic::Sha1 hasher;
      hasher.Update(bytes.data(), bytes.size());
      return hasher.FinalBytes();
    };
    const auto make_work = [](const fs::path& game, const std::string& old_list, const std::string& new_list,
                              const std::string& staged_list) {
      const auto work = game / epic::kUpdateDirName;
      fs::create_directories(work / epic::kUpdateStagingName);
      WriteAll(work / epic::kUpdateOldName, old_list);
      WriteAll(work / epic::kUpdateFilesName, new_list);
      WriteAll(work / epic::kUpdateStagedName, staged_list);
      installs::UpdateState state;
      state.phase = installs::UpdatePhase::kReplacing;
      WriteAll(work / installs::kUpdateStateName, installs::FormatUpdateState(state));
    };
    std::atomic<bool> keep_going{false};

    // a. A staged file that is gone counts as put in place only when the game's copy is the new build's: the old
    //    program left behind stops the update before it names the new build.
    {
      const fs::path game = scratch / "apply-missing";
      fs::create_directories(game / "Bin");
      WriteAll(game / "Bin/Game.exe", "build A program");
      make_work(game, "d\tBin\nf\tBin/Game.exe\n", "d\tBin\nf\tBin/Game.exe\n", "Bin/Game.exe\n");
      epic::PlanEntry exe;
      exe.path = "Bin/Game.exe";
      const std::string build_b = "build B program!";
      exe.size = build_b.size();
      exe.sha1 = sha1_of(build_b);
      epic::PlanHeader header;
      header.build_version = "2.0.0";
      header.manifest_sha1 = std::string(40, 'a');
      header.app_name = "Game";
      header.namespace_id = "ns";
      header.catalog_item_id = std::string(32, 'b');
      fs::create_directories(fs::path(epic::UpdateLayout(game.string()).plan).parent_path());
      CHECK(epic::WritePlanAtomically(epic::UpdateLayout(game.string()), header, {exe}));
      CHECK(stores::ApplyEpicUpdate(game.string(), keep_going).error == Error::kStorage);
      // A link left where the state's temporary copy is written: what it leads to stays as it was.
      const fs::path outside = scratch / "outside.txt";
      WriteAll(outside, "someone else's");
      fs::create_symlink(outside, game / epic::kUpdateDirName / (std::string(installs::kUpdateStateName) + ".tmp"));
      CHECK(installs::ReadUpdateState(game.string()) &&
            installs::ReadUpdateState(game.string())->phase == installs::UpdatePhase::kReplacing);
      // Its copy is the new build's (an earlier run renamed it in): the apply carries on.
      WriteAll(game / "Bin/Game.exe", build_b);
      CHECK(stores::ApplyEpicUpdate(game.string(), keep_going).error == Error::kNone);
      CHECK(ReadAll(game / "Bin/Game.exe") == build_b);
      CHECK(!fs::exists(game / epic::kUpdateDirName));
      CHECK(ReadAll(outside) == "someone else's");
    }

    // b. A name that only changes case in a way the drive folds and FoldCase doesn't (final sigma): the old spelling is
    //    the file just put in place, and stays. Only where the drive ignores case.
    {
      const fs::path probe = scratch / "case-probe";
      fs::create_directories(probe);
      WriteAll(probe / "\xCF\x82.bin", "x");
      if (fs::exists(probe / "\xCE\xA3.bin")) {
        const fs::path game = scratch / "apply-case";
        fs::create_directories(game);
        WriteAll(game / "\xCF\x82.bin", "old");
        make_work(game, "f\t\xCF\x82.bin\n", "f\t\xCE\xA3.bin\n", "\xCE\xA3.bin\n");
        WriteAll(game / epic::kUpdateDirName / epic::kUpdateStagingName / "\xCE\xA3.bin", "new");
        const auto applied = stores::ApplyEpicUpdate(game.string(), keep_going);
        CHECK(applied.error == Error::kNone);
        CHECK(fs::exists(game / "\xCE\xA3.bin") && ReadAll(game / "\xCE\xA3.bin") == "new");
        CHECK(applied.deleted == 0);
      } else {
        std::puts("epic_update: the drive tells cases apart, case-folding apply check skipped");
      }
    }
  }

  // 11. Languages (#1484): a build whose install tags name languages installs the chosen one's files only (the
  //     program from its own folder), an update keeps that language, a language change brings the new language's
  //     files and deletes the old one's, a paused download asked in another language starts over in it, and a record
  //     of every file (an older Playden's) stays so.
  {
    const auto lang_build = [](const std::string& version, std::uint32_t data_seed) {
      return MakeBuild(version,
                       {{"Readme.txt", Pattern(700, 60), 60},
                        {"English/Game.exe", Pattern(4000, 61), 61, "English"},
                        {"English/data.bin", Pattern(3000, data_seed), data_seed, "English"},
                        {"Deutsch/Game.exe", Pattern(4000, 61), 61, "Deutsch"},
                        {"Deutsch/data.bin", Pattern(3200, data_seed + 1), data_seed + 1, "Deutsch"}},
                       "English\\\\Game.exe");
    };
    const Build v1 = lang_build("1.0.0", 62);
    const Build v2 = lang_build("2.0.0", 72);
    const Build v3 = lang_build("3.0.0", 82);
    const auto holds = [](const fs::path& game, const Build& build, const char* folder) {
      for (const auto& [rel, bytes] : build.files)
        if (rel.rfind(folder, 0) == 0 && ReadAll(game / rel) != bytes) return false;
      return true;
    };
    const auto has_folder = [](const fs::path& game, const char* folder) { return fs::exists(game / folder); };
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.build = v1;
      stub.gets.clear();
    }
    const fs::path lang_root = games / "epic-languages";
    installs::InstallOptions german;
    german.language = "german";
    const auto german_change = [] {
      installs::InstallOptions change;
      change.language = "german";
      change.language_choice = true;
      return change;
    };
    CHECK(runner.Install(id, lang_root.string(), german, no_cancel, {}, {}).ok);
    CHECK(holds(lang_root, v1, "Deutsch/") && holds(lang_root, v1, "Readme.txt"));
    CHECK(!has_folder(lang_root, "English"));
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      CHECK(stub.gets.count(v1.chunk_of.at("English/data.bin")) == 0);
    }
    auto record = Record(lang_root);
    CHECK(record && record->epic && record->epic->by_language && record->language == "german");
    CHECK(record->epic->install_tags == std::vector<std::string>{"Deutsch"});
    CHECK(record->launches.size() == 1 && record->launches[0].executable == "Deutsch/Game.exe" &&
          record->launches[0].working_directory == "Deutsch");
    CHECK(record->install_bytes == 700 + 4000 + 3200);

    // The details: the languages, each one's size, the installed game's own; and its update's size in German.
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.build = v2;
      stub.gets.clear();
    }
    {
      stores::EpicDetailsSource details(session, [&] { return StubTransport(stub); }, user_root.string());
      details.SetInstalled([&](const GameId&) { return Record(lang_root); });
      details.SetInstallRoot([&](const GameId&) { return std::optional<std::string>(lang_root.string()); });
      details.SetContentLanguage([] { return std::string("english"); });
      details.Request(id, 1);
      std::optional<stores::GameDetails> answer;
      WaitUntil([&] {
        for (auto& d : details.Pump(8)) answer = std::move(d);
        return answer.has_value();
      });
      CHECK(answer->available && answer->languages == (std::vector<std::string>{"english", "german"}));
      CHECK(answer->install_bytes && *answer->install_bytes == 700 + 4000 + 3200);
      CHECK(answer->versions.size() == 1 && answer->versions[0].name == "public" &&
            answer->versions[0].languages.size() == 2);
      CHECK(answer->versions[0].languages[0].language == "english" &&
            answer->versions[0].languages[0].install_bytes == 700 + 4000 + 3000);
      CHECK(answer->versions[0].languages[1].language == "german" &&
            answer->versions[0].languages[1].install_bytes == 700 + 4000 + 3200);
      CHECK(details.Measure({id, {}, {}, true}, 1));
      std::vector<steam::MeasuredSize> sizes;
      WaitUntil([&] {
        for (auto& size : details.PumpMeasured()) sizes.push_back(std::move(size));
        return !sizes.empty();
      });
      CHECK(sizes[0].measured && sizes[0].staged_bytes == 3200 && sizes[0].install_bytes == 700 + 4000 + 3200);
      details.Shutdown();
    }
    {
      stores::EpicDetailsSource details(session, [&] { return StubTransport(stub); }, user_root.string());
      details.SetContentLanguage([] { return std::string("german"); });
      details.Request(id, 1);
      std::optional<stores::GameDetails> answer;
      WaitUntil([&] {
        for (auto& d : details.Pump(8)) answer = std::move(d);
        return answer.has_value();
      });
      // Not installed: Settings' language decides the game's size.
      CHECK(answer->install_bytes && *answer->install_bytes == 700 + 4000 + 3200);
      details.Shutdown();
    }

    // An update keeps German: only its changed file comes.
    CHECK(runner.Update(id, lang_root.string(), {}, no_cancel, {}, {}, always).ok);
    CHECK(holds(lang_root, v2, "Deutsch/") && !has_folder(lang_root, "English"));
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      CHECK(stub.gets.count(v2.chunk_of.at("English/data.bin")) == 0 &&
            stub.gets.count(v2.chunk_of.at("Deutsch/data.bin")) == 1);
    }
    record = Record(lang_root);
    CHECK(record && record->epic->by_language && record->language == "german" &&
          record->epic->build_version == "2.0.0" && record->launches[0].executable == "Deutsch/Game.exe");

    // A language change, with the same build: English's files come, German's go, the base stays.
    installs::InstallOptions to_english;
    to_english.language = "english";
    to_english.language_choice = true;
    CHECK(runner.Update(id, lang_root.string(), to_english, no_cancel, {}, {}, always).ok);
    CHECK(holds(lang_root, v2, "English/") && holds(lang_root, v2, "Readme.txt"));
    CHECK(!has_folder(lang_root, "Deutsch"));
    record = Record(lang_root);
    CHECK(record && record->epic->by_language && record->language == "english" &&
          record->epic->install_tags == std::vector<std::string>{"English"} &&
          record->launches[0].executable == "English/Game.exe");
    CHECK(ReadAll(lang_root / kFileListName).find("Deutsch") == std::string::npos);

    // An older Playden's record (every file, no language saved with the plan): an update keeps every file.
    {
      auto text = ReadAll(lang_root / installs::kInstallRecordName);
      const auto at = text.find(",\"by_language\":true");
      CHECK(at != std::string::npos);
      text.erase(at, std::string(",\"by_language\":true").size());
      WriteAll(lang_root / installs::kInstallRecordName, text);
      fs::remove(lang_root / (std::string(kPlanPath) + ".language"));
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.build = v3;
    }
    CHECK(runner.Update(id, lang_root.string(), {}, no_cancel, {}, {}, always).ok);
    CHECK(holds(lang_root, v3, "English/") && holds(lang_root, v3, "Deutsch/"));
    record = Record(lang_root);
    CHECK(record && !record->epic->by_language && record->epic->install_tags.empty() &&
          record->launches[0].executable == "English/Game.exe");

    // Paused in German, then asked again in English: the German plan goes and English's files are installed.
    const fs::path paused_root = games / "epic-languages-paused";
    std::atomic<bool> stop{false};
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.cancel = &stop;
      stub.cancel_after = 2;
      stub.chunk_total = 0;
    }
    const auto paused = runner.Install(id, paused_root.string(), german, stop, {}, {});
    CHECK(!paused.ok);
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.cancel = nullptr;
      stub.cancel_after = 0;
    }
    CHECK(ReadAll(paused_root / ".playden-epic/plan.language") == "language german\n");
    installs::InstallOptions english;
    english.language = "english";
    CHECK(runner.Install(id, paused_root.string(), english, no_cancel, {}, {}).ok);
    CHECK(holds(paused_root, v3, "English/") && !fs::exists(paused_root / "Deutsch/data.bin"));
    record = Record(paused_root);
    CHECK(record && record->epic->by_language && record->language == "english");
    {
      std::lock_guard<std::mutex> lk(log_mu);
      CHECK(logs.find("step=plan result=language_changed") != std::string::npos);
    }

    // Following Settings (no language asked), paused in German, resumed after Settings changed to English: the
    // download carries on in German.
    const fs::path settings_root = games / "epic-languages-settings";
    std::atomic<bool> pause{false};
    settings_language = "german";
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.cancel = &pause;
      stub.cancel_after = 1;
      stub.chunk_total = 0;
    }
    CHECK(!runner.Install(id, settings_root.string(), {}, pause, {}, {}).ok);
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.cancel = nullptr;
      stub.cancel_after = 0;
    }
    settings_language = "english";
    {
      std::lock_guard<std::mutex> lk(log_mu);
      logs.clear();
    }
    CHECK(runner.Install(id, settings_root.string(), {}, no_cancel, {}, {}).ok);
    CHECK(holds(settings_root, v3, "Deutsch/") && !has_folder(settings_root, "English"));
    record = Record(settings_root);
    CHECK(record && record->epic->by_language && record->language == "german");
    {
      std::lock_guard<std::mutex> lk(log_mu);
      CHECK(logs.find("language_changed") == std::string::npos && logs.find("step=plan result=resumed") != std::string::npos);
    }
    settings_language = "brazilian";

    // A staged update of every file (the older record above, waiting for the game to close), then a change to German:
    // the staging is made again in German, and the game ends with German's files only.
    const Build v4 = lang_build("4.0.0", 92);
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.build = v4;
    }
    const auto waiting = runner.Update(id, lang_root.string(), {}, no_cancel, {}, {}, never);
    CHECK(!waiting.ok && waiting.retry_later);
    CHECK(stores::EpicUpdateStaged(lang_root.string()));
    CHECK(runner.Update(id, lang_root.string(), german_change(), no_cancel, {}, {}, always).ok);
    CHECK(holds(lang_root, v4, "Deutsch/") && !has_folder(lang_root, "English") && !fs::exists(lang_root / ".playden-update"));
    record = Record(lang_root);
    CHECK(record && record->epic->by_language && record->language == "german" && record->epic->build_version == "4.0.0");

    // A change to English staged and waiting, whose queue line was lost: it comes back with its staging's language
    // only (no "langset"), and still finishes in English.
    const Build v5 = lang_build("5.0.0", 102);
    {
      std::lock_guard<std::mutex> lk(stub.mu);
      stub.build = v5;
    }
    CHECK(runner.Update(id, lang_root.string(), to_english, no_cancel, {}, {}, never).retry_later);
    installs::InstallOptions recovered;
    recovered.language = "english";
    CHECK(runner.Update(id, lang_root.string(), recovered, no_cancel, {}, {}, always).ok);
    CHECK(holds(lang_root, v5, "English/") && !has_folder(lang_root, "Deutsch"));
    record = Record(lang_root);
    CHECK(record && record->epic->by_language && record->language == "english" && record->epic->build_version == "5.0.0");
  }

  std::puts("epic_update: ok");
  return 0;
}
