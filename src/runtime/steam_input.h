// steam_input.h - A game's Steam Input action map, for the offline Steam emulator.
// Copyright (c) 2026 Playden contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playden::runtime {

// One action set of a game's Steam Input map, as the offline Steam emulator reads it from
// steam_settings/controller/<name>.txt: one "action=BUTTON[,BUTTON][=mode]" line per action.
struct SteamInputActionSet {
  std::string name;
  std::string text;
};

// Converts a game's Steam Input controller configuration (a "controller_mappings" VDF, as the game ships it for the
// Xbox controller) to the emulator's action sets. Only the action sets' own presets: action layers and mode shifts
// stay out. Empty when the text is not such a configuration or binds nothing.
// Also empty when a stick or trigger action of an action set can't be converted (a mouse mode, for example): a game
// that reads the controller without Steam Input too (Euro Truck Simulator 2) stops seeing it once Steam Input reports
// one, and would lose that stick. `lost_actions`, when set, gets those actions as "<set>/<action>".
// `keep_partial` keeps the action sets anyway, without the lost actions (Game settings › Steam Input = Steam Input).
std::vector<SteamInputActionSet> ConvertSteamInputConfig(std::string_view controller_vdf,
                                                         std::vector<std::string>* lost_actions = nullptr,
                                                         bool keep_partial = false);

// The configuration named by a Steam Input action manifest ("Action Manifest" VDF) for the controller the emulator
// stands in for, relative to the manifest's folder. Xbox first: its button names are the emulator's. Empty: none.
std::string SteamInputConfigPath(std::string_view manifest_vdf);

// The action set that holds the actions a manifest declares and its configuration doesn't bind, so the emulator has a
// handle for them. No game activates it. "_" sorts after letters: the emulator starts on the first set by name.
inline constexpr const char* kSteamInputUnboundSet = "_playden_unbound";

// Finds the game's Steam Input action manifest (steam_input_manifest.vdf, or an action_manifest.vdf that is one, in any
// case) in its install and converts the configuration it names, with every action set and action the manifest declares.
// Empty when the game has none or the map loses a stick or trigger: the emulator then
// reports no Steam Input controller. `keep_partial` as for ConvertSteamInputConfig. `manifest_found`, when set, tells
// whether the install has a manifest at all (it wins over a configuration from Steam, even when it converts to none).
std::vector<SteamInputActionSet> SteamInputActionSets(const std::string& install_root,
                                                      std::vector<std::string>* lost_actions = nullptr,
                                                      bool keep_partial = false, bool* manifest_found = nullptr);

// The configuration the game's developer published on Steam, for a Steam game that ships no manifest (#1500,
// steam/backend/steam_input_config.h), kept beside the game so later starts don't need Steam. Steam is asked again
// after kSteamInputConfigRefreshSeconds (a game update may come with a new configuration), and the kept one stays in
// use when that fails. That Steam lists none is kept too (published_file_id 0), asked again after
// kSteamInputConfigRecheckSeconds.
// "playden-steam-input 1 <published file id> <controller type> <checked, unix seconds>\n" and the configuration's text.
inline constexpr const char* kSteamInputConfigFile = ".playden-steam-input";
inline constexpr std::int64_t kSteamInputConfigRecheckSeconds = 7 * 24 * 60 * 60;
inline constexpr std::int64_t kSteamInputConfigRefreshSeconds = 30 * 24 * 60 * 60;
inline constexpr std::size_t kSteamInputConfigMaxBytes = 1u << 20;
struct SteamInputConfigCache {
  std::uint64_t published_file_id = 0;  // 0: Steam lists none this Playden can use
  std::string controller_type;          // "controller_xboxone"; "-" when none
  std::int64_t checked = 0;
  std::string text;
};
// None when there is no such file, or it is damaged or larger than kSteamInputConfigMaxBytes.
std::optional<SteamInputConfigCache> ReadSteamInputConfigCache(const std::string& install_root);
bool WriteSteamInputConfigCache(const std::string& install_root, const SteamInputConfigCache& cache);
// Whether Steam should be asked (again) at `now`: no cache, or one checked long enough ago (or in the future).
bool SteamInputConfigDue(const std::optional<SteamInputConfigCache>& cache, std::int64_t now);

}  // namespace playden::runtime
