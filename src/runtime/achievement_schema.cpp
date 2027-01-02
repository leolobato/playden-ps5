// SPDX-License-Identifier: GPL-3.0-or-later
#include "runtime/achievement_schema.h"

#include "platform/managed_directory.h"
#include "steam/backend/json.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <sys/stat.h>
#include <unistd.h>

namespace playden::runtime {
namespace {

using platform::DirectoryPolicy;
using platform::ManagedDirectory;

constexpr const char* kTemporaryName = "achievements-meta.tsv.playden-tmp";
constexpr std::size_t kMaxSchemaBytes = 4u * 1024u * 1024u;
constexpr std::size_t kMaxCacheBytes = 4u * 1024u * 1024u;
constexpr std::size_t kMaxGbeBytes = 2u * 1024u * 1024u;
constexpr std::size_t kMaxEntries = 2048u;

std::string CleanField(std::string_view text, std::size_t max_bytes) {
  std::string out;
  out.reserve(text.size() < max_bytes ? text.size() : max_bytes);
  for (const char ch : text) {
    if (out.size() >= max_bytes) break;
    const auto u = static_cast<unsigned char>(ch);
    out.push_back((u < 0x20u || u == 0x7fu || ch == '\t') ? ' ' : ch);
  }
  // Never cut inside a multibyte UTF-8 sequence.
  if (out.size() == max_bytes && text.size() > max_bytes) {
    std::size_t start = out.size();
    while (start > 0 && (static_cast<unsigned char>(out[start - 1]) & 0xc0u) == 0x80u) --start;
    if (start > 0 && static_cast<unsigned char>(out[start - 1]) >= 0xc0u) {
      const auto lead = static_cast<unsigned char>(out[start - 1]);
      const std::size_t need = lead >= 0xf0u ? 4u : lead >= 0xe0u ? 3u : 2u;
      if (out.size() - (start - 1) < need) out.resize(start - 1);
    }
  }
  return out;
}

void AppendUtf8(std::string& out, std::uint32_t cp) {
  if (cp <= 0x7fu) {
    out.push_back(static_cast<char>(cp));
  } else if (cp <= 0x7ffu) {
    out.push_back(static_cast<char>(0xc0u | (cp >> 6)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3fu)));
  } else if (cp <= 0xffffu) {
    out.push_back(static_cast<char>(0xe0u | (cp >> 12)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3fu)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3fu)));
  } else if (cp <= 0x10ffffu) {
    out.push_back(static_cast<char>(0xf0u | (cp >> 18)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3fu)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3fu)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3fu)));
  }
}

int HexDigit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

struct Cursor {
  const char* p;
  const char* end;

  void SkipWs() {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
  }

  bool Take(char c) {
    SkipWs();
    if (p >= end || *p != c) return false;
    ++p;
    return true;
  }

  bool ParseHex4(std::uint16_t* out) {
    if (static_cast<std::size_t>(end - p) < 4) return false;
    std::uint16_t v = 0;
    for (int i = 0; i < 4; ++i) {
      const int d = HexDigit(*p++);
      if (d < 0) return false;
      v = static_cast<std::uint16_t>((v << 4) | static_cast<std::uint16_t>(d));
    }
    *out = v;
    return true;
  }

  bool ParseString(std::string* out) {
    SkipWs();
    if (p >= end || *p != '"') return false;
    ++p;
    if (out) out->clear();
    while (p < end) {
      const char ch = *p++;
      if (ch == '"') return true;
      if (ch == '\\') {
        if (p >= end) return false;
        const char esc = *p++;
        switch (esc) {
          case '"':
          case '\\':
          case '/':
            if (out) out->push_back(esc);
            break;
          case 'b':
            if (out) out->push_back('\b');
            break;
          case 'f':
            if (out) out->push_back('\f');
            break;
          case 'n':
            if (out) out->push_back('\n');
            break;
          case 'r':
            if (out) out->push_back('\r');
            break;
          case 't':
            if (out) out->push_back('\t');
            break;
          case 'u': {
            std::uint16_t u1 = 0;
            if (!ParseHex4(&u1)) return false;
            std::uint32_t cp = u1;
            if (u1 >= 0xd800u && u1 <= 0xdbffu && static_cast<std::size_t>(end - p) >= 6 &&
                p[0] == '\\' && p[1] == 'u') {
              p += 2;
              std::uint16_t u2 = 0;
              if (!ParseHex4(&u2)) return false;
              if (u2 >= 0xdc00u && u2 <= 0xdfffu)
                cp = 0x10000u + ((static_cast<std::uint32_t>(u1 - 0xd800u) << 10) | (u2 - 0xdc00u));
            }
            if (out) AppendUtf8(*out, cp);
            break;
          }
          default:
            return false;
        }
      } else {
        if (static_cast<unsigned char>(ch) < 0x20u) return false;
        if (out) out->push_back(ch);
      }
    }
    return false;
  }

  bool SkipValue(int depth = 0) {
    if (depth > 16) return false;
    SkipWs();
    if (p >= end) return false;
    if (*p == '"') return ParseString(nullptr);
    if (*p == '{') {
      ++p;
      if (Take('}')) return true;
      for (;;) {
        if (!ParseString(nullptr) || !Take(':') || !SkipValue(depth + 1)) return false;
        if (Take('}')) return true;
        if (!Take(',')) return false;
      }
    }
    if (*p == '[') {
      ++p;
      if (Take(']')) return true;
      for (;;) {
        if (!SkipValue(depth + 1)) return false;
        if (Take(']')) return true;
        if (!Take(',')) return false;
      }
    }
    const char* start = p;
    while (p < end && *p != ',' && *p != '}' && *p != ']' &&
           *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n')
      ++p;
    return p > start;
  }

  bool ParseBool(bool* out) {
    SkipWs();
    if (static_cast<std::size_t>(end - p) >= 4 && std::memcmp(p, "true", 4) == 0) {
      p += 4;
      *out = true;
      return true;
    }
    if (static_cast<std::size_t>(end - p) >= 5 && std::memcmp(p, "false", 5) == 0) {
      p += 5;
      *out = false;
      return true;
    }
    if (p < end && (*p == '0' || *p == '1')) {
      *out = (*p == '1');
      ++p;
      return true;
    }
    return SkipValue(1);
  }
};

std::optional<ManagedDirectory> OpenPlaydenFolder(const std::filesystem::path& prefix, bool create) {
  const auto drive = ManagedDirectory::Open(prefix / "drive_c", DirectoryPolicy::kApprovedTree);
  if (!drive) return std::nullopt;
  return drive->OpenChild("playden", DirectoryPolicy::kApprovedTree, create, 0777);
}

std::optional<std::string> ReadRegularChild(const ManagedDirectory& dir, const std::string& name,
                                            std::size_t max_bytes) {
  const int fd = dir.OpenRegularFile(name);
  if (fd < 0) return std::nullopt;
  struct stat st{};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
      static_cast<std::size_t>(st.st_size) > max_bytes) {
    ::close(fd);
    return std::nullopt;
  }
  std::string out(static_cast<std::size_t>(st.st_size), '\0');
  std::size_t done = 0;
  while (done < out.size()) {
    const ssize_t n = ::read(fd, out.data() + done, out.size() - done);
    if (n < 0) {
      if (errno == EINTR) continue;
      ::close(fd);
      return std::nullopt;
    }
    if (n == 0) break;
    done += static_cast<std::size_t>(n);
  }
  ::close(fd);
  out.resize(done);
  return out;
}

std::optional<ManagedDirectory> OpenSubpath(const ManagedDirectory& root,
                                            std::initializer_list<std::string_view> parts) {
  std::optional<ManagedDirectory> cur;
  for (const auto part : parts) {
    const ManagedDirectory& base = cur ? *cur : root;
    cur = base.OpenChild(std::string(part), DirectoryPolicy::kApprovedTree, false);
    if (!cur) return std::nullopt;
  }
  return cur;
}

bool ParseDoubleC(std::string_view text, double* out) {
  if (text.empty() || text.size() > 32) return false;
  char buf[40];
  std::memcpy(buf, text.data(), text.size());
  buf[text.size()] = '\0';
  char* end = nullptr;
  const double v = std::strtod(buf, &end);
  if (end == buf || *end != '\0') return false;
  *out = v;
  return true;
}

}  // namespace

std::string AchievementSchemaUrl(std::uint32_t app_id, std::string_view language) {
  std::string lang;
  for (const char ch : language) {
    const auto u = static_cast<unsigned char>(ch);
    if (std::isalnum(u) || ch == '_' || ch == '-') lang.push_back(static_cast<char>(std::tolower(u)));
  }
  if (lang.empty()) lang = "english";
  return "https://api.steampowered.com/IPlayerService/GetGameAchievements/v1/?appid=" +
         std::to_string(app_id) + "&language=" + lang;
}

std::string AchievementBadgeUrl(std::uint32_t app_id, std::string_view icon_filename) {
  if (!app_id || icon_filename.empty() || icon_filename.size() > 160) return {};
  if (icon_filename.rfind("https://", 0) == 0) {
    for (const char ch : icon_filename)
      if (static_cast<unsigned char>(ch) <= 0x20u || ch == 0x7f) return {};
    return std::string(icon_filename);
  }
  for (const char ch : icon_filename) {
    const auto u = static_cast<unsigned char>(ch);
    if (u <= 0x20u || ch == '/' || ch == '\\' || ch == '?' || ch == '#' || ch == '%') return {};
  }
  if (icon_filename == "." || icon_filename == ".." || icon_filename.find("..") != std::string_view::npos)
    return {};
  return "https://shared.fastly.steamstatic.com/community_assets/images/apps/" +
         std::to_string(app_id) + "/" + std::string(icon_filename);
}

std::optional<std::vector<AchievementSchemaEntry>> ParseAchievementSchemaJson(std::uint32_t app_id,
                                                                              std::string_view body) {
  if (!app_id || body.empty() || body.size() > kMaxSchemaBytes) return std::nullopt;
  Cursor c{body.data(), body.data() + body.size()};
  if (!c.Take('{')) return std::nullopt;

  std::vector<AchievementSchemaEntry> entries;
  bool found_response = false;

  if (!c.Take('}')) {
    for (;;) {
      std::string top_key;
      if (!c.ParseString(&top_key) || !c.Take(':')) return std::nullopt;
      if (top_key == "response") {
        found_response = true;
        if (!c.Take('{')) return std::nullopt;
        if (!c.Take('}')) {
          for (;;) {
            std::string rkey;
            if (!c.ParseString(&rkey) || !c.Take(':')) return std::nullopt;
            if (rkey == "achievements") {
              if (!c.Take('[')) return std::nullopt;
              if (!c.Take(']')) {
                for (;;) {
                  if (!c.Take('{')) return std::nullopt;
                  AchievementSchemaEntry entry;
                  std::string icon_name;
                  if (!c.Take('}')) {
                    for (;;) {
                      std::string akey;
                      if (!c.ParseString(&akey) || !c.Take(':')) return std::nullopt;
                      if (akey == "internal_name") {
                        if (!c.ParseString(&entry.api_name)) return std::nullopt;
                      } else if (akey == "localized_name") {
                        if (!c.ParseString(&entry.display_name)) return std::nullopt;
                      } else if (akey == "localized_desc") {
                        if (!c.ParseString(&entry.description)) return std::nullopt;
                      } else if (akey == "icon") {
                        if (!c.ParseString(&icon_name)) return std::nullopt;
                      } else if (akey == "hidden") {
                        if (!c.ParseBool(&entry.hidden)) return std::nullopt;
                      } else if (akey == "player_percent_unlocked") {
                        std::string pct;
                        if (c.ParseString(&pct)) {
                          double v = 0.0;
                          if (ParseDoubleC(pct, &v) && v >= 0.0 && v <= 100.0) entry.global_percent = v;
                        } else if (!c.SkipValue(1)) {
                          return std::nullopt;
                        }
                      } else {
                        if (!c.SkipValue(1)) return std::nullopt;
                      }
                      if (c.Take('}')) break;
                      if (!c.Take(',')) return std::nullopt;
                    }
                  }
                  if (!entry.api_name.empty() && entries.size() < kMaxEntries) {
                    entry.api_name = CleanField(entry.api_name, 128);
                    entry.display_name = CleanField(entry.display_name.empty() ? entry.api_name : entry.display_name, 95);
                    entry.description = CleanField(entry.description, 159);
                    entry.icon_url = AchievementBadgeUrl(app_id, icon_name);
                    entries.push_back(std::move(entry));
                  }
                  if (c.Take(']')) break;
                  if (!c.Take(',')) return std::nullopt;
                }
              }
            } else {
              if (!c.SkipValue(1)) return std::nullopt;
            }
            if (c.Take('}')) break;
            if (!c.Take(',')) return std::nullopt;
          }
        }
      } else {
        if (!c.SkipValue(1)) return std::nullopt;
      }
      if (c.Take('}')) break;
      if (!c.Take(',')) return std::nullopt;
    }
  }
  c.SkipWs();
  if (c.p != c.end || !found_response) return std::nullopt;
  return entries;
}

std::map<std::string, std::int64_t> ParseSteamCommunityUnlocksHtml(std::string_view html) {
  std::map<std::string, std::int64_t> out;
  const auto tag = html.find("id=\"valve-ssr-data\"");
  if (tag == std::string_view::npos) return out;
  const auto body_start = html.find('>', tag);
  if (body_start == std::string_view::npos) return out;
  const auto body_end = html.find("</script>", body_start);
  if (body_end == std::string_view::npos || body_end <= body_start) return out;

  // Unescape double-encoded \" -> " inside the SSR queryData JSON blob.
  std::string text;
  text.reserve(body_end - body_start);
  for (std::size_t i = body_start + 1; i < body_end; ++i) {
    if (html[i] == '\\' && i + 1 < body_end && (html[i + 1] == '"' || html[i + 1] == '\\')) {
      text.push_back(html[++i]);
    } else {
      text.push_back(html[i]);
    }
  }

  // Pass 1: map internal_key -> api_name from schema group objects.
  std::map<std::int64_t, std::string> key_to_api;
  std::size_t pos = 0;
  while ((pos = text.find("\"internal_key\":", pos)) != std::string::npos) {
    std::size_t p = pos + 15;
    std::int64_t ikey = 0;
    bool has_num = false;
    while (p < text.size() && text[p] >= '0' && text[p] <= '9') {
      ikey = ikey * 10 + (text[p++] - '0');
      has_num = true;
    }
    const auto brace = text.find('}', p);
    const std::size_t win_end = brace == std::string::npos
        ? std::min<std::size_t>(text.size(), pos + 320)
        : std::min<std::size_t>(brace, pos + 320);
    const std::string_view win(text.data() + pos, win_end - pos);
    const auto api_pos = win.find("\"api_name\":\"");
    if (has_num && api_pos != std::string_view::npos) {
      const std::size_t s = api_pos + 12;
      const auto e = win.find('"', s);
      if (e != std::string_view::npos && e > s) {
        key_to_api[ikey] = std::string(win.substr(s, e - s));
      }
    }
    pos = p;
  }

  // Pass 2: collect internal_key -> unlock_time where "unlocked":true.
  std::map<std::int64_t, std::int64_t> key_to_ts;
  pos = 0;
  while ((pos = text.find("\"internal_key\":", pos)) != std::string::npos) {
    std::size_t p = pos + 15;
    std::int64_t ikey = 0;
    bool has_num = false;
    while (p < text.size() && text[p] >= '0' && text[p] <= '9') {
      ikey = ikey * 10 + (text[p++] - '0');
      has_num = true;
    }
    const auto brace = text.find('}', p);
    const std::size_t win_end = brace == std::string::npos
        ? std::min<std::size_t>(text.size(), pos + 140)
        : std::min<std::size_t>(brace, pos + 140);
    const std::string_view win(text.data() + pos, win_end - pos);
    if (has_num && win.find("\"unlocked\":true") != std::string_view::npos) {
      std::int64_t ts = 1;
      const auto tp = win.find("\"unlock_time\":");
      if (tp != std::string_view::npos) {
        std::size_t q = tp + 14;
        std::int64_t parsed = 0;
        while (q < win.size() && win[q] >= '0' && win[q] <= '9') parsed = parsed * 10 + (win[q++] - '0');
        if (parsed > 0) ts = parsed;
      }
      key_to_ts[ikey] = ts;
    }
    pos = p;
  }

  for (const auto& [ikey, ts] : key_to_ts) {
    const auto it = key_to_api.find(ikey);
    if (it != key_to_api.end()) out[it->second] = ts;
  }
  return out;
}

std::map<std::string, std::int64_t> ReadOfflineGbeUnlocks(const std::filesystem::path& prefix,
                                                          std::uint32_t app_id) {
  std::map<std::string, std::int64_t> out;
  if (prefix.empty() || app_id == 0) return out;
  const auto drive = ManagedDirectory::Open(prefix / "drive_c", DirectoryPolicy::kApprovedTree);
  if (!drive) return out;
  const std::string app_str = std::to_string(app_id);

  std::vector<std::optional<ManagedDirectory>> dirs;
  dirs.push_back(OpenSubpath(*drive, {"Program Files (x86)", "Steam", "userdata", "0", app_str}));
  dirs.push_back(OpenSubpath(*drive, {"users", "prospero", "AppData", "Roaming", "GSE Saves", app_str}));

  for (const auto& dir : dirs) {
    if (!dir) continue;
    const auto raw = ReadRegularChild(*dir, "achievements.json", kMaxGbeBytes);
    if (!raw || raw->empty()) continue;
    const auto parsed = steam::json::Parse(*raw, {kMaxGbeBytes, 16, 32768, 256 * 1024});
    if (!parsed || !parsed->is_object()) continue;
    for (const auto& [api_name, entry] : parsed->object()) {
      if (api_name.empty() || !entry.is_object()) continue;
      const auto* earned = entry.Find("earned");
      if (!earned) continue;
      bool is_earned = false;
      if (earned->is_bool()) {
        is_earned = earned->boolean();
      } else if (earned->is_number()) {
        is_earned = earned->AsUint64().value_or(0) != 0;
      }
      if (!is_earned) continue;
      std::int64_t ts = 1;
      if (const auto* et = entry.Find("earned_time"); et && et->is_number()) {
        const auto v = et->AsUint64().value_or(0);
        if (v > 0) ts = static_cast<std::int64_t>(v);
      }
      out[api_name] = ts;
    }
  }
  return out;
}

std::vector<SteamTrophyEntry> BuildSteamTrophySet(
    const std::vector<AchievementSchemaEntry>& schema,
    const std::map<std::string, std::int64_t>& unlocked_unix_by_api) {
  std::vector<SteamTrophyEntry> out;
  if (schema.empty()) return out;

  const std::size_t limit = std::min<std::size_t>(schema.size(), kMaxEntries);
  out.reserve(limit + 1);

  SteamTrophyEntry plat;
  plat.id = 0;
  plat.grade = 'P';
  plat.hidden = false;
  plat.api_name = "__PLATINUM__";
  plat.name = "All Achievements";
  plat.detail = "Unlock every achievement.";
  out.push_back(std::move(plat));

  bool all_unlocked = true;
  std::int64_t max_ts = 0;
  for (std::size_t i = 0; i < schema.size(); ++i) {
    const auto& s = schema[i];
    const auto it = unlocked_unix_by_api.find(s.api_name);
    const bool unlocked = (it != unlocked_unix_by_api.end() && it->second > 0);
    if (unlocked) {
      if (it->second > max_ts) max_ts = it->second;
    } else {
      all_unlocked = false;
    }
    if (i >= limit) continue;

    SteamTrophyEntry e;
    e.id = static_cast<int>(i + 1);
    e.api_name = s.api_name;
    e.name = s.display_name.empty() ? s.api_name : s.display_name;
    e.detail = s.description.empty() ? e.name : s.description;
    e.hidden = s.hidden;
    e.icon_url = s.icon_url;
    e.global_percent = s.global_percent;
    if (s.global_percent >= 0.0 && s.global_percent < 8.0) {
      e.grade = 'G';
    } else if (s.global_percent >= 0.0 && s.global_percent < 22.0) {
      e.grade = 'S';
    } else {
      e.grade = 'B';
    }
    e.unlocked = unlocked;
    if (unlocked) e.unlock_time = it->second;
    out.push_back(std::move(e));
  }

  if (all_unlocked && !schema.empty()) {
    out[0].unlocked = true;
    out[0].unlock_time = max_ts;
  }
  return out;
}

std::string FormatAchievementMetaTsv(const std::vector<AchievementSchemaEntry>& entries) {
  std::string out;
  out.reserve(entries.size() * 144u);
  for (const auto& e : entries) {
    if (e.api_name.empty()) continue;
    out += CleanField(e.api_name, 128);
    out.push_back('\t');
    out += CleanField(e.display_name.empty() ? e.api_name : e.display_name, 95);
    out.push_back('\t');
    out += CleanField(e.description, 159);
    out.push_back('\t');
    out += CleanField(e.icon_url, 255);
    out.push_back('\t');
    out.push_back(e.hidden ? '1' : '0');
    out.push_back('\t');
    char pct[16];
    const double clamped = std::clamp(e.global_percent, 0.0, 100.0);
    std::snprintf(pct, sizeof(pct), "%.1f", clamped);
    out += pct;
    out.push_back('\n');
  }
  return out;
}

std::vector<AchievementSchemaEntry> ParseAchievementMetaTsv(std::string_view text) {
  std::vector<AchievementSchemaEntry> out;
  std::size_t pos = 0;
  while (pos < text.size() && out.size() < kMaxEntries) {
    std::size_t nl = text.find('\n', pos);
    if (nl == std::string_view::npos) nl = text.size();
    std::string_view line = text.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    pos = nl < text.size() ? nl + 1 : text.size();
    if (line.empty()) continue;

    std::vector<std::string_view> cols;
    std::size_t start = 0;
    while (start <= line.size()) {
      const std::size_t tab = line.find('\t', start);
      if (tab == std::string_view::npos) {
        cols.push_back(line.substr(start));
        break;
      }
      cols.push_back(line.substr(start, tab - start));
      start = tab + 1;
    }
    if (cols.size() < 4 || cols[0].empty()) continue;

    AchievementSchemaEntry e;
    e.api_name = std::string(cols[0]);
    e.display_name = std::string(cols[1]);
    e.description = std::string(cols[2]);
    e.icon_url = std::string(cols[3]);
    if (cols.size() >= 5) {
      e.hidden = (cols[4] == "1" || cols[4] == "true");
    }
    if (cols.size() >= 6) {
      double pct = 50.0;
      if (ParseDoubleC(cols[5], &pct) && pct >= 0.0 && pct <= 100.0) e.global_percent = pct;
    }
    out.push_back(std::move(e));
  }
  return out;
}

bool AchievementMetaExists(const std::filesystem::path& prefix) {
  const auto dir = OpenPlaydenFolder(prefix, false);
  if (!dir) return false;
  struct stat st{};
  return dir->InspectChild(kAchievementMetaFile, &st) && S_ISREG(st.st_mode);
}

bool WriteAchievementMeta(const std::filesystem::path& prefix,
                          const std::vector<AchievementSchemaEntry>& entries) {
  auto dir = OpenPlaydenFolder(prefix, true);
  if (!dir) return false;
  const std::string tsv = FormatAchievementMetaTsv(entries);
  dir->RemoveRegularFile(kTemporaryName);
  const int file = dir->CreateExclusiveFile(kTemporaryName, 0644);
  if (file < 0) return false;
  std::size_t written = 0;
  while (written < tsv.size()) {
    const auto count = ::write(file, tsv.data() + written, tsv.size() - written);
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) break;
    written += static_cast<std::size_t>(count);
  }
  bool ok = written == tsv.size() && ::fsync(file) == 0;
  ok = ::close(file) == 0 && ok;
  ok = ok && dir->RenameChild(kTemporaryName, *dir, kAchievementMetaFile, true,
                              ManagedDirectory::RenameOwners::kReplaceAnyOwner) &&
       dir->Sync();
  if (!ok) dir->RemoveRegularFile(kTemporaryName);
  return ok;
}

std::vector<SteamTrophyEntry> LoadCachedTrophiesForPrefix(const std::filesystem::path& prefix,
                                                          std::uint32_t app_id) {
  if (prefix.empty() || app_id == 0) return {};
  const auto dir = OpenPlaydenFolder(prefix, false);
  if (!dir) return {};
  const auto raw = ReadRegularChild(*dir, kAchievementMetaFile, kMaxCacheBytes);
  if (!raw || raw->empty()) return {};
  const auto schema = ParseAchievementMetaTsv(*raw);
  if (schema.empty()) return {};
  const auto offline_unlocks = ReadOfflineGbeUnlocks(prefix, app_id);
  return BuildSteamTrophySet(schema, offline_unlocks);
}

}  // namespace playden::runtime
