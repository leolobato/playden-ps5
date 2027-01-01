// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace playden::runtime {

// A problem a game's session log shows and the Game setting that fixes it (#1649). Playden offers the setting once per
// game. To add one, add an entry to LogSuggestions: the host finds it and the UI words it from these fields.
struct LogSuggestion {
  std::string id;                     // kept in the state file, so it never changes
  std::vector<std::string> evidence;  // every one has to be in the log; together only this problem writes them
  std::vector<std::string> unless;    // none of them may be: the setting would break this game
  std::string setting;                // a row of SettingsCatalogue
  std::string value;
  std::string title;                  // the dialog's title
  std::string problem;                // what went wrong, after the game's name: " had trouble ..."
};
const std::vector<LogSuggestion>& LogSuggestions();
const LogSuggestion* FindLogSuggestion(std::string_view id);
// The entries whose evidence is all in `log`, and nothing of `unless`, in the list's order.
std::vector<const LogSuggestion*> MatchLogSuggestions(std::string_view log);

// A game's newest session report (<logs>/session-N.log, prospero-win TELEMETRY.md).
struct SessionReport {
  std::string path;
  std::int64_t changed = 0;  // unix seconds; 0 without a report
};
SessionReport NewestSessionReport(const std::string& logs);
// Its text, after the older chunk a long run leaves beside it (session-N.previous.log). Links aren't followed, and at
// most 2 MiB of each is read. Empty when it can't be read.
std::string ReadSessionReport(const SessionReport& report);

// Which report of each install was looked at, and what was offered from it.
struct LogSuggestionRecord {
  std::int64_t report = 0;  // SessionReport::changed
  std::set<std::string> offered;
};
using LogSuggestionState = std::map<std::string, LogSuggestionRecord>;  // by install id
std::string SerializeLogSuggestionState(const LogSuggestionState& state);
// An unreadable file is an empty state: a suggestion may come once more.
LogSuggestionState ParseLogSuggestionState(std::string_view text);

}  // namespace playden::runtime
