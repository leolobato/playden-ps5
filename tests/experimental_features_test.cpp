#include "app/experimental_features.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <unistd.h>

using namespace playden::app;

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

namespace {
void Write(const std::filesystem::path& path, const std::string& text) {
  FILE* file = std::fopen(path.c_str(), "wb");
  CHECK(file != nullptr);
  CHECK(std::fwrite(text.data(), 1, text.size(), file) == text.size());
  std::fclose(file);
}
}  // namespace

int main() {
  // Online Steam features is off in every build, nightlies and dev builds too, until the file names it.
  // Online is on by default in every build, releases included.
  CHECK(DefaultExperimentalFeatures(false).online_steam);
  CHECK(DefaultExperimentalFeatures(true).online_steam);

  // One name per line, surrounding whitespace and CRLF trimmed, comments and blank lines skipped.
  std::vector<std::string> unknown;
  auto features = ParseExperimentalFeatures("# mine\n\n  online-steam \r\nOnline-Steam", {}, &unknown);
  CHECK(features.online_steam);
  CHECK(unknown == std::vector<std::string>{"Online-Steam"});
  CHECK(!ParseExperimentalFeatures("#online-steam\nonline-steam-2\n").online_steam);

  // community-recipes is retired (community recipes are in every build): a file that still has the line keeps
  // working. The line turns nothing on and isn't reported as unknown; a misspelling of it still is.
  unknown.clear();
  features = ParseExperimentalFeatures("community-recipes\n  community-recipes \r\nCommunity-Recipes\ncommunity-recipes-x\n", {}, &unknown);
  CHECK(!features.online_steam);
  CHECK((unknown == std::vector<std::string>{"Community-Recipes", "community-recipes-x"}));
  unknown.clear();
  features = ParseExperimentalFeatures("community-recipes\nonline-steam\n", {}, &unknown);
  CHECK(features.online_steam && unknown.empty());

  // GOG as a store: on by default in every build, releases included; the line is still accepted.
  CHECK(DefaultExperimentalFeatures(false).gog_store && DefaultExperimentalFeatures(true).gog_store);
  {
    std::vector<std::string> gog_unknown;
    const auto gog = ParseExperimentalFeatures(" gog-store\r\ngog\nGOG-STORE\n#gog-store\n", {}, &gog_unknown);
    CHECK(gog.gog_store && !gog.online_steam);
    CHECK((gog_unknown == std::vector<std::string>{"gog", "GOG-STORE"}));
    CHECK(!ParseExperimentalFeatures("gog-store-x\n# gog-store").gog_store);
    CHECK(!ParseExperimentalFeatures("online-steam\ncommunity-recipes\n").gog_store);
    CHECK(ParseExperimentalFeatures("online-steam\n", DefaultExperimentalFeatures(false)).gog_store);
    CHECK(ParseExperimentalFeatures("online-steam\n", DefaultExperimentalFeatures(true)).gog_store);
    CHECK(ParseExperimentalFeatures("gog-store", DefaultExperimentalFeatures(true)).gog_store);
  }

  // The publisher pack download: on in every build since 0.12.0-beta.4, and its line is still accepted.
  CHECK(DefaultExperimentalFeatures(false).publisher_pack_download);
  CHECK(DefaultExperimentalFeatures(true).publisher_pack_download);
  {
    std::vector<std::string> unknown;
    const auto pack = ParseExperimentalFeatures("publisher-pack-download\npublisher-pack\n", {}, &unknown);
    CHECK(pack.publisher_pack_download && !pack.gog_store);
    CHECK((unknown == std::vector<std::string>{"publisher-pack"}));
    CHECK(!ParseExperimentalFeatures("# publisher-pack-download\n").publisher_pack_download);
    CHECK(ParseExperimentalFeatures("", DefaultExperimentalFeatures(true)).publisher_pack_download);
  }

  // Nightly updates: on in nightlies and dev builds, off in releases until the line turns it on.
  CHECK(!DefaultExperimentalFeatures(false).nightly_updates && DefaultExperimentalFeatures(true).nightly_updates);
  // Epic Games Store: on in every build since 0.13.0, releases included; the line is still accepted.
  CHECK(DefaultExperimentalFeatures(false).epic_store && DefaultExperimentalFeatures(true).epic_store);
  {
    std::vector<std::string> unknown;
    const auto nightly = ParseExperimentalFeatures("nightly-updates\nnightly\n", DefaultExperimentalFeatures(false), &unknown);
    CHECK(nightly.nightly_updates && nightly.publisher_pack_download && nightly.epic_store);
    CHECK((unknown == std::vector<std::string>{"nightly"}));
    CHECK(!ParseExperimentalFeatures("# nightly-updates\n").nightly_updates);
  }
  {
    std::vector<std::string> epic_unknown;
    const auto epic = ParseExperimentalFeatures(" epic-store \r\nepic\nEPIC-STORE\n#epic-store\n", {}, &epic_unknown);
    CHECK(epic.epic_store && !epic.nightly_updates);
    CHECK((epic_unknown == std::vector<std::string>{"epic", "EPIC-STORE"}));
    CHECK(!ParseExperimentalFeatures("epic-store-x\n# epic-store").epic_store);
    CHECK(ParseExperimentalFeatures("", DefaultExperimentalFeatures(true)).epic_store);
    CHECK(ParseExperimentalFeatures("", DefaultExperimentalFeatures(false)).epic_store);
    CHECK(ParseExperimentalFeatures("epic-store\n", DefaultExperimentalFeatures(false)).epic_store);
  }

  // EA store: on in nightlies and dev builds, off in releases until the line turns it on.
  CHECK(!DefaultExperimentalFeatures(false).ea_store && DefaultExperimentalFeatures(true).ea_store);
  {
    std::vector<std::string> ea_unknown;
    const auto ea = ParseExperimentalFeatures(" ea-store \r\nea\nEA-STORE\n#ea-store\n", {}, &ea_unknown);
    CHECK(ea.ea_store && !ea.epic_store && !ea.nightly_updates);
    CHECK((ea_unknown == std::vector<std::string>{"ea", "EA-STORE"}));
    CHECK(!ParseExperimentalFeatures("ea-store-x\n# ea-store").ea_store);
    CHECK(ParseExperimentalFeatures("", DefaultExperimentalFeatures(true)).ea_store);
    CHECK(ParseExperimentalFeatures("ea-store\n", DefaultExperimentalFeatures(false)).ea_store);
  }

  // A line only turns a feature on: a default that is on stays on with any file.
  ExperimentalFeatures on;
  on.online_steam = true;
  CHECK(ParseExperimentalFeatures("", on).online_steam);
  CHECK(ParseExperimentalFeatures("# nothing\ncommunity-recipes\n", on).online_steam);
  on.gog_store = true;
  CHECK(ParseExperimentalFeatures("", on).gog_store);

  std::string pattern = (std::filesystem::temp_directory_path() / "playden-features-XXXXXX").string();
  const char* made = mkdtemp(pattern.data());
  CHECK(made != nullptr);
  const std::filesystem::path dir = made;
  const auto file = (dir / kExperimentalFeaturesFileName).string();
  // Missing: the defaults.
  CHECK(!ReadExperimentalFeatures(file).online_steam);
  CHECK(ReadExperimentalFeatures(file, on).online_steam);
  // Empty: the defaults.
  Write(file, "");
  CHECK(!ReadExperimentalFeatures(file).online_steam);
  CHECK(ReadExperimentalFeatures(file, on).online_steam);
  Write(file, "online-steam\n");
  CHECK(ReadExperimentalFeatures(file).online_steam);
  // The retired line read from a file: nothing unknown.
  Write(file, "community-recipes\n");
  unknown.clear();
  CHECK(!ReadExperimentalFeatures(file, {}, &unknown).online_steam && unknown.empty());
  // Unreadable (a folder at the path): the defaults.
  const auto folder = (dir / "folder").string();
  std::filesystem::create_directory(folder);
  CHECK(!ReadExperimentalFeatures(folder).online_steam);
  CHECK(ReadExperimentalFeatures(folder, on).online_steam);
  // Only the first 16 KiB are read: a name past it is not seen.
  Write(file, std::string(kExperimentalFeaturesMaxBytes, '\n') + "online-steam\n");
  CHECK(!ReadExperimentalFeatures(file).online_steam);
  Write(file, std::string(kExperimentalFeaturesMaxBytes - 20, '\n') + "online-steam\n");
  CHECK(ReadExperimentalFeatures(file).online_steam);
  // A line the limit cuts through is dropped: "epic-store-extra" cut after "epic-store" turns nothing on.
  Write(file, std::string(kExperimentalFeaturesMaxBytes - 10, '\n') + "epic-store-extra\n");
  CHECK(!ReadExperimentalFeatures(file).epic_store);
  // A line that ends right at the limit is whole.
  Write(file, std::string(kExperimentalFeaturesMaxBytes - 10, '\n') + "epic-store\nonline-steam\n");
  CHECK(ReadExperimentalFeatures(file).epic_store && !ReadExperimentalFeatures(file).online_steam);
  // A last line that fits whole still counts, with or without a line ending.
  Write(file, std::string(kExperimentalFeaturesMaxBytes - 10, '\n') + "epic-store");
  CHECK(ReadExperimentalFeatures(file).epic_store);

  std::filesystem::remove_all(dir);
  std::puts("experimental_features: ok");
  return 0;
}
