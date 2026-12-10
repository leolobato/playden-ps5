// SPDX-License-Identifier: GPL-3.0-or-later
#include "runtime/ea_installer.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace playden::runtime;

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    ++g_failures;
  }
}

#define EXPECT(x) Check((x), #x, __LINE__)

void WriteFile(const fs::path& path, const std::string& content) {
  fs::create_directories(path.parent_path());
  FILE* f = std::fopen(path.c_str(), "wb");
  EXPECT(f != nullptr);
  if (f) {
    std::fwrite(content.data(), 1, content.size(), f);
    std::fclose(f);
  }
}

fs::path MakeTempDir(const char* tag) {
  std::string tmpl = std::string("/tmp/playden_ea_installer_") + tag + "_XXXXXX";
  char* dir = ::mkdtemp(tmpl.data());
  EXPECT(dir != nullptr);
  return fs::path(dir ? dir : "");
}

void TestTitanfall2RuntimeLauncher() {
  const std::string xml = R"(<?xml version='1.0' encoding='utf-8'?>
<DiPManifest version="4.0">
  <buildMetaData>
    <gameVersion version="1.0.1.3" />
  </buildMetaData>
  <contentIDs>
    <contentID>1039093</contentID>
    <contentID>1039093</contentID>
  </contentIDs>
  <gameTitles>
    <gameTitle locale="fr_FR">Titanfall 2 FR</gameTitle>
    <gameTitle locale="en_US">Titanfall 2</gameTitle>
    <gameTitle locale="zh_TW">Titanfall 2 TW</gameTitle>
  </gameTitles>
  <runtime>
    <launcher uid="1-2">
      <filePath>[HKEY_LOCAL_MACHINE\SOFTWARE\Respawn\Titanfall2\Install Dir]Titanfall2.exe</filePath>
      <trial>0</trial>
    </launcher>
    <launcher uid="2-2">
      <filePath>[HKEY_LOCAL_MACHINE\SOFTWARE\Respawn\Titanfall2\Install Dir]Titanfall2_trial.exe</filePath>
      <trial>1</trial>
    </launcher>
  </runtime>
</DiPManifest>)";

  EAInstallerMetadata meta;
  std::string reason;
  EXPECT(ParseEAInstallerMetadata(xml, &meta, &reason));
  EXPECT(meta.title == "Titanfall 2");
  EXPECT(meta.version == "1.0.1.3");
  EXPECT(meta.content_ids.size() == 1 && meta.content_ids[0] == "1039093");
  EXPECT(meta.executable_relative_path.has_value() && *meta.executable_relative_path == "Titanfall2.exe");
}

void TestFallbackRootGameExecutable() {
  const fs::path root = MakeTempDir("fallback");
  WriteFile(root / "__Installer" / "installerdata.xml",
            "<DiPManifest><contentIDs><contentID>71628</contentID></contentIDs>"
            "<gameTitles><gameTitle locale=\"en_US\">NFS MW</gameTitle></gameTitles></DiPManifest>");
  WriteFile(root / "NFS13.exe", "MZ");
  WriteFile(root / "Cleanup.exe", "MZ");
  WriteFile(root / "Core" / "ActivationUI.exe", "MZ");
  WriteFile(root / "__Installer" / "Touchup.exe", "MZ");

  EAInstallerMetadata meta;
  std::string reason;
  EXPECT(LoadEAInstallerMetadata(root.string(), &meta, &reason));
  EXPECT(!meta.executable_relative_path.has_value());
  EXPECT(meta.version == "1.0.0.0");

  std::string exe;
  EXPECT(ResolveEAExecutable(meta, root.string(), &exe, &reason));
  EXPECT(exe == "NFS13.exe");

  fs::remove_all(root);
}

void TestAmbiguousAndSymlinkRejected() {
  const fs::path root = MakeTempDir("unsafe");
  WriteFile(root / "GameA.exe", "MZ");
  WriteFile(root / "GameB.exe", "MZ");

  EAInstallerMetadata meta;
  meta.content_ids = {"12345"};
  std::string exe, reason;
  EXPECT(!ResolveEAExecutable(meta, root.string(), &exe, &reason));

  // Traversal in metadata executable is rejected.
  meta.executable_relative_path = "../outside.exe";
  EXPECT(!ResolveEAExecutable(meta, root.string(), &exe, &reason));

  // Symlinked executable is rejected.
  EXPECT(::symlink((root / "GameA.exe").c_str(), (root / "Link.exe").c_str()) == 0);
  meta.executable_relative_path = "Link.exe";
  EXPECT(!ResolveEAExecutable(meta, root.string(), &exe, &reason));

  // Case-insensitive match returns on-disk casing.
  meta.executable_relative_path = "gamea.exe";
  EXPECT(ResolveEAExecutable(meta, root.string(), &exe, &reason));
  EXPECT(exe == "GameA.exe");

  fs::remove_all(root);
}

void TestMalformedXmlRejected() {
  EAInstallerMetadata meta;
  std::string reason;
  EXPECT(!ParseEAInstallerMetadata("", &meta, &reason));
  EXPECT(!ParseEAInstallerMetadata("<DiPManifest><contentIDs></contentIDs></DiPManifest>", &meta, &reason));
  EXPECT(!ParseEAInstallerMetadata("<DiPManifest><contentID>1</wrong></DiPManifest>", &meta, &reason));
}

// Older manifests may be UTF-16 (Bejeweled 3, Dead Space 2) and several MB (Mass Effect 2's is 3.5 MB).
void TestUtf16AndLargeManifests() {
  const std::string xml =
      "<?xml version=\"1.0\" encoding=\"UTF-16\"?><game manifestVersion=\"2.1\"><contentIDs>"
      "<contentID>71715_pc</contentID></contentIDs><gameTitles><gameTitle locale=\"en_US\">Bejeweled 3</gameTitle>"
      "</gameTitles></game>";
  std::string utf16 = "\xFF\xFE";
  for (const char c : xml) {
    utf16.push_back(c);
    utf16.push_back('\0');
  }
  const fs::path root = MakeTempDir("utf16");
  WriteFile(root / "__Installer" / "installerdata.xml", utf16);
  EAInstallerMetadata meta;
  std::string reason;
  EXPECT(LoadEAInstallerMetadata(root.string(), &meta, &reason));
  EXPECT(meta.content_ids.size() == 1 && meta.content_ids[0] == "71715_pc");
  EXPECT(meta.title == "Bejeweled 3");
  // A lone surrogate is refused.
  EXPECT(!ParseEAInstallerMetadata(std::string("\xFF\xFE<\0\x00\xD8", 6), &meta, &reason));
  // 4 MB of locale rules.
  std::string large = "<game manifestVersion=\"3.0\"><contentIDs><contentID>1005288</contentID></contentIDs>";
  while (large.size() < 4 * 1024 * 1024) large += "<localeInfo locale=\"de_DE\"><exclude>/x.bin</exclude></localeInfo>";
  large += "</game>";
  meta = {};
  EXPECT(ParseEAInstallerMetadata(large, &meta, &reason));
  EXPECT(meta.content_ids.size() == 1 && meta.content_ids[0] == "1005288");
  fs::remove_all(root);
}

}  // namespace

int main() {
  TestTitanfall2RuntimeLauncher();
  TestFallbackRootGameExecutable();
  TestAmbiguousAndSymlinkRejected();
  TestMalformedXmlRejected();
  TestUtf16AndLargeManifests();
  return g_failures ? 1 : 0;
}
