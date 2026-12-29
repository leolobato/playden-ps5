// SPDX-License-Identifier: GPL-3.0-or-later
#include "runtime/achievement_schema.h"

#include "platform/managed_directory.h"

#include <cctype>
#include <cerrno>
#include <cstring>

#include <sys/stat.h>
#include <unistd.h>

namespace playden::runtime {
namespace {

using platform::DirectoryPolicy;
using platform::ManagedDirectory;

constexpr const char* kTemporaryName = "achievements-meta.tsv.playden-tmp";
constexpr std::size_t kMaxSchemaBytes = 4u * 1024u * 1024u;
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
          case '"': case '\\': case '/':
            if (out) out->push_back(esc);
            break;
          case 'b': if (out) out->push_back('\b'); break;
          case 'f': if (out) out->push_back('\f'); break;
          case 'n': if (out) out->push_back('\n'); break;
          case 'r': if (out) out->push_back('\r'); break;
          case 't': if (out) out->push_back('\t'); break;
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

std::optional<ManagedDirectory> OpenFolder(const std::filesystem::path& prefix, bool create) {
  const auto drive = ManagedDirectory::Open(prefix / "drive_c", DirectoryPolicy::kApprovedTree);
  if (!drive) return std::nullopt;
  return drive->OpenChild("playden", DirectoryPolicy::kApprovedTree, create, 0777);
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
                        std::string pct_s;
                        c.SkipWs();
                        if (c.p < c.end && *c.p == '"') {
                          if (!c.ParseString(&pct_s)) return std::nullopt;
                        } else {
                          const char* start = c.p;
                          while (c.p < c.end && (*c.p == '.' || (*c.p >= '0' && *c.p <= '9'))) ++c.p;
                          pct_s.assign(start, static_cast<std::size_t>(c.p - start));
                        }
                        if (!pct_s.empty()) {
                          char* endptr = nullptr;
                          const double v = std::strtod(pct_s.c_str(), &endptr);
                          if (endptr && endptr != pct_s.c_str() && v >= 0.0 && v <= 100.0) entry.global_percent = v;
                        }
                      } else {
                        if (!c.SkipValue(1)) return std::nullopt;
                      }
                      if (c.Take('}')) break;
                      if (!c.Take(',')) return std::nullopt;
                    }
                  }
                  if (!entry.api_name.empty() && entries.size() < kMaxEntries) {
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

std::string FormatAchievementMetaTsv(const std::vector<AchievementSchemaEntry>& entries) {
  std::string out;
  for (const auto& entry : entries) {
    if (entry.api_name.empty()) continue;
    const auto api = CleanField(entry.api_name, 128);
    const auto title = CleanField(entry.display_name.empty() ? entry.api_name : entry.display_name, 240);
    const auto desc = CleanField(entry.description, 384);
    const auto icon = CleanField(entry.icon_url, 480);
    out += api;
    out.push_back('\t');
    out += title;
    out.push_back('\t');
    out += desc;
    out.push_back('\t');
    out += icon;
    out.push_back('\n');
  }
  return out;
}

bool AchievementMetaExists(const std::filesystem::path& prefix) {
  const auto folder = OpenFolder(prefix, false);
  if (!folder) return false;
  struct stat status {};
  return folder->InspectChild(kAchievementMetaFile, &status) && S_ISREG(status.st_mode);
}

bool WriteAchievementMeta(const std::filesystem::path& prefix,
                          const std::vector<AchievementSchemaEntry>& entries) {
  const auto folder = OpenFolder(prefix, true);
  if (!folder) return false;
  const std::string text = FormatAchievementMetaTsv(entries);
  folder->RemoveRegularFile(kTemporaryName);
  const int file = folder->CreateExclusiveFile(kTemporaryName, 0644);
  if (file < 0) return false;
  std::size_t written = 0;
  while (written < text.size()) {
    const auto count = ::write(file, text.data() + written, text.size() - written);
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) break;
    written += static_cast<std::size_t>(count);
  }
  bool ok = written == text.size() && ::fsync(file) == 0;
  ok = ::close(file) == 0 && ok;
  ok = ok && folder->RenameChild(kTemporaryName, *folder, kAchievementMetaFile) && folder->Sync();
  if (!ok) folder->RemoveRegularFile(kTemporaryName);
  return ok;
}

}  // namespace playden::runtime
