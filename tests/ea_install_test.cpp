// SPDX-License-Identifier: GPL-3.0-or-later
// EaInstallRunner against EA's service layer and CDN served from memory: an install in the player's language with its
// record and program, the offer kept for a resume before the library loads, a sign-in to renew or missing, an offer
// without a live build, EA out of reach until the wait turns into a failure, and the removal of the game's folder.
#include "stores/ea_install.h"

#include "ea_zip_builder.h"
#include "installs/install_record.h"
#include "runtime/publisher_stage.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

using namespace playden;
using namespace playden::ea::test;
using playden::stores::EaGameOffer;
using playden::stores::EaInstallRunner;
namespace fs = std::filesystem;

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

namespace {

const char kManifest[] = R"(<?xml version="1.0" encoding="utf-8"?>
<DiPManifest version="4.0">
  <buildMetaData><gameVersion version="2.0.1" /></buildMetaData>
  <contentIDs><contentID>1039093</contentID><contentID>1039094</contentID></contentIDs>
  <installMetaData>
    <locales>en_US,fr_FR</locales>
    <localeFilters>
      <includes locale="en_US"><include>/sound/english.bin</include></includes>
      <includes locale="fr_FR"><include>/sound/french.bin</include></includes>
    </localeFilters>
  </installMetaData>
</DiPManifest>)";

std::string Bytes(std::size_t size, char seed) {
  std::string data(size, '\0');
  for (std::size_t i = 0; i < size; ++i) data[i] = static_cast<char>(seed + (i * 7) % 61);
  return data;
}

std::vector<Item> GameItems() {
  return {{"__installer/InstallerData.xml", kManifest, true},  // a spelling of its own: found without case
          {"Bin/Game.exe", Bytes(200 * 1024, 'a'), true},
          {"data/big.pak", Bytes(900 * 1024, 'b'), true},
          {"sound/english.bin", Bytes(300 * 1024, 'c'), false},
          {"sound/french.bin", Bytes(250 * 1024, 'd'), false}};
}

std::string Field(const std::string& body, const std::string& name) {
  const auto key = "\"" + name + "\":\"";
  const auto at = body.find(key);
  if (at == std::string::npos) return {};
  const auto start = at + key.size();
  return body.substr(start, body.find('"', start) - start);
}

// EA's service layer and CDN for one game, with the faults a test turns on.
struct Ea {
  std::mutex mutex;
  std::string zip;
  std::map<std::string, bool> live;  // offer -> whether it has a live build
  int generation = 0;
  bool down = false;           // nothing answers
  int refuse_tokens = 0;       // answer 401 to this many service calls
  int graphql_refusals = 0;    // answer 200 with a GraphQL UNAUTHENTICATED error to this many service calls
  std::uint64_t stop_after = 0;  // set `cancel` once this many CDN bytes were served
  std::atomic<bool>* cancel = nullptr;
  std::uint64_t served = 0;
  std::vector<std::string> tokens;  // the Authorization headers received
  std::vector<std::string> asked;   // the offers asked for

  steam::HttpResponse Serve(const steam::HttpRequest& request, const std::atomic<bool>& stop) {
    steam::HttpResponse response;
    std::unique_lock<std::mutex> lock(mutex);
    if (down) {
      response.error = steam::HttpError::kConnectionFailed;
      return response;
    }
    if (request.method == steam::HttpMethod::kPost) {
      const std::string body(request.body.begin(), request.body.end());
      for (const auto& [name, value] : request.headers)
        if (name == "Authorization") tokens.push_back(value);
      if (refuse_tokens > 0) {
        --refuse_tokens;
        response.status_code = 401;
        return response;
      }
      if (graphql_refusals > 0) {
        --graphql_refusals;
        response.status_code = 200;
        const std::string error = R"({"errors":[{"message":"Not signed in","extensions":{"code":"UNAUTHENTICATED"}}]})";
        response.body.assign(error.begin(), error.end());
        return response;
      }
      const auto offer = Field(body, "offerId");
      asked.push_back(offer);
      std::string answer;
      if (Field(body, "operationName") == "availableBuilds") {
        answer = live[offer] ? R"({"data":{"availableBuilds":[{"buildId":"old","downloadType":"PREVIOUS"},)"
                               R"({"buildId":"b-live","downloadType":"LIVE","gameVersion":"2.0.1"}]}})"
                             : R"({"data":{"availableBuilds":[{"buildId":"old","downloadType":"PREVIOUS"}]}})";
      } else {
        CHECK(Field(body, "operationName") == "downloadUrl" && Field(body, "buildId") == "b-live");
        answer = R"({"data":{"downloadUrl":{"url":"https://cdn.test/game.zip?gen=)" + std::to_string(++generation) +
                 R"(","syncUrl":null}}})";
      }
      response.status_code = 200;
      response.body.assign(answer.begin(), answer.end());
      return response;
    }
    std::string range;
    for (const auto& [name, value] : request.headers)
      if (name == "Range") range = value;
    const auto first = std::stoull(range.substr(6, range.find('-') - 6));
    const auto last = std::stoull(range.substr(range.find('-') + 1));
    CHECK(first <= last && last < zip.size());
    response.status_code = 206;
    response.headers.emplace_back("Content-Range", "bytes " + std::to_string(first) + "-" + std::to_string(last) +
                                                       "/" + std::to_string(zip.size()));
    lock.unlock();
    for (std::uint64_t at = first; at <= last;) {
      if (stop.load()) {
        response.error = steam::HttpError::kCanceled;
        return response;
      }
      const auto piece = std::min<std::uint64_t>(16 * 1024, last + 1 - at);
      {
        std::lock_guard<std::mutex> guard(mutex);
        served += piece;
        if (stop_after && served >= stop_after && cancel) cancel->store(true);
      }
      if (!request.body_sink(reinterpret_cast<const std::uint8_t*>(zip.data() + at), static_cast<std::size_t>(piece))) {
        response.error = steam::HttpError::kSinkFailed;
        return response;
      }
      at += piece;
    }
    return response;
  }
};

struct Rig {
  Ea ea;
  std::vector<EaGameOffer> offers;
  stores::EaAccessToken::Status token_status = stores::EaAccessToken::Status::kOk;
  int renewals = 0;
  std::string settings_language = "french";
  std::vector<std::string> logs;
  std::mutex log_mutex;

  std::unique_ptr<EaInstallRunner> Runner() {
    auto runner = std::make_unique<EaInstallRunner>(
        [this](bool renew, const std::atomic<bool>&) {
          stores::EaAccessToken token;
          token.status = token_status;
          if (renew) ++renewals;
          if (token_status == stores::EaAccessToken::Status::kOk) {
            token.token = renew ? "token-2" : "token-1";
            token.account = 7;
          }
          return token;
        },
        [this](const std::string& value) {
          CHECK(value == "1039093");
          return offers;
        },
        [this]() -> ea::Transport {
          return [this](const steam::HttpRequest& request, const std::atomic<bool>& stop) {
            return ea.Serve(request, stop);
          };
        },
        [this] { return settings_language; },
        [this](const std::string& line) {
          std::lock_guard<std::mutex> lock(log_mutex);
          // Never a token or an address.
          CHECK(line.find("token-") == std::string::npos && line.find("https://") == std::string::npos);
          logs.push_back(line);
        },
        [](const std::string&) { return std::optional<std::uint64_t>(1ull << 40); });
    EaInstallRunner::Tuning tuning;
    tuning.parallel = 2;
    tuning.pause = [](std::uint32_t, const std::atomic<bool>&) {};
    tuning.range_bytes = 128 * 1024;
    tuning.resume_every_bytes = 64 * 1024;
    runner->SetTuning(std::move(tuning));
    return runner;
  }

  installs::InstallRunner::Result Install(const fs::path& root, std::atomic<bool>& cancel,
                                          const installs::InstallOptions& options = {}) {
    return Runner()->Install(GameId::Ea("1039093"), root.string(), options, cancel, {}, {});
  }
};

std::string ReadFile(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::stringstream text;
  text << in.rdbuf();
  return text.str();
}

fs::path Fresh(const fs::path& scratch, const char* name) {
  const auto root = scratch / name;
  fs::remove_all(root);
  return root;
}

void TestInstallsWithRecord(const fs::path& scratch) {
  Rig rig;
  rig.ea.zip = MakeZip(GameItems());
  rig.ea.live = {{"OFR.1", true}};
  // The catalog spells the program otherwise than the build.
  rig.offers = {{"OFR.1", "bin/GAME.exe", "-windowed"}};
  const auto root = Fresh(scratch, "fresh");
  std::atomic<bool> cancel{false};
  const auto result = rig.Install(root, cancel);
  CHECK(result.ok && !result.retry_later && result.failure.empty());
  // Settings' language: French files, and English's beside them (this build names no registry key to tell the game).
  CHECK(fs::exists(root / "sound/french.bin") && fs::exists(root / "sound/english.bin"));
  CHECK(ReadFile(root / "Bin/Game.exe") == GameItems()[1].data);
  const auto record = installs::ReadInstallRecord((root / installs::kInstallRecordName).string());
  CHECK(record && record->ea && !record->gog && !record->epic);
  CHECK(record->language == "french" && record->install_bytes == result.install_bytes);
  CHECK(record->ea->offer_id == "OFR.1" && record->ea->build_id == "b-live" && record->ea->version == "2.0.1");
  CHECK(record->ea->locale == "fr_FR");
  // The Language sheet starts from the language installed, not "Every language".
  CHECK(installs::ChosenLanguage(*record) == "french");
  auto every = *record;
  every.ea->locale.clear();  // a build that names no languages
  CHECK(installs::ChosenLanguage(every).empty());
  CHECK((record->ea->content_ids == std::vector<std::string>{"1039093", "1039094"}));
  CHECK(record->launches.size() == 1 && record->launches[0].executable == "Bin/Game.exe" &&
        record->launches[0].working_directory == "Bin" && record->launches[0].arguments == "-windowed");
  // Saved for a resume, and EA saw the token but the log didn't.
  CHECK(stores::ParseEaOffer(ReadFile(root / stores::kEaOfferPath)).has_value());
  CHECK(!rig.ea.tokens.empty() && rig.ea.tokens[0] == "Bearer token-1");
  CHECK(!fs::exists(root / ea::kEaDownloadDirName));
  // Removed: the folder goes.
  CHECK(rig.Runner()->Remove(root.string()).empty());
  CHECK(!fs::exists(root));
}

void TestOfferKeptForResume(const fs::path& scratch) {
  Rig rig;
  rig.ea.zip = MakeZip(GameItems());
  // The first offer has no live build: the second one is installed.
  rig.ea.live = {{"OFR.1", false}, {"OFR.2", true}};
  rig.offers = {{"OFR.1", "Bin/Game.exe", ""}, {"OFR.2", "Bin/Game.exe", ""}};
  const auto root = Fresh(scratch, "resume");
  std::atomic<bool> cancel{false};
  rig.ea.cancel = &cancel;
  rig.ea.stop_after = 300 * 1024;
  auto result = rig.Install(root, cancel);
  CHECK(result.canceled && !result.ok);
  const auto saved = stores::ParseEaOffer(ReadFile(root / stores::kEaOfferPath));
  CHECK(saved && saved->offer_id == "OFR.2");
  // Playden restarts: the library hasn't loaded, Settings now say English. The download carries on, in French.
  rig.offers.clear();
  rig.settings_language = "english";
  rig.ea.stop_after = 0;
  rig.ea.asked.clear();
  cancel.store(false);
  result = rig.Install(root, cancel);
  CHECK(result.ok);
  CHECK(!rig.ea.asked.empty() && rig.ea.asked[0] == "OFR.2");
  CHECK(fs::exists(root / "sound/french.bin") && fs::exists(root / "sound/english.bin"));
  // The player's own choice of language wins.
  installs::InstallOptions english;
  english.language = "english";
  result = rig.Install(root, cancel, english);
  CHECK(result.ok && fs::exists(root / "sound/english.bin") && !fs::exists(root / "sound/french.bin"));
  CHECK(installs::ReadInstallRecord((root / installs::kInstallRecordName).string())->ea->locale == "en_US");
}

// A language change (the game's page › Language): an update with language_choice runs the installer again in the new
// language once the game isn't running, and the record gets the new locale. A plain update is refused. Measure gives
// each language's sizes from the same offers.
void TestLanguageChange(const fs::path& scratch) {
  Rig rig;
  rig.ea.zip = MakeZip(GameItems());
  rig.ea.live = {{"OFR.1", true}};
  rig.offers = {{"OFR.1", "Bin/Game.exe", ""}};
  rig.settings_language = "english";
  const auto root = Fresh(scratch, "language");
  std::atomic<bool> cancel{false};
  CHECK(rig.Install(root, cancel).ok);
  CHECK(fs::exists(root / "sound/english.bin") && !fs::exists(root / "sound/french.bin"));
  // A first install leaves no files-changed marker: the game is set up from it for the first time anyway.
  CHECK(!fs::exists(root / installs::kFilesChangedName));
  const auto id = GameId::Ea("1039093");
  installs::InstallOptions plain;
  plain.language = "english";
  CHECK(!rig.Runner()->Update(id, root.string(), plain, cancel, {}, {}, [] { return true; }).failure.empty());
  installs::InstallOptions french;
  french.language = "french";
  french.language_choice = true;
  // The game runs: nothing changes, it waits.
  auto result = rig.Runner()->Update(id, root.string(), french, cancel, {}, {}, [] { return false; });
  CHECK(result.retry_later && result.waiting == installs::InstallRunner::kWaitingForGame);
  CHECK(!fs::exists(root / "sound/french.bin"));
  result = rig.Runner()->Update(id, root.string(), french, cancel, {}, {}, [] { return true; });
  CHECK(result.ok && fs::exists(root / "sound/french.bin"));
  const auto record = installs::ReadInstallRecord((root / installs::kInstallRecordName).string());
  CHECK(record && record->language == "french" && record->ea && record->ea->locale == "fr_FR");
  // The prepared game is set up again before it next starts, from Home too: the EA pack is told French (#1502).
  CHECK(fs::is_regular_file(root / installs::kFilesChangedName));
  // The page's sizes: both languages, through the saved offer.
  const auto survey = rig.Runner()->Measure(id, "OFR.1", cancel);
  CHECK(survey.error == ea::EaInstaller::Outcome::Error::kNone && survey.languages.size() == 2);
  CHECK(survey.languages[0].language == "english" && survey.languages[1].language == "french");
  CHECK(survey.languages[1].install_bytes > survey.languages[0].install_bytes);
  // Not owned under any offer: said so.
  rig.offers.clear();
  CHECK(rig.Runner()->Measure(id, "", cancel).error == ea::EaInstaller::Outcome::Error::kNotOwned);
}

// A language change takes the EA pack's staged files out of every folder first (#1474): the old language's own folder
// (Bejeweled 3's "Bejeweled 3 FR/", which held the stand-in and a copy of the sign-in, pdea.token) then empties and
// goes. A staged file the game changed since stays, and a game file the stand-in replaced comes back.
const char kFolderManifest[] = R"(<?xml version="1.0" encoding="utf-8"?>
<DiPManifest version="4.0">
  <buildMetaData><gameVersion version="1.0.0" /></buildMetaData>
  <contentIDs><contentID>1039093</contentID></contentIDs>
  <installMetaData>
    <locales>fr_FR,de_DE</locales>
    <localeFilters>
      <includes locale="fr_FR"><include>/Game FR/Game.exe</include><include>/Game FR/data/fr.pak</include></includes>
      <includes locale="de_DE"><include>/Game DE/Game.exe</include><include>/Game DE/data/de.pak</include></includes>
    </localeFilters>
  </installMetaData>
</DiPManifest>)";

const char kStageManifest[] = R"({
  "version": 1,
  "account": {
    "name": "EA",
    "display_fields": ["display_name"],
    "stage_fields": ["access_token"],
    "stage_pattern": { "charset": "token", "min": 8, "max": 64 },
    "max_bytes": 4096
  },
  "titles": { "4000": { "arch": "x86", "args": "" } },
  "files": [
    { "source": "winhttp.dll", "target": "winhttp.dll", "keep_original": "winhttp_game.dll", "arch": "x86" },
    { "source": "helper.dll", "target": "helper.dll", "arch": "x86" }
  ],
  "ini": { "target": "pdea.ini", "lines": ["dump=0"] },
  "credential_file": "pdea.token"
})";

void TestLanguageChangeUnstages(const fs::path& scratch) {
  Rig rig;
  rig.ea.zip = MakeZip({{"__Installer/installerdata.xml", kFolderManifest, true},
                        {"Game.exe", Bytes(64 * 1024, 'a'), true},
                        {"winhttp.dll", "the game's own winhttp", true},
                        {"Game FR/Game.exe", Bytes(64 * 1024, 'b'), false},
                        {"Game FR/data/fr.pak", Bytes(32 * 1024, 'c'), false},
                        {"Game DE/Game.exe", Bytes(64 * 1024, 'd'), false},
                        {"Game DE/data/de.pak", Bytes(32 * 1024, 'e'), false}});
  rig.ea.live = {{"OFR.1", true}};
  rig.offers = {{"OFR.1", "Game.exe", ""}};
  rig.settings_language = "french";
  const auto root = Fresh(scratch, "language-unstage");
  std::atomic<bool> cancel{false};
  CHECK(rig.Install(root, cancel).ok);
  CHECK(fs::exists(root / "Game FR/Game.exe") && !fs::exists(root / "Game DE"));

  // The EA pack staged in the root and in the French folder, as before a Play.
  const auto pack = scratch / "language-unstage-pack";
  fs::remove_all(pack);
  fs::create_directories(pack);
  std::ofstream(pack / "winhttp.dll", std::ios::binary) << "stand-in";
  std::ofstream(pack / "helper.dll", std::ios::binary) << "helper";
  runtime::PublisherStageManifest manifest;
  std::string reason;
  CHECK(runtime::ParsePublisherStageManifest(kStageManifest, &manifest, &reason));
  for (const auto& folder : {root, root / "Game FR"}) {
    CHECK(runtime::ApplyPublisherStage(manifest, pack.string(), folder.string(), "4000", "").ok);
    std::string token = "token-staged-1234";
    CHECK(runtime::WritePublisherCredential(manifest, folder.string(), token, &reason));
  }
  CHECK(ReadFile(root / "winhttp.dll") == "stand-in" && ReadFile(root / "winhttp_game.dll") == "the game's own winhttp");
  CHECK(fs::exists(root / "Game FR/pdea.token") && fs::exists(root / "Game FR" / runtime::kPublisherStageRecordName));
  // The game changed one staged file since.
  std::ofstream(root / "helper.dll", std::ios::binary | std::ios::trunc) << "the game's helper now";

  const auto id = GameId::Ea("1039093");
  installs::InstallOptions german;
  german.language = "german";
  german.language_choice = true;
  // While the game runs nothing is touched, staged files included.
  auto result = rig.Runner()->Update(id, root.string(), german, cancel, {}, {}, [] { return false; });
  CHECK(result.retry_later && fs::exists(root / "Game FR/pdea.token"));
  result = rig.Runner()->Update(id, root.string(), german, cancel, {}, {}, [] { return true; });
  CHECK(result.ok);
  CHECK(fs::exists(root / "Game DE/Game.exe") && fs::exists(root / "Game DE/data/de.pak"));
  // The French folder is gone, its copy of the sign-in with it.
  CHECK(!fs::exists(root / "Game FR"));
  // The root: the game's own winhttp.dll is back, the changed file stays, Playden's other files are gone.
  CHECK(ReadFile(root / "winhttp.dll") == "the game's own winhttp" && !fs::exists(root / "winhttp_game.dll"));
  CHECK(ReadFile(root / "helper.dll") == "the game's helper now");
  CHECK(!fs::exists(root / "pdea.ini") && !fs::exists(root / "pdea.token"));
  CHECK(!fs::exists(root / runtime::kPublisherStageRecordName));
  bool logged = false;
  for (const auto& line : rig.logs) {
    if (line.find("step=unstage") == std::string::npos) continue;
    CHECK(line == "ea install game=" + ToKey(id) + " step=unstage folders=2");  // counts only, never a path
    logged = true;
  }
  CHECK(logged);
  fs::remove_all(pack);
}

void TestWaits(const fs::path& scratch) {
  {
    // Not listed yet and nothing saved: it waits for the library.
    Rig rig;
    rig.ea.zip = MakeZip(GameItems());
    std::atomic<bool> cancel{false};
    const auto result = rig.Install(Fresh(scratch, "unlisted"), cancel);
    CHECK(result.retry_later && result.waiting == EaInstallRunner::kWaitingForLibrary);
  }
  {
    // Signed out: it waits for a sign-in.
    Rig rig;
    rig.ea.zip = MakeZip(GameItems());
    rig.offers = {{"OFR.1", "", ""}};
    rig.ea.live = {{"OFR.1", true}};
    rig.token_status = stores::EaAccessToken::Status::kSignedOut;
    std::atomic<bool> cancel{false};
    const auto result = rig.Install(Fresh(scratch, "signed-out"), cancel);
    CHECK(result.retry_later && result.waiting == EaInstallRunner::kWaitingForSignIn);
  }
  {
    // EA refuses the token once: the sign-in is renewed and the install goes on with the new one.
    Rig rig;
    rig.ea.zip = MakeZip(GameItems());
    rig.offers = {{"OFR.1", "", ""}};
    rig.ea.live = {{"OFR.1", true}};
    rig.ea.refuse_tokens = 1;
    const auto root = Fresh(scratch, "renew");
    std::atomic<bool> cancel{false};
    const auto result = rig.Install(root, cancel);
    CHECK(result.ok && rig.renewals == 1 && rig.ea.tokens.back() == "Bearer token-2");
    // No program in the catalog nor the manifest: none recorded (the player picks one in Game settings).
    CHECK(installs::ReadInstallRecord((root / installs::kInstallRecordName).string())->launches.empty());
  }
  {
    // EA refuses the token inside a 200 answer (GraphQL UNAUTHENTICATED): the sign-in is renewed, as for a 401, and
    // the install goes on with the new token.
    Rig rig;
    rig.ea.zip = MakeZip(GameItems());
    rig.offers = {{"OFR.1", "", ""}};
    rig.ea.live = {{"OFR.1", true}};
    rig.ea.graphql_refusals = 1;
    std::atomic<bool> cancel{false};
    const auto result = rig.Install(Fresh(scratch, "renew-graphql"), cancel);
    CHECK(result.ok && rig.renewals == 1 && rig.ea.tokens.back() == "Bearer token-2");
  }
  {
    // EA out of reach: a wait, until the kNetworkStopsBeforeFailing-th in a row fails; a new job counts again.
    Rig rig;
    rig.ea.zip = MakeZip(GameItems());
    rig.offers = {{"OFR.1", "", ""}};
    rig.ea.down = true;
    const auto root = Fresh(scratch, "down");
    auto runner = rig.Runner();
    std::atomic<bool> cancel{false};
    for (int run = 1; run <= EaInstallRunner::kNetworkStopsBeforeFailing; ++run) {
      const auto result = runner->Install(GameId::Ea("1039093"), root.string(), {}, cancel, {}, {});
      if (run < EaInstallRunner::kNetworkStopsBeforeFailing) {
        CHECK(result.retry_later && result.waiting == EaInstallRunner::kWaitingForEa);
      } else {
        CHECK(!result.retry_later && result.failure == EaInstallRunner::kCantReachEa);
      }
    }
    runner->Queued(GameId::Ea("1039093"));
    rig.ea.down = false;
    rig.ea.live = {{"OFR.1", true}};
    CHECK(runner->Install(GameId::Ea("1039093"), root.string(), {}, cancel, {}, {}).ok);
  }
}

void TestOfferFile() {
  const EaGameOffer offer{"Origin.OFR.50.0001452", "Titanfall2.exe", ""};
  const auto text = stores::FormatEaOffer(offer);
  CHECK(stores::ParseEaOffer(text) == offer);
  CHECK(!stores::ParseEaOffer(text.substr(0, text.size() - 1)));  // torn
  CHECK(!stores::ParseEaOffer("ea-offer\t1\n\n\n\n"));             // no offer
  CHECK(!stores::ParseEaOffer("ea-offer\t2\nO\n\n\n"));            // another format
  CHECK(!stores::ParseEaOffer("ea-offer\t1\nO\na\tb\n\n"));        // a control character
}

}  // namespace

int main(int argc, char** argv) {
  CHECK(argc == 2);
  const fs::path scratch(argv[1]);
  fs::remove_all(scratch);
  fs::create_directories(scratch);
  TestOfferFile();
  TestInstallsWithRecord(scratch);
  TestOfferKeptForResume(scratch);
  TestWaits(scratch);
  TestLanguageChange(scratch);
  TestLanguageChangeUnstages(scratch);
  fs::remove_all(scratch);
  std::puts("ea_install: ok");
  return 0;
}
