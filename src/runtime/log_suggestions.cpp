// SPDX-License-Identifier: GPL-3.0-or-later
#include "log_suggestions.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>

namespace playden::runtime {
namespace {
constexpr std::string_view kHeader = "playden-log-suggestions 1\n";
constexpr std::size_t kMaxReportBytes = 2 * 1024 * 1024;
constexpr std::string_view kReportEnd = ".log";

// session-N.log, and not its older chunk.
bool IsReportName(std::string_view name) {
  constexpr std::string_view kStart = "session-";
  if (name.size() <= kStart.size() + kReportEnd.size() || name.substr(0, kStart.size()) != kStart ||
      name.substr(name.size() - kReportEnd.size()) != kReportEnd)
    return false;
  const auto number = name.substr(kStart.size(), name.size() - kStart.size() - kReportEnd.size());
  return std::all_of(number.begin(), number.end(), [](char c) { return c >= '0' && c <= '9'; });
}

std::string ReadRegularFile(const std::string& path) {
  std::string text;
  const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) return text;
  struct stat info {};
  if (fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0) {
    text.resize(std::min<std::size_t>(static_cast<std::size_t>(info.st_size), kMaxReportBytes));
    std::size_t done = 0;
    while (done < text.size()) {
      const auto count = ::read(fd, text.data() + done, text.size() - done);
      if (count < 0 && errno == EINTR) continue;
      if (count <= 0) break;
      done += static_cast<std::size_t>(count);
    }
    text.resize(done);
  }
  close(fd);
  return text;
}
}  // namespace

const std::vector<LogSuggestion>& LogSuggestions() {
  static const std::vector<LogSuggestion> list = {
      // A player waits for a texture another Direct3D 11 device shares, which the PS5's driver can't do (#1560). DXVK
      // also warns when a game only makes a shared texture ("Failed to write shared resource info"): three other games
      // did in 421 logs of 71 games, with nothing wrong, so that line isn't enough. A game that draws with Direct3D 12
      // needs the vkd3d-proton the setting takes away; loading it says nothing, its swapchain does.
      {"shared-video-textures",
       {"D3D11DXGIKeyedMutex::AcquireSync: Not supported", "winegstreamer.dll"},
       {"dxgi_vk_swap_chain_init: Creating swapchain"},
       "video_decoding",
       "memory",
       "Videos may not show",
       " had trouble showing its videos. They may be green, black or missing."},
  };
  return list;
}

const LogSuggestion* FindLogSuggestion(std::string_view id) {
  for (const auto& entry : LogSuggestions())
    if (entry.id == id) return &entry;
  return nullptr;
}

std::vector<const LogSuggestion*> MatchLogSuggestions(std::string_view log) {
  std::vector<const LogSuggestion*> found;
  const auto in_log = [&](const std::string& line) { return log.find(line) != std::string_view::npos; };
  for (const auto& entry : LogSuggestions())
    if (!entry.evidence.empty() && std::all_of(entry.evidence.begin(), entry.evidence.end(), in_log) &&
        std::none_of(entry.unless.begin(), entry.unless.end(), in_log))
      found.push_back(&entry);
  return found;
}

SessionReport NewestSessionReport(const std::string& logs) {
  SessionReport newest;
  DIR* folder = opendir(logs.c_str());
  if (!folder) return newest;
  std::size_t seen = 0;
  while (const auto* entry = readdir(folder)) {
    if (++seen > 1024) break;
    if (!IsReportName(entry->d_name)) continue;
    const auto path = logs + "/" + entry->d_name;
    struct stat info {};
    if (lstat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) continue;
    if (newest.path.empty() || static_cast<std::int64_t>(info.st_mtime) > newest.changed)
      newest = {path, static_cast<std::int64_t>(info.st_mtime)};
  }
  closedir(folder);
  return newest;
}

std::string ReadSessionReport(const SessionReport& report) {
  if (report.path.size() <= kReportEnd.size()) return {};
  return ReadRegularFile(report.path.substr(0, report.path.size() - kReportEnd.size()) + ".previous.log") +
         ReadRegularFile(report.path);
}

std::string SerializeLogSuggestionState(const LogSuggestionState& state) {
  std::string text(kHeader);
  for (const auto& [install, record] : state) {
    text += install + " " + std::to_string(record.report);
    for (const auto& id : record.offered) text += " " + id;
    text += "\n";
  }
  return text;
}

LogSuggestionState ParseLogSuggestionState(std::string_view text) {
  if (text.substr(0, kHeader.size()) != kHeader) return {};
  LogSuggestionState state;
  text.remove_prefix(kHeader.size());
  while (!text.empty()) {
    const auto end = text.find('\n');
    if (end == std::string_view::npos) return {};
    std::vector<std::string> words;
    for (auto line = text.substr(0, end); !line.empty();) {
      const auto space = line.find(' ');
      words.emplace_back(line.substr(0, space));
      line.remove_prefix(space == std::string_view::npos ? line.size() : space + 1);
    }
    text.remove_prefix(end + 1);
    if (words.size() < 2 || words[0].empty()) return {};
    char* stop = nullptr;
    LogSuggestionRecord record;
    record.report = std::strtoll(words[1].c_str(), &stop, 10);
    if (words[1].empty() || *stop || record.report < 0) return {};
    record.offered.insert(words.begin() + 2, words.end());
    state[words[0]] = std::move(record);
  }
  return state;
}

}  // namespace playden::runtime
