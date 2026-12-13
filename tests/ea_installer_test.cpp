// SPDX-License-Identifier: GPL-3.0-or-later
// EaInstaller against a CDN served from memory: a fresh install in one language, stops and resumes inside a file,
// dropped connections, expired addresses, a server that ignores Range, damaged bytes, a full drive, a build or a
// language that changes between runs, and download state damaged by a power loss.
#include "ea/installer.h"
#include "ea_zip_builder.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

using namespace playden;
using namespace playden::ea;
using namespace playden::ea::test;
namespace fs = std::filesystem;

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

namespace {

using Error = EaInstaller::Outcome::Error;

Options Zip64() {
  Options options;
  options.zip64 = true;
  return options;
}

std::string Pattern(std::size_t size, std::uint32_t seed) {
  std::string data;
  data.reserve(size);
  std::uint32_t x = seed;
  while (data.size() < size) {
    x = x * 1103515245u + 12345u;
    // Compressible runs and noise, so deflate makes several blocks with matches.
    if ((x >> 28) < 6) data.append(std::min<std::size_t>(size - data.size(), 1 + (x >> 20) % 300), 'a' + (x >> 8) % 26);
    else data.push_back(static_cast<char>(x >> 16));
  }
  return data;
}

const char kManifest[] = R"(<DiPManifest version="4.0">
  <buildMetaData><gameVersion version="2.0.1" /></buildMetaData>
  <contentIDs><contentID>1039093</contentID></contentIDs>
  <runtime><launcher><filePath>[HKEY_LOCAL_MACHINE\SOFTWARE\Test\Game\Install Dir]Game.exe</filePath></launcher></runtime>
  <installMetaData>
    <locales>en_US,fr_FR</locales>
    <localeFilters>
      <includes locale="en_US"><include>/sound/english*.bin</include></includes>
      <includes locale="fr_FR"><include>/sound/french*.bin</include></includes>
    </localeFilters>
  </installMetaData>
</DiPManifest>)";

// The build's files: 3 MB deflated and a 600 KB stored file, a run of small files, a folder with nothing in it.
std::vector<Item> BuildItems(std::uint32_t version) {
  std::vector<Item> items = {
      {"__Installer/installerdata.xml", kManifest, true},
      {"Game.exe", Pattern(300 * 1024, 1 + version), true},
      {"data/", "", false},
      {"data/big.pak", Pattern(3 * 1024 * 1024, 2), true},
      {"data/stored.pak", Pattern(600 * 1024, 3), false},
      {"sound/english.bin", Pattern(500 * 1024, 4), true},
      {"sound/french.bin", Pattern(400 * 1024, 5), true},
      {"saves/", "", false},
      {"empty.txt", "", false},
  };
  for (int i = 0; i < 40; ++i)
    items.push_back({"small/file" + std::to_string(i) + ".txt", Pattern(100 + i * 37, 100 + i), i % 2 == 0});
  return items;
}

// A CDN for one ZIP, its address signed with a generation; the faults a test turns on.
struct Cdn {
  std::mutex mutex;
  std::string zip;
  std::string build = "build-1";
  int generation = 0;
  // Faults.
  std::uint64_t stop_after_bytes = 0;      // set `cancel` once this many body bytes were served
  std::atomic<bool>* cancel = nullptr;
  std::uint64_t cut_every_bytes = 0;       // each response stops (as a timeout) after this many bytes
  int expire_after_requests = -1;          // then every address given so far expires (403)
  int expired_below = 0;
  int ignore_range_times = 0;              // answer 200 (whole file) this many times
  int shift_range_times = 0;               // answer a 206 for the range one byte off this many times
  int corrupt_times = 0;                   // flip a byte of the next responses that carry big.pak's data
  std::uint64_t corrupt_offset = 0;
  bool always_down = false;
  // Counts.
  std::uint64_t served = 0;
  int requests = 0;
  int link_calls = 0;

  EaInstaller::Link Link(const std::string& build_id) {
    std::lock_guard<std::mutex> lock(mutex);
    ++link_calls;
    EaInstaller::Link link;
    if (!build_id.empty() && build_id != build) {
      link.status = EaInstaller::Link::Status::kNoBuild;
      return link;
    }
    link.status = EaInstaller::Link::Status::kOk;
    link.build_id = build;
    link.version = "2.0.1";
    link.url = "https://cdn.test/game.zip?gen=" + std::to_string(++generation);
    return link;
  }

  steam::HttpResponse Serve(const steam::HttpRequest& request, const std::atomic<bool>& stop) {
    steam::HttpResponse response;
    std::uint64_t first = 0, last = 0;
    bool corrupt = false;
    {
      std::lock_guard<std::mutex> lock(mutex);
      ++requests;
      if (always_down) {
        response.error = steam::HttpError::kTimeout;
        return response;
      }
      const auto gen = std::stoi(request.url.substr(request.url.find("gen=") + 4));
      if (requests == expire_after_requests) expired_below = generation + 1;
      if (gen < expired_below) {
        response.status_code = 403;
        return response;
      }
      std::string range;
      for (const auto& [name, value] : request.headers)
        if (name == "Range") range = value;
      CHECK(range.rfind("bytes=", 0) == 0);
      first = std::stoull(range.substr(6, range.find('-') - 6));
      last = std::stoull(range.substr(range.find('-') + 1));
      CHECK(first <= last && last < zip.size());
      CHECK(request.sink_range.empty() || "bytes=" + request.sink_range == range);
      if (shift_range_times > 0) {
        --shift_range_times;
        if (first > 0) --first, --last;
        else if (last + 1 < zip.size()) ++first, ++last;
      }
      if (ignore_range_times > 0) {
        --ignore_range_times;
        response.status_code = 200;  // the real client keeps such a body from the sink (sink_status)
        CHECK(request.sink_status == 206);
        return response;
      }
      if (corrupt_times > 0 && first <= corrupt_offset && corrupt_offset <= last) {
        --corrupt_times;
        corrupt = true;
      }
      response.status_code = 206;
      response.headers.emplace_back("Content-Range", "bytes " + std::to_string(first) + "-" + std::to_string(last) +
                                                         "/" + std::to_string(zip.size()));
      // As the real client does: a 206 for another range than sink_range never reaches the sink.
      if (!request.sink_range.empty() && request.sink_range != std::to_string(first) + "-" + std::to_string(last)) {
        response.range_mismatch = true;
        return response;
      }
    }
    std::string body = zip.substr(first, last - first + 1);
    if (corrupt) body[corrupt_offset - first] ^= 0x5A;
    CHECK(body.size() <= request.max_response_bytes);
    std::uint64_t sent = 0;
    constexpr std::size_t kPiece = 7000;
    while (sent < body.size()) {
      if (stop.load()) {
        response.error = steam::HttpError::kCanceled;
        return response;
      }
      std::size_t piece = std::min<std::size_t>(kPiece, body.size() - sent);
      bool cut = false;
      {
        std::lock_guard<std::mutex> lock(mutex);
        if (cut_every_bytes && sent + piece > cut_every_bytes) {
          piece = static_cast<std::size_t>(cut_every_bytes - sent);
          cut = true;
        }
        served += piece;
        if (stop_after_bytes && served >= stop_after_bytes && cancel) cancel->store(true);
      }
      if (piece > 0 && !request.body_sink(reinterpret_cast<const std::uint8_t*>(body.data() + sent), piece)) {
        response.error = steam::HttpError::kSinkFailed;
        return response;
      }
      sent += piece;
      if (cut) {
        response.error = steam::HttpError::kTimeout;
        return response;
      }
    }
    return response;
  }
};

struct Rig {
  Cdn cdn;
  std::vector<std::string> logs;
  std::mutex log_mutex;
  std::uint64_t free_bytes = 1ull << 40;
  std::atomic<bool>* cancel_at_space_check = nullptr;  // set once the plan is made, as the download starts
  int parallel = 3;
  std::atomic<int> clients{0};

  EaInstaller Installer() {
    EaInstaller::Hooks hooks;
    // Each client checks it is never used by two threads at once, as steam::HttpClient can't be.
    hooks.make_transport = [this]() -> Transport {
      auto busy = std::make_shared<std::atomic<bool>>(false);
      ++clients;
      return [this, busy](const steam::HttpRequest& request, const std::atomic<bool>& stop) {
        CHECK(!busy->exchange(true));
        auto response = cdn.Serve(request, stop);
        busy->store(false);
        return response;
      };
    };
    hooks.link = [this](const std::string& build_id, const std::atomic<bool>&) { return cdn.Link(build_id); };
    hooks.free_bytes = [this](const std::string&) {
      if (cancel_at_space_check) cancel_at_space_check->store(true);
      return std::optional<std::uint64_t>(free_bytes);
    };
    hooks.pause = [](std::uint32_t, const std::atomic<bool>&) {};
    hooks.log = [this](const std::string& line) {
      std::lock_guard<std::mutex> lock(log_mutex);
      // No address or token ever reaches a log line.
      CHECK(line.find("https://") == std::string::npos && line.find("gen=") == std::string::npos);
      logs.push_back(line);
    };
    hooks.parallel = parallel;
    hooks.range_bytes = 256 * 1024;
    hooks.resume_every_bytes = 128 * 1024;
    return EaInstaller(std::move(hooks));
  }
};

std::string ReadFile(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::stringstream text;
  text << in.rdbuf();
  return text.str();
}

// The folder holds exactly the build's files for `language`, as the ZIP has them. The game names its registry key, so
// another language doesn't keep English beside it (ea::InstallSelection).
void CheckInstalled(const fs::path& root, const std::vector<Item>& items, const std::string& language = "english") {
  for (const auto& item : items) {
    const auto path = root / item.path;
    const bool other_language = item.path.rfind("sound/", 0) == 0 && item.path.find(language) == std::string::npos;
    if (item.path.back() == '/') {
      CHECK(fs::is_directory(path));
    } else if (other_language) {
      CHECK(!fs::exists(path));
    } else {
      CHECK(fs::is_regular_file(path));
      CHECK(ReadFile(path) == item.data);
    }
  }
  CHECK(!fs::exists(root / kEaDownloadDirName));
  CHECK(fs::exists(root / kEaPlanPath));
  const auto list = ReadFile(root / kEaFileListName);
  CHECK(list.find("f\tGame.exe\n") != std::string::npos && list.find("d\tsaves\n") != std::string::npos);
  for (const auto& entry : fs::recursive_directory_iterator(root))
    CHECK(entry.path().extension() != ".playden-part");
}

fs::path Fresh(const fs::path& scratch, const char* name) {
  const auto root = scratch / name;
  fs::remove_all(root);
  return root;
}

void TestInstallsOneLanguage(const fs::path& scratch) {
  Rig rig;
  const auto items = BuildItems(1);
  rig.cdn.zip = MakeZip(items, Zip64());
  const auto root = Fresh(scratch, "fresh");
  std::atomic<bool> cancel{false};
  std::vector<EaInstaller::Progress> seen;
  const auto outcome = rig.Installer().Run({root.string(), "english"}, cancel,
                                           [&](const EaInstaller::Progress& p) { seen.push_back(p); });
  CHECK(outcome.error == Error::kNone);
  CHECK(outcome.locale == "en_US" && outcome.language == "english" && outcome.version == "2.0.1");
  CHECK(EaInstaller::SavedLanguage(root.string()) == std::optional<std::string>("english"));
  CHECK(!EaInstaller::SavedLanguage((scratch / "nothing").string()));
  CHECK(outcome.build_id == "build-1");
  CheckInstalled(root, items);
  CHECK(!seen.empty() && seen.back().done == seen.back().total && seen.back().total == outcome.install_bytes);
  CHECK(outcome.files == items.size() - 1 /* French */ - 2 /* folders */);
  // The small files came in a few requests, not one each.
  CHECK(outcome.stats.requests < 40);
  CHECK(rig.clients == 1 + outcome.stats.parallel && outcome.stats.parallel == 3);
  // Run again: the plan and the folder are kept, nothing is downloaded.
  rig.cdn.served = 0;
  CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
  CheckInstalled(root, items);
  CHECK(rig.cdn.served < 1024 * 1024);  // the tail and the first byte only
  CHECK(rig.cdn.served < 300 * 1024);
}

void TestResumesInsideAFile(const fs::path& scratch) {
  for (const int parallel : {1, 3}) {
    Rig rig;
    rig.parallel = parallel;
    const auto items = BuildItems(1);
    rig.cdn.zip = MakeZip(items, Zip64());
    const auto root = Fresh(scratch, "resume");
    std::uint64_t first_run = 0;
    // Stop four times along the way, as Playden closing or a Pause would.
    for (int stop = 1; stop <= 4; ++stop) {
      std::atomic<bool> cancel{false};
      rig.cdn.cancel = &cancel;
      rig.cdn.stop_after_bytes = rig.cdn.served + rig.cdn.zip.size() / 6;
      const auto outcome = rig.Installer().Run({root.string(), "english"}, cancel);
      CHECK(outcome.error == Error::kCanceled);
      if (stop == 1) first_run = rig.cdn.served;
      const auto saved = EaInstaller::SavedProgress(root.string());
      CHECK(saved && saved->done > 0 && saved->done < saved->total);
    }
    CHECK(fs::exists(root / kEaResumeDirPath) && !fs::is_empty(root / kEaResumeDirPath));
    std::atomic<bool> cancel{false};
    rig.cdn.stop_after_bytes = 0;
    const auto outcome = rig.Installer().Run({root.string(), "english"}, cancel);
    CHECK(outcome.error == Error::kNone);
    CHECK(outcome.stats.resumed_files >= 1);
    CheckInstalled(root, items);
    // Everything was downloaded about once: resumes didn't start big.pak again.
    CHECK(rig.cdn.served < rig.cdn.zip.size() + 4 * 300 * 1024);
    CHECK(first_run > 0);
  }
}

void TestNetworkTrouble(const fs::path& scratch) {
  const auto items = BuildItems(1);
  {
    // Every response stops after 50 KB: the download goes on from where each one stopped.
    Rig rig;
    rig.cdn.zip = MakeZip(items, Zip64());
    rig.cdn.cut_every_bytes = 50 * 1024;
    const auto root = Fresh(scratch, "cuts");
    std::atomic<bool> cancel{false};
    const auto outcome = rig.Installer().Run({root.string(), "english"}, cancel);
    CHECK(outcome.error == Error::kNone && outcome.stats.retries > 0);
    CheckInstalled(root, items);
  }
  {
    // The address expires: a new one is asked for, and the download carries on.
    Rig rig;
    rig.cdn.zip = MakeZip(items, Zip64());
    rig.cdn.expire_after_requests = 6;
    rig.cdn.cut_every_bytes = 100 * 1024;
    const auto root = Fresh(scratch, "expired");
    std::atomic<bool> cancel{false};
    const auto outcome = rig.Installer().Run({root.string(), "english"}, cancel);
    CHECK(outcome.error == Error::kNone);
    CHECK(rig.cdn.link_calls >= 2 && outcome.stats.link_fetches >= 2);
    CheckInstalled(root, items);
  }
  {
    // The CDN ignores Range a few times, then serves it.
    Rig rig;
    rig.cdn.zip = MakeZip(items, Zip64());
    rig.cdn.ignore_range_times = 3;
    const auto root = Fresh(scratch, "range-once");
    std::atomic<bool> cancel{false};
    CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
    CheckInstalled(root, items);
  }
  {
    // The CDN never serves ranges: the run stops, nothing of its answers is written.
    Rig rig;
    rig.cdn.zip = MakeZip(items, Zip64());
    rig.cdn.ignore_range_times = 1000;
    const auto root = Fresh(scratch, "range-never");
    std::atomic<bool> cancel{false};
    CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kProtocol);
    CHECK(!fs::exists(root / "Game.exe"));
  }
  {
    // The CDN answers another range a few times, then the one asked for.
    Rig rig;
    rig.cdn.zip = MakeZip(items, Zip64());
    rig.cdn.shift_range_times = 3;
    const auto root = Fresh(scratch, "range-shifted-once");
    std::atomic<bool> cancel{false};
    CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
    CheckInstalled(root, items);
  }
  {
    // The CDN always answers another range: the run stops, nothing of its answers is written.
    Rig rig;
    rig.cdn.zip = MakeZip(items, Zip64());
    rig.cdn.shift_range_times = 1000;
    const auto root = Fresh(scratch, "range-shifted");
    std::atomic<bool> cancel{false};
    CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kProtocol);
    CHECK(!fs::exists(root / "Game.exe"));
  }
  {
    // Down: the run ends as a network wait, and a later one finishes.
    Rig rig;
    rig.cdn.zip = MakeZip(items, Zip64());
    rig.cdn.always_down = true;
    const auto root = Fresh(scratch, "down");
    std::atomic<bool> cancel{false};
    CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNetwork);
    rig.cdn.always_down = false;
    CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
    CheckInstalled(root, items);
  }
}

void TestDamagedBytes(const fs::path& scratch) {
  const auto items = BuildItems(1);
  const auto zip = MakeZip(items, Zip64());
  const auto big = zip.find(items[3].path);  // big.pak's local header name; its data follows
  {
    Rig rig;
    rig.cdn.zip = zip;
    rig.cdn.corrupt_times = 1;
    rig.cdn.corrupt_offset = big + 2000;
    const auto root = Fresh(scratch, "damaged-once");
    std::atomic<bool> cancel{false};
    const auto outcome = rig.Installer().Run({root.string(), "english"}, cancel);
    CHECK(outcome.error == Error::kNone && outcome.stats.redone_files == 1);
    CheckInstalled(root, items);
  }
  {
    Rig rig;
    rig.cdn.zip = zip;
    rig.cdn.corrupt_times = 1000;
    rig.cdn.corrupt_offset = big + 2000;
    const auto root = Fresh(scratch, "damaged-always");
    std::atomic<bool> cancel{false};
    CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kCorrupt);
    CHECK(!fs::exists(root / "data/big.pak"));
  }
}

void TestSpace(const fs::path& scratch) {
  Rig rig;
  const auto items = BuildItems(1);
  rig.cdn.zip = MakeZip(items, Zip64());
  const auto root = Fresh(scratch, "space");
  rig.free_bytes = 1024 * 1024;  // the game needs about 5 MB, plus the margin
  std::atomic<bool> cancel{false};
  CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNoSpace);
  CHECK(!fs::exists(root / "Game.exe"));
  // What is already there counts: once most of the game is in, less room is needed.
  rig.free_bytes = 1ull << 40;
  rig.cdn.cancel = &cancel;
  rig.cdn.stop_after_bytes = rig.cdn.zip.size() / 2;
  CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kCanceled);
  const auto saved = EaInstaller::SavedProgress(root.string());
  CHECK(saved);
  rig.free_bytes = saved->total - saved->done + kEaSpaceMargin;
  cancel.store(false);
  rig.cdn.stop_after_bytes = 0;
  CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
  CheckInstalled(root, items);
}

void TestBuildAndLanguageChanges(const fs::path& scratch) {
  Rig rig;
  const auto old_items = BuildItems(1);
  rig.cdn.zip = MakeZip(old_items, Zip64());
  const auto root = Fresh(scratch, "changes");
  std::atomic<bool> cancel{false};
  CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
  // A new build changes Game.exe and drops one small file: the rest is kept.
  auto new_items = BuildItems(2);
  new_items.pop_back();
  rig.cdn.zip = MakeZip(new_items, Zip64());
  rig.cdn.build = "build-2";
  rig.cdn.served = 0;
  auto outcome = rig.Installer().Run({root.string(), "english"}, cancel);
  CHECK(outcome.error == Error::kNone && outcome.build_id == "build-2");
  CHECK(outcome.stats.kept_files == static_cast<int>(outcome.files) - 1);
  CheckInstalled(root, new_items);
  CHECK(!fs::exists(root / old_items.back().path));
  CHECK(rig.cdn.served < 1024 * 1024);
  // French without room for its audio: the run stops before a byte, and the English audio is still there to play.
  // So it is when the file list can't be read: nothing of the installed game goes then.
  rig.free_bytes = 0;
  fs::permissions(root / kEaFileListName, fs::perms::none);
  CHECK(rig.Installer().Run({root.string(), "french"}, cancel).error == Error::kNoSpace);
  fs::permissions(root / kEaFileListName, fs::perms::owner_read | fs::perms::owner_write);
  CHECK(fs::is_regular_file(root / "sound/english.bin") && !fs::exists(root / "sound/french.bin"));
  CHECK(rig.Installer().Run({root.string(), "french"}, cancel).error == Error::kNoSpace);
  CHECK(fs::is_regular_file(root / "sound/english.bin"));
  // A file the stopped French plan never wrote isn't its to delete when the player goes back to English.
  {
    std::FILE* mine = std::fopen((root / "sound/french.bin").c_str(), "wb");
    CHECK(mine);
    std::fputs("mine", mine);
    std::fclose(mine);
  }
  rig.free_bytes = 0;
  CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNoSpace);
  CHECK(ReadFile(root / "sound/french.bin") == "mine");
  fs::remove(root / "sound/french.bin");
  CHECK(rig.Installer().Run({root.string(), "french"}, cancel).error == Error::kNoSpace);
  rig.free_bytes = 1ull << 40;
  // French stopped once planned (the network or a sign-in gone): the English audio is still there too.
  rig.cancel_at_space_check = &cancel;
  CHECK(rig.Installer().Run({root.string(), "french"}, cancel).error == Error::kCanceled);
  CHECK(fs::is_regular_file(root / "sound/english.bin"));
  rig.cancel_at_space_check = nullptr;
  cancel.store(false);
  // French: the French audio comes and the English goes, nothing else is downloaded again.
  rig.cdn.served = 0;
  outcome = rig.Installer().Run({root.string(), "french"}, cancel);
  CHECK(outcome.error == Error::kNone && outcome.locale == "fr_FR");
  CheckInstalled(root, new_items, "french");
  CHECK(!fs::exists(root / "sound/english.bin") && rig.cdn.served < 1024 * 1024);
  // Back to English: the French audio goes. A language the build lacks: English.
  CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
  CheckInstalled(root, new_items);
  CHECK(!fs::exists(root / "sound/french.bin"));
  CHECK(rig.Installer().Run({root.string(), "japanese"}, cancel).locale == "en_US");
}

// A new build that has a folder where the installed one had a file: the file goes so the folder can be made.
void TestFileBecomesFolder(const fs::path& scratch) {
  Rig rig;
  auto old_items = BuildItems(1);
  old_items.push_back({"extra", "a file", false});
  rig.cdn.zip = MakeZip(old_items, Zip64());
  const auto root = Fresh(scratch, "file-to-folder");
  std::atomic<bool> cancel{false};
  CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
  CHECK(fs::is_regular_file(root / "extra"));
  auto new_items = BuildItems(2);
  new_items.push_back({"extra/inside.bin", Pattern(10 * 1024, 9), true});
  rig.cdn.zip = MakeZip(new_items, Zip64());
  rig.cdn.build = "build-2";
  CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
  CHECK(ReadFile(root / "extra/inside.bin") == new_items.back().data);
}

// An older manifest's <ignore> names the player's settings: installed once, then left as the player made them by a new
// build, a language change, and a build that no longer has the file.
void TestIgnoredFilesStay(const fs::path& scratch) {
  const std::string manifest = R"(<game gameVersion="1.0" manifestVersion="3.0">
  <contentIDs><contentID>70377</contentID></contentIDs>
  <metadata>
    <ignore>/Data/Config.xml</ignore>
    <localeInfo locale="en_US"><title>Game</title><exclude>/lang/de.bin</exclude></localeInfo>
    <localeInfo locale="de_DE"><title>Spiel</title><exclude>/lang/en.bin</exclude></localeInfo>
  </metadata>
</game>)";
  const auto items = [&](std::uint32_t version, bool with_config) {
    std::vector<Item> out = {
        {"__Installer/installerdata.xml", manifest, true},
        {"Game.exe", Pattern(200 * 1024, 10 + version), true},
        {"lang/en.bin", Pattern(50 * 1024, 20), true},
        {"lang/de.bin", Pattern(50 * 1024, 21), true},
    };
    if (with_config) out.push_back({"data/config.xml", Pattern(2 * 1024, 30 + version), true});
    return out;
  };
  Rig rig;
  const auto first = items(1, true);
  rig.cdn.zip = MakeZip(first, Zip64());
  const auto root = Fresh(scratch, "ignored");
  std::atomic<bool> cancel{false};
  CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
  CHECK(ReadFile(root / "data/config.xml") == first.back().data);
  {
    std::FILE* mine = std::fopen((root / "data/config.xml").c_str(), "wb");
    CHECK(mine);
    std::fputs("mine", mine);
    std::fclose(mine);
  }
  // A new build changes the file in its ZIP: the player's stays.
  const auto second = items(2, true);
  rig.cdn.zip = MakeZip(second, Zip64());
  rig.cdn.build = "build-2";
  CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
  CHECK(ReadFile(root / "Game.exe") == second[1].data);
  CHECK(ReadFile(root / "data/config.xml") == "mine");
  // Another language: still the player's.
  CHECK(rig.Installer().Run({root.string(), "german"}, cancel).error == Error::kNone);
  CHECK(fs::is_regular_file(root / "lang/de.bin"));
  CHECK(ReadFile(root / "data/config.xml") == "mine");
  // A build without the file doesn't delete it.
  rig.cdn.zip = MakeZip(items(3, false), Zip64());
  rig.cdn.build = "build-3";
  CHECK(rig.Installer().Run({root.string(), "german"}, cancel).error == Error::kNone);
  CHECK(ReadFile(root / "data/config.xml") == "mine");
}

// The player's file stays when an update's manifest no longer has the <ignore> line that named it, and when the same
// build runs again after the player changed the file's size.
void TestIgnoredFilesFollowUps(const fs::path& scratch) {
  const auto manifest = [](bool ignore) {
    return std::string(R"(<game gameVersion="1.0" manifestVersion="3.0">
  <contentIDs><contentID>70377</contentID></contentIDs>
  <metadata>)") + (ignore ? "<ignore>/Data/Config.xml</ignore>" : "") + R"(
    <localeInfo locale="en_US"><title>Game</title></localeInfo>
  </metadata>
</game>)";
  };
  const auto items = [&](std::uint32_t version, bool ignore) {
    return std::vector<Item>{
        {"__Installer/installerdata.xml", manifest(ignore), true},
        {"Game.exe", Pattern(200 * 1024, 10 + version), true},
        {"data/config.xml", Pattern(2 * 1024, 30 + version), true},
    };
  };
  const auto write_mine = [](const fs::path& path) {
    std::FILE* mine = std::fopen(path.c_str(), "wb");
    CHECK(mine);
    std::fputs("mine", mine);
    std::fclose(mine);
  };
  std::atomic<bool> cancel{false};
  {
    // The same build again: the player's shorter file isn't downloaded over.
    Rig rig;
    rig.cdn.zip = MakeZip(items(1, true), Zip64());
    const auto root = Fresh(scratch, "ignored-rerun");
    CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
    write_mine(root / "data/config.xml");
    CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
    CHECK(ReadFile(root / "data/config.xml") == "mine");
  }
  {
    // A new build whose manifest dropped the <ignore> line: the player's file is neither deleted nor replaced.
    Rig rig;
    rig.cdn.zip = MakeZip(items(1, true), Zip64());
    const auto root = Fresh(scratch, "ignored-rule-dropped");
    CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
    write_mine(root / "data/config.xml");
    const auto second = items(2, false);
    rig.cdn.zip = MakeZip(second, Zip64());
    rig.cdn.build = "build-2";
    CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
    CHECK(ReadFile(root / "Game.exe") == second[1].data);
    CHECK(fs::is_regular_file(root / "data/config.xml") && ReadFile(root / "data/config.xml") == "mine");
    // Later builds that still ship it, without the line: still the player's.
    for (std::uint32_t version = 3; version <= 4; ++version) {
      rig.cdn.zip = MakeZip(items(version, false), Zip64());
      rig.cdn.build = "build-" + std::to_string(version);
      CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
      CHECK(ReadFile(root / "data/config.xml") == "mine");
    }
  }
  {
    // A build that drops both the <ignore> line and the file: the player's file stays.
    Rig rig;
    rig.cdn.zip = MakeZip(items(1, true), Zip64());
    const auto root = Fresh(scratch, "ignored-rule-and-file-dropped");
    CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
    write_mine(root / "data/config.xml");
    auto second = items(2, false);
    second.pop_back();
    rig.cdn.zip = MakeZip(second, Zip64());
    rig.cdn.build = "build-2";
    CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
    CHECK(ReadFile(root / "data/config.xml") == "mine");
  }
  {
    // A run of the same build that stopped while it wrote its journal again: the player's file has no row, and is
    // still not downloaded over.
    Rig rig;
    rig.cdn.zip = MakeZip(items(1, true), Zip64());
    const auto root = Fresh(scratch, "ignored-journal-lost");
    CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
    write_mine(root / "data/config.xml");
    fs::remove(root / kEaDonePath);
    fs::create_directories(root / kEaResumeDirPath);
    { std::ofstream(root / kEaJournalPath) << ""; }
    CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
    CHECK(ReadFile(root / "data/config.xml") == "mine");
  }
  {
    // A wildcard an old build ignored doesn't hold back the game's own files once a build drops it.
    const auto wild = [](bool ignore) {
      return std::string(R"(<game gameVersion="1.0" manifestVersion="3.0">
  <contentIDs><contentID>70377</contentID></contentIDs>
  <metadata>)") + (ignore ? "<ignore>/Data/*.xml</ignore>" : "") + R"(
    <localeInfo locale="en_US"><title>Game</title></localeInfo>
  </metadata>
</game>)";
    };
    const auto build = [&](std::uint32_t version, bool ignore, bool catalog) {
      std::vector<Item> out = {{"__Installer/installerdata.xml", wild(ignore), true},
                               {"Game.exe", Pattern(200 * 1024, 10 + version), true},
                               {"data/config.xml", Pattern(2 * 1024, 30), true}};
      if (catalog) out.push_back({"data/catalog.xml", Pattern(3 * 1024, 50 + version), true});
      return out;
    };
    Rig rig;
    rig.cdn.zip = MakeZip(build(1, true, false), Zip64());
    const auto root = Fresh(scratch, "ignored-wildcard-retired");
    CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
    write_mine(root / "data/config.xml");
    rig.cdn.zip = MakeZip(build(2, false, true), Zip64());
    rig.cdn.build = "build-2";
    CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
    const auto third = build(3, false, true);
    rig.cdn.zip = MakeZip(third, Zip64());
    rig.cdn.build = "build-3";
    CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
    CHECK(ReadFile(root / "data/catalog.xml") == third.back().data);
    CHECK(ReadFile(root / "data/config.xml") == "mine");
  }
}

// Each language's voices in a folder of their own: another language takes the old one's folders too, but not a
// folder the player put a file in.
void TestLanguageFoldersGo(const fs::path& scratch) {
  const std::string manifest = R"(<DiPManifest version="4.0">
  <contentIDs><contentID>1039093</contentID></contentIDs>
  <runtime><launcher><filePath>[HKEY_LOCAL_MACHINE\SOFTWARE\Test\Game\Install Dir]Game.exe</filePath></launcher></runtime>
  <installMetaData>
    <locales>en_US,fr_FR</locales>
    <localeFilters>
      <includes locale="en_US"><include>/voice/en/</include><include>/movies/en/</include></includes>
      <includes locale="fr_FR"><include>/voice/fr/</include><include>/movies/fr/</include></includes>
    </localeFilters>
  </installMetaData>
</DiPManifest>)";
  const std::vector<Item> items = {
      {"__Installer/installerdata.xml", manifest, true},
      {"Game.exe", Pattern(100 * 1024, 40), true},
      {"voice/en/deep/a.bin", Pattern(20 * 1024, 41), true},
      {"voice/en/b.bin", Pattern(20 * 1024, 42), true},
      {"voice/fr/deep/a.bin", Pattern(20 * 1024, 43), true},
      {"movies/en/intro.bik", Pattern(20 * 1024, 44), false},
      {"movies/fr/intro.bik", Pattern(20 * 1024, 45), false},
  };
  Rig rig;
  rig.cdn.zip = MakeZip(items, Zip64());
  const auto root = Fresh(scratch, "language-folders");
  std::atomic<bool> cancel{false};
  CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
  CHECK(fs::is_regular_file(root / "voice/en/deep/a.bin") && !fs::exists(root / "voice/fr"));
  { std::ofstream(root / "movies/en/mine.txt") << "mine"; }
  CHECK(rig.Installer().Run({root.string(), "french"}, cancel).error == Error::kNone);
  CHECK(fs::is_regular_file(root / "voice/fr/deep/a.bin"));
  CHECK(!fs::exists(root / "voice/en") && fs::is_directory(root / "voice"));
  CHECK(!fs::exists(root / "movies/en/intro.bik") && fs::is_regular_file(root / "movies/en/mine.txt"));
  CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
  CHECK(!fs::exists(root / "voice/fr") && fs::is_regular_file(root / "voice/en/b.bin"));
  // The old language's folder is a symlink now: its files are left alone, and so are the empty folders behind it.
  const auto outside = Fresh(scratch, "language-folders-outside");
  fs::create_directories(outside / "en/deep");
  fs::remove_all(root / "voice/en");
  fs::create_directory_symlink(outside / "en", root / "voice/en");
  CHECK(rig.Installer().Run({root.string(), "french"}, cancel).error == Error::kNone);
  CHECK(fs::is_regular_file(root / "voice/fr/deep/a.bin"));
  CHECK(fs::is_directory(outside / "en/deep"));
}

// installerdata.xml is found whatever its case, as the drive spells it, and never through a symlink.
void TestFindsInstallManifest(const fs::path& scratch) {
  const auto root = Fresh(scratch, "manifest-path");
  CHECK(!InstallManifestPath(root.string()));
  fs::create_directories(root / "__installer");
  CHECK(!InstallManifestPath(root.string()));
  { std::ofstream(root / "__installer/InstallerData.xml") << "<x/>"; }
  CHECK(InstallManifestPath(root.string()) == std::optional<std::string>((root / "__installer/InstallerData.xml").string()));
  fs::remove(root / "__installer/InstallerData.xml");
  fs::create_directories(root / "__installer/InstallerData.xml");
  CHECK(!InstallManifestPath(root.string()));
  fs::remove_all(root / "__installer");
  fs::create_directories(root / "real");
  { std::ofstream(root / "real/installerdata.xml") << "<x/>"; }
  fs::create_directory_symlink(root / "real", root / "__Installer");
  CHECK(!InstallManifestPath(root.string()));
  fs::remove(root / "__Installer");
  fs::create_directories(root / "__Installer");
  fs::create_symlink(root / "real/installerdata.xml", root / "__Installer/installerdata.xml");
  CHECK(!InstallManifestPath(root.string()));
}

void TestDamagedState(const fs::path& scratch) {
  Rig rig;
  const auto items = BuildItems(1);
  rig.cdn.zip = MakeZip(items, Zip64());
  const auto root = Fresh(scratch, "power-loss");
  std::atomic<bool> cancel{false};
  rig.cdn.cancel = &cancel;
  rig.cdn.stop_after_bytes = rig.cdn.zip.size() / 2;
  CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kCanceled);
  // A torn journal line, a resume point cut short, a finished file the player deleted.
  { std::ofstream(root / kEaJournalPath, std::ios::app) << "f\t3\t0000"; }
  for (const auto& entry : fs::directory_iterator(root / kEaResumeDirPath)) {
    const auto size = fs::file_size(entry.path());
    fs::resize_file(entry.path(), size / 2);
  }
  fs::remove(root / "Game.exe");
  cancel.store(false);
  rig.cdn.stop_after_bytes = 0;
  CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
  CheckInstalled(root, items);
  // A plan that doesn't read back: a new plan, and the files already there with the same CRC are written again.
  { std::ofstream(root / kEaPlanPath) << "garbage"; }
  CHECK(rig.Installer().Run({root.string(), "english"}, cancel).error == Error::kNone);
  CheckInstalled(root, items);
}

}  // namespace

// Measure reads the build's directory and manifest, writes nothing, and gives each language what an install in it
// takes, the chosen one's as the total.
void TestMeasure(const fs::path& scratch) {
  Rig rig;
  const auto items = BuildItems(1);
  rig.cdn.zip = MakeZip(items, Zip64());
  std::atomic<bool> cancel{false};
  const auto survey = rig.Installer().Measure("french", cancel);
  CHECK(survey.error == Error::kNone && survey.build_id == "build-1" && survey.locale == "fr_FR");
  CHECK(survey.languages.size() == 2 && survey.languages[0].language == "english" &&
        survey.languages[1].language == "french");
  CHECK(survey.download_bytes == survey.languages[1].download_bytes &&
        survey.install_bytes == survey.languages[1].install_bytes);
  CHECK(rig.cdn.served < 200 * 1024);  // the tail (up to 64 KiB of ZIP comment), the directory and the manifest
  for (const auto& each : survey.languages) {
    const auto root = Fresh(scratch, ("measure-" + each.language).c_str());
    const auto outcome = rig.Installer().Run({root.string(), each.language}, cancel);
    CHECK(outcome.error == Error::kNone && outcome.install_bytes == each.install_bytes &&
          outcome.download_bytes == each.download_bytes);
  }
  CHECK(survey.languages[0].install_bytes != survey.languages[1].install_bytes);
  // EA out of reach: said so.
  rig.cdn.always_down = true;
  CHECK(rig.Installer().Measure("french", cancel).error == Error::kNetwork);
}

int main(int argc, char** argv) {
  CHECK(argc == 2);
  const fs::path scratch(argv[1]);
  fs::remove_all(scratch);
  fs::create_directories(scratch);
  TestInstallsOneLanguage(scratch);
  TestResumesInsideAFile(scratch);
  TestNetworkTrouble(scratch);
  TestDamagedBytes(scratch);
  TestSpace(scratch);
  TestBuildAndLanguageChanges(scratch);
  TestFileBecomesFolder(scratch);
  TestIgnoredFilesStay(scratch);
  TestIgnoredFilesFollowUps(scratch);
  TestFindsInstallManifest(scratch);
  TestLanguageFoldersGo(scratch);
  TestDamagedState(scratch);
  TestMeasure(scratch);
  fs::remove_all(scratch);
  std::puts("ea_installer: ok");
  return 0;
}
