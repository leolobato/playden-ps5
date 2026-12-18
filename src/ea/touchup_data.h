// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// An older EA build's __Installer/Touchup.dat: the data of the game's installer (Touchup), which names the registry key
// the installer writes when installerdata.xml doesn't (Dead Space 2, Bejeweled 3, Mass Effect 2). The file is "EAIN"
// followed by a Lua 5.1 chunk XORed with 0xb4; its main function sets the globals STUDIO ("EA Games") and
// DEFAULT_TITLE_NAME ("Dead Space 2"), and Touchup writes "Install Dir" and "Locale" under
// HKLM\SOFTWARE\<STUDIO>\<DEFAULT_TITLE_NAME>.
//
// The chunk is read, never run: only its header, its main function's code and its constants, and only a global set
// by LOADK then SETGLOBAL from a string constant counts. Nothing here touches the disk or the network.

#include <cstddef>
#include <string>
#include <string_view>

#include "ea/install_manifest.h"

namespace playden::ea {

// Touchup.dat larger than this is refused (the ones seen are 39 to 60 KB).
inline constexpr std::size_t kMaxTouchupDataBytes = 1024 * 1024;

// The key below HKLM that `data` (Touchup.dat's bytes) names, "SOFTWARE\EA Games\Dead Space 2", or empty when it
// names none: not an EAIN Lua 5.1 chunk Playden can read (little-endian, 4-byte int and instruction, 4- or 8-byte
// size_t, 8-byte numbers), damaged or cut short, a global missing, set twice or set from anything but a string
// constant, or a name that is empty, longer than 128 bytes, or holds a byte outside printable ASCII or a '\', '[' or
// ']'.
std::string TouchupDataKey(std::string_view data);

// What Touchup writes under TouchupDataKey(data), as TouchupRegistryFor does for a key from installerdata.xml:
// "Install Dir" (the game folder as Windows sees it, with a trailing backslash) and "Locale" (when `locale` isn't
// empty). Empty when `data` names no key.
TouchupRegistry TouchupDataRegistryFor(std::string_view data, std::string_view locale,
                                       std::string_view windows_folder);

}  // namespace playden::ea
