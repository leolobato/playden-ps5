#include "runtime/publisher_detect.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

namespace fs = std::filesystem;
using namespace playden::runtime;

namespace {
void Write(const fs::path& path, const std::string& bytes) {
  fs::create_directories(path.parent_path());
  std::ofstream(path, std::ios::binary) << bytes;
}
PublisherDetection Detect(const fs::path& root, std::vector<std::string> targets = {"game.exe"}) {
  return DetectPublisher(root.string(), targets);
}
}  // namespace

int main() {
  const auto base = fs::temp_directory_path() / ("playden-detect-" + std::to_string(::getpid()));
  fs::remove_all(base);
  int n = 0;
  const auto fresh = [&] {
    const auto root = base / std::to_string(++n);
    fs::create_directories(root);
    Write(root / "game.exe", "MZ");
    return root;
  };

  // An ordinary game.
  auto root = fresh();
  Write(root / "steam_api64.dll", "MZ");
  CHECK(!Detect(root).found);

  // A game EA's launcher starts (launch URI in any case, or its installer metadata) is EA's, even with
  // Social Club beside it.
  root = fresh();
  Write(root / "socialclub.dll", "MZ");
  CHECK(Detect(root).found && Detect(root).publisher == Publisher::kRockstar);
  auto found = Detect(root, {"LINK2EA://launchgame/123"});
  CHECK(found.found && found.publisher == Publisher::kEA && found.title_directory.empty() &&
        found.evidence.find("EA") != std::string::npos);
  found = Detect(root, {"steam2ea://x"});
  CHECK(found.found && found.publisher == Publisher::kEA);
  Write(root / "__Installer/installerdata.xml", "<DiPManifest/>");
  found = Detect(root);
  CHECK(found.found && found.publisher == Publisher::kEA && found.evidence.find("installerdata.xml") != std::string::npos);

  // Rockstar: title.rgl with its magic, in a child folder; the folder is reported.
  root = fresh();
  Write(root / "GTAIV/title.rgl", "RGLM....");
  found = Detect(root);
  CHECK(found.found && found.publisher == Publisher::kRockstar);
  CHECK(found.title_directory == "GTAIV");
  // Without the magic it doesn't count; Social Club in the root does (any case).
  root = fresh();
  Write(root / "title.rgl", "nope");
  CHECK(!Detect(root).found);
  Write(root / "SocialClub64.DLL", "MZ");
  found = Detect(root);
  CHECK(found.found && found.publisher == Publisher::kRockstar && found.title_directory.empty());
  // Hidden folders and grandchildren are not searched.
  root = fresh();
  Write(root / ".hidden/socialclub.dll", "MZ");
  Write(root / "a/b/socialclub.dll", "MZ");
  CHECK(!Detect(root).found);
  // Child folders in case-insensitive order: "alpha" before "Beta".
  root = fresh();
  Write(root / "Beta/socialclub.dll", "MZ");
  Write(root / "alpha/title.rgl", "RGLM");
  CHECK(Detect(root).title_directory == "alpha");

  // Links are not followed.
  root = fresh();
  Write(base / "elsewhere/socialclub.dll", "MZ");
  fs::create_directory_symlink(base / "elsewhere", root / "linked");
  fs::create_symlink(base / "elsewhere/socialclub.dll", root / "socialclub64.dll");
  CHECK(!Detect(root).found);
  // A launch target that climbs out of the game folder is ignored.
  Write(base / "title.rgl", "RGLM");
  CHECK(!Detect(root, {"../x.exe"}).found);

  // Ubisoft Connect: a loader beside the launch target (Far Cry 3: bin\upc_r1_loader.dll), names and folders matched
  // without case; its files go in the root.
  root = fresh();
  Write(root / "bin/FC3UpdaterSteam.exe", "MZ");
  Write(root / "bin/upc_r1_loader.dll", "MZ");
  found = Detect(root, {"bin\\FC3UpdaterSteam.exe"});
  CHECK(found.found && found.publisher == Publisher::kUbisoft && found.title_directory.empty());
  CHECK(found.evidence == "Ubisoft: bin/upc_r1_loader.dll");
  CHECK(Detect(root, {"BIN/fc3updatersteam.exe"}).publisher == Publisher::kUbisoft);
  CHECK(Detect(root, {"./bin/x.exe"}).found);
  // Not in other folders, nor through a target that climbs out or a publisher URI.
  CHECK(!Detect(root).found);
  CHECK(!Detect(root, {"../bin/x.exe"}).found);
  CHECK(!Detect(root, {"uplay://launch/46/0"}).found);
  CHECK(!Detect(root, {"missing/x.exe"}).found);
  // In the root, any loader of the list, any case.
  for (const char* name : {"upc_r2_loader64.dll", "UPC_R2_LOADER.DLL", "uplay_r1_loader64.dll", "uplay_r1_loader.dll",
                           "ubiorbitapi_r2_loader.dll"}) {
    root = fresh();
    Write(root / name, "MZ");
    found = Detect(root);
    CHECK(found.found && found.publisher == Publisher::kUbisoft);
  }
  // EA wins, then Rockstar.
  found = Detect(root, {"link2ea://x"});
  CHECK(found.found && found.publisher == Publisher::kEA);
  Write(root / "socialclub.dll", "MZ");
  CHECK(Detect(root).publisher == Publisher::kRockstar);
  // EA game whose launcher sits in a subfolder (e.g. Mass Effect LE): title_directory is that subfolder.
  root = fresh();
  Write(root / "__Installer/installerdata.xml",
        "<DiPManifest><contentIDs><contentID>198196</contentID></contentIDs>"
        "<runtime><launcher><filePath>[HKEY_LOCAL_MACHINE\\SOFTWARE\\EA\\Install Dir]Game\\Launcher\\MassEffectLauncher.exe</filePath></launcher></runtime></DiPManifest>");
  Write(root / "Game/Launcher/MassEffectLauncher.exe", "MZ");
  found = Detect(root);
  CHECK(found.found && found.publisher == Publisher::kEA && found.title_directory == "Game/Launcher");
  // A loader folder reached through a link is not used.
  root = fresh();
  Write(base / "ubi/upc_r1_loader.dll", "MZ");
  fs::create_directory_symlink(base / "ubi", root / "bin");
  CHECK(!Detect(root, {"bin/game.exe"}).found);

  // A missing folder is simply not a publisher game.
  CHECK(!Detect(base / "missing").found);

  // A Steam page names Ubisoft Connect in its account notice (Steam's own words, 2026-12), or in its DRM notice.
  CHECK(StoreNoticesNamePublisher(Publisher::kUbisoft, "Uplay (Supports Linking to Steam Account)", ""));
  CHECK(StoreNoticesNamePublisher(Publisher::kUbisoft, "Ubisoft Account (Supports Linking to Steam Account)", ""));
  CHECK(StoreNoticesNamePublisher(Publisher::kUbisoft, "", "Requires UBISOFT CONNECT"));
  CHECK(!StoreNoticesNamePublisher(Publisher::kUbisoft, "EA Account (Supports Linking to Steam Account)",
                                   "Denuvo Anti-tamper<br>5 different PC within a day machine activation limit"));
  CHECK(!StoreNoticesNamePublisher(Publisher::kUbisoft, "", ""));
  CHECK(!StoreNoticesNamePublisher(Publisher::kRockstar, "Uplay (Supports Linking to Steam Account)", ""));

  // Multi-executable EA collections (e.g. Mass Effect Legendary Edition): every subfolder with Core/Activation[64].dll
  // other than the primary title_directory is reported in extra_title_directories (sorted, symlinks skipped).
  {
    const auto g = base / "ea-trilogy";
    Write(g / "__Installer/installerdata.xml",
          "<DiPManifest><contentIDs><contentID>198196</contentID></contentIDs>"
          "<runtime><launcher><filePath>[HKEY_LOCAL_MACHINE\\SOFTWARE\\Test\\Install Dir]Game\\Launcher\\MassEffectLauncher.exe</filePath><trial>0</trial></launcher></runtime></DiPManifest>");
    Write(g / "Game/Launcher/MassEffectLauncher.exe", "MZ");
    Write(g / "Game/Launcher/Core/Activation64.dll", "MZ");
    Write(g / "Game/ME1/Binaries/Win64/Core/Activation64.dll", "MZ");
    Write(g / "Game/ME2/Binaries/Win64/Core/Activation64.dll", "MZ");
    Write(g / "Game/ME3/Binaries/Win64/Core/Activation64.dll", "MZ");
    // A previously staged sibling whose Activation64.dll was removed by an update still stays discoverable for cleanup.
    Write(g / "Game/OldChild/.playden-publisher-stage", "pack=ea\n");
    const auto outside = base / "ea-trilogy-outside";
    Write(outside / "Core/Activation64.dll", "MZ");
    fs::create_directory_symlink(outside, g / "Game/Linked");
    const auto d = DetectPublisher(g.string(), {"link2ea://launchgame/1328670"});
    CHECK(d.found && d.publisher == Publisher::kEA && d.title_directory == "Game/Launcher");
    const std::vector<std::string> expected_extra = {
        "Game/ME1/Binaries/Win64", "Game/ME2/Binaries/Win64", "Game/ME3/Binaries/Win64", "Game/OldChild"};
    CHECK(d.extra_title_directories == expected_extra);
    CHECK(d.AllTitleDirectories().size() == 5 && d.AllTitleDirectories().front() == "Game/Launcher");
  }
  // Single-executable EA game: extra_title_directories is empty.
  {
    const auto g = base / "ea-single";
    Write(g / "__Installer/installerdata.xml",
          "<DiPManifest><contentIDs><contentID>1039093</contentID></contentIDs>"
          "<runtime><launcher><filePath>Titanfall2.exe</filePath><trial>0</trial></launcher></runtime></DiPManifest>");
    Write(g / "Titanfall2.exe", "MZ");
    Write(g / "Core/Activation64.dll", "MZ");
    const auto d = DetectPublisher(g.string(), {"link2ea://launchgame/1237970"});
    CHECK(d.found && d.publisher == Publisher::kEA && d.title_directory.empty());
    CHECK(d.extra_title_directories.empty());
  }

  // EA's licence check: Core/Activation64.dll or Activation.dll in the title folder, names matched without case, never
  // through a link.
  {
    const auto g = base / "ea-activation";
    Write(g / "Bin/CORE/activation.DLL", "MZ");
    Write(g / "Other/Core/readme.txt", "");
    CHECK(HasEAActivation(g.string(), "Bin"));
    CHECK(!HasEAActivation(g.string(), ""));
    CHECK(!HasEAActivation(g.string(), "Other"));
    CHECK(!HasEAActivation(g.string(), "Missing"));
    const auto outside = base / "ea-activation-outside";
    Write(outside / "Core/Activation64.dll", "MZ");
    fs::create_directory_symlink(outside, g / "Linked");
    CHECK(!HasEAActivation(g.string(), "Linked"));
    fs::create_directories(g / "Through");
    fs::create_directory_symlink(outside / "Core", g / "Through/Core");
    CHECK(!HasEAActivation(g.string(), "Through"));
  }

  fs::remove_all(base);
  std::printf("runtime_publisher_detect: ok\n");
  return 0;
}
