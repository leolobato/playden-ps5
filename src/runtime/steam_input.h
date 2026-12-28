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
// steam_settings/controller/<name>.txt: one "action=BUTTON[,BUTTON][=mode]" line per action, "action=" or
// "action==mode" for one nothing is bound to. A stick's mouse modes take a speed ("=606"), and "=mouse_left" makes a
// button click the mouse.
struct SteamInputActionSet {
  std::string name;
  std::string text;
  // The layout also gives the game Xbox controller input while this set is in use: a button bound to an Xbox button, or
  // a stick or trigger that moves an Xbox controller's. The emulator doesn't pass that on, so the game needs its own XInput for it.
  bool xbox_input = false;
};

// Converts a game's Steam Input controller configuration (a "controller_mappings" VDF, as the game ships it for the
// Xbox controller) to the emulator's action sets, with every action set and action the configuration or the game's
// manifest (`manifest_vdf`, when it has one) declares. Only the action sets' own presets: action layers and mode shifts
// stay out. Empty when the text is not such a configuration or binds nothing.
// Also empty when a stick or trigger of an action set can't be converted (a stick that only moves the pointer, for
// example): a game that reads the controller without Steam Input too (Euro Truck Simulator 2) stops seeing it once Steam
// Input reports one, and would lose that stick. `lost_actions`, when set, gets those actions as "<set>/<action>".
// `keep_partial` keeps the action sets anyway, without the lost actions (Game settings › Steam Input = Steam Input).
std::vector<SteamInputActionSet> ConvertSteamInputConfig(std::string_view controller_vdf,
                                                         std::vector<std::string>* lost_actions = nullptr,
                                                         bool keep_partial = false, std::string_view manifest_vdf = {});

// Whether any of these sets also gives the game Xbox controller input.
bool SteamInputGivesXboxInput(const std::vector<SteamInputActionSet>& sets);

// Whether a stick in these sets moves the mouse, which only the emulator Playden ships can do.
bool SteamInputMovesMouse(const std::vector<SteamInputActionSet>& sets);

// The configuration named by a Steam Input action manifest ("Action Manifest" VDF) for the controller the emulator
// stands in for, relative to the manifest's folder. Xbox first: its button names are the emulator's. Empty: none.
std::string SteamInputConfigPath(std::string_view manifest_vdf);

// Finds the game's Steam Input action manifest in its install and converts the configuration it names. `manifest_path`
// is where Steam says it is (SteamInputConfigCache::manifest_path); without one, or when no manifest is there, the
// install is searched for a file that is one, whatever its name. Only a manifest that names a configuration the install
// has counts, and two different ones count as none (Half-Life 2 holds Portal's too), unless one has the usual name
// steam_input_manifest.vdf. Empty when the game has none or the map loses a stick or trigger: the emulator then reports
// no Steam Input controller. `keep_partial` as for ConvertSteamInputConfig. `manifest_found`, when set, tells whether
// the install has a manifest at all (it wins over a configuration from Steam, even when it converts to none).
std::vector<SteamInputActionSet> SteamInputActionSets(const std::string& install_root,
                                                      std::vector<std::string>* lost_actions = nullptr,
                                                      bool keep_partial = false, bool* manifest_found = nullptr,
                                                      const std::string& manifest_path = {});

// What Steam says about a game's Steam Input layout (steam/backend/steam_input_config.h), kept beside the game so later
// starts don't need Steam: where its manifest is in the install (appinfo config/steaminputmanifestpath), or, for a game
// that ships none, the configuration its developer published on Steam (#1500). Steam is asked again after
// kSteamInputConfigRefreshSeconds (a game update may come with a new layout), and what is kept stays in use when that
// fails. That Steam names neither is kept too, asked again after kSteamInputConfigRecheckSeconds.
// "playden-steam-input 2 <published file id> <controller type> <checked, unix seconds>\n", the manifest's path (empty
// when Steam names none) and "\n", and the configuration's text.
inline constexpr const char* kSteamInputConfigFile = ".playden-steam-input";
inline constexpr std::int64_t kSteamInputConfigRecheckSeconds = 7 * 24 * 60 * 60;
inline constexpr std::int64_t kSteamInputConfigRefreshSeconds = 30 * 24 * 60 * 60;
inline constexpr std::size_t kSteamInputConfigMaxBytes = 1u << 20;
struct SteamInputConfigCache {
  std::uint64_t published_file_id = 0;  // 0: Steam lists none this Playden can use
  std::string controller_type;          // "controller_xboxone"; "-" when none
  std::int64_t checked = 0;
  std::string text;
  std::string manifest_path;   // relative to the install, as Steam writes it; empty when it names none
  bool manifest_asked = true;  // false: written before Playden asked for the path, so Steam is asked again
};
// Whether a path from Steam can be kept: one short line. It is only ever looked up below the install.
bool IsSteamInputManifestPath(std::string_view path);
// None when there is no such file, or it is damaged or larger than kSteamInputConfigMaxBytes.
std::optional<SteamInputConfigCache> ReadSteamInputConfigCache(const std::string& install_root);
bool WriteSteamInputConfigCache(const std::string& install_root, const SteamInputConfigCache& cache);
// Whether Steam should be asked (again) at `now`: no cache, or one checked long enough ago (or in the future).
bool SteamInputConfigDue(const std::optional<SteamInputConfigCache>& cache, std::int64_t now);

}  // namespace playden::runtime
