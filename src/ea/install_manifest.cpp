// SPDX-License-Identifier: GPL-3.0-or-later
#include "ea/install_manifest.h"

#include <algorithm>
#include <cstdlib>

namespace playden::ea {
namespace {

constexpr std::size_t kMaxDepth = 32;
constexpr std::size_t kMaxPatternBytes = 1024;

bool Fail(std::string* reason, const char* why) {
  if (reason) *reason = why;
  return false;
}

char LowerChar(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

std::string Lower(std::string_view text) {
  std::string out(text);
  for (auto& c : out) c = LowerChar(c);
  return out;
}

bool EqualFold(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i)
    if (LowerChar(a[i]) != LowerChar(b[i])) return false;
  return true;
}

bool IsSpace(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

std::string Trim(std::string_view text) {
  std::size_t start = 0, end = text.size();
  while (start < end && IsSpace(text[start])) ++start;
  while (end > start && IsSpace(text[end - 1])) --end;
  return std::string(text.substr(start, end - start));
}

void AppendUtf8(std::string& out, std::uint32_t code) {
  if (code < 0x80) {
    out.push_back(static_cast<char>(code));
  } else if (code < 0x800) {
    out.push_back(static_cast<char>(0xC0 | (code >> 6)));
    out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
  } else if (code < 0x10000) {
    out.push_back(static_cast<char>(0xE0 | (code >> 12)));
    out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xF0 | (code >> 18)));
    out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
  }
}

// UTF-16 (little or big endian, with or without a byte order mark) to UTF-8. False on an odd size or a lone surrogate.
bool DecodeUtf16(std::string_view bytes, bool big_endian, std::string* out) {
  if (bytes.size() % 2 != 0) return false;
  out->clear();
  out->reserve(bytes.size() / 2);
  const auto unit = [&](std::size_t at) {
    const auto a = static_cast<unsigned char>(bytes[at]), b = static_cast<unsigned char>(bytes[at + 1]);
    return static_cast<std::uint32_t>(big_endian ? (a << 8) | b : (b << 8) | a);
  };
  for (std::size_t at = 0; at < bytes.size(); at += 2) {
    std::uint32_t code = unit(at);
    if (code >= 0xD800 && code <= 0xDBFF) {
      if (at + 2 >= bytes.size()) return false;
      const auto low = unit(at + 2);
      if (low < 0xDC00 || low > 0xDFFF) return false;
      code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
      at += 2;
    } else if (code >= 0xDC00 && code <= 0xDFFF) {
      return false;
    }
    AppendUtf8(*out, code);
  }
  return true;
}

// The manifest as UTF-8 text (a UTF-8 byte order mark dropped).
bool ToUtf8(std::string_view bytes, std::string* text) {
  if (bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFF && static_cast<unsigned char>(bytes[1]) == 0xFE)
    return DecodeUtf16(bytes.substr(2), false, text);
  if (bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFE && static_cast<unsigned char>(bytes[1]) == 0xFF)
    return DecodeUtf16(bytes.substr(2), true, text);
  if (bytes.size() >= 2 && bytes[0] == '<' && bytes[1] == '\0') return DecodeUtf16(bytes, false, text);
  if (bytes.size() >= 2 && bytes[0] == '\0' && bytes[1] == '<') return DecodeUtf16(bytes, true, text);
  if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF &&
      static_cast<unsigned char>(bytes[1]) == 0xBB && static_cast<unsigned char>(bytes[2]) == 0xBF)
    bytes.remove_prefix(3);
  text->assign(bytes);
  return true;
}

// Replaces XML's entities; an unknown one stays as written.
std::string Unescape(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] != '&') {
      out.push_back(text[i]);
      continue;
    }
    const auto semi = text.find(';', i);
    if (semi == std::string_view::npos || semi - i > 10) {
      out.push_back('&');
      continue;
    }
    const auto name = text.substr(i + 1, semi - i - 1);
    if (name == "amp") out.push_back('&');
    else if (name == "lt") out.push_back('<');
    else if (name == "gt") out.push_back('>');
    else if (name == "quot") out.push_back('"');
    else if (name == "apos") out.push_back('\'');
    else if (name.size() > 1 && name[0] == '#') {
      const bool hex = name[1] == 'x' || name[1] == 'X';
      const std::string digits(name.substr(hex ? 2 : 1));
      char* end = nullptr;
      const unsigned long code = std::strtoul(digits.c_str(), &end, hex ? 16 : 10);
      if (digits.empty() || *end != '\0' || code == 0 || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF)) {
        out.push_back('&');
        continue;
      }
      AppendUtf8(out, static_cast<std::uint32_t>(code));
    } else {
      out.push_back('&');
      continue;
    }
    i = semi;
  }
  return out;
}

struct Element {
  std::string name;  // lower case
  std::vector<std::pair<std::string, std::string>> attributes;  // lower-case name, unescaped value
  std::string Attribute(std::string_view wanted) const {
    for (const auto& [key, value] : attributes)
      if (key == wanted) return value;
    return {};
  }
};

// Reads "<name a="1" b='2'" (without '<' and the closing '>' or "/>").
bool ParseStartTag(std::string_view tag, Element* element) {
  std::size_t at = 0;
  while (at < tag.size() && !IsSpace(tag[at])) ++at;
  element->name = Lower(tag.substr(0, at));
  if (element->name.empty()) return false;
  element->attributes.clear();
  while (true) {
    while (at < tag.size() && IsSpace(tag[at])) ++at;
    if (at >= tag.size()) return true;
    const auto eq = tag.find('=', at);
    if (eq == std::string_view::npos) return false;
    const auto key = Lower(Trim(tag.substr(at, eq - at)));
    at = eq + 1;
    while (at < tag.size() && IsSpace(tag[at])) ++at;
    if (at >= tag.size() || (tag[at] != '"' && tag[at] != '\'')) return false;
    const char quote = tag[at];
    const auto close = tag.find(quote, at + 1);
    if (close == std::string_view::npos || key.empty()) return false;
    element->attributes.emplace_back(key, Unescape(tag.substr(at + 1, close - at - 1)));
    at = close + 1;
  }
}

void AddOnce(std::vector<std::string>& list, std::string value) {
  if (value.empty()) return;
  for (const auto& existing : list)
    if (existing == value) return;
  list.push_back(std::move(value));
}

InstallManifest::LocaleFiles& FilesOf(std::vector<InstallManifest::LocaleFiles>& list, const std::string& locale) {
  for (auto& files : list)
    if (files.locale == locale) return files;
  list.push_back({locale, {}});
  return list.back();
}

// "[HKEY_LOCAL_MACHINE\SOFTWARE\X\Y\Install Dir]Game.exe" -> key, value, "Game.exe"; a plain path stays as it is.
void SplitLauncherPath(std::string_view raw, InstallManifest::Launcher* launcher) {
  std::string_view rest = raw;
  if (!rest.empty() && rest.front() == '[') {
    const auto close = rest.find(']');
    if (close != std::string_view::npos) {
      const auto inside = rest.substr(1, close - 1);
      const auto slash = inside.rfind('\\');
      if (slash != std::string_view::npos) {
        launcher->registry_key = std::string(inside.substr(0, slash));
        launcher->registry_value = std::string(inside.substr(slash + 1));
      }
      rest.remove_prefix(close + 1);
    }
  }
  std::string path(rest);
  std::replace(path.begin(), path.end(), '\\', '/');
  while (!path.empty() && path.front() == '/') path.erase(path.begin());
  launcher->path = std::move(path);
}

std::string GuidIn(std::string_view text) {
  const auto open = text.find('{');
  if (open == std::string_view::npos) return {};
  const auto close = text.find('}', open);
  if (close == std::string_view::npos || close - open != 37) return {};
  return std::string(text.substr(open, close - open + 1));
}

class Builder {
 public:
  explicit Builder(InstallManifest* out) : out_(out) {}

  bool Start(const std::vector<Element>& stack) {
    const auto& element = stack.back();
    const auto& name = element.name;
    if (stack.size() == 1) {
      if (name == "dipmanifest") {
        out_->format = InstallManifest::Format::kDiP;
      } else if (name == "game") {
        out_->format = InstallManifest::Format::kLegacy;
        out_->version = Trim(element.Attribute("gameversion"));
      } else {
        return false;
      }
      root_ = true;
      return true;
    }
    const auto& parent = stack[stack.size() - 2].name;
    if (name == "gameversion" && parent == "buildmetadata") {
      const auto version = Trim(element.Attribute("version"));
      if (!version.empty()) out_->version = version;
    } else if (name == "launcher" && parent == "runtime") {
      out_->launchers.emplace_back();
      in_launcher_ = true;
    } else if (name == "includes" && parent == "localefilters") {
      locale_ = Trim(element.Attribute("locale"));
      AddOnce(out_->locales, locale_);
    } else if (name == "localeinfo") {
      locale_ = Trim(element.Attribute("locale"));
      AddOnce(out_->locales, locale_);
    } else if (name == "gametitle") {
      title_locale_ = Trim(element.Attribute("locale"));
    }
    return true;
  }

  void End(const std::vector<Element>& stack, const std::string& raw_text) {
    const auto& name = stack.back().name;
    const std::string parent = stack.size() >= 2 ? stack[stack.size() - 2].name : std::string();
    const auto text = Trim(raw_text);
    if (name == "contentid") {
      AddOnce(out_->content_ids, text);
    } else if (name == "locales" && out_->format == InstallManifest::Format::kDiP) {
      std::size_t at = 0;
      while (at <= text.size()) {
        const auto comma = std::min(text.find(',', at), text.size());
        AddOnce(out_->locales, Trim(std::string_view(text).substr(at, comma - at)));
        at = comma + 1;
      }
    } else if (name == "gametitle" && !text.empty()) {
      out_->titles.emplace_back(title_locale_, text);
    } else if (name == "title" && parent == "localeinfo" && !text.empty()) {
      out_->titles.emplace_back(locale_, text);
    } else if (name == "filepath" && parent == "launcher" && in_launcher_) {
      SplitLauncherPath(text, &out_->launchers.back());
    } else if (name == "trial" && parent == "launcher" && in_launcher_) {
      out_->launchers.back().trial = text == "1" || EqualFold(text, "true");
    } else if (name == "launcher") {
      in_launcher_ = false;
    } else if (name == "include" && parent == "includes" && !locale_.empty() && !text.empty()) {
      if (text.size() <= kMaxPatternBytes) FilesOf(out_->includes, locale_).patterns.push_back(text);
    } else if (name == "exclude" && parent == "localeinfo" && !locale_.empty() && !text.empty()) {
      if (text.size() <= kMaxPatternBytes) FilesOf(out_->excludes, locale_).patterns.push_back(text);
    } else if (name == "delete" && !text.empty()) {
      out_->deletes.push_back(text);
    } else if (name == "ignore" && !text.empty()) {
      out_->ignores.push_back(text);
    } else if (name == "path" && parent == "uninstall") {
      out_->uninstall_guid = GuidIn(text);
    } else if (name == "includes" || name == "localeinfo") {
      locale_.clear();
    }
  }

  bool root() const { return root_; }

 private:
  InstallManifest* out_;
  bool root_ = false;
  bool in_launcher_ = false;
  std::string locale_;
  std::string title_locale_;
};

// Matches one path part against one pattern part ('*' for any run of characters), without case.
bool PartMatches(std::string_view pattern, std::string_view part) {
  std::size_t p = 0, s = 0, star = std::string_view::npos, mark = 0;
  while (s < part.size()) {
    if (p < pattern.size() && pattern[p] == '*') {
      star = p++;
      mark = s;
    } else if (p < pattern.size() && LowerChar(pattern[p]) == LowerChar(part[s])) {
      ++p;
      ++s;
    } else if (star != std::string_view::npos) {
      p = star + 1;
      s = ++mark;
    } else {
      return false;
    }
  }
  while (p < pattern.size() && pattern[p] == '*') ++p;
  return p == pattern.size();
}

std::vector<std::string_view> Parts(std::string_view path) {
  std::vector<std::string_view> parts;
  std::size_t at = 0;
  while (at < path.size()) {
    const auto slash = std::min(path.find('/', at), path.size());
    if (slash > at) parts.push_back(path.substr(at, slash - at));
    at = slash + 1;
  }
  return parts;
}

// A pattern's parts joined by '/', lower case; `folder` says whether it ended with a separator.
std::string NormalizePattern(std::string_view pattern, bool* folder) {
  std::string normalized(pattern);
  std::replace(normalized.begin(), normalized.end(), '\\', '/');
  *folder = !normalized.empty() && normalized.back() == '/';
  std::string joined;
  for (const auto part : Parts(normalized)) {
    if (!joined.empty()) joined.push_back('/');
    joined += Lower(part);
  }
  return joined;
}

struct LocaleLanguage {
  std::string_view locale;
  std::string_view language;
};

// EA's locales and the Steam content language each one is. en_GB and es_MX come after en_US and es_ES in manifests
// that have both, so the first locale of a language is the one installed.
constexpr LocaleLanguage kLocales[] = {
    {"en_US", "english"},    {"en_GB", "english"},    {"en_AU", "english"},   {"fr_FR", "french"},
    {"fr_CA", "french"},     {"de_DE", "german"},     {"it_IT", "italian"},   {"es_ES", "spanish"},
    {"es_MX", "latam"},      {"pt_BR", "brazilian"},  {"pt_PT", "portuguese"}, {"ru_RU", "russian"},
    {"pl_PL", "polish"},     {"ja_JP", "japanese"},   {"ko_KR", "koreana"},   {"zh_CN", "schinese"},
    {"zh_TW", "tchinese"},   {"cs_CZ", "czech"},      {"hu_HU", "hungarian"}, {"nl_NL", "dutch"},
    {"sv_SE", "swedish"},    {"da_DK", "danish"},     {"fi_FI", "finnish"},   {"no_NO", "norwegian"},
    {"nb_NO", "norwegian"},  {"tr_TR", "turkish"},    {"ar_SA", "arabic"},    {"th_TH", "thai"},
    {"el_GR", "greek"},      {"uk_UA", "ukrainian"},  {"ro_RO", "romanian"},  {"bg_BG", "bulgarian"},
    {"vi_VN", "vietnamese"},
};

}  // namespace

bool ParseInstallManifest(std::string_view bytes, InstallManifest* out, std::string* reason) {
  if (!out) return Fail(reason, "no output");
  *out = InstallManifest{};
  if (bytes.empty() || bytes.size() > kMaxInstallManifestBytes)
    return Fail(reason, "installerdata.xml is empty or too large");
  std::string text;
  if (!ToUtf8(bytes, &text)) return Fail(reason, "installerdata.xml is not valid UTF-16");
  std::string_view xml = text;

  Builder builder(out);
  std::vector<Element> stack;
  std::vector<std::string> texts;  // each open element's text
  bool closed_root = false;
  std::size_t i = 0;
  while (i < xml.size()) {
    const auto lt = xml.find('<', i);
    const auto chunk = xml.substr(i, (lt == std::string_view::npos ? xml.size() : lt) - i);
    if (!stack.empty()) texts.back() += Unescape(chunk);
    else if (!Trim(chunk).empty()) return Fail(reason, "text outside the root element");
    if (lt == std::string_view::npos) break;
    const auto rest = xml.substr(lt);
    if (rest.rfind("<!--", 0) == 0) {
      const auto end = xml.find("-->", lt + 4);
      if (end == std::string_view::npos) return Fail(reason, "unterminated XML comment");
      i = end + 3;
      continue;
    }
    if (rest.rfind("<![CDATA[", 0) == 0) {
      const auto end = xml.find("]]>", lt + 9);
      if (end == std::string_view::npos) return Fail(reason, "unterminated CDATA");
      if (!stack.empty()) texts.back().append(xml.substr(lt + 9, end - lt - 9));
      i = end + 3;
      continue;
    }
    if (rest.rfind("<?", 0) == 0) {
      const auto end = xml.find("?>", lt + 2);
      if (end == std::string_view::npos) return Fail(reason, "unterminated XML declaration");
      i = end + 2;
      continue;
    }
    if (rest.rfind("<!", 0) == 0) {
      const auto end = xml.find('>', lt + 2);
      if (end == std::string_view::npos) return Fail(reason, "unterminated XML declaration");
      i = end + 1;
      continue;
    }
    // A tag ends at the first '>' outside quotes.
    std::size_t gt = lt + 1;
    char quote = 0;
    for (; gt < xml.size(); ++gt) {
      if (quote) {
        if (xml[gt] == quote) quote = 0;
      } else if (xml[gt] == '"' || xml[gt] == '\'') {
        quote = xml[gt];
      } else if (xml[gt] == '>') {
        break;
      }
    }
    if (gt >= xml.size()) return Fail(reason, "unterminated XML tag");
    auto tag = xml.substr(lt + 1, gt - lt - 1);
    i = gt + 1;
    if (!tag.empty() && tag.front() == '/') {
      const auto name = Lower(Trim(tag.substr(1)));
      if (stack.empty() || stack.back().name != name) return Fail(reason, "mismatched closing tag");
      builder.End(stack, texts.back());
      stack.pop_back();
      texts.pop_back();
      if (stack.empty()) closed_root = true;
      continue;
    }
    const bool self_closing = !tag.empty() && tag.back() == '/';
    if (self_closing) tag.remove_suffix(1);
    if (closed_root) return Fail(reason, "a second root element");
    Element element;
    if (!ParseStartTag(Trim(tag), &element)) return Fail(reason, "malformed XML tag");
    if (stack.size() >= kMaxDepth) return Fail(reason, "XML nested too deep");
    stack.push_back(std::move(element));
    texts.emplace_back();
    if (!builder.Start(stack)) return Fail(reason, "not an EA install manifest");
    if (self_closing) {
      builder.End(stack, texts.back());
      stack.pop_back();
      texts.pop_back();
      if (stack.empty()) closed_root = true;
    }
  }
  if (!stack.empty()) return Fail(reason, "unclosed XML element");
  if (!builder.root()) return Fail(reason, "no root element");
  if (out->content_ids.empty()) return Fail(reason, "no content ID");
  return true;
}

bool PatternMatches(std::string_view pattern, std::string_view path) {
  std::string normalized(pattern);
  std::replace(normalized.begin(), normalized.end(), '\\', '/');
  const bool folder = !normalized.empty() && normalized.back() == '/';
  const auto pattern_parts = Parts(normalized);
  const auto path_parts = Parts(path);
  if (pattern_parts.empty()) return false;
  if (folder ? path_parts.size() <= pattern_parts.size() : path_parts.size() != pattern_parts.size()) return false;
  for (std::size_t i = 0; i < pattern_parts.size(); ++i)
    if (!PartMatches(pattern_parts[i], path_parts[i])) return false;
  return true;
}

std::string SteamLanguageFor(std::string_view ea_locale) {
  for (const auto& entry : kLocales)
    if (EqualFold(entry.locale, ea_locale)) return std::string(entry.language);
  return {};
}

std::string ChooseLocale(const InstallManifest& manifest, std::string_view steam_language) {
  if (manifest.locales.empty()) return {};
  for (const auto& locale : manifest.locales)
    if (!steam_language.empty() && SteamLanguageFor(locale) == steam_language) return locale;
  for (const auto& locale : manifest.locales)
    if (EqualFold(locale, "en_US")) return locale;
  for (const auto& locale : manifest.locales)
    if (SteamLanguageFor(locale) == "english") return locale;
  return manifest.locales.front();
}

void PatternSet::Add(std::string_view pattern) {
  bool folder = false;
  auto normalized = NormalizePattern(pattern, &folder);
  if (normalized.empty()) return;
  if (normalized.find('*') != std::string::npos) wildcards_.emplace_back(pattern);
  else (folder ? folders_ : files_).insert(std::move(normalized));
}

bool PatternSet::Matches(std::string_view path) const {
  if (!files_.empty() || !folders_.empty()) {
    std::string lower;
    for (const auto part : Parts(path)) {
      if (!folders_.empty() && !lower.empty() && folders_.count(lower)) return true;
      if (!lower.empty()) lower.push_back('/');
      lower += Lower(part);
    }
    if (files_.count(lower)) return true;
  }
  for (const auto& pattern : wildcards_)
    if (PatternMatches(pattern, path)) return true;
  return false;
}

FileSelector::FileSelector(const InstallManifest& manifest, std::string_view locale) {
  if (locale.empty()) return;
  dip_ = manifest.format == InstallManifest::Format::kDiP;
  for (const auto& files : dip_ ? manifest.includes : manifest.excludes) {
    const bool chosen = EqualFold(files.locale, locale);
    if (!dip_ && !chosen) continue;
    for (const auto& pattern : files.patterns) (chosen ? chosen_ : others_).Add(pattern);
  }
  every_ = chosen_.empty() && others_.empty();
}

bool FileSelector::Installs(std::string_view path) const {
  if (every_) return true;
  // DiP: a file another language names is installed only when the chosen one names it too. Older: the chosen
  // language's excludes are left out.
  if (dip_) return chosen_.Matches(path) || !others_.Matches(path);
  return !chosen_.Matches(path);
}

bool InstallsFile(const InstallManifest& manifest, std::string_view locale, std::string_view path) {
  return FileSelector(manifest, locale).Installs(path);
}

std::vector<std::string> ManifestLanguages(const InstallManifest& manifest) {
  std::vector<std::string> languages;
  for (const auto& locale : manifest.locales)
    if (SteamLanguageFor(locale) == "english") {
      languages.push_back("english");
      break;
    }
  for (const auto& locale : manifest.locales) AddOnce(languages, SteamLanguageFor(locale));
  return languages;
}

std::string LaunchPath(const InstallManifest& manifest) {
  std::string chosen;
  for (const auto& launcher : manifest.launchers) {
    if (launcher.trial || launcher.path.empty()) continue;
    if (chosen.empty()) chosen = launcher.path;
    else if (!EqualFold(chosen, launcher.path)) return {};
  }
  return chosen;
}

std::string TitleFor(const InstallManifest& manifest, std::string_view locale) {
  for (const auto& [title_locale, title] : manifest.titles)
    if (EqualFold(title_locale, locale)) return title;
  for (const auto& [title_locale, title] : manifest.titles)
    if (EqualFold(title_locale, "en_US")) return title;
  return manifest.titles.empty() ? std::string() : manifest.titles.front().second;
}

}  // namespace playden::ea
