#include "steam/app_details_service.h"
#include "steam/backend/cm_app_details.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <mutex>
#include <thread>
#include "steam_id.h"

using namespace playden;
using namespace playden::steam;
using namespace std::chrono_literals;

namespace {

class Sessions final : public SessionRepository {
 public:
  Result<std::optional<StoredSession>> Load() const override {
    return Result<std::optional<StoredSession>>::Success(StoredSession{123, "synthetic", "refresh", "access", {}});
  }
  Result<void> Save(const StoredSession&) const override { return Result<void>::Success(); }
  Result<void> Clear() const override { return Result<void>::Success(); }
};

class Source final : public AppDetailsSource {
 public:
  std::mutex mutex;
  std::vector<std::vector<GameId>> calls;
  std::vector<SizeRequest> measures;
  std::atomic<bool> fail{false};
  std::atomic<bool> hold{false};
  std::atomic<bool> block_fetch{false};  // Fetch waits until released  // a size check that waits (on manifests) until released or canceled
  MeasuredSize Measure(const StoredSession&, const SizeRequest& request, const std::atomic<bool>& cancel) override {
    {
      std::lock_guard<std::mutex> lock(mutex);
      measures.push_back(request);
    }
    while (hold && !cancel) std::this_thread::sleep_for(1ms);
    MeasuredSize result{request};
    if (fail) {
      result.failed = true;
      return result;
    }
    result.measured = true;
    result.install_bytes = *request.id.steam_app() * 7ull;
    return result;
  }
  std::vector<AppDetails> Fetch(const StoredSession&, const std::vector<GameId>& ids,
                                const std::atomic<bool>&) override {
    {
      std::lock_guard<std::mutex> lock(mutex);
      calls.push_back(ids);
    }
    while (block_fetch) std::this_thread::sleep_for(1ms);
    if (fail) return {};
    std::vector<AppDetails> result;
    for (const auto& id : ids) result.push_back({id, 0, true, *id.steam_app() * 10ull, *id.steam_app() * 100ull, true, {}});
    return result;
  }
};

// How long a test waits for the service's worker. The waits end as soon as the worker answers; the limit only
// has to hold on a busy machine, such as ctest running tests in parallel next to a build.
constexpr auto kWorkerWait = 30s;

std::vector<AppDetails> Await(AppDetailsService& service, std::size_t count) {
  std::vector<AppDetails> all;
  const auto deadline = std::chrono::steady_clock::now() + kWorkerWait;
  while (all.size() < count && std::chrono::steady_clock::now() < deadline) {
    for (auto& details : service.Pump()) all.push_back(std::move(details));
    std::this_thread::sleep_for(1ms);
  }
  assert(all.size() >= count);
  return all;
}

void RequestsAreDeduplicatedPerGeneration() {
  Sessions sessions;
  Source source;
  AppDetailsService service(source, sessions);
  service.Request(SteamId(7), 1);
  service.Request(SteamId(7), 1);
  const auto first = Await(service, 1);
  assert(first[0].id == SteamId(7) && first[0].available && first[0].install_bytes == 700u && first[0].account_generation == 1);
  service.Request(SteamId(7), 1);
  std::this_thread::sleep_for(20ms);
  assert(service.Pump().empty());
  std::lock_guard<std::mutex> lock(source.mutex);
  assert(source.calls.size() == 1);
}

void NewGenerationDropsResultsAndRefetches() {
  Sessions sessions;
  Source source;
  AppDetailsService service(source, sessions);
  service.Request(SteamId(7), 1);
  Await(service, 1);
  service.Invalidate(2);
  service.Request(SteamId(7), 2);
  const auto again = Await(service, 1);
  assert(again[0].account_generation == 2);
}

// A new download language keeps the account: invalidating the same generation asks Steam again.
void SameGenerationInvalidateRefetches() {
  Sessions sessions;
  Source source;
  AppDetailsService service(source, sessions);
  service.Request(SteamId(7), 1);
  Await(service, 1);
  service.Invalidate(1);
  service.Request(SteamId(7), 1);
  const auto again = Await(service, 1);
  assert(again[0].id == SteamId(7) && again[0].account_generation == 1);
  std::lock_guard<std::mutex> lock(source.mutex);
  assert(source.calls.size() == 2);
}

// An installed game whose update finished is asked for again, alone: other answers stay cached.
void RefreshAsksAgainForOneGame() {
  Sessions sessions;
  Source source;
  AppDetailsService service(source, sessions);
  service.Request(SteamId(7), 1);
  service.Request(SteamId(8), 1);
  Await(service, 2);
  service.Refresh(SteamId(7), 1);
  const auto again = Await(service, 1);
  assert(again.size() == 1 && again[0].id == SteamId(7));
  service.Request(SteamId(8), 1);
  std::this_thread::sleep_for(20ms);
  assert(service.Pump().empty());
  // Another generation's refresh is an ordinary request of that generation.
  service.Refresh(SteamId(7), 2);
  assert(Await(service, 1)[0].account_generation == 2);
}

InstalledCheck AwaitCheck(AppDetailsService& service, std::vector<AppDetails>* answers = nullptr) {
  const auto deadline = std::chrono::steady_clock::now() + kWorkerWait;
  for (;;) {
    for (auto& details : service.Pump()) if (answers) answers->push_back(std::move(details));
    const auto check = service.CheckProgress();
    if (check.done()) return check;
    assert(std::chrono::steady_clock::now() < deadline);
    std::this_thread::sleep_for(1ms);
  }
}

// A check of 100 installed games asks Steam for each, past the 64 a request queue holds, answered games
// included, and counts its progress as the answers are handed out.
void InstalledCheckFeedsPastTheQueueLimit() {
  Sessions sessions;
  Source source;
  AppDetailsService service(source, sessions);
  service.Request(SteamId(1000), 1);
  Await(service, 1);
  std::vector<GameId> ids;
  for (std::uint32_t app = 1000; app < 1100; ++app) ids.push_back(SteamId(app));
  ids.push_back(SteamId(1000));  // twice: asked once
  assert(service.CheckInstalled(ids, 1));
  assert(!service.CheckInstalled(ids, 1));  // one at a time
  const auto started = service.CheckProgress();
  assert(started.total == 100 && started.account_generation == 1);
  std::vector<AppDetails> answers;
  const auto check = AwaitCheck(service, &answers);
  assert(check.asked == 100 && check.answered == 100 && check.failed == 0);
  assert(answers.size() == 100);
  std::lock_guard<std::mutex> lock(source.mutex);
  std::size_t asked = 0;
  for (const auto& call : source.calls) {
    assert(call.size() <= AppDetailsService::kBatch);
    asked += call.size();
  }
  assert(asked == 101);  // the earlier request, then all 100 again
}

// A page opened while the check runs is asked in the next batch, ahead of the games the check has left.
void PageGoesFirstWhileCheckRuns() {
  Sessions sessions;
  Source source;
  source.block_fetch = true;
  AppDetailsService service(source, sessions);
  std::vector<GameId> ids;
  for (std::uint32_t app = 100; app < 140; ++app) ids.push_back(SteamId(app));
  assert(service.CheckInstalled(ids, 1));
  const auto deadline = std::chrono::steady_clock::now() + kWorkerWait;
  for (;;) {
    {
      std::lock_guard<std::mutex> lock(source.mutex);
      if (!source.calls.empty()) break;
    }
    assert(std::chrono::steady_clock::now() < deadline);
    std::this_thread::sleep_for(1ms);
  }
  service.Request(SteamId(620), 1, true);
  service.Refresh(SteamId(130), 1, true);  // one the check hasn't asked yet: the page asks it now
  source.block_fetch = false;
  AwaitCheck(service);
  std::lock_guard<std::mutex> lock(source.mutex);
  assert(source.calls.size() >= 2 && source.calls[0].size() == AppDetailsService::kBatch);
  assert(source.calls[1][0] == SteamId(130) && source.calls[1][1] == SteamId(620));
}

// A page's answer for a game, still waiting for Pump when a check starts, is not the check's: the check
// counts the answer to its own question (here a failure), not the earlier one.
void EarlierAnswerDoesNotCountForTheCheck() {
  Sessions sessions;
  Source source;
  AppDetailsService service(source, sessions);
  const auto calls = [&](std::size_t count) {
    const auto deadline = std::chrono::steady_clock::now() + kWorkerWait;
    for (;;) {
      {
        std::lock_guard<std::mutex> lock(source.mutex);
        if (source.calls.size() == count) return;
      }
      assert(std::chrono::steady_clock::now() < deadline);
      std::this_thread::sleep_for(1ms);
    }
  };
  service.Request(SteamId(7), 1);
  calls(1);
  std::this_thread::sleep_for(20ms);  // the answer is queued, not pumped
  // The check's question is asked and held until the earlier answer is handed out.
  source.fail = true;
  source.block_fetch = true;
  assert(service.CheckInstalled({SteamId(7)}, 1));
  calls(2);
  std::vector<AppDetails> answers = service.Pump();
  assert(answers.size() == 1 && answers[0].available && !service.CheckProgress().done());
  source.block_fetch = false;
  const auto check = AwaitCheck(service, &answers);
  assert(check.answered == 1 && check.failed == 1);
  assert(answers.size() == 2 && answers[0].available && answers[1].failed);
}

// Invalidate (another account, a new download language) drops a running check.
void InvalidateCancelsTheCheck() {
  Sessions sessions;
  Source source;
  source.block_fetch = true;
  AppDetailsService service(source, sessions);
  std::vector<GameId> ids;
  for (std::uint32_t app = 100; app < 140; ++app) ids.push_back(SteamId(app));
  assert(service.CheckInstalled(ids, 1));
  const auto deadline = std::chrono::steady_clock::now() + kWorkerWait;
  for (;;) {
    {
      std::lock_guard<std::mutex> lock(source.mutex);
      if (!source.calls.empty()) break;
    }
    assert(std::chrono::steady_clock::now() < deadline);
    std::this_thread::sleep_for(1ms);
  }
  service.Invalidate(2);
  source.block_fetch = false;
  std::this_thread::sleep_for(30ms);
  assert(service.Pump().empty());
  const auto check = service.CheckProgress();
  assert(check.total == 0 && !check.done());
  {
    std::lock_guard<std::mutex> lock(source.mutex);
    assert(source.calls.size() == 1);  // nothing more was asked
  }
  // The new account can start its own.
  assert(service.CheckInstalled(ids, 2));
  assert(AwaitCheck(service).account_generation == 2);
}

// Steam unreachable: the first batch gets nothing and the rest of the check fails without asking.
void UnreachableSteamFailsTheCheck() {
  Sessions sessions;
  Source source;
  source.fail = true;
  AppDetailsService service(source, sessions);
  std::vector<GameId> ids;
  for (std::uint32_t app = 100; app < 140; ++app) ids.push_back(SteamId(app));
  assert(service.CheckInstalled(ids, 1));
  std::vector<AppDetails> answers;
  const auto check = AwaitCheck(service, &answers);
  assert(check.failed == 40 && check.answered == 40);
  assert(answers.size() == AppDetailsService::kBatch);
  for (const auto& details : answers) assert(details.failed && !details.available);
  std::lock_guard<std::mutex> lock(source.mutex);
  assert(source.calls.size() == 1);
}

void FailuresAreRetryable() {
  Sessions sessions;
  Source source;
  source.fail = true;
  AppDetailsService service(source, sessions);
  service.Request(SteamId(9), 1);
  const auto failed = Await(service, 1);
  assert(!failed[0].available && !failed[0].reason.empty());
  source.fail = false;
  service.Request(SteamId(9), 1);
  const auto recovered = Await(service, 1);
  assert(recovered[0].available && recovered[0].download_bytes == 90u);
}

std::vector<MeasuredSize> AwaitMeasured(AppDetailsService& service, std::size_t count) {
  std::vector<MeasuredSize> all;
  const auto deadline = std::chrono::steady_clock::now() + kWorkerWait;
  while (all.size() < count && std::chrono::steady_clock::now() < deadline) {
    for (auto& size : service.PumpMeasured()) all.push_back(std::move(size));
    std::this_thread::sleep_for(1ms);
  }
  assert(all.size() >= count);
  return all;
}

// An install choice's exact size is asked once while it is queued or checked; answered, it can be asked again (the
// sheet decides when), and so can one that failed.
void SizeChecksAreAnsweredOncePerChoice() {
  Sessions sessions;
  Source source;
  AppDetailsService service(source, sessions);
  // Held, so the first is still in flight when the second comes: an answered one could be asked again.
  source.hold = true;
  service.Measure({SteamId(400), "public", "english"}, 1);
  service.Measure({SteamId(400), "public", "english"}, 1);
  source.hold = false;
  const auto first = AwaitMeasured(service, 1);
  assert(first.size() == 1 && first[0].measured && first[0].install_bytes == 2800u && first[0].account_generation == 1);
  assert(first[0].request == (SizeRequest{SteamId(400), "public", "english"}));
  {
    std::lock_guard<std::mutex> lock(source.mutex);
    assert(source.measures.size() == 1);
  }
  service.Measure({SteamId(400), "beta", "english"}, 1);
  const auto second = AwaitMeasured(service, 1);
  assert(second.size() == 1 && second[0].request.branch == "beta");
  service.Measure({SteamId(400), "public", "english"}, 1);
  assert(AwaitMeasured(service, 1)[0].request.branch == "public");
  source.fail = true;
  service.Measure({SteamId(401), "public", "english"}, 1);
  assert(AwaitMeasured(service, 1)[0].failed);
  source.fail = false;
  service.Measure({SteamId(401), "public", "english"}, 1);
  const auto retried = AwaitMeasured(service, 1);
  assert(retried[0].measured && retried[0].install_bytes == 2807u);
  // Another account asks again.
  service.Measure({SteamId(400), "public", "english"}, 2);
  assert(AwaitMeasured(service, 1)[0].account_generation == 2);
}

// The game the player opens goes ahead of installed games checked for updates, queued or not.
void OpenedGameGoesFirst() {
  Sessions sessions;
  Source source;
  source.hold = false;
  AppDetailsService service(source, sessions);
  {
    std::lock_guard<std::mutex> lock(source.mutex);
    source.block_fetch = true;
  }
  for (std::uint32_t app = 100; app < 140; ++app) service.Request(SteamId(app), 1);  // the first batch blocks the worker
  const auto deadline = std::chrono::steady_clock::now() + kWorkerWait;
  for (;;) {
    {
      std::lock_guard<std::mutex> lock(source.mutex);
      if (!source.calls.empty()) break;
    }
    assert(std::chrono::steady_clock::now() < deadline);
    std::this_thread::sleep_for(1ms);
  }
  service.Request(SteamId(620), 1, true);  // not queued yet
  service.Request(SteamId(135), 1, true);  // queued at the back
  source.block_fetch = false;
  Await(service, 40);
  std::lock_guard<std::mutex> lock(source.mutex);
  assert(source.calls.size() >= 2 && source.calls[1].size() >= 2);
  assert(source.calls[1][0] == SteamId(135) && source.calls[1][1] == SteamId(620));
}

// A size check waiting on manifests doesn't hold up a game's details: they have their own worker.
void SlowSizeChecksDontBlockDetails() {
  Sessions sessions;
  Source source;
  source.hold = true;
  AppDetailsService service(source, sessions);
  service.Measure({SteamId(400), "public", "english"}, 1);
  const auto deadline = std::chrono::steady_clock::now() + kWorkerWait;
  for (;;) {
    {
      std::lock_guard<std::mutex> lock(source.mutex);
      if (!source.measures.empty()) break;
    }
    assert(std::chrono::steady_clock::now() < deadline);
    std::this_thread::sleep_for(1ms);
  }
  service.Request(SteamId(2005010), 1);
  const auto details = Await(service, 1);
  assert(details[0].id == SteamId(2005010) && details[0].available);
  assert(service.PumpMeasured().empty());
  source.hold = false;
  assert(AwaitMeasured(service, 1)[0].measured);
}

// The install sheet's size is waited for on screen: it goes ahead of updates' sizes already queued.
void InstallSizesGoAheadOfUpdates() {
  Sessions sessions;
  Source source;
  source.hold = true;
  AppDetailsService service(source, sessions);
  assert(service.Measure({SteamId(500), {}, {}, true}, 1));  // holds the worker
  const auto deadline = std::chrono::steady_clock::now() + kWorkerWait;
  for (;;) {
    {
      std::lock_guard<std::mutex> lock(source.mutex);
      if (!source.measures.empty()) break;
    }
    assert(std::chrono::steady_clock::now() < deadline);
    std::this_thread::sleep_for(1ms);
  }
  assert(service.Measure({SteamId(501), {}, {}, true}, 1) && service.Measure({SteamId(502), {}, {}, true}, 1));
  // Updates fill their own room: a full one still takes the install sheet's.
  for (std::uint32_t app = 600; app < 600 + AppDetailsService::kMaxPending - 2; ++app)
    assert(service.Measure({SteamId(app), {}, {}, true}, 1));
  assert(!service.Measure({SteamId(700), {}, {}, true}, 1));
  assert(service.Measure({SteamId(400), "public", "english"}, 1) && service.Measure({SteamId(501), {}, {}, true}, 1));
  source.hold = false;
  AwaitMeasured(service, 4 + AppDetailsService::kMaxPending - 2);
  std::lock_guard<std::mutex> lock(source.mutex);
  assert(source.measures[1] == (SizeRequest{SteamId(400), "public", "english"}) && source.measures[2].id == SteamId(501) &&
         source.measures[3].id == SteamId(502));
}

// Only a selection whose merged size can be far from Steam's sum is worth its manifests: two depots or more of
// kMeasureDepotBytes. Portal's 401 and 409 hold mostly the same files.
void LargeOverlappingDepotsAreMeasured() {
  const std::string portal = R"("appinfo"
{
  "appid" "400"
  "common" { "name" "Portal" "type" "Game" }
  "config" { "launch" { "0" { "executable" "portal.exe" "config" { "oslist" "windows" } } } }
  "depots"
  {
    "401" { "config" { "oslist" "windows" } "manifests" { "public" { "gid" "1" "size" "4184288203" "download" "2520000000" } } }
    "402" { "config" { "oslist" "windows" "language" "russian" } "manifests" { "public" { "gid" "2" "size" "160000000" "download" "90000000" } } }
    "409" { "manifests" { "public" { "gid" "9" "size" "3850000000" "download" "2360000000" } } }
  }
})";
  const auto english = DepotsToMeasure(400, portal, std::nullopt, "public", "english");
  assert(english.size() == 2 && english[0].id == 401 && english[1].id == 409 && english[1].manifest_gid == 9u);
  const auto russian = DepotsToMeasure(400, portal, std::nullopt, "", "russian");
  assert(russian.size() == 3);
  const std::string small = R"("appinfo"
{
  "appid" "440"
  "common" { "name" "Synthetic" "type" "Game" }
  "depots"
  {
    "441" { "config" { "oslist" "windows" } "manifests" { "public" { "gid" "1" "size" "4000000000" } } }
    "442" { "config" { "oslist" "windows" "language" "german" } "manifests" { "public" { "gid" "2" "size" "30000000" } } }
  }
})";
  assert(DepotsToMeasure(440, small, std::nullopt, "public", "german").empty());
  assert(DepotsToMeasure(440, "not vdf {", std::nullopt, "public", "english").empty());
}

void AppInfoBecomesWindowsEstimate() {
  const std::string buffer = R"("appinfo"
{
  "appid" "440"
  "common" { "name" "Synthetic" "type" "game" }
  "config"
  {
    "installdir" "Synthetic"
    "launch"
    {
      "0" { "executable" "game.exe" "type" "default" "config" { "oslist" "windows" } }
      "1" { "executable" "bin\\safe.exe" "arguments" "-safe" "description" "Safe mode" "config" { "oslist" "windows" } }
      "2" { "executable" "game.app" "config" { "oslist" "macos" } }
    }
  }
  "depots"
  {
    "441" { "config" { "oslist" "windows" } "manifests" { "public" { "gid" "11" "size" "3000" "download" "1200" } } }
    "442" { "manifests" { "public" { "gid" "12" "size" "500" "download" "200" } } }
    "443" { "config" { "oslist" "macos" } "manifests" { "public" { "gid" "13" "size" "999" "download" "999" } } }
  }
})";
  const auto details = DetailsFromAppInfo(440, buffer + std::string(2, '\0'));
  assert(details.available && details.windows_installable);
  assert(details.install_bytes == 3500u && details.download_bytes == 1400u);
  // The Windows launch options, default first, are kept for preparing the game.
  assert(details.launches.size() == 2 && details.launches[0].executable == "game.exe");
  assert(details.launches[1].executable == "bin\\safe.exe" && details.launches[1].arguments == "-safe" &&
         details.launches[1].description == "Safe mode");
  const auto unreadable = DetailsFromAppInfo(440, "not vdf {");
  assert(!unreadable.available && !unreadable.reason.empty());
  const std::string mac_only = R"("appinfo" { "depots" { "1" { "config" { "oslist" "macos" } "manifests" { "public" { "gid" "1" } } } } })";
  const auto none = DetailsFromAppInfo(440, mac_only);
  assert(none.available && !none.windows_installable && !none.install_bytes);
}

// Chicory: A Colorful Tale's appinfo (trimmed, issue #1042). The game lists its art book DLC's depot with one manifest and
// the DLC's own app with an older one. The game's listing is kept; the whole game read as "No Windows version to
// install". UNBEATABLE's appinfo has the same shape (#837).
void GameListingWinsOverDlcAppCopy() {
  const std::string buffer = R"("appinfo"
{
  "appid" "1123450"
  "common" { "name" "Chicory: A Colorful Tale" "type" "Game" "oslist" "windows,macos" "osarch" "64" }
  "extended" { "listofdlc" "2446380" }
  "config"
  {
    "installdir" "Chicory A Colorful Tale"
    "launch"
    {
      "0" { "executable" "PC/Chicory.exe" "type" "none" "config" { "oslist" "windows" } }
      "1" { "executable" "Mac/Chicory_A_Colorful_Tale.app/Contents/MacOS/Mac_Runner" "type" "default" "config" { "oslist" "macos" } }
      "2" { "executable" "monsterball/monsterball.exe" "type" "none" "description" "MONSTERBALL"
            "config" { "betakey" "gregs_cool_and_fun_secret" "oslist" "windows" } }
    }
  }
  "depots"
  {
    "1123451" { "config" { "oslist" "windows" } "manifests" { "public" { "gid" "3968246222362590880" "size" "1491132487" "download" "1129297024" } } }
    "1123452" { "config" { "oslist" "macos" } "manifests" { "public" { "gid" "2911755491900749576" "size" "1497265374" "download" "1196889792" } } }
    "2446380" { "dlcappid" "2446380" "manifests" { "public" { "gid" "6455313017870902760" "size" "46033787" "download" "41238096" } } }
    "baselanguages" "english"
    "hasdepotsindlc" "1"
    "branches" { "public" { "buildid" "13534773" } }
  }
})";
  const auto art_book = ParseAppInfo(2446380, R"("appinfo"
{
  "appid" "2446380"
  "common" { "name" "Chicory: Official Art Book" "type" "DLC" "parent" "1123450" }
  "extended" { "dlcforappid" "1123450" }
  "depots"
  {
    "2446380" { "dlcappid" "2446380" "manifests" { "public" { "gid" "6147808531808534855" "size" "46033787" "download" "41238096" } } }
    "branches" { "public" { "buildid" "11289412" } }
  }
})");
  assert(art_book);
  const auto details = DetailsFromAppInfo(1123450, buffer, std::nullopt, kDefaultContentLanguage, std::nullopt, {*art_book});
  assert(details.available && details.windows_installable && details.reason.empty());
  assert(details.install_bytes == 1491132487u);
  assert(details.launches.size() == 1 && details.launches[0].executable == "PC/Chicory.exe");
  // With the art book owned, an install takes the game's manifest of its depot, and an update compares with that one.
  const LicensedDepots::Grant grant{{1123450, 2446380}, {1123451, 2446380}};
  installs::InstalledRecord record;
  record.version = 2;
  record.app_id = 1123450;
  record.depots = {{1123451, 3968246222362590880ull, 1123450, 1123450}, {2446380, 6455313017870902760ull, 2446380, 1123450}};
  auto installed = DetailsFromAppInfo(1123450, buffer, grant, kDefaultContentLanguage, record, {*art_book});
  assert(installed.windows_installable && !installed.update.available());
  record.depots[1].gid = 6147808531808534855ull;  // the DLC app's manifest: not the one kept
  installed = DetailsFromAppInfo(1123450, buffer, grant, kDefaultContentLanguage, record, {*art_book});
  assert(installed.update.newer);
  const auto to_update = DepotsToUpdate(1123450, buffer, grant, record, {*art_book});
  assert(to_update.size() == 2 && to_update[1].id == 2446380 && to_update[1].manifest_gid == 6455313017870902760ull &&
         to_update[1].source_app == 1123450 && to_update[1].owner_app == 2446380);
}

// Why a Steam game can't be installed stays in its details, for the log: the page shows its own text.
void NotInstallableKeepsTheReason() {
  const std::string mac_only = R"("appinfo" { "depots" { "1" { "config" { "oslist" "macos" } "manifests" { "public" { "gid" "1" } } } } })";
  const auto content = DetailsFromAppInfo(440, mac_only);
  assert(!content.windows_installable && content.reason == "No Windows content to install: This game has no downloadable Windows content.");
  const std::string no_launch = R"("appinfo"
{
  "config" { "launch" { "0" { "executable" "game" "config" { "oslist" "macos" } } } }
  "depots" { "1" { "manifests" { "public" { "gid" "1" "size" "10" } } } }
})";
  const auto launch = DetailsFromAppInfo(440, no_launch);
  assert(launch.available && !launch.windows_installable && launch.reason == "No Windows launch configuration: The game has no valid Windows launch configuration.");
}

// Half-Life 2's appinfo since its 20th anniversary update (trimmed): the public branch's Windows launch option is tagged
// betakey "default", and the other Windows options belong to the steam_legacy and test branches (issue #10).
void DefaultBetaKeyIsThePublicBranch() {
  const std::string buffer = R"("appinfo"
{
  "appid" "220"
  "common" { "name" "Half-Life 2" "type" "Game" }
  "config"
  {
    "installdir" "Half-Life 2"
    "launch"
    {
      "0" { "executable" "hl2.exe" "arguments" "-steam -game hl2_complete" "workingdir" "bin" "config" { "betakey" "default" "oslist" "windows" } }
      "1" { "executable" "hl2.sh" "arguments" "-game hl2 -steam" "config" { "oslist" "macos" } }
      "2" { "executable" "hl2.sh" "arguments" "-steam -game hl2_complete" "config" { "oslist" "linux" } }
      "3" { "executable" "hl2.exe" "arguments" "-steam -game hl2" "workingdir" "bin" "config" { "betakey" "steam_legacy" "oslist" "windows" } }
      "4" { "executable" "hl2.sh" "arguments" "-steam -game hl2" "config" { "betakey" "steam_legacy" "oslist" "linux" } }
      "5" { "executable" "hl2.exe" "arguments" "-steam -game hl2_complete" "workingdir" "bin" "config" { "betakey" "test" "oslist" "windows" } }
      "6" { "executable" "hl2.sh" "arguments" "-steam -game hl2_complete" "config" { "betakey" "test" "oslist" "linux" } }
    }
  }
  "depots"
  {
    "221" { "manifests" { "public" { "download" "2751430624" "gid" "4622516436473900521" "size" "5437140737" } } "systemdefined" "1" }
    "222" { "config" { "oslist" "windows" } "manifests" { "public" { "download" "205502384" "gid" "6432688940779947022" "size" "333424562" } } "systemdefined" "1" }
    "389" { "depotfromapp" "380" "sharedinstall" "2" }
  }
})";
  const auto details = DetailsFromAppInfo(220, buffer);
  assert(details.available && details.windows_installable);
  assert(details.launches.size() == 1 && details.launches[0].executable == "hl2.exe" &&
         details.launches[0].arguments == "-steam -game hl2_complete");
}

// FINAL FANTASY XIII's appinfo (trimmed) reports each depot's download as about 1,700 times its installed size, which
// showed 160 TB on Install (issue #5). A compressed download is never larger than what it installs.
void ImpossibleDownloadSizeFallsBackToInstallSize() {
  const std::string buffer = R"("appinfo"
{
  "appid" "292120"
  "common" { "name" "FINAL FANTASY XIII" "type" "Game" }
  "config" { "launch" { "0" { "executable" "FFXiiiLauncher.exe" "config" { "oslist" "windows" } } } }
  "depots"
  {
    "228990" { "config" { "oslist" "windows" } "depotfromapp" "228980" "sharedinstall" "1" }
    "292121" { "config" { "oslist" "windows" } "manifests" { "public" { "gid" "1" "size" "30738676601" "download" "56430184027278" } } }
    "292122" { "config" { "oslist" "windows" } "manifests" { "public" { "gid" "2" "size" "61851360699" "download" "103960316066861" } } }
    "292123" { "manifests" { "public" { "gid" "3" "size" "1000" "download" "400" } } }
  }
})";
  const auto details = DetailsFromAppInfo(292120, buffer);
  assert(details.available && details.windows_installable);
  assert(details.install_bytes == 30738676601ull + 61851360699ull + 1000u);
  assert(details.download_bytes == 30738676601ull + 61851360699ull + 400u);
}

// Marvel Rivals lists two copies of its content and a third content depot; the free license grants
// one copy. The page showed 168.5 GB, the sum of all three, for a 74 GB install.
void SizesCountOnlyLicensedDepots() {
  const std::string buffer = R"("appinfo"
{
  "appid" "2767030"
  "common" { "name" "Synthetic Rivals" "type" "Game" }
  "config" { "launch" { "0" { "executable" "Rivals.exe" "config" { "oslist" "windows" } } } }
  "depots"
  {
    "2767031" { "manifests" { "public" { "gid" "1" "size" "74083193346" "download" "67000000000" } } }
    "2767032" { "manifests" { "public" { "gid" "2" "size" "74083193346" "download" "67000000000" } } }
    "2767033" { "manifests" { "public" { "gid" "3" "size" "20311069758" "download" "18000000000" } } }
  }
})";
  const auto unlicensed = DetailsFromAppInfo(2767030, buffer);
  assert(unlicensed.install_bytes == 2 * 74083193346ull + 20311069758ull);
  LicensedDepots::Grant grant{{2767030}, {2767031}};
  const auto licensed = DetailsFromAppInfo(2767030, buffer, grant);
  assert(licensed.available && licensed.windows_installable);
  assert(licensed.install_bytes == 74083193346ull && licensed.download_bytes == 67000000000ull);
  // Licenses that grant none of it (not loaded for this game yet) keep the full estimate.
  const auto none = DetailsFromAppInfo(2767030, buffer, LicensedDepots::Grant{{}, {}});
  assert(none.install_bytes == unlicensed.install_bytes);
}

}  // namespace

// Options only for other branches (RuneScape: Dragonwilds and GUILTY GEAR -STRIVE-, trimmed): a betakey list naming
// "public" is the public branch's; with none, every branch's Windows options are kept and marked.
void OtherBranchOptionsAreCandidates() {
  const std::string listed = R"("appinfo"
{
  "config" { "launch" {
    "0" { "executable" "Dungeons.exe" "type" "default" "config" { "betakey" "public, build_debug, latest\t" "oslist" "windows" } }
  } }
  "depots" { "1912411" { "manifests" { "public" { "gid" "1" "size" "10" "download" "5" } } } }
})";
  const auto dungeons = DetailsFromAppInfo(1912410, listed);
  assert(dungeons.windows_installable && !dungeons.launches_any_branch && dungeons.launches.size() == 1);
  const std::string branches = R"("appinfo"
{
  "config" { "launch" {
    "0" { "executable" "RSDragonwilds.exe" "type" "default" "config" { "betakey" "any-undefined" } }
    "1" { "executable" "Aqua-Coyote.exe" "type" "default" "config" { "betakey" "adventurerbranch" } }
    "3" { "executable" "RSDragonwilds.exe" "type" "option1" "config" { "betakey" "trunk.dev.latest" "ownsdlc" "4179820" } }
  } }
  "depots" { "1374491" { "config" { "oslist" "windows" } "manifests" { "public" { "gid" "1" "size" "10" "download" "5" } } } }
})";
  const auto dragonwilds = DetailsFromAppInfo(1374490, branches);
  assert(dragonwilds.windows_installable && dragonwilds.launches_any_branch);
  assert(dragonwilds.launches.size() == 2 && dragonwilds.launches[0].executable == "RSDragonwilds.exe" &&
         dragonwilds.launches[1].executable == "Aqua-Coyote.exe");
}

// The size shown has to count the depots the install will fetch: a localised game is bigger in
// a language it carries, and the free-space check is made against that figure.
void SizesFollowTheContentLanguage() {
  const std::string buffer = R"("appinfo"
{
  "appid" "400"
  "common" { "name" "Portal" "type" "Game" }
  "config" { "launch" { "0" { "executable" "portal.exe" "config" { "oslist" "windows" } } } }
  "depots"
  {
    "401" { "config" { "oslist" "windows" } "manifests" { "public" { "gid" "1" "size" "1000" "download" "400" } } }
    "402" { "config" { "oslist" "windows" "language" "russian" } "manifests" { "public" { "gid" "2" "size" "500" "download" "200" } } }
  }
})";
  const auto english = DetailsFromAppInfo(400, buffer);
  assert(english.available && english.install_bytes == 1000u && english.download_bytes == 400u);

  const auto russian = DetailsFromAppInfo(400, buffer, std::nullopt, "russian");
  assert(russian.available && russian.install_bytes == 1500u && russian.download_bytes == 600u);

  // A language the game does not carry is installed in English, and sized as English.
  const auto polish = DetailsFromAppInfo(400, buffer, std::nullopt, "polish");
  assert(polish.available && polish.install_bytes == 1000u && polish.download_bytes == 400u);
  // The languages an install can choose from: the neutral content is the game's English.
  assert((polish.languages == std::vector<std::string>{"english", "russian"}));
}

// The install sheet's "Includes N DLC": owned DLC whose Windows content the install selects.
void IncludedDlcIsCounted() {
  const std::string buffer = R"("appinfo"
{
  "appid" "6000"
  "common" { "name" "DLC" "type" "Game" }
  "config" { "launch" { "0" { "executable" "game.exe" "config" { "oslist" "windows" } } } }
  "depots"
  {
    "6000" { "manifests" { "public" { "gid" "1" "size" "1000" "download" "400" } } }
    "6011" { "dlcappid" "6001" "config" { "oslist" "windows" } "manifests" { "public" { "gid" "2" "size" "10" "download" "5" } } }
    "6012" { "dlcappid" "6001" "config" { "oslist" "windows" } "manifests" { "public" { "gid" "3" "size" "10" "download" "5" } } }
    "6021" { "dlcappid" "6002" "config" { "oslist" "windows" } "manifests" { "public" { "gid" "4" "size" "10" "download" "5" } } }
    "6031" { "dlcappid" "6003" "config" { "oslist" "macos" } "manifests" { "public" { "gid" "5" "size" "10" "download" "5" } } }
  }
})";
  // Without licenses no DLC counts as owned.
  assert(DetailsFromAppInfo(6000, buffer).dlc.empty());
  LicensedDepots::Grant grant;
  grant.apps = {6000, 6001, 6003};
  grant.depots = {6000, 6011, 6012, 6021, 6031};
  const auto details = DetailsFromAppInfo(6000, buffer, grant);
  // 6001 counts once for its two depots; 6002 isn't owned and 6003 is Mac only.
  assert(details.install_bytes == 1020u);
  assert(details.dlc.size() == 1 && details.dlc[0].id == SteamId(6001) && details.dlc[0].install_bytes == 20 &&
         details.dlc[0].download_bytes == 10 && !details.dlc[0].free);
  // An installed game offers its DLC for Manage DLC, also one its install left out, as the record's branch and language
  // have them (no other sizes): a DLC change keeps those.
  installs::InstalledRecord record;
  record.version = 2;
  record.app_id = 6000;
  record.depots = {{6000, 1, 6000, 6000}};
  record.excluded_dlc = {6001};
  const auto installed = DetailsFromAppInfo(6000, buffer, grant, "english", record);
  assert(installed.dlc.size() == 1 && installed.dlc[0].id == SteamId(6001) && installed.dlc[0].install_bytes == 20 &&
         installed.dlc[0].other_sizes.empty());
  // Without licenses, nothing says what is owned: no list.
  assert(DetailsFromAppInfo(6000, buffer, std::nullopt, "english", record).dlc.empty());
  // A free pack on the game's own list, as Space Marine 2's: offered and sized, unless Steam refused it.
  const std::string pack_game = R"("appinfo"
{
  "common" { "name" "Big Game" "type" "Game" }
  "extended" { "listofdlc" "6101" }
  "config" { "launch" { "0" { "executable" "game.exe" "config" { "oslist" "windows" } } } }
  "depots"
  {
    "6100" { "manifests" { "public" { "gid" "1" "size" "100000000" "download" "1000" } } }
    "6111" { "dlcappid" "6101" "manifests" { "public" { "gid" "2" "size" "300000000" "download" "2000" } } }
  }
})";
  const auto pack = ParseAppInfo(6101, R"("appinfo" { "common" { "name" "Big Game - Pack" "type" "DLC" } "extended" { "isfreeapp" "1" } })");
  assert(pack.has_value() && pack->install_script.empty());
  // The install script an app names (Cthulhu Saves the World's CSTW2.vdf, which its depot doesn't flag).
  const auto named = ParseAppInfo(107310, R"("appinfo" { "common" { "name" "Cthulhu" } "extended" { "installscript" "CSTW2.vdf" "installscript_macos" "x.app/i.vdf" } })");
  assert(named && named->install_script == "CSTW2.vdf");
  assert(named->legacy_key_method.empty() && named->legacy_key_location.empty());
  // A game sold with a CD key names where Steam puts it (DOOM 3's appinfo).
  const auto keyed = ParseAppInfo(9050, R"("appinfo" { "common" { "name" "DOOM 3" } "extended" { "installscript" "instscript.vdf" "legacykeyregistrationmethod" "registry" "legacykeyregistrylocation" "HKEY_CURRENT_USER\\Software\\Valve\\TestApp9050\\SteamKey" "ShowCDKeyInMenu" "1" } })");
  assert(keyed && keyed->legacy_key_method == "registry" &&
         keyed->legacy_key_location == "HKEY_CURRENT_USER\\Software\\Valve\\TestApp9050\\SteamKey");
  const LicensedDepots::Grant game_only{{6100}, {6100}};
  auto offered = DetailsFromAppInfo(6100, pack_game, game_only, "english", std::nullopt, {*pack});
  assert(offered.dlc.size() == 1 && offered.dlc[0].free && offered.dlc[0].name == "Pack" && offered.dlc[0].install_bytes == 300000000u);
  assert(offered.install_bytes == 100000000u);  // not owned: the game's own figure leaves it out
  assert(!offered.dlc[0].optional);
  const std::set<std::uint32_t> refused{6101};
  assert(DetailsFromAppInfo(6100, pack_game, game_only, "english", std::nullopt, {*pack}, &refused).dlc.empty());
  // Installed, Manage DLC offers the unclaimed pack too, unless Steam refused it.
  installs::InstalledRecord pack_record;
  pack_record.version = 2;
  pack_record.app_id = 6100;
  pack_record.depots = {{6100, 1, 6100, 6100}};
  pack_record.excluded_dlc = {6101};
  const auto installed_pack = DetailsFromAppInfo(6100, pack_game, game_only, "english", pack_record, {*pack});
  assert(installed_pack.dlc.size() == 1 && installed_pack.dlc[0].free);
  assert(DetailsFromAppInfo(6100, pack_game, game_only, "english", pack_record, {*pack}, &refused).dlc.empty());
  // Each version and language says where it differs: another size, no DLC at all, or a DLC only it has.
  const std::string branched = R"("appinfo"
{
  "common" { "name" "Big Game" "type" "Game" }
  "extended" { "listofdlc" "6201,6202,6203" }
  "config" { "launch" { "0" { "executable" "game.exe" "config" { "oslist" "windows" } } } }
  "depots"
  {
    "6200" { "manifests" { "public" { "gid" "1" "size" "100" "download" "50" } "beta" { "gid" "2" "size" "100" "download" "50" } } }
    "6211" { "dlcappid" "6201" "manifests" { "public" { "gid" "3" "size" "20" "download" "10" } "beta" { "gid" "4" "size" "5" "download" "2" } } }
    "6212" { "dlcappid" "6202" "manifests" { "public" { "gid" "5" "size" "30" "download" "20" } } }
    "6213" { "dlcappid" "6203" "manifests" { "beta" { "gid" "6" "size" "40" "download" "30" } } }
    "6221" { "dlcappid" "6201" "config" { "language" "german" } "manifests" { "public" { "gid" "7" "size" "60" "download" "45" } } }
    "6222" { "config" { "language" "german" } "manifests" { "public" { "gid" "8" "size" "10" "download" "5" } } }
    "branches" { "public" { "buildid" "1" } "beta" { "buildid" "2" } }
  }
})";
  const LicensedDepots::Grant all{{6200, 6201, 6202, 6203}, {6200, 6211, 6212, 6213, 6221, 6222}};
  const auto choices = DetailsFromAppInfo(6200, branched, all).dlc;
  const auto choice = [&](std::uint32_t app) {
    const auto found = std::find_if(choices.begin(), choices.end(), [&](const DlcChoice& dlc) { return dlc.id == SteamId(app); });
    assert(found != choices.end());
    return *found;
  };
  const auto other = [](const DlcChoice& dlc, const std::string& branch, const std::string& language) -> const DlcChoice::OtherSize* {
    for (const auto& size : dlc.other_sizes)
      if (size.branch == branch && size.language == language) return &size;
    return nullptr;
  };
  assert(choices.size() == 3);
  assert(choice(6201).install_bytes == 20 && other(choice(6201), "beta", "english") && other(choice(6201), "beta", "english")->install_bytes == 5);
  assert(choice(6202).install_bytes == 30 && other(choice(6202), "beta", "english") && other(choice(6202), "beta", "english")->install_bytes == 0);
  assert(choice(6203).install_bytes == 0 && other(choice(6203), "beta", "english")->install_bytes == 40);
  // A language only the public version carries, chosen with beta: beta's DLC, not the public list.
  assert(other(choice(6201), "public", "german") && other(choice(6201), "public", "german")->install_bytes == 80);
  assert(other(choice(6202), "beta", "german") && other(choice(6202), "beta", "german")->install_bytes == 0);
  assert(other(choice(6203), "beta", "german") && other(choice(6203), "beta", "german")->install_bytes == 40);
  // The same on another choice: nothing to say.
  assert(!other(choice(6202), "public", "english"));
  // Optional in one language only: that choice says so, even at the same size.
  const std::string voiced = R"("appinfo"
{
  "extended" { "listofdlc" "6301" }
  "config" { "launch" { "0" { "executable" "game.exe" "config" { "oslist" "windows" } } } }
  "depots"
  {
    "6300" { "manifests" { "public" { "gid" "1" "size" "100" "download" "50" } } }
    "6305" { "config" { "language" "german" } "manifests" { "public" { "gid" "2" "size" "10" "download" "5" } } }
    "6311" { "dlcappid" "6301" "config" { "language" "english" } "manifests" { "public" { "gid" "3" "size" "20" "download" "10" } } }
    "6312" { "dlcappid" "6301" "config" { "language" "german" "optionaldlc" "6301" } "manifests" { "public" { "gid" "4" "size" "20" "download" "10" } } }
    "branches" { "public" { "buildid" "1" } }
  }
})";
  const LicensedDepots::Grant voiced_grant{{6300, 6301}, {6300, 6305, 6311, 6312}};
  const auto voiced_dlc = DetailsFromAppInfo(6300, voiced, voiced_grant).dlc;
  assert(voiced_dlc.size() == 1 && !voiced_dlc[0].optional);
  bool german_optional = false;
  for (const auto& size : voiced_dlc[0].other_sizes)
    if (size.branch == "public" && size.language == "german") german_optional = size.optional;
  assert(german_optional);
  // The exact size check measures what is left once DLC is turned off.
  const LicensedDepots::Grant both{{6100, 6101}, {6100, 6111}};
  assert(DepotsToMeasure(6100, pack_game, both, "public", "english", {*pack}).size() == 2);
  assert(DepotsToMeasure(6100, pack_game, both, "public", "english", {*pack}, {6101}).empty());
}

// A launch entry that needs a DLC is offered once the install holds that DLC, after the game's own.
void LaunchesFollowInstalledDlc() {
  const std::string buffer = R"("appinfo"
{
  "extended" { "listofdlc" "9101" }
  "config" { "launch" {
    "0" { "executable" "HD/game.exe" "description" "Game HD" "config" { "oslist" "windows" "ownsdlc" "9101" } }
    "1" { "executable" "game.exe" "description" "Game" "config" { "oslist" "windows" } }
  } }
  "depots"
  {
    "9000" { "manifests" { "public" { "gid" "1" "size" "100" "download" "50" } } }
    "9111" { "dlcappid" "9101" "manifests" { "public" { "gid" "2" "size" "10" "download" "5" } } }
    "branches" { "public" { "buildid" "1" } }
  }
})";
  const LicensedDepots::Grant grant{{9000, 9101}, {9000, 9111}};
  // Not installed: only what any install can start, whatever is owned.
  auto details = DetailsFromAppInfo(9000, buffer, grant);
  assert(details.launches.size() == 1 && details.launches[0].executable == "game.exe");
  // Owned but turned off, so not in the install: still not offered.
  installs::InstalledRecord record;
  record.version = 2;
  record.app_id = 9000;
  record.depots = {{9000, 1, 9000, 9000}};
  record.excluded_dlc = {9101};
  details = DetailsFromAppInfo(9000, buffer, grant, "english", record);
  assert(details.launches.size() == 1 && details.launches[0].executable == "game.exe");
  assert(!installs::HoldsDlc(record));
  // In the install: offered, and the game itself stays first, what Play starts.
  record.excluded_dlc.clear();
  record.depots.push_back({9111, 2, 9101, 9000});
  assert(installs::HoldsDlc(record));
  details = DetailsFromAppInfo(9000, buffer, grant, "english", record);
  assert(details.launches.size() == 2 && details.launches[0].executable == "game.exe" && details.launches[1].executable == "HD/game.exe");
}

// Assassin's Creed Valhalla (trimmed): every launch entry needs a DLC. The "Full Game Ownership" DLC has no depots, only
// a license, and owning it is enough. A DLC with content (in the game's depots or its own) waits for the install, and
// so does one whose own details Steam didn't send, or that lends the game its depots.
void LaunchesFollowLicenseOnlyDlc() {
  const std::string buffer = R"("appinfo"
{
  "extended" { "listofdlc" "2210540,2216800,2247900,2251610,2253270" }
  "config" { "launch" {
    "5" { "executable" "ACValhalla.exe" "arguments" "-uplay_steam_mode" "type" "default" "config" { "oslist" "windows" "ownsdlc" "2251610" } }
    "6" { "executable" "Shared.exe" "config" { "oslist" "windows" "ownsdlc" "2260000" } }
    "1" { "executable" "ACValhalla.exe" "arguments" "-free 1" "description" "Free weekend" "config" { "oslist" "windows" "ownsdlc" "2247900" } }
    "2" { "executable" "Extra.exe" "config" { "oslist" "windows" "ownsdlc" "2210540" } }
    "3" { "executable" "Own.exe" "config" { "oslist" "windows" "ownsdlc" "2216800" } }
    "4" { "executable" "ACValhalla.exe" "arguments" "-free 2" "description" "Free weekend" "config" { "oslist" "windows" "ownsdlc" "2253270" } }
  } }
  "depots"
  {
    "2208921" { "manifests" { "public" { "gid" "1" "size" "100" "download" "50" } } }
    "2210540" { "dlcappid" "2210540" "manifests" { "public" { "gid" "2" "size" "10" "download" "5" } } }
    "2260001" { "depotfromapp" "2260000" }
    "branches" { "public" { "buildid" "1" } }
  }
})";
  const auto license_only = [](std::uint32_t id) {
    return *ParseAppInfo(id, R"("appinfo" { "common" { "name" "License" "type" "DLC" } "extended" { "activationonlydlc" "1" } })");
  };
  auto own_content = *ParseAppInfo(2216800, R"("appinfo"
{
  "common" { "name" "Pack" "type" "DLC" }
  "depots" { "2216801" { "manifests" { "public" { "gid" "3" "size" "10" "download" "5" } } } "branches" { "public" { "buildid" "1" } } }
})");
  assert(!own_content.depots.empty());
  // The lender's own list, trimmed to the depots it lends: none of them here.
  const std::vector<AppInfo> dlc_apps{license_only(2251610), license_only(2247900), license_only(2210540), own_content,
                                      license_only(2260000)};
  const LicensedDepots::Grant grant{{2208920, 2251610, 2210540, 2216800, 2260000}, {2208921, 2210540, 2216801}};
  auto details = DetailsFromAppInfo(2208920, buffer, grant, "english", std::nullopt, dlc_apps);
  assert(details.windows_installable && details.launches.size() == 1 && details.launches[0].arguments == "-uplay_steam_mode");
  // Without that license, nothing starts.
  const LicensedDepots::Grant game_only{{2208920}, {2208921}};
  details = DetailsFromAppInfo(2208920, buffer, game_only, "english", std::nullopt, dlc_apps);
  assert(!details.windows_installable);
  // Owned, but Steam sent no details for it: it might have content, so it waits.
  details = DetailsFromAppInfo(2208920, buffer, grant);
  assert(!details.windows_installable);
  // A free weekend license as well: its entry is a choice, after the default entry Play starts.
  const LicensedDepots::Grant weekend{{2208920, 2251610, 2247900, 2253270}, {2208921}};
  details = DetailsFromAppInfo(2208920, buffer, weekend, "english", std::nullopt, dlc_apps);
  assert(details.launches.size() == 2 && details.launches[0].arguments == "-uplay_steam_mode" &&
         details.launches[1].arguments == "-free 1");
  // Installed with both content DLC: their entries join, after the game's.
  installs::InstalledRecord record;
  record.version = 2;
  record.app_id = 2208920;
  record.depots = {{2208921, 1, 2208920, 2208920}, {2210540, 2, 2210540, 2208920}, {2216801, 3, 2216800, 2208920}};
  details = DetailsFromAppInfo(2208920, buffer, grant, "english", record, dlc_apps);
  assert(details.launches.size() == 3 && details.launches[0].executable == "ACValhalla.exe" &&
         details.launches[1].executable == "Extra.exe" && details.launches[2].executable == "Own.exe");
  // Before the licenses are read, only what the install holds starts.
  details = DetailsFromAppInfo(2208920, buffer, std::nullopt, "english", record, dlc_apps);
  assert(details.launches.size() == 2 && details.launches[0].executable == "Extra.exe" && details.launches[1].executable == "Own.exe");
  // A DLC the install turned off stays off, license-only or not.
  record.depots = {{2208921, 1, 2208920, 2208920}};
  record.excluded_dlc = {2251610};
  details = DetailsFromAppInfo(2208920, buffer, grant, "english", record, dlc_apps);
  assert(!details.windows_installable);
}

// The versions an install can choose, with each one's own size; the licenses filter them as they do the sizes.
void VersionsAreOffered() {
  const std::string buffer = R"("appinfo"
{
  "config" { "launch" { "0" { "executable" "game.exe" "config" { "oslist" "windows" } } } }
  "depots"
  {
    "7001" { "manifests" { "public" { "gid" "1" "size" "1000" "download" "400" } "4.04" { "gid" "2" "size" "800" "download" "300" } } }
    "7002" { "config" { "oslist" "windows" } "manifests" { "4.04" { "gid" "3" "size" "100" "download" "50" } }
             "encryptedmanifests" { "beta" { "encrypted_gid_2" "AB" } } }
    "branches"
    {
      "public" { "buildid" "90" "timeupdated" "1760000000" }
      "4.04" { "buildid" "40" "description" "Patch 4.04" "timeupdated" "1670000000" }
      "beta" { "buildid" "95" "description" "Beta" "timeupdated" "1765000000" }
      "private" { "buildid" "96" "pwdrequired" "1" "timeupdated" "1766000000" }
    }
  }
})";
  const auto details = DetailsFromAppInfo(7000, buffer);
  assert(details.available && details.install_bytes == 1000u);
  assert(details.versions.size() == 2 && details.versions[0].name == "public" && details.versions[0].build_id == 90 &&
         details.versions[0].install_bytes == 1000 && details.versions[0].download_bytes == 400);
  assert(details.versions[1].name == "4.04" && details.versions[1].description == "Patch 4.04" &&
         details.versions[1].time_updated == 1670000000 && details.versions[1].install_bytes == 900 &&
         details.versions[1].download_bytes == 350);
  // Licenses granting only the public content: 4.04's own depot is not the account's, but its content is.
  const auto licensed = DetailsFromAppInfo(7000, buffer, LicensedDepots::Grant{{7000}, {7001}});
  assert(licensed.versions.size() == 2 && licensed.versions[1].install_bytes == 800);
}

// An installed game's details compare what Steam selects now with its install record.
void InstalledGamesCompareWithTheirRecord() {
  const std::string buffer = R"("appinfo"
{
  "config" { "launch" { "0" { "executable" "game.exe" "config" { "oslist" "windows" } }
                        "1" { "executable" "beta.exe" "config" { "oslist" "windows" "betakey" "beta" } } } }
  "depots"
  {
    "8001" { "manifests" { "public" { "gid" "11" "size" "1000" "download" "400" } "beta" { "gid" "12" "size" "1000" "download" "500" } } }
    "8002" { "config" { "oslist" "windows" } "manifests" { "public" { "gid" "21" "size" "100" "download" "40" } } }
    "8011" { "dlcappid" "8100" "config" { "oslist" "windows" } "manifests" { "public" { "gid" "31" "size" "10" "download" "5" } } }
    "8012" { "dlcappid" "8101" "manifests" { "public" { "gid" "32" "size" "0" "download" "0" } } }
    "branches" { "public" { "buildid" "2" } "beta" { "buildid" "3" } }
  }
})";
  // 8012 is an empty depot of owned DLC 8101 that the install never held (Steam lists free DLC this way): no update.
  const LicensedDepots::Grant grant{{8000, 8100, 8101}, {8001, 8002, 8011, 8012}};
  installs::InstalledRecord record;
  record.version = 2;
  record.app_id = 8000;
  record.depots = {{8001, 11, 8000, 8000}, {8002, 21, 8000, 8000}, {8011, 31, 8100, 8000}};
  // The same manifests: nothing to do.
  auto details = DetailsFromAppInfo(8000, buffer, grant, "english", record);
  assert(!details.update.available() && details.update.target == 0);
  // A new manifest: an update, to what Steam selects now (its target, which DepotsToUpdate selects too).
  record.depots[1].gid = 20;
  details = DetailsFromAppInfo(8000, buffer, grant, "english", record);
  assert(details.update.newer && !details.update.new_dlc && details.update.target != 0);
  const auto to_update = DepotsToUpdate(8000, buffer, grant, record, {});
  assert(!to_update.empty() && details.update.target == UpdateTarget(to_update));
  assert(DepotsToUpdate(8000, buffer, std::nullopt, record, {}).empty());
  record.depots[1].gid = 21;
  // A recorded depot Steam no longer selects (here: no longer licensed... as a removed one reads).
  record.depots.push_back({8003, 41, 8000, 8000});
  details = DetailsFromAppInfo(8000, buffer, grant, "english", record);
  assert(details.update.newer);
  record.depots.pop_back();
  // A depot listed by a DLC app whose appinfo wasn't read can't have left.
  record.depots.push_back({8201, 51, 8200, 8200});
  details = DetailsFromAppInfo(8000, buffer, grant, "english", record);
  assert(!details.update.available());
  record.depots.pop_back();
  // DLC bought after the install: its depot is new content of an owner the record doesn't hold.
  const auto bought = record;
  record.depots.pop_back();
  details = DetailsFromAppInfo(8000, buffer, grant, "english", record);
  assert(details.update.new_dlc && !details.update.newer);
  // DLC turned off at install stays out of the install: nothing new, and an update doesn't bring it.
  record.excluded_dlc = {8100};
  details = DetailsFromAppInfo(8000, buffer, grant, "english", record);
  assert(!details.update.available());
  for (const auto& depot : DepotsToUpdate(8000, buffer, grant, record, {})) assert(depot.id != 8011);
  record.excluded_dlc.clear();
  // A version 1 record names the game as every depot's owner: a held DLC depot is not new DLC.
  record = bought;
  record.version = 1;
  record.depots[2].owner = 8000;
  details = DetailsFromAppInfo(8000, buffer, grant, "english", record);
  assert(!details.update.available());
  // Licenses unknown: nothing is said.
  record.depots[1].gid = 20;
  assert(!DetailsFromAppInfo(8000, buffer, std::nullopt, "english", record).update.available());
  // A record without depots (an imported copy): nothing either.
  installs::InstalledRecord imported;
  imported.app_id = 8000;
  assert(!DetailsFromAppInfo(8000, buffer, grant, "english", imported).update.available());
  // The record's branch selects, and the launch options are that branch's.
  record = bought;
  record.branch = "beta";
  details = DetailsFromAppInfo(8000, buffer, grant, "english", record);
  assert(details.update.newer);
  // Another branch's manifests: another target.
  const auto beta = DepotsToUpdate(8000, buffer, grant, record, {});
  assert(details.update.target == UpdateTarget(beta) && UpdateTarget(beta) != UpdateTarget(to_update));
  const auto has_beta = [](const AppDetails& value) {
    return std::any_of(value.launches.begin(), value.launches.end(),
                       [](const LaunchOption& option) { return option.executable == "beta.exe"; });
  };
  assert(has_beta(details) && !has_beta(DetailsFromAppInfo(8000, buffer, grant, "english", bought)));
}

int main() {
  SizeChecksAreAnsweredOncePerChoice();
  InstallSizesGoAheadOfUpdates();
  SlowSizeChecksDontBlockDetails();
  OpenedGameGoesFirst();
  LargeOverlappingDepotsAreMeasured();
  SizesCountOnlyLicensedDepots();
  RequestsAreDeduplicatedPerGeneration();
  NewGenerationDropsResultsAndRefetches();
  SameGenerationInvalidateRefetches();
  RefreshAsksAgainForOneGame();
  FailuresAreRetryable();
  InstalledCheckFeedsPastTheQueueLimit();
  PageGoesFirstWhileCheckRuns();
  EarlierAnswerDoesNotCountForTheCheck();
  InvalidateCancelsTheCheck();
  UnreachableSteamFailsTheCheck();
  AppInfoBecomesWindowsEstimate();
  DefaultBetaKeyIsThePublicBranch();
  GameListingWinsOverDlcAppCopy();
  NotInstallableKeepsTheReason();
  OtherBranchOptionsAreCandidates();
  ImpossibleDownloadSizeFallsBackToInstallSize();
  SizesFollowTheContentLanguage();
  IncludedDlcIsCounted();
  LaunchesFollowInstalledDlc();
  LaunchesFollowLicenseOnlyDlc();
  VersionsAreOffered();
  InstalledGamesCompareWithTheirRecord();
}
