// SPDX-License-Identifier: GPL-3.0-or-later
// EaDetailsSource: each language's sizes for the install sheet and the Language action, the chosen language's as the
// total, the answer kept between pages, and what signed out, no build and Refresh give.
#include "stores/ea_details.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace playden;
using playden::stores::EaDetailsSource;
using playden::stores::GameDetails;
using Error = ea::EaInstaller::Outcome::Error;

namespace {

int g_failures = 0;
#define CHECK(x)                                                                 \
  do {                                                                           \
    if (!(x)) {                                                                  \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x); \
      ++g_failures;                                                              \
    }                                                                            \
  } while (0)

ea::EaInstaller::Survey Survey() {
  ea::EaInstaller::Survey survey;
  survey.error = Error::kNone;
  survey.build_id = "build-1";
  survey.download_bytes = 100;
  survey.install_bytes = 200;
  survey.languages = {{"english", 100, 200}, {"french", 90, 180}, {"german", 95, 190}};
  return survey;
}

std::vector<GameDetails> Wait(EaDetailsSource& source, std::size_t count) {
  std::vector<GameDetails> out;
  for (int i = 0; i < 400 && out.size() < count; ++i) {
    for (auto& each : source.Pump(8)) out.push_back(std::move(each));
    if (out.size() < count) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return out;
}

void TestDetailsFor() {
  const auto id = GameId::Ea("1039093");
  // Settings › Game language: French.
  auto details = EaDetailsSource::DetailsFor(id, 3, Survey(), "french");
  CHECK(details.available && details.windows_installable && !details.failed && details.account_generation == 3);
  CHECK(details.download_bytes == std::optional<std::uint64_t>(90) && details.install_bytes == std::optional<std::uint64_t>(180));
  CHECK((details.languages == std::vector<std::string>{"english", "french", "german"}));
  CHECK(details.versions.size() == 1 && details.versions[0].name == "public" && details.versions[0].languages.size() == 3);
  CHECK(details.versions[0].languages[2].language == "german" && details.versions[0].languages[2].install_bytes == 190);
  // A language the build lacks: English's sizes, as the install takes English.
  details = EaDetailsSource::DetailsFor(id, 3, Survey(), "japanese");
  CHECK(details.install_bytes == std::optional<std::uint64_t>(200));
  // One language: nothing to choose.
  auto one = Survey();
  one.languages = {{"english", 100, 200}};
  details = EaDetailsSource::DetailsFor(id, 3, one, "french");
  CHECK(details.languages.empty() && details.versions.empty() && details.install_bytes == std::optional<std::uint64_t>(200));
  // No manifest: the totals.
  one.languages.clear();
  details = EaDetailsSource::DetailsFor(id, 3, one, "");
  CHECK(details.windows_installable && details.install_bytes == std::optional<std::uint64_t>(200));
  // No live build, or not owned: not installable, with a reason. Signed out or EA out of reach: failed (asked again).
  ea::EaInstaller::Survey none;
  none.error = Error::kNoBuild;
  details = EaDetailsSource::DetailsFor(id, 3, none, "");
  CHECK(details.available && !details.windows_installable && details.reason == EaDetailsSource::kNoBuildReason);
  none.error = Error::kSignedOut;
  CHECK(EaDetailsSource::DetailsFor(id, 3, none, "").failed);
  none.error = Error::kNetwork;
  CHECK(EaDetailsSource::DetailsFor(id, 3, none, "").failed);
}

void TestWorker() {
  const auto game = GameId::Ea("1039093");
  const auto installed_game = GameId::Ea("71530");
  std::mutex mutex;
  int measures = 0;
  std::string offer_asked;
  auto now = std::chrono::steady_clock::now();
  std::vector<std::string> logs;
  EaDetailsSource source(
      [&](const GameId& id, const std::string& offer, const std::atomic<bool>&) {
        std::lock_guard<std::mutex> lock(mutex);
        ++measures;
        if (id == installed_game) offer_asked = offer;
        return Survey();
      },
      [] { return std::string("german"); },
      [&](const GameId& id) -> std::optional<installs::InstalledRecord> {
        if (id != installed_game) return std::nullopt;
        installs::InstalledRecord record;
        record.language = "french";
        installs::EaRecord ea;
        ea.offer_id = "Origin.OFR.50.0000001";
        ea.locale = "fr_FR";
        record.ea = ea;
        return record;
      },
      [&](const std::string& line) {
        std::lock_guard<std::mutex> lock(mutex);
        logs.push_back(line);
      },
      [&] {
        std::lock_guard<std::mutex> lock(mutex);
        return now;
      });
  // A game that isn't installed: Settings' language.
  source.RequestFirst(game, 1);
  auto answers = Wait(source, 1);
  CHECK(answers.size() == 1 && answers[0].id == game && answers[0].install_bytes == std::optional<std::uint64_t>(190));
  // An installed game: its record's language, asked with its offer.
  source.Request(installed_game, 1);
  answers = Wait(source, 1);
  CHECK(answers.size() == 1 && answers[0].install_bytes == std::optional<std::uint64_t>(180));
  {
    std::lock_guard<std::mutex> lock(mutex);
    CHECK(offer_asked == "Origin.OFR.50.0000001" && measures == 2);
  }
  // The page again, or Refresh after an install: the kept answer, EA isn't asked.
  source.Refresh(game, 1, true);
  CHECK(Wait(source, 1).size() == 1);
  {
    std::lock_guard<std::mutex> lock(mutex);
    CHECK(measures == 2);
  }
  // A new sign-in forgets what was kept.
  source.Invalidate(2);
  source.Request(game, 2);
  CHECK(Wait(source, 1).size() == 1);
  {
    std::lock_guard<std::mutex> lock(mutex);
    CHECK(measures == 3);
  }
  source.Shutdown();
  std::lock_guard<std::mutex> lock(mutex);
  for (const auto& line : logs) CHECK(line.find("1039093") == std::string::npos && line.find("OFR") == std::string::npos);
}

// What EA said is kept kKeepSeconds, then asked again.
void TestKept() {
  const auto game = GameId::Ea("1039093");
  std::atomic<int> measures{0};
  std::mutex mutex;
  auto now = std::chrono::steady_clock::now();
  EaDetailsSource source(
      [&](const GameId&, const std::string&, const std::atomic<bool>&) {
        ++measures;
        return Survey();
      },
      [] { return std::string(); }, {}, {},
      [&] {
        std::lock_guard<std::mutex> lock(mutex);
        return now;
      });
  source.Request(game, 1);
  CHECK(Wait(source, 1).size() == 1 && measures.load() == 1);
  {
    std::lock_guard<std::mutex> lock(mutex);
    now += std::chrono::seconds(EaDetailsSource::kKeepSeconds + 1);
  }
  source.Refresh(game, 1);
  CHECK(Wait(source, 1).size() == 1 && measures.load() == 2);
  source.Shutdown();
}

}  // namespace

int main() {
  TestDetailsFor();
  TestWorker();
  TestKept();
  if (g_failures) return 1;
  std::puts("ea_details: ok");
  return 0;
}
