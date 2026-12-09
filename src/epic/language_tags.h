// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// An Epic build's languages, from its manifest's install tags (#1484). Epic doesn't standardise install tags: some
// games tag each language's files with its name ("German", "Deutsch", "Simplified_Chinese"), others tag content
// chunks (Fortnite's "Startup", "FortniteBR"). A build is chosen by language only when every tag it carries names a
// language; any other tag, and every file is installed, as before.
//
// The languages are Steam content language codes ("german"), as Settings › Game language and install records name
// them. Untagged files are the base every language installs. A base beside language tags that don't name English is
// the English version (Fallout 3 GOTY: English at the top, the other languages in folders of their own), so English is
// offered too, as the base alone.
//
// The game's program follows the language: when the build's program is only in another language's files (Kerbal Space
// Program: "English/KSP_x64.exe"), the chosen language's file at the same place under its own top folder
// ("Deutsch/KSP_x64.exe") is started instead. Without exactly one such file, the program's own files are added to the
// selection, as are the prerequisite installer's, so a selection never leaves out what the game starts with.

#include "epic/manifest.h"

#include <string>
#include <string_view>
#include <vector>

namespace playden::epic {

// The Steam content language code an install tag names ("Deutsch" -> "german"), case, '_', '-' and blanks ignored;
// empty when it names none.
std::string LanguageForInstallTag(std::string_view tag);

// The languages a build can be installed in, English first, then by code; empty when it can't be chosen by language
// (no tags, or a tag that names no language).
std::vector<std::string> ManifestLanguages(const Manifest& manifest);

struct LanguageSelection {
  bool by_language = false;            // false: every file (and the rest below is empty)
  std::string language;                // the language installed, from ManifestLanguages
  std::vector<std::string> tags;       // the install tags selected, sorted; empty: the untagged base only
  std::string launch_exe;              // the program to start, as the manifest spells it
};

// The files `requested` installs: that language when the build carries it, else English, else its first language
// (as Steam's ResolveContentLanguage falls back). An empty request selects every file.
LanguageSelection SelectLanguage(const Manifest& manifest, std::string_view requested);

}  // namespace playden::epic
