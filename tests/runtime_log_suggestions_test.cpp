// SPDX-License-Identifier: GPL-3.0-or-later
// What a game's session log says about a setting that would help it (#1649).
#include "runtime/log_suggestions.h"

#include "runtime/game_settings.h"

#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <set>

namespace fs = std::filesystem;
using namespace playden::runtime;

#define CHECK(condition)                                                          \
  do {                                                                            \
    if (!(condition)) {                                                           \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                               \
    }                                                                             \
  } while (false)

namespace {
constexpr const char* kLoaded =
    "REC seq=927 t=86857.829818390 WINE 015c:trace:loaddll:build_module Loaded L\"C:\\\\windows\\\\system32\\\\winegstreamer.dll\" at 00000081DB4F0000: builtin\n";
constexpr const char* kWarned = "REC seq=1135 t=86858.524659756 WINE warn:  D3D11: Failed to write shared resource info for a texture\n";
constexpr const char* kWaited = "REC seq=1136 t=86858.524676756 WINE err:   D3D11DXGIKeyedMutex::AcquireSync: Not supported\n";

void Write(const fs::path& path, const std::string& text, std::int64_t when) {
  std::FILE* file = std::fopen(path.c_str(), "wb");
  CHECK(file && std::fwrite(text.data(), 1, text.size(), file) == text.size());
  std::fclose(file);
  const utimbuf times{static_cast<time_t>(when), static_cast<time_t>(when)};
  CHECK(utime(path.c_str(), &times) == 0);
}

// Every entry names a row and a value Game settings has, and can be told from the others.
void ListIsUsable() {
  std::set<std::string> ids;
  for (const auto& entry : LogSuggestions()) {
    CHECK(ids.insert(entry.id).second && entry.id.find_first_of(" \n") == std::string::npos && !entry.id.empty());
    CHECK(!entry.evidence.empty() && !entry.title.empty() && !entry.problem.empty() && entry.problem.front() == ' ');
    for (const auto& line : entry.evidence) CHECK(line.size() >= 8);
    const auto* row = FindSetting(entry.setting);
    CHECK(row && row->playden_default != entry.value);
    CHECK(std::any_of(row->choices.begin(), row->choices.end(), [&](const auto& each) { return each.value == entry.value; }));
    CHECK(FindLogSuggestion(entry.id) == &entry);
  }
  CHECK(!FindLogSuggestion("nothing"));
}

void SharedVideoTextures() {
  const auto found = MatchLogSuggestions(std::string(kLoaded) + kWarned + kWaited);
  CHECK(found.size() == 1 && found[0]->setting == "video_decoding" && found[0]->value == "memory");
  // The warning alone comes up in games with nothing wrong, and a wait without a video decoder isn't a video's.
  CHECK(MatchLogSuggestions(std::string(kLoaded) + kWarned).empty());
  CHECK(MatchLogSuggestions(std::string(kWarned) + kWaited).empty());
  CHECK(MatchLogSuggestions("").empty());
  // A game that draws with Direct3D 12 needs vkd3d-proton. One that only loads it, as Unreal does, doesn't.
  const std::string both = std::string(kLoaded) + kWaited + "WINE 1.1:0020:0024:info:vkd3d-proton:vkd3d_instance_init: vkd3d-proton\n";
  CHECK(MatchLogSuggestions(both).size() == 1);
  CHECK(MatchLogSuggestions(both + "WINE 1.2:0020:0024:info:vkd3d-proton:dxgi_vk_swap_chain_init: Creating swapchain (1920 x 1080), "
                                   "BufferCount = 3.\n").empty());
}

void Reports(const fs::path& root) {
  const auto logs = root / "logs";
  CHECK(NewestSessionReport(logs.string()).path.empty());
  fs::create_directories(logs);
  Write(logs / "session-9.log", "older", 1000);
  Write(logs / "session-0.log", "newer\n", 2000);
  // Not reports of a run of their own, however new.
  Write(logs / "session-0.previous.log", "chunk\n", 3000);
  Write(logs / "session-x.log", "x", 3000);
  Write(logs / "next.txt", "1", 3000);
  Write(root / "elsewhere.log", "secret", 3000);
  CHECK(symlink((root / "elsewhere.log").c_str(), (logs / "session-5.log").c_str()) == 0);
  const auto newest = NewestSessionReport(logs.string());
  CHECK(newest.path == (logs / "session-0.log").string() && newest.changed == 2000);
  CHECK(ReadSessionReport(newest) == "chunk\nnewer\n");
  CHECK(ReadSessionReport({(logs / "session-5.log").string(), 1}).empty());
  CHECK(ReadSessionReport({}).empty());
}

void State() {
  LogSuggestionState state;
  state["steam-4150720"] = {1798826851, {"shared-video-textures"}};
  state["epic-abc"] = {5, {}};
  const auto text = SerializeLogSuggestionState(state);
  CHECK(text == "playden-log-suggestions 1\nepic-abc 5\nsteam-4150720 1798826851 shared-video-textures\n");
  const auto read = ParseLogSuggestionState(text);
  CHECK(read.size() == 2 && read.at("epic-abc").report == 5 && read.at("epic-abc").offered.empty() &&
        read.at("steam-4150720").offered.count("shared-video-textures"));
  CHECK(SerializeLogSuggestionState(read) == text);
  for (const char* bad : {"", "other\n", "playden-log-suggestions 1\nsteam-1\n", "playden-log-suggestions 1\nsteam-1 x\n",
                          "playden-log-suggestions 1\nsteam-1 5"})
    CHECK(ParseLogSuggestionState(bad).empty());
}
}  // namespace

int main() {
  auto root = (fs::canonical(fs::temp_directory_path()) / "playden-log-suggestions-XXXXXX").string();
  CHECK(mkdtemp(root.data()));
  ListIsUsable();
  SharedVideoTextures();
  Reports(root);
  State();
  fs::remove_all(root);
  return 0;
}
