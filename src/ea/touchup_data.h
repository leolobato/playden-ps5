// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// An older EA build's __Installer/Touchup.dat: the data of the game's installer (Touchup), which names the registry key
// the installer writes when installerdata.xml doesn't (Dead Space 2, Bejeweled 3, Mass Effect 2). The file is "EAIN"
// followed by a Lua 5.1 chunk XORed with 0xb4; its main function sets the globals STUDIO ("EA Games") and
// DEFAULT_TITLE_NAME ("Dead Space 2"), and Touchup writes "Install Dir" and "Locale" under
// HKLM\SOFTWARE\<STUDIO>\<DEFAULT_TITLE_NAME>. Some games have it write the game folder there under another name too:
// Mass Effect 2's own launcher finds the game through "Path". Those are calls in a nested function, one for each
// language with the same value:
//   if LOCALE == "fr_FR" then
//     inst.SetRegKeyString("HKLM", "SOFTWARE\BioWare\Mass Effect 2", "Path", "" .. INSTALL_LOCATION .. "", "")
//   end
//
// The chunk is read, never run: its functions' code and constants. A global counts only when the main function sets it
// by LOADK then SETGLOBAL from a string constant, and a value only when a function makes exactly the call above. Nothing
// here touches the disk or the network.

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
// empty), then the other names it writes the folder to under that key, whatever language they are for: each once, at
// most kMaxTouchupFolderValues. A name Touchup's own two take, or one TouchupDataKey would refuse, is left out, and
// damage past the main function's constants costs only the names after it. Empty when `data` names no key.
inline constexpr std::size_t kMaxTouchupFolderValues = 16;
TouchupRegistry TouchupDataRegistryFor(std::string_view data, std::string_view locale,
                                       std::string_view windows_folder);

}  // namespace playden::ea
