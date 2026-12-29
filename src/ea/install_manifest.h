// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// An EA build's install manifest, __Installer/installerdata.xml, as the EA app reads it to install a game: what it is
// (content IDs, version, titles), which files each language installs, the program and the registry key the game's
// installer (Touchup) writes. Two families:
// - DiP 4.0 (<DiPManifest>): <locales> lists the languages; <localeFilters><includes locale=".."> names the files only
//   that language installs (a file no language names is common); each <runtime><launcher>'s <filePath> starts with the
//   game's registry value ("[HKEY_LOCAL_MACHINE\SOFTWARE\Respawn\Titanfall2\Install Dir]Titanfall2.exe");
//   <uninstall><path> names the game's uninstall key, whose GUID Touchup writes as "Product GUID".
// - older ones (<game manifestVersion="2.1|3.0">): <localeInfo locale=".."> holds the language's title and the files
//   it leaves out (<exclude>); <delete> and <ignore> name files to delete and player files a repair leaves alone.
// Either may be UTF-8 or UTF-16 (Dead Space 2, Bejeweled 3) and up to a few MB (Mass Effect 2: 3.5 MB).
//
// A pattern is a path from the game folder's root, '/' or '\' separated, matched without case: "*" stands for any
// run of characters within one path part, and a trailing '/' names a folder and everything below it.
// Nothing here touches the disk or the network.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace playden::ea {

// installerdata.xml larger than this is refused (the largest seen is 3.5 MB).
inline constexpr std::size_t kMaxInstallManifestBytes = 8 * 1024 * 1024;

struct InstallManifest {
  enum class Format { kDiP, kLegacy };
  Format format = Format::kDiP;
  std::string version;                   // the game's version, when the manifest says
  std::vector<std::string> content_ids;  // in order, without repeats
  std::vector<std::string> locales;      // EA locale codes ("en_US"), in the manifest's order, without repeats
  std::vector<std::pair<std::string, std::string>> titles;  // locale, title
  struct LocaleFiles {
    std::string locale;
    std::vector<std::string> patterns;
  };
  std::vector<LocaleFiles> includes;  // DiP: the files only these languages install
  std::vector<LocaleFiles> excludes;  // older: the files each language leaves out
  std::vector<std::string> deletes;   // older: files to delete once installed
  std::vector<std::string> ignores;   // older: the player's files a repair or update leaves alone
  struct Launcher {
    std::string registry_key;    // "HKEY_LOCAL_MACHINE\SOFTWARE\Respawn\Titanfall2", or empty
    std::string registry_value;  // "Install Dir", or empty
    std::string path;            // below the game folder, '/' separated ("Titanfall2.exe")
    bool trial = false;
  };
  std::vector<Launcher> launchers;
  std::string uninstall_guid;  // "{4BD80373-FEE7-45B6-8249-6E8E98717405}", or empty
};

// Parses installerdata.xml's bytes: UTF-8, or UTF-16 with a byte order mark or a "<" as its first character. False
// (with a short reason) for malformed XML, an unknown root element, no content ID, or more than
// kMaxInstallManifestBytes.
bool ParseInstallManifest(std::string_view bytes, InstallManifest* out, std::string* reason = nullptr);

// Whether `pattern` (as the manifest spells it) names `path` (a ZIP entry's '/' separated path).
bool PatternMatches(std::string_view pattern, std::string_view path);

// The Steam content language code (steam/backend/content_language.h) of an EA locale ("fr_FR" -> "french"), or empty.
std::string SteamLanguageFor(std::string_view ea_locale);

// The locale installed for `steam_language` (Settings › Game language, or the install sheet's Language row): the
// manifest's locale for that language, else en_US, else English of any country, else its first locale. Empty when
// the manifest names no locale (every file installs).
std::string ChooseLocale(const InstallManifest& manifest, std::string_view steam_language);

// Patterns compiled for many lookups: a plain path or folder is one hash lookup per path part; only patterns with '*'
// are tried one by one (Mass Effect 2 has 47,000 patterns, none with '*', for 10,600 files).
class PatternSet {
 public:
  void Add(std::string_view pattern);
  bool Matches(std::string_view path) const;
  bool empty() const { return files_.empty() && folders_.empty() && wildcards_.empty(); }

 private:
  std::unordered_set<std::string> files_;    // lower case, '/' separated, no leading '/'
  std::unordered_set<std::string> folders_;  // the same, without the trailing '/'
  std::vector<std::string> wildcards_;
};

// Which files a game installed in one locale has. An empty locale, or a manifest without filters, installs every
// file.
class FileSelector {
 public:
  FileSelector(const InstallManifest& manifest, std::string_view locale);
  bool Installs(std::string_view path) const;

 private:
  bool every_ = true;
  bool dip_ = true;
  PatternSet chosen_;  // DiP: the locale's includes; older: its excludes
  PatternSet others_;  // DiP: every other locale's includes
};

// The locale of the build's English version (en_US, else another English locale), or empty when it has none.
std::string EnglishLocale(const InstallManifest& manifest);

// The registry key EA's installer (Touchup) writes for the game and the values the game reads there, from the
// launchers' paths: below HKLM ("SOFTWARE\Respawn\Titanfall2"), the launchers' value ("Install Dir": the game folder
// as Windows sees it, with a trailing backslash, as Touchup writes it) and "Locale" (the installed EA locale). Empty
// when no launcher names a key under HKEY_LOCAL_MACHINE\SOFTWARE (Dead Space 2, Mass Effect 2, Jade Empire): the key
// is then only in Touchup's own data (ea/touchup_data.h).
struct TouchupRegistry {
  std::string key;
  std::vector<std::pair<std::string, std::string>> values;  // name, data
};
TouchupRegistry TouchupRegistryFor(const InstallManifest& manifest, std::string_view locale,
                                   std::string_view windows_folder);
// Whether the manifest itself names the registry key the game learns its language from (TouchupRegistryFor has a key).
// False for a game whose key is only in Touchup.dat, though Playden writes that one too: a build is planned from its
// manifest alone, so InstallSelection still takes the English files for it.
bool TellsLocale(const InstallManifest& manifest);

// The files an install in `locale` takes, as the EA app installs them: the locale's own and the common ones. A game
// whose manifest names no registry key (TellsLocale false) may start in English whatever was installed, and some keep
// their English videos or voices only in the English locale's files (Dead Space 2): it takes the English version's
// files too when `locale` isn't that version's (EnglishLocale; Dead Space 2 +0.8 GB in French).
class InstallSelection {
 public:
  InstallSelection(const InstallManifest& manifest, std::string_view locale);
  bool Installs(std::string_view path) const {
    return chosen_.Installs(path) || (english_ && english_->Installs(path));
  }

 private:
  FileSelector chosen_;
  std::optional<FileSelector> english_;
};

// One lookup with FileSelector (build a FileSelector for many).
bool InstallsFile(const InstallManifest& manifest, std::string_view locale, std::string_view path);

// The languages a game can be installed in, as Steam content language codes, English first and then in the manifest's
// order, each once (en_US before en_GB, es_ES before es_MX: the first locale of a language is the one installed).
std::vector<std::string> ManifestLanguages(const InstallManifest& manifest);

// The program to start: the one non-trial launcher's path. Empty when there is none, or several that differ.
std::string LaunchPath(const InstallManifest& manifest);

// The title in `locale`, else en_US's, else the first one.
std::string TitleFor(const InstallManifest& manifest, std::string_view locale);

}  // namespace playden::ea
