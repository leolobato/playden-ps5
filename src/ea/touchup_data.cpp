// SPDX-License-Identifier: GPL-3.0-or-later
#include "ea/touchup_data.h"

#include <cstdint>
#include <optional>
#include <vector>

namespace playden::ea {
namespace {

constexpr std::string_view kPrefix = "EAIN";
constexpr unsigned char kXor = 0xb4;
constexpr std::size_t kMaxNameBytes = 128;
// Lua 5.1's header: signature, version 5.1, official format, little-endian, then the sizes of int, size_t,
// Instruction and lua_Number, and floating-point numbers.
constexpr unsigned char kHeader[] = {0x1b, 'L', 'u', 'a', 0x51, 0, 1, 4, 0 /* size_t */, 4, 8, 0};
constexpr std::size_t kSizeTAt = 8;
// Lua 5.1 opcodes: LOADK A Bx (R(A) := Kst(Bx)) and SETGLOBAL A Bx (Gbl[Kst(Bx)] := R(A)).
constexpr std::uint32_t kLoadK = 1;
constexpr std::uint32_t kSetGlobal = 7;
// Constant types.
constexpr unsigned char kNil = 0;
constexpr unsigned char kBoolean = 1;
constexpr unsigned char kNumber = 3;
constexpr unsigned char kString = 4;

// The chunk, XORed back as it is read, and the offset reached. Every read checks what is left.
class Reader {
 public:
  explicit Reader(std::string_view data) : data_(data) {}

  std::size_t Left() const { return data_.size() - at_; }
  bool Byte(unsigned char* out) {
    if (Left() < 1) return false;
    *out = static_cast<unsigned char>(data_[at_++]) ^ kXor;
    return true;
  }
  bool Skip(std::uint64_t bytes) {
    if (bytes > Left()) return false;
    at_ += static_cast<std::size_t>(bytes);
    return true;
  }
  // A little-endian unsigned number of `size` bytes (4 or 8).
  bool Unsigned(std::size_t size, std::uint64_t* out) {
    if (Left() < size) return false;
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < size; ++i) {
      unsigned char byte = 0;
      Byte(&byte);
      value |= static_cast<std::uint64_t>(byte) << (8 * i);
    }
    *out = value;
    return true;
  }
  // A Lua string: its size (with the closing NUL, 0 for none) then its bytes. `*present` is false for size 0.
  bool String(std::size_t size_t_bytes, std::string* out, bool* present) {
    std::uint64_t size = 0;
    if (!Unsigned(size_t_bytes, &size) || size > Left()) return false;
    out->clear();
    *present = size != 0;
    if (!size) return true;
    out->reserve(static_cast<std::size_t>(size - 1));
    for (std::uint64_t i = 0; i + 1 < size; ++i) {
      unsigned char byte = 0;
      Byte(&byte);
      out->push_back(static_cast<char>(byte));
    }
    unsigned char end = 0;
    return Byte(&end) && end == 0;
  }

 private:
  std::string_view data_;
  std::size_t at_ = 0;
};

bool UsableName(std::string_view name) {
  if (name.empty() || name.size() > kMaxNameBytes) return false;
  for (const char value : name) {
    const auto ch = static_cast<unsigned char>(value);
    if (ch < 0x20 || ch > 0x7e || ch == '\\' || ch == '[' || ch == ']') return false;
  }
  return true;
}

}  // namespace

std::string TouchupDataKey(std::string_view data) {
  if (data.size() > kMaxTouchupDataBytes || data.substr(0, kPrefix.size()) != kPrefix) return {};
  Reader in(data.substr(kPrefix.size()));
  std::size_t size_t_bytes = 0;
  for (std::size_t i = 0; i < sizeof(kHeader); ++i) {
    unsigned char byte = 0;
    if (!in.Byte(&byte)) return {};
    if (i == kSizeTAt) {
      if (byte != 4 && byte != 8) return {};
      size_t_bytes = byte;
    } else if (byte != kHeader[i]) {
      return {};
    }
  }
  // The main function: its source name, line range, four one-byte counts, then its code and its constants. What
  // follows (nested functions, debug data) isn't needed.
  std::string text;
  bool present = false;
  if (!in.String(size_t_bytes, &text, &present) || !in.Skip(4 + 4 + 4)) return {};
  std::uint64_t count = 0;
  if (!in.Unsigned(4, &count) || count > in.Left() / 4) return {};
  std::vector<std::uint32_t> code(static_cast<std::size_t>(count));
  for (auto& instruction : code) {
    std::uint64_t value = 0;
    in.Unsigned(4, &value);
    instruction = static_cast<std::uint32_t>(value);
  }
  // Every constant takes at least its type byte.
  if (!in.Unsigned(4, &count) || count > in.Left()) return {};
  std::vector<std::optional<std::string>> constants;  // a string's text; nothing for any other type
  constants.reserve(static_cast<std::size_t>(count));
  for (std::uint64_t i = 0; i < count; ++i) {
    unsigned char type = 0;
    if (!in.Byte(&type)) return {};
    if (type == kNil) {
      constants.emplace_back();
    } else if (type == kBoolean) {
      if (!in.Skip(1)) return {};
      constants.emplace_back();
    } else if (type == kNumber) {
      if (!in.Skip(8)) return {};
      constants.emplace_back();
    } else if (type == kString) {
      if (!in.String(size_t_bytes, &text, &present) || !present) return {};
      constants.emplace_back(text);
    } else {
      return {};
    }
  }

  const auto string_at = [&](std::uint32_t index) -> const std::string* {
    return index < constants.size() && constants[index] ? &*constants[index] : nullptr;
  };
  std::optional<std::string> studio, title;
  for (std::size_t i = 0; i < code.size(); ++i) {
    const auto op = code[i] & 0x3f;
    if (op != kSetGlobal) continue;
    const auto* name = string_at(code[i] >> 14);
    if (!name || (*name != "STUDIO" && *name != "DEFAULT_TITLE_NAME")) continue;
    auto& slot = *name == "STUDIO" ? studio : title;
    if (slot) return {};  // set twice
    // The register it stores must have just been loaded from a string constant.
    const auto reg = (code[i] >> 6) & 0xff;
    if (i == 0 || (code[i - 1] & 0x3f) != kLoadK || ((code[i - 1] >> 6) & 0xff) != reg) return {};
    const auto* value = string_at(code[i - 1] >> 14);
    if (!value || !UsableName(*value)) return {};
    slot = *value;
  }
  if (!studio || !title) return {};
  return "SOFTWARE\\" + *studio + "\\" + *title;
}

TouchupRegistry TouchupDataRegistryFor(std::string_view data, std::string_view locale,
                                       std::string_view windows_folder) {
  TouchupRegistry out;
  out.key = TouchupDataKey(data);
  if (out.key.empty()) return out;
  std::string folder(windows_folder);
  if (folder.empty() || folder.back() != '\\') folder += '\\';
  out.values.emplace_back("Install Dir", folder);
  if (!locale.empty()) out.values.emplace_back("Locale", std::string(locale));
  return out;
}

}  // namespace playden::ea
