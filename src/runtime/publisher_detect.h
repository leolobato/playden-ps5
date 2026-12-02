#pragma once

#include "runtime/publisher_pack.h"

#include <string>
#include <vector>

namespace playden::runtime {

// Steam games that start through Rockstar Games' or Ubisoft Connect's launcher (the macOS
// PublisherPreparation.publisher rules, after EA's).
struct PublisherDetection {
  bool found = false;
  Publisher publisher = Publisher::kRockstar;
  std::string title_directory;  // the folder with title.rgl or Social Club, relative ("" = root)
  std::string evidence;         // for logs: what matched, or why a game is not Rockstar's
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

}  // namespace playden::runtime
