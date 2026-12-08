// experimental_features.cpp - Features a player turns on with a line in features.txt.
// Copyright (c) 2026 Playden contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/experimental_features.h"

#include <cctype>
#include <cstdio>

namespace playden::app {

ExperimentalFeatures DefaultExperimentalFeatures(bool all_on) {
  // Online and GOG are on in every build since 0.12.0-beta.1. 0.11.0, the oldest release a beta updates from and
  // the release a nightly falls back to, reads GOG records and resets games set to Online, so going back stays safe.
  // The publisher pack download is on in every build since 0.12.0-beta.4, the Epic store since 0.13.0. Nightly
  // updates are on in nightlies and dev builds, so a nightly console can choose the Nightly track; a release needs
  // the line.
  ExperimentalFeatures features;
  features.nightly_updates = all_on;
  features.ea_store = all_on;
  features.epic_store = true;
  features.online_steam = true;
  features.gog_store = true;
  features.publisher_pack_download = true;
  return features;
}

ExperimentalFeatures ParseExperimentalFeatures(std::string_view text, ExperimentalFeatures defaults,
                                               std::vector<std::string>* unknown) {
  ExperimentalFeatures features = defaults;
  while (!text.empty()) {
    const auto end = text.find('\n');
    auto line = text.substr(0, end);
    text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
    while (!line.empty() && std::isspace(static_cast<unsigned char>(line.front()))) line.remove_prefix(1);
    while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back()))) line.remove_suffix(1);
    if (line.empty() || line.front() == '#') continue;
    // Retired: community recipes are part of every build. Older files still name it.
    if (line == "community-recipes") continue;
    if (line == "online-steam") features.online_steam = true;
    else if (line == "gog-store") features.gog_store = true;
    else if (line == "epic-store") features.epic_store = true;
    else if (line == "ea-store") features.ea_store = true;
    else if (line == "publisher-pack-download") features.publisher_pack_download = true;
    else if (line == "nightly-updates") features.nightly_updates = true;
    else if (unknown) unknown->emplace_back(line);
  }
  return features;
}

ExperimentalFeatures ReadExperimentalFeatures(const std::string& path, ExperimentalFeatures defaults,
                                              std::vector<std::string>* unknown) {
  FILE* file = std::fopen(path.c_str(), "rb");
  if (!file) return defaults;
  std::string text;
  char chunk[1024];
  for (std::size_t count; text.size() <= kExperimentalFeaturesMaxBytes && (count = std::fread(chunk, 1, sizeof(chunk), file)) > 0;)
    text.append(chunk, count);
  std::fclose(file);
  // A file past the limit is cut at the last line ending before it: a line cut short could name another feature
  // ("epic-store-extra" read as "epic-store").
  if (text.size() > kExperimentalFeaturesMaxBytes) {
    const bool whole = text[kExperimentalFeaturesMaxBytes] == '\n' || text[kExperimentalFeaturesMaxBytes] == '\r';
    text.resize(kExperimentalFeaturesMaxBytes);
    if (!whole) {
      const auto end = text.rfind('\n');
      text.resize(end == std::string::npos ? 0 : end);
    }
  }
  return ParseExperimentalFeatures(text, defaults, unknown);
}

}  // namespace playden::app
