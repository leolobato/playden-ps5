#include "update/file_ops.h"
#include "update/update_service.h"
#include "zip_fixture.h"

#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace playden::update;
using playden::steam::HttpRequest;
using playden::steam::HttpResponse;
using zip_fixture::Entry;
#define CHECK(value) do { if (!(value)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #value); std::exit(1); } } while(false)

namespace {
const std::string kLatest = "https://api.github.com/repos/o/r/releases/latest";
const std::string kReleases = "https://api.github.com/repos/o/r/releases?per_page=100";
const std::string kDownload = "https://github.com/o/r/releases/download/v0.3.0/";
const std::string kKitSha = std::string(64, 'c');

std::string Read(const std::string& path) {
  std::string text;
  return ReadSmallFile(path, &text) ? text : "<missing>";
}
// A stand-in for SHA-256 (FNV-1a, 64 hex digits): the service only compares digests.
std::string FakeSha(const std::string& text) {
  std::uint64_t hash = 1469598103934665603ull;
  for (unsigned char c : text) hash = (hash ^ c) * 1099511628211ull;
  char hex[17];
  std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(hash));
  return std::string(hex) + hex + hex + hex;
}
unsigned Mode(const std::string& path) {
  struct stat st{};
  CHECK(stat(path.c_str(), &st) == 0);
  return st.st_mode & 07777;
}
// Everyone can write over the app's files and folders (web file manager and FTP run as other users).
void CheckWritableApp(const std::string& app) {
  CHECK(Mode(app + "/eboot.bin") == 0777);
  CHECK(Mode(app + "/LICENSE") == 0666 && Mode(app + "/sce_sys/param.json") == 0666);
  CHECK(Mode(app + "/assets/a.txt") == 0666 && Mode(app + "/assets/run.elf") == 0777);
  CHECK(Mode(app + "/sce_sys") == 0777 && Mode(app + "/assets") == 0777 && Mode(app + "/assets/deep") == 0777);
  CHECK(Mode(app + "/assets/deep/x.prx") == 0777);
}
void Put(const std::string& path, const std::string& text) {
  CHECK(MakeParents(path));
  CHECK(zip_fixture::Write(path, text));
}

// Fake GitHub: a release, its update manifest and two zips, served with Range support.
struct Server {
  std::map<std::string, std::string> files;
  std::string latest;
  std::string releases;  // the list, newest first
  int kit_downloads = 0;
  int requests = 0;

  HttpResponse operator()(const HttpRequest& request) {
    HttpResponse response;
    std::string range;
    for (const auto& [key, value] : request.headers)
      if (key == "Range") range = value;
    ++requests;
    if (request.url == kLatest || request.url == kReleases) {
      const std::string& body = request.url == kLatest ? latest : releases;
      response.status_code = 200;
      response.body.assign(body.begin(), body.end());
      return response;
    }
    const auto found = files.find(request.url);
    if (found == files.end()) {
      response.status_code = 404;
      return response;
    }
    const std::string& body = found->second;
    if (range.empty()) {
      response.status_code = 200;
      response.body.assign(body.begin(), body.end());
      return response;
    }
    if (request.url.find("kit") != std::string::npos && range != "bytes=0-0") ++kit_downloads;
    const auto dash = range.find('-');
    const std::size_t from = std::stoull(range.substr(6, dash - 6));
    const std::size_t to = std::min<std::size_t>(std::stoull(range.substr(dash + 1)), body.size() - 1);
    response.status_code = 206;
    response.body.assign(body.begin() + from, body.begin() + to + 1);
    response.headers.push_back({"Content-Range", "bytes " + std::to_string(from) + "-" + std::to_string(to) + "/" +
                                                     std::to_string(body.size())});
    return response;
  }
};

std::string AppZip(const std::string& version_text, const std::string& content_version, const std::string& full_version = "") {
  // The app folder at the top, as ProsperoStore installs it, with the tools next to it (0.7.1 and older zips had
  // both one folder down).
  return zip_fixture::Build({{"tools/console_title_deploy.py", "py"},
                             {"FAKE77031/LICENSE", "license"},
                             {"FAKE77031/eboot.bin", "eboot " + version_text},
                             {"FAKE77031/playden-version", full_version.empty() ? version_text + "\n" : full_version},
                             {"FAKE77031/sce_sys/param.json",
                              R"({"titleId":"FAKE77031","contentVersion":")" + content_version + R"("})"},
                             {"FAKE77031/assets/a.txt", "asset " + version_text, 0100600},
                             {"FAKE77031/assets/run.elf", "elf", 0100755},
                             {"FAKE77031/assets/deep/x.prx", "prx", 0100644},
                             {"FAKE77031/logs/", "", 040755}});
}

std::string KitZip() {
  return zip_fixture::Build({{"playden-kit-h-r9/LICENSES/x", "license"},
                             {"playden-kit-h-r9/kitid/manifest.json", kKitSha},
                             {"playden-kit-h-r9/kitid/runtime/wine.bin", std::string(100, 'w')}});
}

void Publish(Server& server, const std::string& tag, const std::string& min_from = "0.2.0",
             const std::string& content_version = "00.003.000", bool with_kit = true, bool with_digests = true,
             const std::string& kit_revision = "r9", const std::string& full_version = "") {
  const std::string version_text = tag.substr(1);
  const std::string app = AppZip(version_text, content_version, full_version);
  const std::string kit = KitZip();
  const std::string manifest =
      R"({"format":1,"app":{"version":")" + version_text + R"(","title_id":"FAKE77031","min_from":")" + min_from +
      R"(","asset":"playden-ps5-)" + version_text + R"(.zip","prefix":"FAKE77031/"},"kit":{"kit_id":"kitid","revision":")" + kit_revision + R"(","manifest_sha256":")" + kKitSha +
      R"(","asset":"playden-kit-h-r9.zip","prefix":"playden-kit-h-r9/kitid/"},"notes":"New things."})";
  server.files[kDownload + "playden-update.json"] = manifest;
  server.files[kDownload + "playden-ps5-" + version_text + ".zip"] = app;
  server.files[kDownload + "playden-kit-h-r9.zip"] = kit;
  auto asset = [&](const std::string& name, const std::string& body) {
    return R"({"name":")" + name + R"(","size":)" + std::to_string(body.size()) +
           (with_digests ? R"(,"digest":"sha256:)" + FakeSha(body) + "\"" : std::string()) +
           R"(,"browser_download_url":")" + kDownload + name + R"("})";
  };
  server.latest = R"({"tag_name":")" + tag + R"(","draft":false,"prerelease":false,"assets":[)" +
                  asset("playden-update.json", manifest) + "," + asset("playden-ps5-" + version_text + ".zip", app) +
                  (with_kit ? "," + asset("playden-kit-h-r9.zip", kit) : std::string()) + "]}";
}

struct Fixture {
  std::string root;
  Server server;
  std::uint64_t free = 1ull << 40;
  UpdateConfig Config(Version current) {
    UpdateConfig config;
    config.latest_release_url = kLatest;
    config.releases_page = "https://github.com/o/r/releases";
    config.installed_root = root + "/homebrew/FAKE77031";
    config.work_root = root + "/playden/self-update";
    config.kits_root = root + "/playden/kits";
    config.appmeta_root = root + "/user/appmeta/FAKE77031";
    config.registered_app_root = root + "/user/app/FAKE77031";
    config.current = current;
    config.fetch = [this](const HttpRequest& request, const std::atomic<bool>&) { return server(request); };
    config.hash_file = [](const std::string& path) -> std::optional<std::string> {
      std::string text;
      if (!ReadSmallFile(path, &text, 64 << 20)) return std::nullopt;
      return FakeSha(text);
    };
    config.verify_kit = [](const std::string& kit_root) -> std::optional<std::string> {
      std::string sha;
      if (!ReadSmallFile(kit_root + "/manifest.json", &sha) || !Exists(kit_root + "/runtime/wine.bin")) return std::nullopt;
      return sha;
    };
    config.free_bytes = [this](const std::string&) -> std::optional<std::uint64_t> { return free; };
    config.wait_before_retry = [](int) {};
    config.now = [] { return std::int64_t{1000}; };
    return config;
  }
};

void Wait(const UpdateService& service) {
  for (int i = 0; i < 2000 && service.Busy(); ++i) usleep(5000);
  CHECK(!service.Busy());
}

// The kit-only install for version 0.3.0, on a console with `installed` as its kit (empty: none).
struct KitOnly {
  Fixture fixture;
  std::string kits;
  explicit KitOnly(const std::string& name, const std::string& installed) {
    fixture.root = zip_fixture::TempFolder(name.c_str());
    kits = fixture.root + "/playden/kits";
    if (!installed.empty()) {
      Put(kits + "/kitid/manifest.json", installed);
      Put(kits + "/kitid/runtime/wine.bin", "old");
    }
  }
  UpdateConfig Config() {
    auto config = fixture.Config({0, 3, 0});
    config.kit_id = "kitid";
    config.kit_manifest_sha256 = kKitSha;
    return config;
  }
};

void Installed(const std::string& root) {
  Put(root + "/homebrew/FAKE77031/eboot.bin", "eboot 0.2.0");
  Put(root + "/homebrew/FAKE77031/sce_sys/param.json", "old param");
  Put(root + "/homebrew/FAKE77031/assets/a.txt", "asset 0.2.0");
  Put(root + "/homebrew/FAKE77031/playden-data/session", "session");
  Put(root + "/user/appmeta/FAKE77031/param.json", "old param");
  Put(root + "/user/app/FAKE77031/sce_sys/param.json", "old param");
  Put(root + "/playden/kits/kitid/manifest.json", std::string(64, 'b'));
  Put(root + "/playden/kits/kitid/runtime/wine.bin", "old");
  Put(root + "/playden/kits/.previous-kitid-1/manifest.json", std::string(64, '7'));
}

// The publisher pack download: archive served under the builds page's packs folder.
const std::string kPackPrefix = "https://builds.playden.club/packs/";
const std::string kPackUrl = kPackPrefix + "9/playden-rgschost-9.tzst";
struct Pack {
  std::string name = "Rockstar Games pack";
  std::string url = kPackUrl;
  std::string archive = "playden-rgschost-9.tzst";
  std::string bytes = std::string(3000, 'p');
  bool ready = false;
  bool install_ok = true;
  bool marks_ready = false;            // an install puts it in place: ready() says so after
  std::vector<std::string> installed;  // what install() was given, read at the time
  void Configure(UpdateConfig& config) {
    UpdateConfig::PublisherPack pack;
    pack.name = name;
    pack.url = url;
    pack.allowed_url_prefix = kPackPrefix;
    pack.archive = archive;
    pack.size = bytes.size();
    pack.sha256 = FakeSha(bytes);
    pack.ready = [this] { return ready; };
    pack.install = [this](const std::string& path, std::string* reason) {
      installed.push_back(Read(path));
      if (!install_ok) *reason = "no room";
      else if (marks_ready) ready = true;
      return install_ok;
    };
    config.packs.push_back(std::move(pack));
  }
};

// The nightly builds list on a builds site: each nightly's app zip and the kit zip, with their SHA-256s.
const std::string kSite = "https://builds.example/";
const std::string kKitPath = "kits/cccccccccccc/playden-kit-h-r9.zip";
std::string Nightly(Server& server, const std::string& version, const std::string& base,
                    const std::string& min_from = "0.2.0", const std::string& kit_sha = kKitSha) {
  const std::string app = AppZip(version, "00.003.000");
  const std::string kit = KitZip();
  const std::string app_path = "builds/playden-ps5-" + version + ".zip";
  server.files[kSite + app_path] = app;
  server.files[kSite + kKitPath] = kit;
  return R"({"version":")" + version + R"(","base":")" + base + R"(","title_id":"FAKE77031","min_from":")" + min_from +
         R"(","notes":"Nightly things.","app":{"path":")" + app_path + R"(","size":)" + std::to_string(app.size()) +
         R"(,"sha256":")" + FakeSha(app) + R"(","prefix":"FAKE77031/"},"kit":{"kit_id":"kitid","revision":"r9",)" +
         R"("manifest_sha256":")" + kit_sha + R"(","path":")" + kKitPath + R"(","size":)" + std::to_string(kit.size()) +
         R"(,"sha256":")" + FakeSha(kit) + R"(","prefix":"playden-kit-h-r9/kitid/"}})";
}
void Feed(Server& server, const std::vector<std::string>& nightlies) {
  std::string list;
  for (const auto& entry : nightlies) list += (list.empty() ? "" : ",") + entry;
  server.files[kSite + "updates.json"] = R"({"format":1,"nightlies":[)" + list + "]}";
}
// A beta release on the fake GitHub, listed in releases.
std::string Beta(Server& server, const std::string& tag) {
  Publish(server, tag, "0.2.0", "00.003.000");
  auto beta = server.latest;
  beta.replace(beta.find("\"prerelease\":false"), 18, "\"prerelease\":true");
  return beta;
}
}  // namespace

int main() {
  // The publisher pack: downloaded and installed with no offer when it is not in place.
  {
    // Off (no URL): nothing runs.
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("pack-off");
    UpdateService off(fixture.Config({0, 3, 0}));
    off.CheckPack();
    CHECK(!off.Busy() && off.Snapshot().pack.phase == PackInstallPhase::kIdle);
    off.Shutdown();

    // In place: not needed, nothing fetched.
    Pack pack;
    pack.ready = true;
    auto config = fixture.Config({0, 3, 0});
    pack.Configure(config);
    UpdateService ready(config);
    ready.CheckPack(); Wait(ready);
    CHECK(ready.Snapshot().pack.phase == PackInstallPhase::kNotNeeded && fixture.server.requests == 0);
    ready.Shutdown();

    // Missing: downloaded from the packs folder, handed to install, and the download removed.
    pack.ready = false;
    fixture.server.files[kPackUrl] = pack.bytes;
    UpdateService fresh(config);
    fresh.CheckPack(); Wait(fresh);
    auto snapshot = fresh.Snapshot();
    CHECK(snapshot.pack.phase == PackInstallPhase::kInstalled);
    CHECK(snapshot.pack.done == pack.bytes.size() && snapshot.pack.total == pack.bytes.size());
    CHECK(pack.installed.size() == 1 && pack.installed[0] == pack.bytes);
    CHECK(!Exists(fixture.root + "/playden/self-update/downloads/playden-rgschost-9.tzst"));
    CHECK(!Exists(fixture.root + "/playden/self-update/downloads/playden-rgschost-9.tzst.part"));
    CHECK(std::string(PackInstallPhaseName(snapshot.pack.phase)) == "installed");
    fresh.Shutdown();

    // Install refused: failed, with the reason in the log only.
    pack.install_ok = false;
    UpdateService refused(config);
    refused.CheckPack(); Wait(refused);
    CHECK(refused.Snapshot().pack.phase == PackInstallPhase::kFailed);
    CHECK(refused.Snapshot().pack.error == "Playden could not install the Rockstar Games pack.");
    refused.Shutdown();
    pack.install_ok = true;

    // Bytes that aren't the pinned archive: failed, nothing installed, nothing kept.
    pack.installed.clear();
    fixture.server.files[kPackUrl] = std::string(3000, 'x');
    UpdateService tampered(config);
    tampered.CheckPack(); Wait(tampered);
    CHECK(tampered.Snapshot().pack.phase == PackInstallPhase::kFailed && pack.installed.empty());
    CHECK(tampered.Snapshot().pack.error.find("Check the network") != std::string::npos);
    CHECK(!Exists(fixture.root + "/playden/self-update/downloads/playden-rgschost-9.tzst.part"));
    tampered.Shutdown();

    // Not on the server (or offline): failed; CheckPack again tries again.
    fixture.server.files.erase(kPackUrl);
    UpdateService missing(config);
    missing.CheckPack(); Wait(missing);
    CHECK(missing.Snapshot().pack.phase == PackInstallPhase::kFailed && pack.installed.empty());
    fixture.server.files[kPackUrl] = pack.bytes;
    missing.CheckPack(); Wait(missing);
    CHECK(missing.Snapshot().pack.phase == PackInstallPhase::kInstalled && pack.installed.size() == 1);
    missing.Shutdown();

    // A URL outside the allowed prefix is never fetched.
    auto elsewhere = config;
    elsewhere.packs[0].url = "https://example.com/packs/9/playden-rgschost-9.tzst";
    fixture.server.files[elsewhere.packs[0].url] = pack.bytes;
    const int before = fixture.server.requests;
    UpdateService outside(elsewhere);
    outside.CheckPack(); Wait(outside);
    CHECK(outside.Snapshot().pack.phase == PackInstallPhase::kFailed && fixture.server.requests == before);
    outside.Shutdown();

    // Cancel: failed as cancelled.
    std::atomic<bool> started{false};
    auto held = config;
    held.fetch = [&](const HttpRequest& request, const std::atomic<bool>& cancel) {
      started = true;
      while (!cancel) usleep(1000);
      HttpResponse response;
      response.error = playden::steam::HttpError::kCanceled;
      (void)request;
      return response;
    };
    UpdateService cancelled(held);
    cancelled.CheckPack();
    for (int i = 0; i < 2000 && !started; ++i) usleep(1000);
    CHECK(cancelled.Snapshot().pack.phase == PackInstallPhase::kDownloading);
    cancelled.Cancel(); Wait(cancelled);
    CHECK(cancelled.Snapshot().pack.phase == PackInstallPhase::kFailed);
    CHECK(cancelled.Snapshot().pack.error == "The Rockstar Games pack download was cancelled.");
    cancelled.Shutdown();
  }
  // Two publishers' packs: each missing one in turn, one in place left alone, and a failure doesn't stop the others.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("pack-two");
    Pack rockstar, ubisoft;
    ubisoft.name = "Ubisoft Connect pack";
    ubisoft.archive = "playden-ubisoft-ps5-9.tzst";
    ubisoft.url = kPackPrefix + "9/" + ubisoft.archive;
    ubisoft.bytes = std::string(2000, 'u');
    rockstar.marks_ready = ubisoft.marks_ready = true;
    fixture.server.files[kPackUrl] = rockstar.bytes;
    fixture.server.files[ubisoft.url] = ubisoft.bytes;
    auto config = fixture.Config({0, 3, 0});
    rockstar.Configure(config);
    ubisoft.Configure(config);

    // Rockstar's fails: Ubisoft's is installed all the same, and counted, while the snapshot shows the failure.
    rockstar.install_ok = false;
    UpdateService first(config);
    first.CheckPack();
    Wait(first);
    CHECK(!first.Snapshot().pack_checking);
    CHECK(first.Snapshot().pack.phase == PackInstallPhase::kFailed && first.Snapshot().pack.name == "Rockstar Games pack");
    CHECK(rockstar.installed.size() == 1 && ubisoft.installed.size() == 1 && first.Snapshot().packs_installed == 1);
    CHECK((first.Snapshot().pack_errors == std::map<std::string, std::string>{
        {"Rockstar Games pack", "Playden could not install the Rockstar Games pack."}}));
    first.Shutdown();

    // Both missing: both installed, the last one named.
    rockstar.install_ok = true;
    rockstar.installed.clear();
    ubisoft.installed.clear();
    ubisoft.ready = false;
    UpdateService both(config);
    both.CheckPack(); Wait(both);
    CHECK(both.Snapshot().pack.phase == PackInstallPhase::kInstalled && both.Snapshot().pack.name == "Ubisoft Connect pack");
    CHECK(both.Snapshot().packs_installed == 2 && both.Snapshot().pack_errors.empty());
    CHECK(rockstar.installed == std::vector<std::string>{rockstar.bytes} && ubisoft.installed == std::vector<std::string>{ubisoft.bytes});
    both.Shutdown();

    // Rockstar's in place: only Ubisoft's is fetched.
    ubisoft.ready = false;
    rockstar.installed.clear();
    ubisoft.installed.clear();
    const int before = fixture.server.requests;
    UpdateService one(config);
    one.CheckPack(); Wait(one);
    CHECK(one.Snapshot().pack.phase == PackInstallPhase::kInstalled && rockstar.installed.empty() &&
          ubisoft.installed.size() == 1 && fixture.server.requests > before);
    one.CheckPack(); Wait(one);
    CHECK(one.Snapshot().pack.phase == PackInstallPhase::kNotNeeded);
    one.Shutdown();
  }
  // With a kit check asked while the pack downloads: the kit check runs after it.
  {
    KitOnly kit("pack-then-kit", "");
    Publish(kit.fixture.server, "v0.3.0");
    kit.fixture.server.releases = "[" + kit.fixture.server.latest + "]";
    Pack pack;
    kit.fixture.server.files[kPackUrl] = pack.bytes;
    auto config = kit.Config();
    pack.Configure(config);
    std::atomic<bool> hold{true};
    config.fetch = [&](const HttpRequest& request, const std::atomic<bool>&) {
      while (hold && request.url == kPackUrl) usleep(1000);
      return kit.fixture.server(request);
    };
    UpdateService service(config);
    service.CheckPack();
    service.CheckKit();
    CHECK(service.Busy() && service.Snapshot().kit.phase == KitInstallPhase::kIdle);
    hold = false;
    Wait(service);
    CHECK(service.Snapshot().pack.phase == PackInstallPhase::kInstalled);
    CHECK(service.Snapshot().kit.phase == KitInstallPhase::kAvailable);
    service.Shutdown();
  }
  // A staged update: skipped, the new Playden checks its own pin.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("pack-staged");
    Installed(fixture.root);
    Publish(fixture.server, "v0.3.0");
    Pack pack;
    fixture.server.files[kPackUrl] = pack.bytes;
    auto config = fixture.Config({0, 2, 0});
    pack.Configure(config);
    UpdateService service(config);
    service.Check(false); Wait(service);
    service.Install(); Wait(service);
    CHECK(service.Snapshot().phase == UpdatePhase::kStaged);
    service.CheckPack(); Wait(service);
    CHECK(service.Snapshot().pack.phase == PackInstallPhase::kIdle && pack.installed.empty());
    service.Shutdown();
  }
  // Skip this version (#1085): saved, so a later start finds it quietly; it still installs; a newer one isn't quiet.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("skip-version");
    Installed(fixture.root);
    Publish(fixture.server, "v0.3.0");
    // A busy worker takes no skip: the caller asks again later.
    std::atomic<bool> hold{true};
    auto held = fixture.Config({0, 2, 0});
    held.fetch = [&](const HttpRequest& request, const std::atomic<bool>&) {
      while (hold) usleep(1000);
      return fixture.server(request);
    };
    UpdateService busy(held);
    busy.Check(false);
    const Version shown{0, 3, 0};
    CHECK(busy.Busy() && !busy.SkipAvailable(shown));
    hold = false;
    Wait(busy);
    CHECK(busy.Snapshot().phase == UpdatePhase::kAvailable && !busy.Snapshot().quiet);
    CHECK(!Exists(fixture.root + "/playden/self-update/declined-version"));
    // A skip of another version than the available one (the dialog showed an older offer) saves nothing.
    CHECK(busy.SkipAvailable(Version{0, 2, 5}));
    Wait(busy);
    CHECK(!busy.Snapshot().quiet && !Exists(fixture.root + "/playden/self-update/declined-version"));
    CHECK(busy.SkipAvailable(shown));
    Wait(busy);
    CHECK(busy.Snapshot().quiet && Read(fixture.root + "/playden/self-update/declined-version") == "0.3.0\n");
    busy.Shutdown();
    UpdateService later(fixture.Config({0, 2, 0}));
    later.Check(false); Wait(later);
    CHECK(later.Snapshot().phase == UpdatePhase::kAvailable && later.Snapshot().quiet);
    CHECK(later.SkipAvailable(shown));  // already skipped: nothing to do
    later.Install(); Wait(later);
    CHECK(later.Snapshot().phase == UpdatePhase::kStaged);
    later.Shutdown();
    Publish(fixture.server, "v0.4.0", "0.2.0", "00.004.000");
    UpdateService newer(fixture.Config({0, 2, 0}));
    newer.Check(false); Wait(newer);
    CHECK(newer.Snapshot().phase == UpdatePhase::kAvailable && newer.Snapshot().available.ToString() == "0.4.0" &&
          !newer.Snapshot().quiet);
    newer.Shutdown();
  }
  // Opt-in selects by version, never GitHub list order; disabling never downgrades.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("beta-track");
    Installed(fixture.root);
    Publish(fixture.server, "v0.7.1-beta.2", "0.7.0", "00.007.001");
    auto beta = fixture.server.latest;
    beta.replace(beta.find("\"prerelease\":false"), 18, "\"prerelease\":true");
    fixture.server.releases = "[{\"tag_name\":\"v99.0.0\",\"draft\":true,\"assets\":[]}," + beta +
        ",{\"tag_name\":\"nightly\",\"prerelease\":true,\"assets\":[]},"
        "{\"tag_name\":\"v0.7.0\",\"assets\":[]}]";
    fixture.server.latest = R"({"tag_name":"v0.7.0","assets":[]})";
    auto config = fixture.Config({0, 7, 0});
    config.track = UpdateTrack::kBeta;
    UpdateService service(config);
    service.Check(true); Wait(service);
    CHECK(service.Snapshot().phase == UpdatePhase::kAvailable);
    CHECK(service.Snapshot().available.ToString() == "0.7.1-beta.2");
    // A stable release wins over every beta of its version, even if listed last.
    Publish(fixture.server, "v0.7.1", "0.7.0", "00.007.001");
    fixture.server.releases = "[" + beta + "," + fixture.server.latest + "]";
    service.Check(true); Wait(service);
    CHECK(service.Snapshot().available.ToString() == "0.7.1");
    config.current = *ParseVersion("0.7.1-beta.2");
    config.track = UpdateTrack::kStable;
    Publish(fixture.server, "v0.7.0", "0.7.0", "00.007.000");
    UpdateService stable(config);
    stable.Check(true); Wait(stable);
    CHECK(stable.Snapshot().phase == UpdatePhase::kUpToDate);
    fixture.server.latest = beta;
    stable.Check(true); Wait(stable);
    CHECK(stable.Snapshot().phase == UpdatePhase::kUpToDate);
    Publish(fixture.server, "v0.7.1-beta.3", "0.7.1-beta.2", "00.007.001");
    fixture.server.releases = "[" + fixture.server.latest + "]";
    stable.SetTrack(UpdateTrack::kBeta);
    stable.Check(true); Wait(stable);
    CHECK(stable.Snapshot().available.ToString() == "0.7.1-beta.3");
    stable.Install(); Wait(stable);
    CHECK(stable.Snapshot().phase == UpdatePhase::kStaged);
    // The local override uses the same opt-in rule and needs no GitHub request.
    config.track = UpdateTrack::kBeta;
    config.local_release_dir = fixture.root + "/local";
    auto local_release = fixture.server.latest;
    local_release.replace(local_release.find("\"prerelease\":false"), 18, "\"prerelease\":true");
    Put(config.local_release_dir + "/release.json", local_release);
    Put(config.local_release_dir + "/playden-update.json", fixture.server.files[kDownload + "playden-update.json"]);
    const int before = fixture.server.requests;
    UpdateService local(config);
    local.Check(true); Wait(local);
    CHECK(local.Snapshot().phase == UpdatePhase::kAvailable);
    CHECK(fixture.server.requests == before);
    // The tag must match the full manifest version, including beta number.
    auto mismatch = fixture.server.files[kDownload + "playden-update.json"];
    mismatch.replace(mismatch.find("0.7.1-beta.3"), 12, "0.7.1-beta.4");
    Put(config.local_release_dir + "/playden-update.json", mismatch);
    local.Check(true); Wait(local);
    CHECK(local.Snapshot().phase == UpdatePhase::kFailed);
  }
  // A nightly build is offered its version's stable release, and its betas when they are opted in; its
  // notes link to the page that lists the nightlies.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("nightly-track");
    Installed(fixture.root);
    Publish(fixture.server, "v0.7.0", "0.7.0", "00.007.000");
    auto config = fixture.Config(*ParseVersion("0.7.1-nightly.20261027.1"));
    config.nightly_page = "https://builds.example/";
    UpdateService before(config);
    before.Start();
    before.Check(true); Wait(before);
    CHECK(before.Snapshot().phase == UpdatePhase::kUpToDate);  // an older release is no update
    CHECK(before.Snapshot().current_notes_url == "https://builds.example/");
    Publish(fixture.server, "v0.7.1-beta.1", "0.7.0", "00.007.001");
    auto beta = fixture.server.latest;
    beta.replace(beta.find("\"prerelease\":false"), 18, "\"prerelease\":true");
    fixture.server.releases = "[" + beta + "]";
    config.track = UpdateTrack::kBeta;
    UpdateService betas(config);
    betas.Check(true); Wait(betas);
    CHECK(betas.Snapshot().phase == UpdatePhase::kAvailable && betas.Snapshot().available.ToString() == "0.7.1-beta.1");
    Publish(fixture.server, "v0.7.1", "0.7.0", "00.007.001");
    config.track = UpdateTrack::kStable;
    UpdateService stable(config);
    stable.Check(true); Wait(stable);
    CHECK(stable.Snapshot().phase == UpdatePhase::kAvailable && stable.Snapshot().available.ToString() == "0.7.1");
  }
  // A nightly built on a release isn't offered that release or an older one, only a newer one.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("nightly-base");
    Installed(fixture.root);
    const auto beta_named = [&](const char* tag) {
      Publish(fixture.server, tag, "0.7.0", "00.007.001");
      auto beta = fixture.server.latest;
      beta.replace(beta.find("\"prerelease\":false"), 18, "\"prerelease\":true");
      return beta;
    };
    auto config = fixture.Config(*ParseVersion("0.7.1-nightly.20261027.1"));
    config.nightly_base = *ParseVersion("0.7.1-beta.1");
    config.track = UpdateTrack::kBeta;
    const auto beta1 = beta_named("v0.7.1-beta.1");
    fixture.server.releases = "[" + beta1 + "]";
    UpdateService same(config);
    same.Check(true); Wait(same);
    CHECK(same.Snapshot().phase == UpdatePhase::kUpToDate);
    const auto beta2 = beta_named("v0.7.1-beta.2");
    fixture.server.releases = "[" + beta2 + "," + beta1 + "]";
    UpdateService newer(config);
    newer.Check(true); Wait(newer);
    CHECK(newer.Snapshot().phase == UpdatePhase::kAvailable && newer.Snapshot().available.ToString() == "0.7.1-beta.2");
    Publish(fixture.server, "v0.7.1", "0.7.0", "00.007.001");
    config.track = UpdateTrack::kStable;
    UpdateService stable(config);
    stable.Check(true); Wait(stable);
    CHECK(stable.Snapshot().phase == UpdatePhase::kAvailable && stable.Snapshot().available.ToString() == "0.7.1");
    // A base older than the nightly's own version changes nothing, and neither does one on a non-nightly build.
    auto older_base = fixture.Config(*ParseVersion("0.7.1-nightly.20261027.1"));
    older_base.nightly_base = *ParseVersion("0.7.0");
    older_base.track = UpdateTrack::kBeta;
    fixture.server.releases = "[" + beta_named("v0.7.1-beta.1") + "]";
    UpdateService older(older_base);
    older.Check(true); Wait(older);
    CHECK(older.Snapshot().phase == UpdatePhase::kAvailable && older.Snapshot().available.ToString() == "0.7.1-beta.1");
    auto not_nightly = fixture.Config(*ParseVersion("0.7.0"));
    not_nightly.nightly_base = *ParseVersion("0.7.1-beta.1");
    not_nightly.track = UpdateTrack::kBeta;
    UpdateService plain(not_nightly);
    plain.Check(true); Wait(plain);
    CHECK(plain.Snapshot().phase == UpdatePhase::kAvailable && plain.Snapshot().available.ToString() == "0.7.1-beta.1");
    // A release that updates only from the base accepts the nightly built on it, and no other nightly.
    Publish(fixture.server, "v0.7.1-beta.2", "0.7.1-beta.1", "00.007.001");
    fixture.server.releases = "[" + fixture.server.latest + "]";
    config.track = UpdateTrack::kBeta;
    UpdateService from_base(config);
    from_base.Check(true); Wait(from_base);
    CHECK(from_base.Snapshot().phase == UpdatePhase::kAvailable);
    config.nightly_base.reset();
    UpdateService no_base(config);
    no_base.Check(true); Wait(no_base);
    CHECK(no_base.Snapshot().phase == UpdatePhase::kFailed);
  }
  // An update staged before a nightly built on that release was put in place is dropped at the next start.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("nightly-base-staged");
    Installed(fixture.root);
    Publish(fixture.server, "v0.7.1-beta.1", "0.7.0", "00.007.001");
    fixture.server.releases = "[" + fixture.server.latest + "]";
    auto config = fixture.Config(*ParseVersion("0.7.1-nightly.20261027.1"));
    config.track = UpdateTrack::kBeta;
    {
      UpdateService service(config);
      service.Start();
      service.Check(true); Wait(service);
      service.Install(); Wait(service);
      CHECK(service.Snapshot().phase == UpdatePhase::kStaged);
    }
    {
      UpdateService still(config);
      still.Start(); Wait(still);
      CHECK(still.Snapshot().phase == UpdatePhase::kStaged);
    }
    config.nightly_base = *ParseVersion("0.7.1-beta.1");
    UpdateService based(config);
    based.Start(); Wait(based);
    CHECK(based.Snapshot().phase != UpdatePhase::kStaged);
  }
  // The nightly track (nightly-updates): with betas on, the newest of stable, beta and nightly is offered. A nightly
  // sits right after the release it was built on, and its files come from the builds site only.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("nightly-updates");
    Installed(fixture.root);
    const auto beta1 = Beta(fixture.server, "v0.3.0-beta.1");
    const auto beta2 = Beta(fixture.server, "v0.3.0-beta.2");
    fixture.server.releases = "[" + beta2 + "," + beta1 + "]";
    fixture.server.latest = R"({"tag_name":"v0.2.0","assets":[]})";
    Feed(fixture.server, {Nightly(fixture.server, "0.3.0-nightly.20261121.1", "0.3.0-beta.1"),
                          Nightly(fixture.server, "0.3.0-nightly.20261123.1", "0.3.0-beta.2"),
                          Nightly(fixture.server, "0.3.0-nightly.20261122.1", "0.3.0-beta.2")});
    auto config = fixture.Config(*ParseVersion("0.3.0-beta.2"));
    config.nightly_page = kSite;
    config.nightly_site = kSite;
    config.track = UpdateTrack::kNightly;
    // Betas off: the list isn't read, whatever the feature says.
    auto stable_only = config;
    stable_only.track = UpdateTrack::kStable;
    const int before_off = fixture.server.requests;
    UpdateService off(stable_only);
    off.Check(true); Wait(off);
    CHECK(off.Snapshot().phase == UpdatePhase::kUpToDate && fixture.server.requests == before_off + 1);
    // Feature off: GitHub only.
    auto no_feature = config;
    no_feature.nightly_site.clear();
    UpdateService github_only(no_feature);
    github_only.Check(true); Wait(github_only);
    CHECK(github_only.Snapshot().phase == UpdatePhase::kUpToDate);
    // The beta track with the feature on: betas only, the list isn't read.
    {
      auto beta_track = config;
      beta_track.track = UpdateTrack::kBeta;
      std::vector<std::string> asked;
      beta_track.fetch = [&](const HttpRequest& request, const std::atomic<bool>&) {
        asked.push_back(request.url);
        return fixture.server(request);
      };
      UpdateService betas(beta_track);
      betas.Check(true); Wait(betas);
      CHECK(betas.Snapshot().phase == UpdatePhase::kUpToDate);
      for (const auto& url : asked) CHECK(url.rfind(kSite, 0) != 0);
      // A running nightly that moves down to Beta or Stable is offered neither a newer nightly nor the beta it was
      // built on: nothing until a newer build on that track is out.
      beta_track.current = *ParseVersion("0.3.0-nightly.20261122.1");
      beta_track.nightly_base = *ParseVersion("0.3.0-beta.2");
      for (const auto track : {UpdateTrack::kBeta, UpdateTrack::kStable}) {
        beta_track.track = track;
        UpdateService down(beta_track);
        down.Check(true); Wait(down);
        CHECK(down.Snapshot().phase == UpdatePhase::kUpToDate);
      }
      for (const auto& url : asked) CHECK(url.rfind(kSite, 0) != 0);
      // The nightly track offers the newer nightly; moving to Beta before Install drops it.
      beta_track.track = UpdateTrack::kNightly;
      UpdateService moved(beta_track);
      moved.Check(true); Wait(moved);
      CHECK(moved.Snapshot().phase == UpdatePhase::kAvailable &&
            moved.Snapshot().available.ToString() == "0.3.0-nightly.20261123.1");
      CHECK(moved.SetTrack(UpdateTrack::kBeta) && !moved.SetTrack(UpdateTrack::kBeta));
      moved.Install(); Wait(moved);
      CHECK(moved.Snapshot().phase == UpdatePhase::kUpToDate);
      CHECK(!Exists(fixture.root + "/playden/self-update/stage/0.3.0-nightly.20261123.1"));
      moved.Shutdown();
      // Beta chosen while a Nightly check reads the list: the check starts over on Beta and offers nothing.
      {
        auto racing = beta_track;
        UpdateService* running = nullptr;
        racing.fetch = [&](const HttpRequest& request, const std::atomic<bool>&) {
          if (request.url == std::string(kSite) + "updates.json") running->SetTrack(UpdateTrack::kBeta);
          return fixture.server(request);
        };
        UpdateService service(racing);
        running = &service;
        service.Check(true); Wait(service);
        CHECK(service.Snapshot().phase == UpdatePhase::kUpToDate);
        service.Shutdown();
      }
      // Beta chosen during the nightly's download stops it (no Cancel from the player)...
      {
        auto racing = beta_track;
        UpdateService* running = nullptr;
        bool switched = false;
        int zips_after = 0;  // app zips asked for after the switch
        racing.fetch = [&](const HttpRequest& request, const std::atomic<bool>&) {
          if (request.url.find(".zip") != std::string::npos) {
            if (switched) zips_after += request.url.find("playden-ps5-") != std::string::npos;
            else {
              switched = true;
              CHECK(running->SetTrack(UpdateTrack::kBeta));
            }
          }
          return fixture.server(request);
        };
        UpdateService service(racing);
        running = &service;
        service.Check(true); Wait(service);
        service.Install(); Wait(service);
        CHECK(switched && service.Snapshot().phase != UpdatePhase::kStaged);
        CHECK(zips_after == 0);  // the cancel stops at the runtime kit: the app is never downloaded
        CHECK(!Exists(fixture.root + "/playden/self-update/stage/0.3.0-nightly.20261123.1"));
        service.Shutdown();
      }
      // ...and one chosen before the download shows (here, while free space is checked) is not staged either.
      {
        auto racing = beta_track;
        UpdateService* running = nullptr;
        racing.free_bytes = [&](const std::string&) -> std::optional<std::uint64_t> {
          running->SetTrack(UpdateTrack::kBeta);
          return std::nullopt;
        };
        UpdateService service(racing);
        running = &service;
        service.Check(true); Wait(service);
        CHECK(service.Snapshot().available.ToString() == "0.3.0-nightly.20261123.1");
        service.Install(); Wait(service);
        CHECK(service.Snapshot().phase == UpdatePhase::kAvailable);
        CHECK(!Exists(fixture.root + "/playden/self-update/stage/0.3.0-nightly.20261123.1"));
        service.Install(); Wait(service);
        CHECK(service.Snapshot().phase == UpdatePhase::kUpToDate);
        service.Shutdown();
      }
      // The nightly's runtime kit may be staged already; the next install reuses it. Later checks expect none.
      RemoveTree(fixture.root + "/playden/kits/.next-kitid-r9");
      // A newer beta than the nightly's base is offered on Beta.
      const auto beta3 = Beta(fixture.server, "v0.3.0-beta.3");
      fixture.server.releases = "[" + beta3 + "," + beta2 + "," + beta1 + "]";
      beta_track.track = UpdateTrack::kBeta;
      UpdateService next_beta(beta_track);
      next_beta.Check(true); Wait(next_beta);
      CHECK(next_beta.Snapshot().phase == UpdatePhase::kAvailable &&
            next_beta.Snapshot().available.ToString() == "0.3.0-beta.3");
      next_beta.Shutdown();
      fixture.server.releases = "[" + beta2 + "," + beta1 + "]";
    }
    // On: the newest nightly on beta.2, not the one on beta.1 nor list order; notes link to the builds page.
    UpdateService service(config);
    service.Start();
    service.Check(true); Wait(service);
    auto snapshot = service.Snapshot();
    CHECK(snapshot.phase == UpdatePhase::kAvailable && snapshot.available.ToString() == "0.3.0-nightly.20261123.1");
    CHECK(snapshot.notes == "Nightly things." && snapshot.notes_url == kSite && snapshot.kit_needed);
    service.Install(); Wait(service);
    CHECK(service.Snapshot().phase == UpdatePhase::kStaged);
    CHECK(Read(fixture.root + "/playden/kits/.next-kitid-r9/manifest.json") == kKitSha);
    service.Shutdown();
    // A restart keeps the staged nightly: it is newer than beta.2 because of its base.
    {
      UpdateService restarted(config);
      restarted.Start(); Wait(restarted);
      CHECK(restarted.Snapshot().phase == UpdatePhase::kStaged &&
            restarted.Snapshot().available.ToString() == "0.3.0-nightly.20261123.1");
      restarted.RequestRestart();
      restarted.Shutdown();
      CHECK(restarted.ApplyAtQuit());
    }
    // (Above the nightly was applied. Below, a staged nightly off the Nightly track, at a check and at a start.)
    {
      Installed(fixture.root);
      UpdateService staging(config);
      staging.Check(true); Wait(staging);
      staging.Install(); Wait(staging);
      CHECK(staging.Snapshot().phase == UpdatePhase::kStaged);
      // Beta chosen: the check that follows removes the staged nightly and finds nothing on Beta.
      CHECK(staging.SetTrack(UpdateTrack::kBeta));
      staging.Check(true); Wait(staging);
      CHECK(staging.Snapshot().phase == UpdatePhase::kUpToDate);
      CHECK(!Exists(fixture.root + "/playden/self-update/stage/0.3.0-nightly.20261123.1"));
      staging.Shutdown();
      // Staged again on Nightly, then started on Beta: removed at the start.
      UpdateService again(config);
      again.Check(true); Wait(again);
      again.Install(); Wait(again);
      CHECK(again.Snapshot().phase == UpdatePhase::kStaged);
      again.Shutdown();
      auto beta_start = config;
      beta_start.track = UpdateTrack::kBeta;
      UpdateService started(beta_start);
      started.Start(); Wait(started);
      CHECK(started.Snapshot().phase != UpdatePhase::kStaged);
      CHECK(!Exists(fixture.root + "/playden/self-update/stage/0.3.0-nightly.20261123.1"));
      started.Shutdown();
      // Staged on Nightly and started on Nightly: kept, and applied as before.
      UpdateService third(config);
      third.Check(true); Wait(third);
      third.Install(); Wait(third);
      third.Shutdown();
      UpdateService kept(config);
      kept.Start(); Wait(kept);
      CHECK(kept.Snapshot().phase == UpdatePhase::kStaged);
      kept.RequestRestart();
      kept.Shutdown();
      CHECK(kept.ApplyAtQuit());
    }
    CHECK(Read(fixture.root + "/homebrew/FAKE77031/eboot.bin") == "eboot 0.3.0-nightly.20261123.1");
    CHECK(Read(fixture.root + "/playden/kits/kitid/manifest.json") == kKitSha);
    // The nightly starts: confirmed, and up to date while GitHub still lists beta.2 and the list still lists it.
    {
      auto swapped = config;
      swapped.current = *ParseVersion("0.3.0-nightly.20261123.1");
      swapped.nightly_base = *ParseVersion("0.3.0-beta.2");
      UpdateService confirmed(swapped);
      confirmed.Start();
      CHECK(confirmed.Snapshot().finished_message == "Playden was updated to 0.3.0-nightly.20261123.1.");
      confirmed.Check(true); Wait(confirmed);
      CHECK(confirmed.Snapshot().phase == UpdatePhase::kUpToDate);
      confirmed.Shutdown();
    }
    RemoveTree(fixture.root + "/playden/self-update");
    // A beta newer than every nightly's base wins.
    const auto beta3 = Beta(fixture.server, "v0.3.0-beta.3");
    fixture.server.releases = "[" + beta3 + "," + beta2 + "]";
    UpdateService newer_beta(config);
    newer_beta.Check(true); Wait(newer_beta);
    CHECK(newer_beta.Snapshot().available.ToString() == "0.3.0-beta.3");
    newer_beta.Shutdown();
    fixture.server.releases = "[" + beta2 + "]";
    // A list that can't be read leaves GitHub's answer.
    const auto feed = fixture.server.files[kSite + "updates.json"];
    fixture.server.files[kSite + "updates.json"] = "not json";
    UpdateService broken(config);
    broken.Check(true); Wait(broken);
    CHECK(broken.Snapshot().phase == UpdatePhase::kUpToDate);
    broken.Shutdown();
    fixture.server.files[kSite + "updates.json"] = feed;
    // The running nightly: a later one on the same base is offered, the same one is no update.
    auto nightly_config = config;
    nightly_config.current = *ParseVersion("0.3.0-nightly.20261122.1");
    nightly_config.nightly_base = *ParseVersion("0.3.0-beta.2");
    UpdateService running(nightly_config);
    running.Check(true); Wait(running);
    CHECK(running.Snapshot().available.ToString() == "0.3.0-nightly.20261123.1");
    running.Shutdown();
    nightly_config.current = *ParseVersion("0.3.0-nightly.20261123.1");
    UpdateService newest(nightly_config);
    newest.Check(true); Wait(newest);
    CHECK(newest.Snapshot().phase == UpdatePhase::kUpToDate);
    newest.Shutdown();
    // Bytes that don't match the list's SHA-256 are refused.
    auto& served = fixture.server.files[kSite + "builds/playden-ps5-0.3.0-nightly.20261123.1.zip"];
    served[served.size() / 2] ^= 1;
    UpdateService tampered(config);
    tampered.Install(); Wait(tampered);
    CHECK(tampered.Snapshot().phase == UpdatePhase::kFailed);
    CHECK(!Exists(fixture.root + "/playden/self-update/stage/0.3.0-nightly.20261123.1"));
    tampered.Shutdown();
    // A nightly that can't update from this version says so.
    Feed(fixture.server, {Nightly(fixture.server, "0.3.0-nightly.20261124.1", "0.3.0-beta.2", "0.3.0")});
    UpdateService too_old(config);
    too_old.Check(true); Wait(too_old);
    CHECK(too_old.Snapshot().phase == UpdatePhase::kFailed);
    too_old.Shutdown();
    // A redirect off the builds site is never followed.
    Feed(fixture.server, {Nightly(fixture.server, "0.3.0-nightly.20261124.2", "0.3.0-beta.2")});
    auto redirected = config;
    std::vector<std::string> asked;
    redirected.fetch = [&](const HttpRequest& request, const std::atomic<bool>&) {
      asked.push_back(request.url);
      if (request.url.find("/builds/") != std::string::npos) {
        HttpResponse response;
        response.status_code = 302;
        response.headers.push_back({"Location", "https://github.com/o/r/releases/download/v0.3.0/x.zip"});
        return response;
      }
      return fixture.server(request);
    };
    UpdateService elsewhere(redirected);
    elsewhere.Install(); Wait(elsewhere);
    CHECK(elsewhere.Snapshot().phase == UpdatePhase::kFailed);
    for (const auto& url : asked) CHECK(url.find("github.com/o/r/releases/download") == std::string::npos);
    elsewhere.Shutdown();
    RemoveTree(fixture.root);
  }
  // Console testing: updates.json and the zips it names, by file name, in the local folder; nothing from the site.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("nightly-local");
    Installed(fixture.root);
    fixture.server.releases = "[]";
    const std::string local = fixture.root + "/local";
    Server site;
    const auto entry = Nightly(site, "0.3.0-nightly.20261123.1", "0.2.0");
    Put(local + "/updates.json", R"({"format":1,"nightlies":[)" + entry + "]}");
    Put(local + "/playden-ps5-0.3.0-nightly.20261123.1.zip", site.files[kSite + "builds/playden-ps5-0.3.0-nightly.20261123.1.zip"]);
    Put(local + "/playden-kit-h-r9.zip", site.files[kSite + kKitPath]);
    auto config = fixture.Config({0, 2, 0});
    config.nightly_site = kSite;
    config.track = UpdateTrack::kNightly;
    config.local_release_dir = local;
    std::vector<std::string> asked;
    config.fetch = [&](const HttpRequest& request, const std::atomic<bool>&) {
      asked.push_back(request.url);
      return fixture.server(request);
    };
    UpdateService service(config);
    service.Check(true); Wait(service);
    CHECK(service.Snapshot().available.ToString() == "0.3.0-nightly.20261123.1");
    service.Install(); Wait(service);
    CHECK(service.Snapshot().phase == UpdatePhase::kStaged);
    for (const auto& url : asked) CHECK(url.rfind(kSite, 0) != 0);
    service.Shutdown();
    RemoveTree(fixture.root);
  }
  // A running nightly takes its own kit from the builds site when the list names it with the kit it trusts.
  {
    KitOnly test("kit-nightly-site", "");
    test.fixture.server.releases = "[]";
    Feed(test.fixture.server, {Nightly(test.fixture.server, "0.4.0-nightly.20261122.1", "0.3.0")});
    auto config = test.Config();
    config.current = *ParseVersion("0.4.0-nightly.20261122.1");
    config.nightly_site = kSite;
    UpdateService service(config);
    service.CheckKit(); Wait(service);
    CHECK(service.Snapshot().kit.phase == KitInstallPhase::kAvailable &&
          service.Snapshot().kit.version == "0.4.0-nightly.20261122.1");
    service.InstallKit(); Wait(service);
    CHECK(service.Snapshot().kit.phase == KitInstallPhase::kInstalled);
    CHECK(Read(test.kits + "/kitid/manifest.json") == kKitSha);
    service.Shutdown();
    // The list naming another kit for this build: not used, and GitHub has none.
    KitOnly other("kit-nightly-site-other", "");
    other.fixture.server.releases = "[]";
    Feed(other.fixture.server, {Nightly(other.fixture.server, "0.4.0-nightly.20261122.1", "0.3.0", "0.2.0",
                                        std::string(64, 'd'))});
    auto other_config = other.Config();
    other_config.current = *ParseVersion("0.4.0-nightly.20261122.1");
    other_config.nightly_site = kSite;
    UpdateService refused(other_config);
    refused.CheckKit(); Wait(refused);
    CHECK(refused.Snapshot().kit.phase == KitInstallPhase::kUnavailable);
    refused.Shutdown();
  }
  // Opting out during a download and cancelling must not leave a beta installable.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("beta-cancel-opt-out");
    Installed(fixture.root);
    Publish(fixture.server, "v0.7.1-beta.1", "0.7.0", "00.007.001");
    fixture.server.releases = "[" + fixture.server.latest + "]";
    fixture.server.latest = R"({"tag_name":"v0.7.0","assets":[]})";
    auto config = fixture.Config({0, 7, 0});
    config.track = UpdateTrack::kBeta;
    UpdateService* running = nullptr;
    bool cancelled = false;
    config.fetch = [&](const HttpRequest& request, const std::atomic<bool>&) {
      if (!cancelled && request.url.find(".zip") != std::string::npos) {
        cancelled = true;
        running->SetTrack(UpdateTrack::kStable);
        running->Check(true);
        running->Cancel();
      }
      return fixture.server(request);
    };
    UpdateService service(config);
    running = &service;
    service.Check(true); Wait(service);
    CHECK(service.Snapshot().phase == UpdatePhase::kAvailable);
    service.Install(); Wait(service);
    CHECK(cancelled && service.Snapshot().phase == UpdatePhase::kAvailable);
    service.Install(); Wait(service);
    CHECK(service.Snapshot().phase == UpdatePhase::kUpToDate);
    RemoveTree(fixture.root);
  }
  // Present full-version metadata must be readable and match, even for stable packages.
  for (const auto& metadata : {std::string(65, 'x'), std::string("0.7.1-beta.9\n")}) {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("bad-full-version");
    Installed(fixture.root);
    Publish(fixture.server, "v0.7.1", "0.7.0", "00.007.001", true, true, "r9", metadata);
    UpdateService service(fixture.Config({0, 7, 0}));
    service.Install(); Wait(service);
    CHECK(service.Snapshot().phase == UpdatePhase::kFailed);
    RemoveTree(fixture.root);
  }
  // First run on a console without a kit: the running version's kit is found and put in place at once.
  {
    KitOnly test("kit-fresh", "");
    Publish(test.fixture.server, "v0.3.0");
    test.fixture.server.releases = "[" + test.fixture.server.latest + "]";
    UpdateService service(test.Config());
    service.Start();
    service.CheckKit();
    Wait(service);
    auto kit = service.Snapshot().kit;
    CHECK(kit.phase == KitInstallPhase::kAvailable && !kit.replaces && kit.version == "0.3.0");
    CHECK(kit.download_bytes == test.fixture.server.files[kDownload + "playden-kit-h-r9.zip"].size());
    CHECK(service.Snapshot().phase == UpdatePhase::kIdle);  // the update's own state is untouched
    service.InstallKit();
    Wait(service);
    kit = service.Snapshot().kit;
    CHECK(kit.phase == KitInstallPhase::kInstalled);
    CHECK(Read(test.kits + "/kitid/manifest.json") == kKitSha && Read(test.kits + "/kitid/runtime/wine.bin").size() == 100);
    CHECK(!Exists(test.kits + "/.next-kitid-r9") && !Exists(test.kits + "/.staging-kitid-r9"));
    CHECK(ListFolder(test.fixture.root + "/playden/self-update/downloads").empty());
    // Installed: the next check needs nothing, and asks GitHub for nothing.
    const int requests = test.fixture.server.requests;
    service.CheckKit();
    Wait(service);
    CHECK(service.Snapshot().kit.phase == KitInstallPhase::kNotNeeded && test.fixture.server.requests == requests);
    service.Shutdown();
  }
  // A nightly has no release of its own: the newest release before it provides the kit when it names the same
  // kit, and a newer release (its version's stable) is never used.
  {
    KitOnly test("kit-nightly", "");
    Publish(test.fixture.server, "v0.3.0");
    const auto older = test.fixture.server.latest;
    test.fixture.server.releases = "[{\"tag_name\":\"v0.4.0\",\"assets\":[]}," + older + "]";
    auto config = test.Config();
    config.current = *ParseVersion("0.4.0-nightly.20261027.1");
    UpdateService service(config);
    service.Start();
    service.CheckKit();
    Wait(service);
    auto kit = service.Snapshot().kit;
    CHECK(kit.phase == KitInstallPhase::kAvailable && kit.version == "0.3.0");
    service.InstallKit();
    Wait(service);
    CHECK(service.Snapshot().kit.phase == KitInstallPhase::kInstalled);
    service.Shutdown();
    // One naming another kit is not used.
    KitOnly other("kit-nightly-other", "");
    Publish(other.fixture.server, "v0.3.0");
    other.fixture.server.releases = "[" + other.fixture.server.latest + "]";
    auto other_config = other.Config();
    other_config.current = *ParseVersion("0.4.0-nightly.20261027.1");
    other_config.kit_manifest_sha256 = std::string(64, 'd');
    UpdateService refused(other_config);
    refused.Start();
    refused.CheckKit();
    Wait(refused);
    CHECK(refused.Snapshot().kit.phase == KitInstallPhase::kUnavailable);
    refused.Shutdown();
    // A nightly built on a release takes its kit from that release, though it sorts after the nightly.
    KitOnly based("kit-nightly-base", "");
    Publish(based.fixture.server, "v0.4.0-beta.1");
    based.fixture.server.releases = "[" + based.fixture.server.latest + "]";
    auto based_config = based.Config();
    based_config.current = *ParseVersion("0.4.0-nightly.20261027.1");
    based_config.nightly_base = *ParseVersion("0.4.0-beta.1");
    UpdateService from_base(based_config);
    from_base.Start();
    from_base.CheckKit();
    Wait(from_base);
    CHECK(from_base.Snapshot().kit.phase == KitInstallPhase::kAvailable && from_base.Snapshot().kit.version == "0.4.0-beta.1");
    from_base.Shutdown();
  }
  // Another kit is installed: the right one replaces it, and the old one is left as a ".replaced-" leftover.
  {
    KitOnly test("kit-replace", std::string(64, 'b'));
    Publish(test.fixture.server, "v0.3.0");
    test.fixture.server.releases = "[" + test.fixture.server.latest + "]";
    UpdateService service(test.Config());
    service.InstallKit();  // checks first
    Wait(service);
    const auto kit = service.Snapshot().kit;
    CHECK(kit.phase == KitInstallPhase::kInstalled && kit.replaces);
    CHECK(Read(test.kits + "/kitid/manifest.json") == kKitSha);
    CHECK(Read(test.kits + "/.replaced-kitid-1000/manifest.json") == std::string(64, 'b'));
    service.Shutdown();
  }
  // Reinstall: the installed kit is this version's (it passes its check) but one of its files was changed. It is
  // downloaded again and put in place with no offer first; the one it replaces is a ".replaced-" leftover.
  {
    KitOnly test("kit-reinstall", kKitSha);  // wine.bin reads "old": a changed file
    Publish(test.fixture.server, "v0.3.0");
    test.fixture.server.releases = "[" + test.fixture.server.latest + "]";
    UpdateService service(test.Config());
    service.CheckKit();
    Wait(service);
    CHECK(service.Snapshot().kit.phase == KitInstallPhase::kNotNeeded && test.fixture.server.kit_downloads == 0);
    service.ReinstallKit();
    Wait(service);
    const auto kit = service.Snapshot().kit;
    CHECK(kit.phase == KitInstallPhase::kInstalled && kit.reinstall && kit.replaces);
    CHECK(test.fixture.server.kit_downloads == 1);
    CHECK(Read(test.kits + "/kitid/manifest.json") == kKitSha && Read(test.kits + "/kitid/runtime/wine.bin").size() == 100);
    CHECK(Read(test.kits + "/.replaced-kitid-1000/runtime/wine.bin") == "old");
    CHECK(!Exists(test.kits + "/.next-kitid-r9") && !Exists(test.kits + "/.staging-kitid-r9"));
    // A ready copy next to it is not taken either: the download is what is trusted.
    Put(test.kits + "/.next-kitid-r9/manifest.json", kKitSha);
    Put(test.kits + "/.next-kitid-r9/runtime/wine.bin", "stale");
    RemoveTree(test.kits + "/.replaced-kitid-1000");
    service.ReinstallKit();
    Wait(service);
    CHECK(service.Snapshot().kit.phase == KitInstallPhase::kInstalled && test.fixture.server.kit_downloads == 2);
    CHECK(Read(test.kits + "/kitid/runtime/wine.bin").size() == 100);
    CHECK(service.Snapshot().kit_installs == 2 && service.Snapshot().kit_reinstalls_done == 2);
    service.Shutdown();
  }
  // Cancel that comes after the download and unpacking (while the swap waits for root) still keeps the
  // installed kit, and leaves nothing on offer.
  {
    KitOnly test("kit-reinstall-cancel", kKitSha);
    Publish(test.fixture.server, "v0.3.0");
    test.fixture.server.releases = "[" + test.fixture.server.latest + "]";
    auto config = test.Config();
    UpdateService* running = nullptr;
    const std::string next = test.kits + "/.next-kitid-r9";
    config.as_root = [&](const std::function<bool()>& work) {
      if (running && Exists(next)) running->Cancel();  // the new copy is ready: the next root step is the swap
      return work();
    };
    UpdateService service(std::move(config));
    running = &service;
    service.ReinstallKit();
    Wait(service);
    CHECK(service.Snapshot().kit.phase == KitInstallPhase::kIdle && service.Snapshot().kit_reinstalls_done == 1);
    CHECK(service.Snapshot().kit_installs == 0 && Read(test.kits + "/kitid/runtime/wine.bin") == "old");
    service.Shutdown();
  }
  // A build whose kit no release has: the reinstall stops at the check and leaves the installed kit alone.
  {
    KitOnly test("kit-reinstall-none", kKitSha);
    Publish(test.fixture.server, "v0.2.0");
    test.fixture.server.releases = "[" + test.fixture.server.latest + "]";
    UpdateService service(test.Config());
    service.ReinstallKit();
    Wait(service);
    CHECK(service.Snapshot().kit.phase == KitInstallPhase::kUnavailable && service.Snapshot().kit.reinstall);
    CHECK(Read(test.kits + "/kitid/runtime/wine.bin") == "old" && test.fixture.server.kit_downloads == 0);
    service.Shutdown();
  }
  // Only a missing or older kit is replaced: a newer one (a development kit) or the same version built elsewhere
  // stays, and nothing is downloaded. An older one is offered as before.
  {
    const auto kit_manifest = [](const std::string& version) {
      return R"({"schema":"playden-prospero-kit/1","runtime":{"artifact_revision":"f729534-kit-)" + version + R"("}})";
    };
    for (const char* kept : {"0.13-dev.20261023.1", "0.12"}) {
      KitOnly test(std::string("kit-kept-") + kept, kit_manifest(kept));
      Publish(test.fixture.server, "v0.3.0", "0.2.0", "00.003.000", true, true, "0.12");
      test.fixture.server.releases = "[" + test.fixture.server.latest + "]";
      UpdateService service(test.Config());
      service.InstallKit();  // checks first
      Wait(service);
      CHECK(service.Snapshot().kit.phase == KitInstallPhase::kNotNeeded);
      CHECK(Read(test.kits + "/kitid/manifest.json") == kit_manifest(kept) && test.fixture.server.kit_downloads == 0);
      service.Shutdown();
    }
    KitOnly test("kit-older-version", kit_manifest("0.11"));
    Publish(test.fixture.server, "v0.3.0", "0.2.0", "00.003.000", true, true, "0.12");
    test.fixture.server.releases = "[" + test.fixture.server.latest + "]";
    UpdateService service(test.Config());
    service.CheckKit();
    Wait(service);
    CHECK(service.Snapshot().kit.phase == KitInstallPhase::kAvailable && service.Snapshot().kit.replaces);
    service.Shutdown();
  }
  // The running version's release left the kit zip out (its kit did not change): an older release has it.
  {
    KitOnly test("kit-older", "");
    Publish(test.fixture.server, "v0.2.0");
    const std::string older = test.fixture.server.latest;
    Publish(test.fixture.server, "v0.3.0", "0.2.0", "00.003.000", false);
    Publish(test.fixture.server, "v0.4.0");  // newer than this version: never its kit's source
    const std::string newer = test.fixture.server.latest;
    Publish(test.fixture.server, "v0.3.0", "0.2.0", "00.003.000", false);
    test.fixture.server.releases = "[" + newer + "," + test.fixture.server.latest + "," + older + "]";
    UpdateService service(test.Config());
    service.CheckKit();
    Wait(service);
    const auto kit = service.Snapshot().kit;
    CHECK(kit.phase == KitInstallPhase::kAvailable && kit.version == "0.2.0");
    service.Shutdown();
  }
  // A staged update brings its kit at the restart: the kit-only install leaves it alone, even when asked.
  {
    KitOnly test("kit-staged", "");
    Installed(test.fixture.root);
    unlink((test.kits + "/kitid/manifest.json").c_str());  // no complete kit
    Publish(test.fixture.server, "v0.3.0");
    test.fixture.server.releases = "[" + test.fixture.server.latest + "]";
    auto config = test.Config();
    config.current = {0, 2, 0};
    UpdateService service(std::move(config));
    service.Check(true);
    Wait(service);
    service.Install();
    Wait(service);
    CHECK(service.Snapshot().phase == UpdatePhase::kStaged && Exists(test.kits + "/.next-kitid-r9"));
    service.CheckKit();
    Wait(service);
    CHECK(service.Snapshot().kit.phase == KitInstallPhase::kIdle);
    service.InstallKit();
    Wait(service);
    CHECK(service.Snapshot().kit.phase == KitInstallPhase::kIdle && Exists(test.kits + "/.next-kitid-r9"));
    service.Shutdown();
  }
  // A replaced kit (here one uploaded over FTP) is removed at the next start.
  {
    KitOnly test("kit-leftover", kKitSha);
    Put(test.kits + "/.replaced-kitid-5/manifest.json", std::string(64, 'b'));
    Put(test.kits + "/.replaced-kitid-5/runtime/wine.bin", "old");
    UpdateService service(test.Config());
    service.Start();
    CHECK(!Exists(test.kits + "/.replaced-kitid-5"));
    service.Shutdown();
  }
  // A swap that stopped between its two renames left no installed kit: the newest one it moved aside goes back
  // at the next start, before leftovers are removed.
  {
    KitOnly test("kit-half-swap", "");
    Put(test.kits + "/.replaced-kitid-5/manifest.json", std::string(64, 'b'));
    Put(test.kits + "/.replaced-kitid-7/manifest.json", kKitSha);
    Put(test.kits + "/.replaced-kitid-7/runtime/wine.bin", "kept");
    Put(test.kits + "/.replaced-kitid-x/manifest.json", std::string(64, 'c'));  // not a time: never taken
    UpdateService service(test.Config());
    service.Start();
    CHECK(Read(test.kits + "/kitid/runtime/wine.bin") == "kept");
    CHECK(!Exists(test.kits + "/.replaced-kitid-5") && !Exists(test.kits + "/.replaced-kitid-7"));
    service.Shutdown();
  }
  // A development build has no release, and a release made with another kit doesn't offer it.
  {
    KitOnly test("kit-none", "");
    Publish(test.fixture.server, "v0.2.0");
    test.fixture.server.releases = "[" + test.fixture.server.latest + "]";
    UpdateService service(test.Config());
    service.CheckKit();
    Wait(service);
    CHECK(service.Snapshot().kit.phase == KitInstallPhase::kUnavailable);
    auto other = test.Config();
    other.kit_manifest_sha256 = std::string(64, 'd');
    Publish(test.fixture.server, "v0.3.0");
    test.fixture.server.releases = "[" + test.fixture.server.latest + "]";
    UpdateService another(std::move(other));
    another.CheckKit();
    Wait(another);
    CHECK(another.Snapshot().kit.phase == KitInstallPhase::kUnavailable);
    CHECK(!Exists(test.kits + "/kitid"));
    service.Shutdown();
    another.Shutdown();
  }
  // Full run: check, install (kit and app), restart, swap, then confirm on the next start.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("service");
    Installed(fixture.root);
    Publish(fixture.server, "v0.3.0");
    UpdateService service(fixture.Config({0, 2, 0}));
    service.Start();
    CHECK(service.Snapshot().phase == UpdatePhase::kIdle);
    service.Check(true);
    Wait(service);
    auto snapshot = service.Snapshot();
    CHECK(snapshot.phase == UpdatePhase::kAvailable && snapshot.available == (Version{0, 3, 0}));
    CHECK(snapshot.kit_needed && snapshot.notes == "New things." && snapshot.user_check);
    CHECK(snapshot.notes_url == "https://github.com/o/r/releases/tag/v0.3.0");  // no html_url: built from the tag
    CHECK(snapshot.download_bytes == fixture.server.files[kDownload + "playden-ps5-0.3.0.zip"].size() +
                                         fixture.server.files[kDownload + "playden-kit-h-r9.zip"].size());
    const mode_t old_umask = umask(022);  // the app's folders get 0777 whatever the umask
    service.Install();
    Wait(service);
    snapshot = service.Snapshot();
    CHECK(snapshot.phase == UpdatePhase::kStaged);
    const std::string kits = fixture.root + "/playden/kits";
    // The new kit waits next to the installed one until the restart.
    CHECK(Read(kits + "/.next-kitid-r9/manifest.json") == kKitSha && !Exists(kits + "/.staging-kitid-r9"));
    CHECK(!Exists(kits + "/.next-kitid-r9/LICENSES"));
    CHECK(Read(kits + "/kitid/manifest.json") == std::string(64, 'b'));
    CHECK(Read(fixture.root + "/playden/self-update/stage/0.3.0/eboot.bin") == "eboot 0.3.0");
    CheckWritableApp(fixture.root + "/playden/self-update/stage/0.3.0");
    umask(old_umask);
    CHECK(Read(fixture.root + "/playden/self-update/state.json").find("\"staged\"") != std::string::npos);
    CHECK(ListFolder(fixture.root + "/playden/self-update/downloads").empty());  // zips removed after unpacking
    // Nothing is swapped without a restart request.
    CHECK(!service.ApplyAtQuit());
    service.RequestRestart();
    CHECK(service.Snapshot().restart_requested);
    service.Shutdown();
    CHECK(service.ApplyAtQuit());
    const std::string app = fixture.root + "/homebrew/FAKE77031";
    CHECK(Read(app + "/eboot.bin") == "eboot 0.3.0" && Read(app + "/assets/a.txt") == "asset 0.3.0");
    CHECK(Read(app + "/playden-data/session") == "session");
    CheckWritableApp(app);  // the swap's renames keep the modes
    CHECK(Read(fixture.root + "/user/appmeta/FAKE77031/param.json").find("00.003.000") != std::string::npos);
    CHECK(Read(fixture.root + "/user/app/FAKE77031/sce_sys/param.json").find("00.003.000") != std::string::npos);
    CHECK(Read(fixture.root + "/playden/self-update/backup/0.2.0-1000/eboot.bin") == "eboot 0.2.0");
    // The kit was swapped in the same transaction; the old one is kept for going back.
    CHECK(Read(kits + "/kitid/manifest.json") == kKitSha && !Exists(kits + "/.next-kitid-r9"));
    CHECK(Read(kits + "/.previous-kitid-1000/manifest.json") == std::string(64, 'b'));

    // The new version starts: the update is confirmed and old files are cleaned up.
    std::vector<std::thread::id> raised;
    std::mutex raised_mutex;
    const auto record_root = [&](UpdateConfig config) {
      config.as_root = [&](const std::function<bool()>& work) {
        {
          std::lock_guard<std::mutex> lock(raised_mutex);
          raised.push_back(std::this_thread::get_id());
        }
        return work();
      };
      return config;
    };
    const auto root_only_on_this_thread = [&] {
      std::lock_guard<std::mutex> lock(raised_mutex);
      for (const auto& id : raised) CHECK(id == std::this_thread::get_id());
    };
    UpdateService next(record_root(fixture.Config({0, 3, 0})));
    next.Start();
    // Root is process-wide: it is raised only while Start runs, before the runtime and the UI start,
    // and the confirm is complete by then, so a start closed early does not confirm again.
    CHECK(!raised.empty());
    root_only_on_this_thread();
    CHECK(!Exists(fixture.root + "/playden/self-update/state.json"));
    next.Check(false);  // queued behind the cleanup, not dropped
    CHECK(next.Snapshot().finished_message == "Playden was updated to 0.3.0." && !next.Snapshot().finished_failed);
    // What's new: the release notes travel with the update and stay for Settings.
    CHECK(next.Snapshot().whats_new && next.Snapshot().current_notes == "New things." &&
          next.Snapshot().current_notes_url == "https://github.com/o/r/releases/tag/v0.3.0");
    Wait(next);
    root_only_on_this_thread();  // the worker's cleanup never raised root
    CHECK(Exists(fixture.root + "/playden/self-update/backup/0.2.0-1000"));  // newest backup kept
    CHECK(!Exists(fixture.root + "/playden/self-update/state.json"));
    CHECK(Exists(kits + "/kitid") && Exists(kits + "/.previous-kitid-1000") && !Exists(kits + "/.previous-kitid-1"));
    CHECK(next.Snapshot().phase == UpdatePhase::kUpToDate);
    next.AcknowledgeFinished();
    CHECK(next.Snapshot().finished_message.empty() && !next.Snapshot().whats_new);
    {
      UpdateService later(fixture.Config({0, 3, 0}));  // a later start: notes still there, no what's new
      later.Start();
      CHECK(!later.Snapshot().whats_new && later.Snapshot().current_notes == "New things.");
    }

    // Go back: the previous app and kit return at quit, and the old version says so.
    CHECK(next.Snapshot().previous == "0.2.0");
    next.RequestRollback();
    CHECK(next.Snapshot().rollback_requested);
    next.Shutdown();
    CHECK(next.ApplyAtQuit());
    CHECK(Read(app + "/eboot.bin") == "eboot 0.2.0" && Read(app + "/assets/a.txt") == "asset 0.2.0");
    CHECK(Read(app + "/playden-data/session") == "session");
    CHECK(Read(kits + "/kitid/manifest.json") == std::string(64, 'b') && !Exists(kits + "/.previous-kitid-1000"));
    CHECK(ListFolder(fixture.root + "/playden/self-update/backup").empty());
    CHECK(Read(fixture.root + "/user/appmeta/FAKE77031/param.json") == "old param");
    UpdateService back(record_root(fixture.Config({0, 2, 0})));
    back.Start();
    CHECK(back.Snapshot().finished_message == "Playden went back to version 0.2.0." && back.Snapshot().previous.empty());
    CHECK(!Exists(fixture.root + "/playden/self-update/state.json"));
    Wait(back);
    root_only_on_this_thread();
    CHECK(!Exists(fixture.root + "/playden/self-update/replaced"));
    for (const auto& name : ListFolder(kits)) CHECK(name.rfind(".replaced-", 0) != 0);  // removed on this start
    // The version gone back from is still found, but quietly.
    back.Check(false);
    Wait(back);
    CHECK(back.Snapshot().phase == UpdatePhase::kAvailable && back.Snapshot().quiet);
    back.Shutdown();

    // A start closed before its cleanup finished: the next start, with no state left, cleans up
    // without confirming again; an empty kit folder left by going back goes during Start.
    const std::string work = fixture.root + "/playden/self-update";
    Put(work + "/stage/eboot.bin", "stage");
    Put(work + "/downloads/playden-ps5-0.3.0.zip", "zip");
    Put(kits + "/.replaced-kitid-5/runtime/wine.bin", "files");
    CHECK(MakeFolders(kits + "/.replaced-kitid-6"));
    UpdateService resumed(record_root(fixture.Config({0, 2, 0})));
    resumed.Start();
    CHECK(!Exists(kits + "/.replaced-kitid-6") && resumed.Snapshot().finished_message.empty());
    Wait(resumed);
    root_only_on_this_thread();
    CHECK(!Exists(work + "/stage") && !Exists(work + "/downloads") && !Exists(kits + "/.replaced-kitid-5"));
    CHECK(Exists(kits + "/kitid/manifest.json"));
    RemoveTree(fixture.root);
  }
  // A kit renamed between versions (0.6.0 keeps it at hl2-fw1360-dev1, 0.7.0 at playden-kit; here oldkit and kitid).
  // The old Playden's update (ReadyKit, StageKit and ApplyAtQuit are 0.6.0's) puts the new kit in next to its own
  // and leaves that one alone. The new Playden retires it as the previous kit: going back puts it back in its own
  // folder (the new kit stays), and the next update removes it.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("service-renamed-kit");
    Installed(fixture.root);
    const std::string kits = fixture.root + "/playden/kits";
    const std::string app = fixture.root + "/homebrew/FAKE77031";
    CHECK(rename((kits + "/kitid").c_str(), (kits + "/oldkit").c_str()) == 0);
    RemoveTree(kits + "/.previous-kitid-1");
    const auto previous_kits = [&] {
      std::vector<std::string> names;
      for (const auto& name : ListFolder(kits))
        if (name.rfind(".previous-", 0) == 0) names.push_back(name);
      return names;
    };
    const auto renamed = [&](Version current) {
      auto config = fixture.Config(current);
      config.kit_id = "kitid";
      config.kit_manifest_sha256 = kKitSha;
      config.renamed_kit_ids = {"oldkit"};
      return config;
    };
    Publish(fixture.server, "v0.3.0");
    {
      UpdateService old(fixture.Config({0, 2, 0}));
      old.Start();
      old.Check(true);
      Wait(old);
      CHECK(old.Snapshot().phase == UpdatePhase::kAvailable && old.Snapshot().kit_needed);
      old.Install();
      Wait(old);
      CHECK(old.Snapshot().phase == UpdatePhase::kStaged && Read(kits + "/.next-kitid-r9/manifest.json") == kKitSha);
      old.RequestRestart();
      old.Shutdown();
      CHECK(old.ApplyAtQuit());
    }
    CHECK(Read(app + "/eboot.bin") == "eboot 0.3.0" && Read(kits + "/kitid/manifest.json") == kKitSha);
    CHECK(Read(kits + "/oldkit/manifest.json") == std::string(64, 'b') && previous_kits().empty());
    // A version that has no kit under its own id yet keeps the old folder.
    {
      CHECK(rename((kits + "/kitid").c_str(), (kits + "/.aside").c_str()) == 0);
      UpdateService waiting(renamed({0, 3, 0}));
      waiting.Start();
      Wait(waiting);
      CHECK(Exists(kits + "/oldkit") && previous_kits().empty());
      CHECK(rename((kits + "/.aside").c_str(), (kits + "/kitid").c_str()) == 0);
      // The update is confirmed again below: the state was removed by this start.
      CHECK(!Exists(fixture.root + "/playden/self-update/state.json"));
    }
    UpdateService next(renamed({0, 3, 0}));
    next.Start();
    CHECK(!Exists(kits + "/oldkit") && Read(kits + "/.previous-oldkit-1000/manifest.json") == std::string(64, 'b'));
    CHECK(Read(kits + "/kitid/manifest.json") == kKitSha);
    Wait(next);
    CHECK(next.Snapshot().previous == "0.2.0");
    next.RequestRollback();
    next.Shutdown();
    CHECK(next.ApplyAtQuit());
    CHECK(Read(app + "/eboot.bin") == "eboot 0.2.0" && Read(kits + "/oldkit/manifest.json") == std::string(64, 'b'));
    CHECK(Read(kits + "/kitid/manifest.json") == kKitSha && previous_kits().empty());
    {
      UpdateService back(fixture.Config({0, 2, 0}));
      back.Start();
      CHECK(back.Snapshot().finished_message == "Playden went back to version 0.2.0.");
      Wait(back);
      CHECK(Exists(kits + "/oldkit/runtime/wine.bin") && Exists(kits + "/kitid/runtime/wine.bin"));
      // Updating again finds the new kit in place: only the app is downloaded.
      back.Check(true);
      Wait(back);
      CHECK(back.Snapshot().phase == UpdatePhase::kAvailable && !back.Snapshot().kit_needed);
      back.Install();
      Wait(back);
      back.RequestRestart();
      back.Shutdown();
      CHECK(back.ApplyAtQuit());
    }
    {
      UpdateService again(renamed({0, 3, 0}));
      again.Start();
      Wait(again);
      CHECK(!Exists(kits + "/oldkit") && previous_kits() == std::vector<std::string>{".previous-oldkit-1000"});
      // The next update removes the retired kit with the other previous ones.
      Publish(fixture.server, "v0.4.0", "0.2.0", "00.004.000");
      again.Check(true);
      Wait(again);
      CHECK(again.Snapshot().phase == UpdatePhase::kAvailable && !again.Snapshot().kit_needed);
      again.Install();
      Wait(again);
      again.RequestRestart();
      again.Shutdown();
      CHECK(again.ApplyAtQuit());
      CHECK(Read(app + "/eboot.bin") == "eboot 0.4.0" && previous_kits().empty() && !Exists(kits + "/oldkit"));
      CHECK(Read(kits + "/kitid/manifest.json") == kKitSha);
    }
    RemoveTree(fixture.root);
  }
  // Going back to a version whose kit was retired under its earlier id, when that version's update also replaced a kit
  // under the new id (the same backup time): the retired kit is the one the older app reads, so it is restored.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("service-renamed-same-time");
    Installed(fixture.root);
    const std::string kits = fixture.root + "/playden/kits";
    RemoveTree(kits + "/.previous-kitid-1");
    Put(fixture.root + "/playden/self-update/backup/0.2.0-1000/eboot.bin", "eboot 0.2.0 backup");
    Put(fixture.root + "/playden/self-update/backup/0.2.0-1000/sce_sys/param.json", "old param");
    // The earlier id is listed first, as it is on the console.
    Put(kits + "/.previous-kitid-1000/manifest.json", std::string(64, 'e'));
    Put(kits + "/.previous-hl2kit-1000/manifest.json", std::string(64, 'f'));
    auto config = fixture.Config({0, 3, 0});
    config.kit_id = "kitid";
    config.renamed_kit_ids = {"hl2kit"};
    UpdateService service(config);
    service.Start();
    Wait(service);
    CHECK(service.Snapshot().previous == "0.2.0");
    service.RequestRollback();
    service.Shutdown();
    CHECK(service.ApplyAtQuit());
    CHECK(Read(fixture.root + "/homebrew/FAKE77031/eboot.bin") == "eboot 0.2.0 backup");
    CHECK(Read(kits + "/hl2kit/manifest.json") == std::string(64, 'f'));
    CHECK(Read(kits + "/kitid/manifest.json") == std::string(64, 'b') && Exists(kits + "/.previous-kitid-1000"));
    RemoveTree(fixture.root);
  }
  // A staged update survives a restart without a swap, and a swap that did not take is reported.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("service-staged");
    Installed(fixture.root);
    Publish(fixture.server, "v0.3.0");
    {
      UpdateService service(fixture.Config({0, 2, 0}));
      service.Install();  // checks first when nothing is known
      Wait(service);
      CHECK(service.Snapshot().phase == UpdatePhase::kStaged);
    }
    UpdateService again(fixture.Config({0, 2, 0}));
    again.Start();
    CHECK(again.Snapshot().phase == UpdatePhase::kStaged && again.Snapshot().available == (Version{0, 3, 0}));
    again.Check(false);  // ignored while staged
    Wait(again);
    CHECK(again.Snapshot().phase == UpdatePhase::kStaged);
    again.RequestRestart();
    again.Shutdown();
    CHECK(again.ApplyAtQuit());
    // The old version starts again (the swap did not take): reported, and the old app is put back.
    UpdateService old(fixture.Config({0, 2, 0}));
    old.Start();
    CHECK(old.Snapshot().finished_failed);
    CHECK(old.Snapshot().finished_message.find("did not finish") != std::string::npos);
    const std::string app = fixture.root + "/homebrew/FAKE77031";
    CHECK(Read(app + "/eboot.bin") == "eboot 0.2.0" && Read(app + "/assets/a.txt") == "asset 0.2.0");
    CHECK(!Exists(fixture.root + "/playden/self-update/backup/0.2.0-1000") && old.Snapshot().previous.empty());
    // ...and the old kit is back in place for the old app; the new one waits for a retry.
    CHECK(Read(fixture.root + "/playden/kits/kitid/manifest.json") == std::string(64, 'b'));
    CHECK(!Exists(fixture.root + "/playden/kits/.previous-kitid-1000"));
    CHECK(Read(fixture.root + "/playden/kits/.next-kitid-r9/manifest.json") == kKitSha);
    RemoveTree(fixture.root);
  }
  // The process died part way through the swap at quit (the executable moves last, so the old one
  // starts): the next start puts the replaced entries and the old kit back.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("service-crash");
    const std::string app = fixture.root + "/homebrew/FAKE77031", work = fixture.root + "/playden/self-update";
    const std::string kits = fixture.root + "/playden/kits";
    Put(app + "/eboot.bin", "eboot 0.2.0");                    // not moved yet
    Put(app + "/assets/a.txt", "asset 0.3.0");                 // moved in
    Put(app + "/sce_sys/param.json", "new param");
    Put(app + "/playden-data/session", "session");
    Put(work + "/backup/0.2.0-1000/assets/a.txt", "asset 0.2.0");
    Put(work + "/backup/0.2.0-1000/sce_sys/param.json", "old param");
    Put(work + "/stage/0.3.0/eboot.bin", "eboot 0.3.0");
    Put(kits + "/kitid/manifest.json", kKitSha);               // the new kit went in first
    Put(kits + "/kitid/runtime/wine.bin", "new");
    Put(kits + "/.previous-kitid-1000/manifest.json", std::string(64, 'b'));
    Put(work + "/state.json",
        R"({"phase":"applied","version":"0.3.0","from":"0.2.0","backup":")" + work + R"(/backup/0.2.0-1000","stage":")" +
            work + R"(/stage/0.3.0","kit_id":"kitid","previous_kit":")" + kits + R"(/.previous-kitid-1000","next_kit":")" +
            kits + R"(/.next-kitid-r9"})");
    UpdateService old(fixture.Config({0, 2, 0}));
    old.Start();
    CHECK(old.Snapshot().finished_failed);
    CHECK(Read(app + "/eboot.bin") == "eboot 0.2.0" && Read(app + "/assets/a.txt") == "asset 0.2.0" &&
          Read(app + "/sce_sys/param.json") == "old param" && Read(app + "/playden-data/session") == "session");
    CHECK(Read(work + "/stage/0.3.0/assets/a.txt") == "asset 0.3.0" && !Exists(work + "/backup/0.2.0-1000"));
    CHECK(Read(kits + "/kitid/manifest.json") == std::string(64, 'b') && !Exists(kits + "/.previous-kitid-1000"));
    CHECK(Read(kits + "/.next-kitid-r9/manifest.json") == kKitSha && !Exists(work + "/state.json"));
    RemoveTree(fixture.root);
  }
  // Going back after two updates, the second without a new kit: the app returns, the kit stays
  // (it is the one that app needs), and the kit replaced by the first update is gone.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("service-twice");
    Installed(fixture.root);
    const std::string kits = fixture.root + "/playden/kits", app = fixture.root + "/homebrew/FAKE77031";
    Publish(fixture.server, "v0.3.0");
    {
      UpdateService first(fixture.Config({0, 2, 0}));
      first.Install();
      Wait(first);
      first.RequestRestart();
      first.Shutdown();
      CHECK(first.ApplyAtQuit() && Read(kits + "/kitid/manifest.json") == kKitSha);
    }
    Publish(fixture.server, "v0.4.0", "0.3.0", "00.004.000", false);
    auto config = fixture.Config({0, 3, 0});
    config.now = [] { return std::int64_t{2000}; };
    {
      UpdateService second(config);
      second.Start();
      Wait(second);
      second.Install();
      Wait(second);
      CHECK(second.Snapshot().phase == UpdatePhase::kStaged);
      second.RequestRestart();
      second.Shutdown();
      CHECK(second.ApplyAtQuit() && Read(app + "/eboot.bin") == "eboot 0.4.0");
    }
    for (const auto& name : ListFolder(kits)) CHECK(name.rfind(".previous-", 0) != 0);  // K1 went with its backup
    auto latest = fixture.Config({0, 4, 0});
    latest.now = [] { return std::int64_t{3000}; };
    UpdateService current(latest);
    current.Start();
    Wait(current);
    CHECK(current.Snapshot().previous == "0.3.0");
    current.RequestRollback();
    current.Shutdown();
    CHECK(current.ApplyAtQuit());
    CHECK(Read(app + "/eboot.bin") == "eboot 0.3.0" && Read(kits + "/kitid/manifest.json") == kKitSha);
    RemoveTree(fixture.root);
  }
  // A release without GitHub's checksums is not offered.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("service-nodigest");
    Installed(fixture.root);
    Publish(fixture.server, "v0.3.0", "0.2.0", "00.003.000", true, false);
    UpdateService service(fixture.Config({0, 2, 0}));
    service.Check(true);
    Wait(service);
    CHECK(service.Snapshot().phase == UpdatePhase::kFailed && service.Snapshot().error.find("checksums") != std::string::npos);
    RemoveTree(fixture.root);
  }
  // A release whose kit is already installed downloads only the app, even without a kit zip.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("service-kit");
    Installed(fixture.root);
    Put(fixture.root + "/playden/kits/kitid/manifest.json", kKitSha);
    Put(fixture.root + "/playden/kits/kitid/runtime/wine.bin", "w");
    Publish(fixture.server, "v0.3.0", "0.2.0", "00.003.000", false);
    UpdateService service(fixture.Config({0, 2, 0}));
    service.Check(false);
    Wait(service);
    CHECK(service.Snapshot().phase == UpdatePhase::kAvailable && !service.Snapshot().kit_needed);
    service.Install();
    Wait(service);
    CHECK(service.Snapshot().phase == UpdatePhase::kStaged && fixture.server.kit_downloads == 0);
    service.RequestRestart();
    service.Shutdown();
    CHECK(service.ApplyAtQuit());
    CHECK(Read(fixture.root + "/playden/kits/kitid/runtime/wine.bin") == "w");  // kit untouched
    CHECK(Read(fixture.root + "/homebrew/FAKE77031/eboot.bin") == "eboot 0.3.0");
    RemoveTree(fixture.root);
  }
  // Without the kit installed, a release that left its kit zip out takes it from an older release; never from a
  // newer one, and with no release that has it, the update cannot be installed.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("service-nokit");
    Installed(fixture.root);
    // Each release's kit zip at its own address: only the older one's can be downloaded.
    const auto moved = [](std::string release, const std::string& folder) {
      const std::string from = kDownload + "playden-kit-h-r9.zip";
      release.replace(release.find(from), from.size(), kDownload + folder + "/playden-kit-h-r9.zip");
      return release;
    };
    Publish(fixture.server, "v0.2.5", "0.2.0", "00.002.005");
    const std::string older = moved(fixture.server.latest, "older");
    fixture.server.files[kDownload + "older/playden-kit-h-r9.zip"] = fixture.server.files[kDownload + "playden-kit-h-r9.zip"];
    Publish(fixture.server, "v0.4.0", "0.2.0", "00.004.000");
    const std::string newer = moved(fixture.server.latest, "newer");
    Publish(fixture.server, "v0.3.0", "0.2.0", "00.003.000", false);
    fixture.server.releases = "[" + newer + "," + fixture.server.latest + "]";
    {
      UpdateService service(fixture.Config({0, 2, 0}));
      service.Check(false);
      Wait(service);
      CHECK(service.Snapshot().phase == UpdatePhase::kFailed);
      service.Shutdown();
    }
    fixture.server.releases = "[" + newer + "," + fixture.server.latest + "," + older + "]";
    UpdateService service(fixture.Config({0, 2, 0}));
    service.Check(false);
    Wait(service);
    auto snapshot = service.Snapshot();
    CHECK(snapshot.phase == UpdatePhase::kAvailable && snapshot.available == (Version{0, 3, 0}) && snapshot.kit_needed);
    CHECK(snapshot.download_bytes == fixture.server.files[kDownload + "playden-ps5-0.3.0.zip"].size() +
                                         fixture.server.files[kDownload + "playden-kit-h-r9.zip"].size());
    service.Install();
    Wait(service);
    CHECK(service.Snapshot().phase == UpdatePhase::kStaged && fixture.server.kit_downloads > 0);
    CHECK(Read(fixture.root + "/playden/kits/.next-kitid-r9/manifest.json") == kKitSha);
    service.Shutdown();
    RemoveTree(fixture.root);
  }
  // Up to date, too old to update, a wrong app inside the zip, and too little free space.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("service-edges");
    Installed(fixture.root);
    Publish(fixture.server, "v0.2.0", "0.2.0", "00.002.000");
    UpdateService current(fixture.Config({0, 2, 0}));
    current.Check(true);
    Wait(current);
    CHECK(current.Snapshot().phase == UpdatePhase::kUpToDate);

    Publish(fixture.server, "v0.3.0", "0.2.5");
    UpdateService old(fixture.Config({0, 2, 0}));
    old.Check(true);
    Wait(old);
    CHECK(old.Snapshot().phase == UpdatePhase::kFailed && old.Snapshot().error.find("by hand") != std::string::npos);

    Publish(fixture.server, "v0.3.0", "0.2.0", "00.002.009");  // the zip holds another version
    UpdateService mismatch(fixture.Config({0, 2, 0}));
    mismatch.Install();
    Wait(mismatch);
    CHECK(mismatch.Snapshot().phase == UpdatePhase::kFailed);
    CHECK(!Exists(fixture.root + "/playden/self-update/stage/0.3.0"));

    Publish(fixture.server, "v0.3.0");
    fixture.free = 10;
    UpdateService full(fixture.Config({0, 2, 0}));
    full.Install();
    Wait(full);
    CHECK(full.Snapshot().phase == UpdatePhase::kFailed && full.Snapshot().error.find("free space") != std::string::npos);
    RemoveTree(fixture.root);
  }
  // A local release folder (console testing) replaces GitHub: release, manifest and zips.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("service-local");
    Installed(fixture.root);
    Publish(fixture.server, "v0.3.0");
    const std::string local = fixture.root + "/local";
    Put(local + "/release.json", fixture.server.latest);
    for (const auto& [url, body] : fixture.server.files) Put(local + "/" + url.substr(kDownload.size()), body);
    auto config = fixture.Config({0, 2, 0});
    config.local_release_dir = local;
    config.fetch = [](const HttpRequest&, const std::atomic<bool>&) { return HttpResponse{}; };  // no network at all
    UpdateService service(config);
    service.Install();
    Wait(service);
    CHECK(service.Snapshot().phase == UpdatePhase::kStaged);
    CHECK(Exists(local + "/playden-ps5-0.3.0.zip") && Exists(local + "/playden-kit-h-r9.zip"));  // left in place
    RemoveTree(fixture.root);
  }
  // Quitting during a stalled request does not wait for the network timeout.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("service-stall");
    auto config = fixture.Config({0, 2, 0});
    config.fetch = [](const HttpRequest&, const std::atomic<bool>& cancel) {
      for (int i = 0; i < 3000 && !cancel; ++i) usleep(1000);  // a server that never answers (3 s)
      HttpResponse response;
      response.error = playden::steam::HttpError::kCanceled;
      return response;
    };
    config.wait_before_retry = nullptr;  // the real, cancellable wait
    UpdateService service(config);
    service.Check(true);
    usleep(50000);
    const auto start = std::chrono::steady_clock::now();
    service.Shutdown();
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(500));
    RemoveTree(fixture.root);
  }
  // Without a backup there is nothing to go back to.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("service-noback");
    Installed(fixture.root);
    UpdateService service(fixture.Config({0, 2, 0}));
    service.Start();
    CHECK(service.Snapshot().previous.empty());
    service.RequestRollback();
    CHECK(!service.Snapshot().rollback_requested && !service.ApplyAtQuit());
    RemoveTree(fixture.root);
  }
  // Going back never crosses 0.6.0: older versions can't read the data it moved out of the app.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("service-layout");
    Installed(fixture.root);
    Put(fixture.root + "/playden/self-update/backup/0.5.0-900/eboot.bin", "eboot 0.5.0");
    UpdateService service(fixture.Config({0, 6, 0}));
    service.Start();
    CHECK(service.Snapshot().previous.empty());
    service.RequestRollback();
    CHECK(!service.Snapshot().rollback_requested && !service.ApplyAtQuit());
    CHECK(Exists(fixture.root + "/playden/self-update/backup/0.5.0-900/eboot.bin"));
    RemoveTree(fixture.root);
  }
  // A legacy build reporting below 0.6.0 still refuses going back when the move record exists.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("service-journal");
    Installed(fixture.root);
    Put(fixture.root + "/playden/self-update/backup/0.4.2-900/eboot.bin", "eboot 0.4.2");
    const std::string journal = fixture.root + "/playden/runtime-state/layout-0.6.json";
    Put(journal, "{\"step\":\"done\"}");
    auto config = fixture.Config({0, 5, 0});
    config.layout_journal = journal;
    UpdateService refused(config);
    refused.Start();
    CHECK(refused.Snapshot().previous.empty());
    refused.RequestRollback();
    CHECK(!refused.Snapshot().rollback_requested && !refused.ApplyAtQuit());
    CHECK(Exists(fixture.root + "/playden/self-update/backup/0.4.2-900/eboot.bin"));
    CHECK(Read(fixture.root + "/homebrew/FAKE77031/eboot.bin") == "eboot 0.2.0");
    // Without the record (never moved, or reverted) it is offered.
    CHECK(unlink(journal.c_str()) == 0);
    UpdateService offered(config);
    offered.Start();
    CHECK(offered.Snapshot().previous == "0.4.2");
    offered.RequestRollback();
    CHECK(offered.Snapshot().rollback_requested);
    RemoveTree(fixture.root);
  }
  // GitHub out of reach.
  {
    Fixture fixture;
    fixture.root = zip_fixture::TempFolder("service-offline");
    UpdateService service(fixture.Config({0, 2, 0}));
    service.Check(true);
    Wait(service);
    CHECK(service.Snapshot().phase == UpdatePhase::kFailed);
    RemoveTree(fixture.root);
  }
  std::puts("ok");
  return 0;
}
