// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// UTC times as the stores' web APIs write them, read with integer arithmetic only: the console's libc has no strptime or
// timegm to rely on.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace playden::platform {

// Days since 1970-01-01 of a proleptic Gregorian date (Howard Hinnant's days_from_civil).
constexpr std::int64_t DaysFromCivil(std::int64_t year, unsigned month, unsigned day) {
  year -= month <= 2;
  const std::int64_t era = (year >= 0 ? year : year - 399) / 400;
  const auto year_of_era = static_cast<unsigned>(year - era * 400);
  const unsigned day_of_year = (153 * (month > 2 ? month - 3 : month + 9) + 2) / 5 + day - 1;
  const unsigned day_of_era = year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
  return era * 146097 + static_cast<std::int64_t>(day_of_era) - 719468;
}

// Unix seconds of an ISO 8601 time: "2026-12-28T10:00:00", then an optional fraction (dropped), then "Z" or an offset
// ("+0000", "+00:00"). Nothing for anything else, or for a time that isn't after 1970-01-01T00:00:00Z.
inline std::optional<std::uint64_t> ParseIsoTime(std::string_view text) {
  bool digits_ok = true;
  const auto number = [&](std::size_t at, std::size_t count) {
    unsigned value = 0;
    for (std::size_t i = at; i < at + count; ++i) {
      if (i >= text.size() || text[i] < '0' || text[i] > '9') {
        digits_ok = false;
        return 0u;
      }
      value = value * 10 + static_cast<unsigned>(text[i] - '0');
    }
    return value;
  };
  if (text.size() < 20 || text[4] != '-' || text[7] != '-' || text[10] != 'T' || text[13] != ':' || text[16] != ':')
    return std::nullopt;
  const unsigned year = number(0, 4), month = number(5, 2), day = number(8, 2);
  const unsigned hour = number(11, 2), minute = number(14, 2), second = number(17, 2);
  if (!digits_ok || month < 1 || month > 12 || hour > 23 || minute > 59 || second > 60) return std::nullopt;
  const std::int64_t first = DaysFromCivil(year, month, 1);
  const std::int64_t next = month == 12 ? DaysFromCivil(year + 1, 1, 1) : DaysFromCivil(year, month + 1, 1);
  if (day < 1 || static_cast<std::int64_t>(day) > next - first) return std::nullopt;

  std::size_t at = 19;
  if (text[at] == '.') {
    const std::size_t start = ++at;
    while (at < text.size() && text[at] >= '0' && text[at] <= '9') ++at;
    if (at == start) return std::nullopt;
  }
  std::int64_t offset = 0;
  const auto zone = text.substr(at);
  if (zone.size() == 5 || (zone.size() == 6 && zone[3] == ':')) {
    if (zone[0] != '+' && zone[0] != '-') return std::nullopt;
    const unsigned hours = number(at + 1, 2), minutes = number(at + zone.size() - 2, 2);
    if (!digits_ok || hours > 23 || minutes > 59) return std::nullopt;
    offset = static_cast<std::int64_t>(hours * 3600 + minutes * 60) * (zone[0] == '-' ? -1 : 1);
  } else if (zone != "Z") {
    return std::nullopt;
  }
  const std::int64_t value = (first + day - 1) * 86400 + hour * 3600 + minute * 60 + second - offset;
  if (value <= 0) return std::nullopt;
  return static_cast<std::uint64_t>(value);
}

}  // namespace playden::platform
