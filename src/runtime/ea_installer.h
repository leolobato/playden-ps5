// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playden::runtime {

// Metadata parsed from an EA game's __Installer/installerdata.xml: content IDs, display title,
// version, and optional relative executable path (using forward slashes).
struct EAInstallerMetadata {
  std::string title;
  std::string version = "1.0.0.0";
  std::vector<std::string> content_ids;
  std::optional<std::string> executable_relative_path;
};

// Parses installerdata.xml bytes into EAInstallerMetadata. Returns false on malformed XML or
// missing content IDs, writing a short explanation to reason when non-null.
bool ParseEAInstallerMetadata(std::string_view xml, EAInstallerMetadata* out, std::string* reason = nullptr);

// Reads __Installer/installerdata.xml (matched without case, refusing symlinks) under install_root.
bool LoadEAInstallerMetadata(const std::string& install_root, EAInstallerMetadata* out, std::string* reason = nullptr);

// Whether install_root holds __Installer/installerdata.xml (matched without case), without reading it.
bool HasEAInstallerData(const std::string& install_root);

// Resolves the game's relative Windows/POSIX executable path (returned with '/' separators and the
// on-disk casing) from metadata or by scanning install_root (refusing symlinks and helper folders).
bool ResolveEAExecutable(const EAInstallerMetadata& metadata, const std::string& install_root,
                         std::string* executable, std::string* reason = nullptr);

}  // namespace playden::runtime
