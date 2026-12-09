// SPDX-License-Identifier: GPL-3.0-or-later
// Epic install tags chosen by language (#1484), on the shapes real builds have: Kerbal Space Program (every file in one
// language's folder, the program in English's), Fallout 3 GOTY (an untagged English base, the other languages in
// folders of their own) and Fortnite (content tags, a language tag among them).
#include "epic/language_tags.h"
#include "epic/path_rules.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace playden::epic;

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

namespace {

FileEntry File(const std::string& name, std::vector<std::string> tags, std::uint64_t size = 100) {
  FileEntry file;
  file.filename = name;
  file.install_tags = std::move(tags);
  file.file_size = size;
  return file;
}

std::vector<std::string> Names(const Manifest& manifest, const LanguageSelection& selection) {
  std::vector<std::string> names;
  for (const auto index : SelectManifestFileIndices(manifest, selection.by_language ? &selection.tags : nullptr))
    names.push_back(manifest.files[index].filename);
  return names;
}

using Strings = std::vector<std::string>;

}  // namespace

int main() {
  // 1. Tags as games name languages: English and native names, locale codes; anything else names none.
  CHECK(LanguageForInstallTag("Deutsch") == "german");
  CHECK(LanguageForInstallTag("German") == "german");
  CHECK(LanguageForInstallTag("Simplified_Chinese") == "schinese");
  CHECK(LanguageForInstallTag("zh-CN") == "schinese");
  CHECK(LanguageForInstallTag("pt-BR") == "brazilian");
  CHECK(LanguageForInstallTag("Portuguese") == "portuguese");
  CHECK(LanguageForInstallTag("es-419") == "latam");
  CHECK(LanguageForInstallTag("Korean") == "koreana");
  CHECK(LanguageForInstallTag("ENGLISH") == "english");
  CHECK(LanguageForInstallTag("Langde").empty());
  CHECK(LanguageForInstallTag("Startup").empty());
  CHECK(LanguageForInstallTag("hires").empty());
  CHECK(LanguageForInstallTag("").empty());

  // 2. Kerbal Space Program: nothing untagged, each language a whole copy in its own folder, the program English's.
  {
    Manifest m;
    m.meta.launch_exe = "English/KSP_x64.exe";
    for (const char* language : {"English", "Deutsch", "Japanese", "Simplified_Chinese"}) {
      m.files.push_back(File(std::string(language) + "/KSP_x64.exe", {language}));
      m.files.push_back(File(std::string(language) + "/GameData/Squad/Agencies/Agents.cfg", {language}, 1000));
    }
    CHECK(ManifestLanguages(m) == (Strings{"english", "german", "japanese", "schinese"}));

    const auto german = SelectLanguage(m, "german");
    CHECK(german.by_language && german.language == "german");
    CHECK(german.tags == Strings{"Deutsch"});
    // The program follows the language: its copy in Deutsch's folder, never a selection without it.
    CHECK(german.launch_exe == "Deutsch/KSP_x64.exe");
    CHECK(Names(m, german) == (Strings{"Deutsch/KSP_x64.exe", "Deutsch/GameData/Squad/Agencies/Agents.cfg"}));
    CHECK(MeasureManifestSelection(m, &german.tags).install_bytes == 1100);

    const auto english = SelectLanguage(m, "english");
    CHECK(english.tags == Strings{"English"} && english.launch_exe == "English/KSP_x64.exe");

    // A language the build doesn't carry falls back to English.
    const auto french = SelectLanguage(m, "french");
    CHECK(french.by_language && french.language == "english" && french.tags == Strings{"English"});

    // No language asked: every file, as before.
    const auto every = SelectLanguage(m, "");
    CHECK(!every.by_language && every.tags.empty() && every.launch_exe == "English/KSP_x64.exe");
    CHECK(Names(m, every).size() == m.files.size());
  }

  // 3. Without English, a language the build doesn't carry falls back to its first one; the program, when no copy of
  // it is in the chosen language's folder, brings its own language's files.
  {
    Manifest m;
    m.meta.launch_exe = "French/Game.exe";
    m.files = {File("French/Game.exe", {"French"}), File("German/Data.pak", {"German"})};
    const auto japanese = SelectLanguage(m, "japanese");
    CHECK(japanese.language == "french" && japanese.tags == Strings{"French"});
    const auto german = SelectLanguage(m, "german");
    CHECK(german.language == "german" && german.launch_exe == "French/Game.exe");
    CHECK(german.tags == (Strings{"French", "German"}));
  }

  // 4. Fallout 3 GOTY: an untagged English base with the root launcher and the prerequisite, the other languages in
  // folders. English is the base alone; another language adds its folder and keeps the root launcher.
  {
    Manifest m;
    m.meta.launch_exe = "Launcher.exe";
    m.meta.prereq_path = "Installers/DirectX/DXSETUP.exe";
    m.files = {File("Launcher.exe", {}), File("Installers/DirectX/DXSETUP.exe", {}),
               File("Fallout 3 GOTY English/Fallout3.exe", {}, 8000),
               File("Fallout 3 GOTY French/Fallout3.exe", {"French"}, 8000),
               File("Fallout 3 GOTY German/Fallout3.exe", {"German"}, 8000)};
    CHECK(ManifestLanguages(m) == (Strings{"english", "french", "german"}));

    const auto english = SelectLanguage(m, "english");
    CHECK(english.by_language && english.language == "english" && english.tags.empty());
    CHECK(Names(m, english) ==
          (Strings{"Launcher.exe", "Installers/DirectX/DXSETUP.exe", "Fallout 3 GOTY English/Fallout3.exe"}));

    const auto french = SelectLanguage(m, "french");
    CHECK(french.tags == Strings{"French"} && french.launch_exe == "Launcher.exe");
    CHECK(Names(m, french).size() == 4);
    CHECK(MeasureManifestSelection(m, &french.tags).install_bytes == 16200);

    // A language the build lacks gets the English base.
    const auto polish = SelectLanguage(m, "polish");
    CHECK(polish.by_language && polish.language == "english" && polish.tags.empty());
  }

  // 5. A tagged prerequisite installer is always in the selection.
  {
    Manifest m;
    m.meta.launch_exe = "Game.exe";
    m.meta.prereq_path = "Redist/English/setup.exe";
    m.files = {File("Game.exe", {}), File("Redist/English/setup.exe", {"English"}), File("Voice/de.pak", {"German"})};
    const auto german = SelectLanguage(m, "german");
    CHECK(german.tags == (Strings{"English", "German"}));
  }

  // 6. Fortnite: content tags beside language ones; and a build of one unknown tag. Every file, whatever is asked.
  {
    Manifest m;
    m.meta.launch_exe = "FortniteGame/Binaries/Win64/FortniteLauncher.exe";
    m.files = {File("FortniteGame/Binaries/Win64/FortniteLauncher.exe", {"Startup"}),
               File("FortniteGame/Content/DefaultTags/TagPlaceholder_Langde.txt", {"Langde"}),
               File("FortniteGame/Content/Paks/pakchunk10-WindowsClient.pak", {"DefaultGameplayChunk"}),
               File("FortniteGame/Content/Paks/fr.pak", {"French"}),
               File("FortniteGame/Content/Paks/global.utoc", {""})};
    CHECK(ManifestLanguages(m).empty());
    const auto german = SelectLanguage(m, "german");
    CHECK(!german.by_language && german.tags.empty() && german.launch_exe == m.meta.launch_exe);
    CHECK(Names(m, german).size() == m.files.size());

    Manifest hires;
    hires.meta.launch_exe = "Game.exe";
    hires.files = {File("Game.exe", {}), File("HiRes.pak", {"hires"})};
    CHECK(ManifestLanguages(hires).empty() && !SelectLanguage(hires, "english").by_language);
  }

  // 7. A build without tags: nothing to choose, every file.
  {
    Manifest m;
    m.meta.launch_exe = "Game.exe";
    m.files = {File("Game.exe", {}), File("Data.pak", {})};
    CHECK(ManifestLanguages(m).empty() && !SelectLanguage(m, "german").by_language);
  }

  // 8. Two tags naming one language are both selected; the program's copy must be the only one at its place.
  {
    Manifest m;
    m.meta.launch_exe = "en/Game.exe";
    m.files = {File("en/Game.exe", {"en-US"}), File("de/Game.exe", {"de-DE"}), File("de/voice.pak", {"Deutsch"}),
               File("de2/Game.exe", {"German"})};
    const auto german = SelectLanguage(m, "german");
    // Two German copies of the program (de/, de2/): it isn't guessed, English's files come too.
    CHECK(german.launch_exe == "en/Game.exe");
    CHECK(german.tags == (Strings{"Deutsch", "German", "de-DE", "en-US"}));
  }

  std::puts("epic_language_tags: ok");
  return 0;
}
