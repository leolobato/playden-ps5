#pragma once

#include "runtime/publisher_pack.h"

#include <string>
#include <string_view>
#include <vector>

namespace playden::runtime {

// Steam games that start through Rockstar Games' or Ubisoft Connect's launcher (the macOS
// PublisherPreparation.publisher rules, after EA's).
struct PublisherDetection {
  bool found = false;
  Publisher publisher = Publisher::kRockstar;
  std::string title_directory;  // the primary folder needing staged files, relative ("" = root)
  // Additional relative folders (e.g. sibling game executables in a multi-game collection) that need
  // the same staged DLL, ini and credential file as title_directory.
  std::vector<std::string> extra_title_directories;
  std::string evidence;         // for logs: what matched, or why a game is not Rockstar's

  std::vector<std::string> AllTitleDirectories() const {
    std::vector<std::string> all;
    all.reserve(1 + extra_title_directories.size());
    all.push_back(title_directory);
    for (const auto& dir : extra_title_directories) all.push_back(dir);
    return all;
  }
};

// install_root: the game folder. launch_targets: the Steam launch entries' executables as
// listed (relative paths with '/' or '\', or publisher URIs such as link2ea://...).
// A game EA's launcher starts (a link2ea:// or steam2ea:// entry, or __Installer/installerdata.xml) is
// not found, whatever else it holds. Rockstar: title.rgl starting with "RGLM", or socialclub.dll /
// socialclub64.dll, in the root or a direct child folder (hidden entries and links skipped, folders in case-insensitive order).
// Ubisoft Connect (when not Rockstar's): one of its SDK loaders (upc_r2_loader64.dll, upc_r2_loader.dll,
// upc_r1_loader.dll, uplay_r1_loader64.dll, uplay_r1_loader.dll, ubiorbitapi_r2_loader.dll) in the root or in the
// folder of a relative launch target, not in other folders; title_directory is then the root.
// Names are compared without case; links are never followed.
PublisherDetection DetectPublisher(const std::string& install_root, const std::vector<std::string>& launch_targets);

// Whether title_directory (below install_root, "" for the root) holds EA's licence check: a Core folder with
// Activation64.dll or Activation.dll, each name matched without case and never through a link. A game with it can't
// start without the EA app, and the EA pack's stand-in reaches it through that DLL.
bool HasEAActivation(const std::string& install_root, const std::string& title_directory);

// Whether a Steam game's store page names the publisher's launcher in its notices (store appdetails
// ext_user_account_notice and drm_notice: "Uplay (Supports Linking to Steam Account)", "Ubisoft Connect launcher ...").
// Ubisoft Connect: "ubisoft" or "uplay", without case. Other publishers: never.
bool StoreNoticesNamePublisher(Publisher publisher, std::string_view account_notice, std::string_view drm_notice);

// Whether a Steam game's store page names Denuvo in its DRM notice (store appdetails drm_notice: "Denuvo
// Anti-Tampering", "Denuvo Anti-tamper"), without case: copy protection that makes its own system calls, which the
// console only lets through with the runtime kit's syscall dispatch (Game settings › DRM system calls).
bool StoreNoticeNamesDenuvo(std::string_view drm_notice);

}  // namespace playden::runtime
