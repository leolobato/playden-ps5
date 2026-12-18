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

inline constexpr std::uint32_t kLoadK = 1, kGetGlobal = 5, kSetGlobal = 7, kReturn = 30, kMove = 0;
inline std::uint32_t ABx(std::uint32_t op, std::uint32_t a, std::uint32_t bx) { return op | (a << 6) | (bx << 14); }

struct Chunk {
  unsigned size_t_bytes = 4;
  std::vector<std::uint32_t> code;
  std::vector<Constant> constants;
};

inline void Put(std::string* out, std::uint64_t value, unsigned bytes) {
  for (unsigned i = 0; i < bytes; ++i) out->push_back(static_cast<char>((value >> (8 * i)) & 0xff));
}
inline void PutString(std::string* out, const std::string& text, unsigned size_t_bytes) {
  Put(out, text.size() + 1, size_t_bytes);
  *out += text;
  out->push_back('\0');
}

inline std::string Plain(const Chunk& chunk) {
  std::string out = {0x1b, 'L', 'u', 'a', 0x51, 0, 1, 4, static_cast<char>(chunk.size_t_bytes), 4, 8, 0};
  PutString(&out, "=(touchup)", chunk.size_t_bytes);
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
      PutString(&out, constant.text, chunk.size_t_bytes);
    }
  }
  Put(&out, 0, 4);  // no nested functions
  Put(&out, 0, 4);  // no line info
  Put(&out, 0, 4);  // no locals
  Put(&out, 0, 4);  // no upvalue names
  return out;
}

inline std::string File(const std::string& plain, unsigned char key = 0xb4) {
  std::string out = "EAIN";
  for (const char value : plain) out.push_back(static_cast<char>(static_cast<unsigned char>(value) ^ key));
  return out;
}

// A Touchup.dat whose main function sets STUDIO and DEFAULT_TITLE_NAME from string constants.
inline std::string TouchupData(const std::string& studio, const std::string& title) {
  Chunk chunk;
  chunk.constants = {Str("STUDIO"), Str(studio), Str("DEFAULT_TITLE_NAME"), Str(title)};
  chunk.code = {ABx(kLoadK, 0, 1), ABx(kSetGlobal, 0, 0), ABx(kLoadK, 0, 3), ABx(kSetGlobal, 0, 2),
                ABx(kReturn, 0, 1 << 9)};
  return File(Plain(chunk));
}

}  // namespace playden::ea::test
