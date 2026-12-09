// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/language_tags.h"

#include "epic/path_rules.h"

#include <algorithm>
#include <cstddef>
#include <utility>

namespace playden::epic {
namespace {

// Lower case, without '_', '-', '.' and blanks: "Simplified_Chinese" -> "simplifiedchinese", "zh-CN" -> "zhcn".
std::string Key(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    if (c == '_' || c == '-' || c == '.' || c == ' ') continue;
    out.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
  }
  return out;
}

struct Name {
  std::string_view key;
  std::string_view code;
};

// English and native names, and locale codes, as games name their language tags.
constexpr Name kNames[] = {
    {"english", "english"}, {"en", "english"}, {"enus", "english"}, {"engb", "english"},
    {"german", "german"}, {"deutsch", "german"}, {"de", "german"}, {"dede", "german"},
    {"french", "french"}, {"francais", "french"}, {"fr", "french"}, {"frfr", "french"},
    {"italian", "italian"}, {"italiano", "italian"}, {"it", "italian"}, {"itit", "italian"},
    {"spanish", "spanish"}, {"espanol", "spanish"}, {"es", "spanish"}, {"eses", "spanish"},
    {"latam", "latam"}, {"es419", "latam"}, {"esmx", "latam"}, {"latinamericanspanish", "latam"},
    {"spanishlatinamerica", "latam"},
    {"japanese", "japanese"}, {"ja", "japanese"}, {"jajp", "japanese"},
    {"korean", "koreana"}, {"koreana", "koreana"}, {"ko", "koreana"}, {"kokr", "koreana"},
    {"russian", "russian"}, {"ru", "russian"}, {"ruru", "russian"},
    {"polish", "polish"}, {"polski", "polish"}, {"pl", "polish"}, {"plpl", "polish"},
    {"portuguese", "portuguese"}, {"portugues", "portuguese"}, {"pt", "portuguese"}, {"ptpt", "portuguese"},
    {"brazilian", "brazilian"}, {"brazilianportuguese", "brazilian"}, {"portuguesebrazil", "brazilian"},
    {"ptbr", "brazilian"},
    {"schinese", "schinese"}, {"simplifiedchinese", "schinese"}, {"chinesesimplified", "schinese"},
    {"zhcn", "schinese"}, {"zhhans", "schinese"},
    {"tchinese", "tchinese"}, {"traditionalchinese", "tchinese"}, {"chinesetraditional", "tchinese"},
    {"zhtw", "tchinese"}, {"zhhant", "tchinese"},
    {"arabic", "arabic"}, {"ar", "arabic"},
    {"bulgarian", "bulgarian"}, {"bg", "bulgarian"},
    {"czech", "czech"}, {"cs", "czech"}, {"cscz", "czech"},
    {"danish", "danish"}, {"da", "danish"},
    {"dutch", "dutch"}, {"nederlands", "dutch"}, {"nl", "dutch"}, {"nlnl", "dutch"},
    {"finnish", "finnish"}, {"fi", "finnish"},
    {"greek", "greek"}, {"el", "greek"},
    {"hungarian", "hungarian"}, {"hu", "hungarian"},
    {"norwegian", "norwegian"}, {"nb", "norwegian"},
    {"romanian", "romanian"}, {"ro", "romanian"},
    {"swedish", "swedish"}, {"sv", "swedish"}, {"svse", "swedish"},
    {"thai", "thai"}, {"th", "thai"},
    {"turkish", "turkish"}, {"tr", "turkish"}, {"trtr", "turkish"},
    {"ukrainian", "ukrainian"}, {"uk", "ukrainian"},
    {"vietnamese", "vietnamese"}, {"vi", "vietnamese"},
};

constexpr std::string_view kEnglish = "english";

// A manifest path as the installer compares files (epic/path_rules.h): '/' separators, no leading one, its case
// folding; empty when the installer would refuse the path.
std::string PathKey(std::string_view path) {
  while (!path.empty() && (path.front() == '/' || path.front() == '\\')) path.remove_prefix(1);
  const auto normal = NormalizePath(path);
  return normal ? FoldCase(*normal) : std::string();
}

const FileEntry* FindFile(const Manifest& manifest, std::string_view path) {
  const auto wanted = PathKey(path);
  if (wanted.empty()) return nullptr;
  for (const auto& file : manifest.files)
    if (PathKey(file.filename) == wanted) return &file;
  return nullptr;
}

bool Selected(const FileEntry& file, const std::vector<std::string>& tags) {
  if (file.install_tags.empty()) return true;
  for (const auto& tag : file.install_tags)
    if (std::find(tags.begin(), tags.end(), tag) != tags.end()) return true;
  return false;
}

void AddTags(const FileEntry& file, std::vector<std::string>* tags) {
  for (const auto& tag : file.install_tags)
    if (std::find(tags->begin(), tags->end(), tag) == tags->end()) tags->push_back(tag);
}

}  // namespace

std::string LanguageForInstallTag(std::string_view tag) {
  const auto key = Key(tag);
  for (const auto& name : kNames)
    if (name.key == key) return std::string(name.code);
  return {};
}

std::vector<std::string> ManifestLanguages(const Manifest& manifest) {
  std::vector<std::string> languages;
  bool tagged = false;
  bool base = false;
  for (const auto& file : manifest.files) {
    if (file.install_tags.empty()) base = true;
    for (const auto& tag : file.install_tags) {
      tagged = true;
      const auto code = LanguageForInstallTag(tag);
      if (code.empty()) return {};
      if (std::find(languages.begin(), languages.end(), code) == languages.end()) languages.push_back(code);
    }
  }
  if (!tagged) return {};
  if (base && std::find(languages.begin(), languages.end(), kEnglish) == languages.end())
    languages.emplace_back(kEnglish);
  std::sort(languages.begin(), languages.end(), [](const std::string& left, const std::string& right) {
    if ((left == kEnglish) != (right == kEnglish)) return left == kEnglish;
    return left < right;
  });
  return languages;
}

LanguageSelection SelectLanguage(const Manifest& manifest, std::string_view requested) {
  LanguageSelection out;
  out.launch_exe = manifest.meta.launch_exe;
  if (requested.empty()) return out;
  const auto languages = ManifestLanguages(manifest);
  if (languages.empty()) return out;

  const auto wanted = Key(requested);
  if (std::find(languages.begin(), languages.end(), wanted) != languages.end()) out.language = wanted;
  else if (std::find(languages.begin(), languages.end(), kEnglish) != languages.end()) out.language = kEnglish;
  else out.language = languages.front();
  out.by_language = true;

  for (const auto& file : manifest.files)
    for (const auto& tag : file.install_tags)
      if (LanguageForInstallTag(tag) == out.language &&
          std::find(out.tags.begin(), out.tags.end(), tag) == out.tags.end())
        out.tags.push_back(tag);

  // The program: in the selection, or the chosen language's copy of it under that language's own top folder.
  if (const auto* program = FindFile(manifest, manifest.meta.launch_exe); program && !Selected(*program, out.tags)) {
    const auto key = PathKey(program->filename);
    const auto slash = key.find('/');
    const FileEntry* swapped = nullptr;
    std::size_t matches = 0;
    if (slash != std::string::npos) {
      const std::string rest = key.substr(slash);  // "/ksp_x64.exe"
      for (const auto& file : manifest.files) {
        if (file.install_tags.empty() || !Selected(file, out.tags)) continue;
        const auto candidate = PathKey(file.filename);
        const auto first = candidate.find('/');
        if (first != std::string::npos && first > 0 && candidate.compare(first, std::string::npos, rest) == 0) {
          swapped = &file;
          ++matches;
        }
      }
    }
    if (matches == 1) out.launch_exe = swapped->filename;
    else AddTags(*program, &out.tags);
  }
  if (const auto* prereq = FindFile(manifest, manifest.meta.prereq_path); prereq && !Selected(*prereq, out.tags))
    AddTags(*prereq, &out.tags);

  std::sort(out.tags.begin(), out.tags.end());
  return out;
}

}  // namespace playden::epic
