// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Builds Touchup.dat files shaped as older EA builds' are, for the EA tests (ea_touchup_data, homebrew_runtime_host).

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace playden::ea::test {

// A Lua 5.1 main function, built here the way luac lays it out, then XORed and prefixed as Touchup.dat is. Not EA's
// file: only its shape.
struct Constant {
  enum Type { kNil, kBoolean, kNumber, kString } type;
  std::string text;
};
inline Constant Str(std::string text) { return {Constant::kString, std::move(text)}; }
inline Constant Num() { return {Constant::kNumber, {}}; }

inline constexpr std::uint32_t kLoadK = 1, kGetGlobal = 5, kGetTable = 6, kSetGlobal = 7, kConcat = 21, kJmp = 22,
                               kEq = 23, kCall = 28, kReturn = 30, kMove = 0;
inline std::uint32_t ABx(std::uint32_t op, std::uint32_t a, std::uint32_t bx) { return op | (a << 6) | (bx << 14); }
inline std::uint32_t ABC(std::uint32_t op, std::uint32_t a, std::uint32_t b, std::uint32_t c) {
  return op | (a << 6) | (c << 14) | (b << 23);
}
inline std::uint32_t Jump(int by) { return ABx(kJmp, 0, static_cast<std::uint32_t>(by + 131071)); }

struct Chunk {
  unsigned size_t_bytes = 4;
  std::vector<std::uint32_t> code;
  std::vector<Constant> constants;
  std::vector<Chunk> nested;
};

inline void Put(std::string* out, std::uint64_t value, unsigned bytes) {
  for (unsigned i = 0; i < bytes; ++i) out->push_back(static_cast<char>((value >> (8 * i)) & 0xff));
}
inline void PutString(std::string* out, const std::string& text, unsigned size_t_bytes) {
  Put(out, text.size() + 1, size_t_bytes);
  *out += text;
  out->push_back('\0');
}

// One function, as luac lays it out; the ones in it have debug data, as the files seen do.
inline std::string PlainFunction(const Chunk& chunk, unsigned size_t_bytes, bool debug) {
  std::string out;
  PutString(&out, "=(touchup)", size_t_bytes);
  Put(&out, 0, 4);  // linedefined
  Put(&out, 0, 4);  // lastlinedefined
  out += std::string{0, 0, 2, 2};  // nups, numparams, is_vararg, maxstacksize
  Put(&out, chunk.code.size(), 4);
  for (const auto instruction : chunk.code) Put(&out, instruction, 4);
  Put(&out, chunk.constants.size(), 4);
  for (const auto& constant : chunk.constants) {
    if (constant.type == Constant::kNil) {
      out.push_back(0);
    } else if (constant.type == Constant::kBoolean) {
      out += std::string{1, 1};
    } else if (constant.type == Constant::kNumber) {
      out.push_back(3);
      Put(&out, 0x4045000000000000ull, 8);  // 42.0
    } else {
      out.push_back(4);
      PutString(&out, constant.text, size_t_bytes);
    }
  }
  Put(&out, chunk.nested.size(), 4);
  for (const auto& nested : chunk.nested) out += PlainFunction(nested, size_t_bytes, true);
  Put(&out, debug ? chunk.code.size() : 0, 4);  // line info
  for (std::size_t i = 0; debug && i < chunk.code.size(); ++i) Put(&out, i + 1, 4);
  Put(&out, debug ? 1 : 0, 4);  // locals: name, first and last instruction
  if (debug) {
    PutString(&out, "local", size_t_bytes);
    Put(&out, 0, 4);
    Put(&out, 1, 4);
  }
  Put(&out, debug ? 1 : 0, 4);  // upvalue names
  if (debug) PutString(&out, "upvalue", size_t_bytes);
  return out;
}

inline std::string Plain(const Chunk& chunk) {
  return std::string{0x1b, 'L', 'u', 'a', 0x51, 0, 1, 4, static_cast<char>(chunk.size_t_bytes), 4, 8, 0} +
         PlainFunction(chunk, chunk.size_t_bytes, false);
}

// A function that writes the game folder as `name` under `key`, once for each locale, as Mass Effect 2's does:
//   if LOCALE == locale then inst.SetRegKeyString("HKLM", key, name, "" .. INSTALL_LOCATION .. "", "") end
// Each locale takes kFolderBlock instructions, the call from the fourth on.
inline constexpr std::size_t kFolderBlock = 14;
inline Chunk FolderFunction(const std::string& key, const std::string& name, const std::vector<std::string>& locales) {
  Chunk out;
  out.constants = {Str("LOCALE"), Str("inst"), Str("SetRegKeyString"), Str("HKLM"), Str(key),
                   Str(name),     Str(""),     Str("INSTALL_LOCATION")};
  for (const auto& locale : locales) {
    const auto at = static_cast<std::uint32_t>(out.constants.size());
    out.constants.push_back(Str(locale));
    out.code.insert(out.code.end(),
                    {ABx(kGetGlobal, 0, 0), ABC(kEq, 0, 0, 256 + at), Jump(11), ABx(kGetGlobal, 0, 1),
                     ABC(kGetTable, 0, 0, 256 + 2), ABx(kLoadK, 1, 3), ABx(kLoadK, 2, 4), ABx(kLoadK, 3, 5),
                     ABx(kLoadK, 4, 6), ABx(kGetGlobal, 5, 7), ABx(kLoadK, 6, 6), ABC(kConcat, 4, 4, 6),
                     ABx(kLoadK, 5, 6), ABC(kCall, 0, 6, 1)});
  }
  out.code.push_back(ABx(kReturn, 0, 1 << 9));
  return out;
}

inline std::string File(const std::string& plain, unsigned char key = 0xb4) {
  std::string out = "EAIN";
  for (const char value : plain) out.push_back(static_cast<char>(static_cast<unsigned char>(value) ^ key));
  return out;
}

// A Touchup.dat whose main function sets STUDIO and DEFAULT_TITLE_NAME from string constants, with nested functions.
inline std::string TouchupData(const std::string& studio, const std::string& title, std::vector<Chunk> nested = {}) {
  Chunk chunk;
  chunk.constants = {Str("STUDIO"), Str(studio), Str("DEFAULT_TITLE_NAME"), Str(title)};
  chunk.code = {ABx(kLoadK, 0, 1), ABx(kSetGlobal, 0, 0), ABx(kLoadK, 0, 3), ABx(kSetGlobal, 0, 2),
                ABx(kReturn, 0, 1 << 9)};
  chunk.nested = std::move(nested);
  return File(Plain(chunk));
}

}  // namespace playden::ea::test
