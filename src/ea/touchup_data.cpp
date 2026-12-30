// SPDX-License-Identifier: GPL-3.0-or-later
#include "ea/touchup_data.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <utility>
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
// Lua 5.1 opcodes: LOADK A Bx (R(A) := Kst(Bx)), GETGLOBAL A Bx (R(A) := Gbl[Kst(Bx)]), GETTABLE A B C
// (R(A) := R(B)[RK(C)]), SETGLOBAL A Bx (Gbl[Kst(Bx)] := R(A)), CONCAT A B C (R(A) := R(B) .. ... .. R(C)),
// CALL A B C (R(A)(R(A+1), ... R(A+B-1)), and those that jump by sBx: JMP, FORLOOP, FORPREP.
constexpr std::uint32_t kLoadK = 1;
constexpr std::uint32_t kGetGlobal = 5;
constexpr std::uint32_t kGetTable = 6;
constexpr std::uint32_t kSetGlobal = 7;
constexpr std::uint32_t kConcat = 21;
constexpr std::uint32_t kJmp = 22;
constexpr std::uint32_t kCall = 28;
constexpr std::uint32_t kForLoop = 31;
constexpr std::uint32_t kForPrep = 32;
constexpr std::uint32_t kConstantOperand = 256;  // RK: a B or C from here on is a constant
constexpr std::int64_t kJumpBias = 131071;       // sBx
// The files seen nest one level, six functions.
constexpr int kMaxDepth = 8;
constexpr int kMaxFunctions = 256;
// A nested function with more constants isn't read: one takes a byte in the file and far more here (EA's largest has
// under a thousand).
constexpr std::size_t kMaxNestedConstants = 65536;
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

char LowerAscii(char ch) { return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch; }
bool SameName(std::string_view a, std::string_view b) {  // as the registry compares names
  return a.size() == b.size() &&
         std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return LowerAscii(x) == LowerAscii(y); });
}

// A function's code and constants.
struct Function {
  std::vector<std::uint32_t> code;
  std::vector<std::optional<std::string>> constants;  // a string's text; nothing for any other type

  const std::string* StringAt(std::uint32_t index) const {
    return index < constants.size() && constants[index] ? &*constants[index] : nullptr;
  }
};

// The chunk's header, and the size of its size_t.
bool ReadHeader(Reader* in, std::size_t* size_t_bytes) {
  for (std::size_t i = 0; i < sizeof(kHeader); ++i) {
    unsigned char byte = 0;
    if (!in->Byte(&byte)) return false;
    if (i == kSizeTAt) {
      if (byte != 4 && byte != 8) return false;
      *size_t_bytes = byte;
    } else if (byte != kHeader[i]) {
      return false;
    }
  }
  return true;
}

// A function up to its constants: its source name, line range, four one-byte counts, then its code and its constants.
// Its nested functions and debug data follow.
bool ReadFunction(Reader* in, std::size_t size_t_bytes, std::size_t max_constants, Function* out) {
  std::string text;
  bool present = false;
  if (!in->String(size_t_bytes, &text, &present) || !in->Skip(4 + 4 + 4)) return false;
  std::uint64_t count = 0;
  if (!in->Unsigned(4, &count) || count > in->Left() / 4) return false;
  out->code.resize(static_cast<std::size_t>(count));
  for (auto& instruction : out->code) {
    std::uint64_t value = 0;
    in->Unsigned(4, &value);
    instruction = static_cast<std::uint32_t>(value);
  }
  // Every constant takes at least its type byte.
  if (!in->Unsigned(4, &count) || count > in->Left() || count > max_constants) return false;
  out->constants.reserve(static_cast<std::size_t>(count));
  for (std::uint64_t i = 0; i < count; ++i) {
    unsigned char type = 0;
    if (!in->Byte(&type)) return false;
    if (type == kNil) {
      out->constants.emplace_back();
    } else if (type == kBoolean) {
      if (!in->Skip(1)) return false;
      out->constants.emplace_back();
    } else if (type == kNumber) {
      if (!in->Skip(8)) return false;
      out->constants.emplace_back();
    } else if (type == kString) {
      if (!in->String(size_t_bytes, &text, &present) || !present) return false;
      out->constants.emplace_back(text);
    } else {
      return false;
    }
  }
  return true;
}

// What a function has after its nested functions: line numbers, local variables and upvalue names.
bool SkipDebugData(Reader* in, std::size_t size_t_bytes) {
  std::string text;
  bool present = false;
  std::uint64_t count = 0;
  if (!in->Unsigned(4, &count) || !in->Skip(count * 4)) return false;
  if (!in->Unsigned(4, &count)) return false;
  for (std::uint64_t i = 0; i < count; ++i)
    if (!in->String(size_t_bytes, &text, &present) || !in->Skip(4 + 4)) return false;
  if (!in->Unsigned(4, &count)) return false;
  for (std::uint64_t i = 0; i < count; ++i)
    if (!in->String(size_t_bytes, &text, &present)) return false;
  return true;
}

// The key the main function's STUDIO and DEFAULT_TITLE_NAME name, or empty.
std::string KeyFrom(const Function& main) {
  std::optional<std::string> studio, title;
  for (std::size_t i = 0; i < main.code.size(); ++i) {
    if ((main.code[i] & 0x3f) != kSetGlobal) continue;
    const auto* name = main.StringAt(main.code[i] >> 14);
    if (!name || (*name != "STUDIO" && *name != "DEFAULT_TITLE_NAME")) continue;
    auto& slot = *name == "STUDIO" ? studio : title;
    if (slot) return {};  // set twice
    // The register it stores must have just been loaded from a string constant.
    const auto reg = (main.code[i] >> 6) & 0xff;
    if (i == 0 || (main.code[i - 1] & 0x3f) != kLoadK || ((main.code[i - 1] >> 6) & 0xff) != reg) return {};
    const auto* value = main.StringAt(main.code[i - 1] >> 14);
    if (!value || !UsableName(*value)) return {};
    slot = *value;
  }
  if (!studio || !title) return {};
  return "SOFTWARE\\" + *studio + "\\" + *title;
}

// Adds to `names` those the function writes the game folder to under `key`: the call shown in touchup_data.h, as luac
// compiles it. A call another instruction jumps into the middle of isn't that call.
void FolderNamesIn(const Function& function, std::string_view key, std::vector<std::string>* names) {
  constexpr std::size_t kLength = 11;
  const auto& code = function.code;
  if (code.size() < kLength) return;
  std::vector<bool> jumped_to(code.size());
  for (std::size_t i = 0; i < code.size(); ++i) {
    const auto op = code[i] & 0x3f;
    if (op != kJmp && op != kForLoop && op != kForPrep) continue;
    const auto target = static_cast<std::int64_t>(i) + 1 + static_cast<std::int64_t>(code[i] >> 14) - kJumpBias;
    if (target >= 0 && target < static_cast<std::int64_t>(code.size())) jumped_to[static_cast<std::size_t>(target)] = true;
  }
  for (std::size_t at = 0; at + kLength <= code.size() && names->size() < kMaxTouchupFolderValues; ++at) {
    const auto* call = &code[at];
    const auto reg = (call[0] >> 6) & 0xff;
    // The string constant an instruction loads (or the global's name) when it is `op` into register reg + offset.
    const auto loads = [&](std::size_t i, std::uint32_t op, std::uint32_t offset) -> const std::string* {
      if ((call[i] & 0x3f) != op || ((call[i] >> 6) & 0xff) != reg + offset) return nullptr;
      return function.StringAt(call[i] >> 14);
    };
    const auto is = [](const std::string* text, std::string_view want) { return text && *text == want; };
    const auto abc = [](std::uint32_t op, std::uint32_t a, std::uint32_t b, std::uint32_t c) {
      return op | (a << 6) | (c << 14) | (b << 23);
    };
    if (!is(loads(0, kGetGlobal, 0), "inst")) continue;
    const auto member = (call[1] >> 14) & 0x1ff;
    if (member < kConstantOperand || call[1] != abc(kGetTable, reg, reg, member) ||
        !is(function.StringAt(member - kConstantOperand), "SetRegKeyString"))
      continue;
    const auto* path = loads(3, kLoadK, 2);
    const auto* name = loads(4, kLoadK, 3);
    if (!is(loads(2, kLoadK, 1), "HKLM") || !path || !SameName(*path, key) || !name ||
        !is(loads(5, kLoadK, 4), "") || !is(loads(6, kGetGlobal, 5), "INSTALL_LOCATION") ||
        !is(loads(7, kLoadK, 6), "") || call[8] != abc(kConcat, reg + 4, reg + 4, reg + 6) ||
        !is(loads(9, kLoadK, 5), "") || call[10] != abc(kCall, reg, 6, 1))
      continue;
    if (std::any_of(jumped_to.begin() + static_cast<std::ptrdiff_t>(at) + 1,
                    jumped_to.begin() + static_cast<std::ptrdiff_t>(at + kLength), [](bool to) { return to; }))
      continue;
    // A name with a quote is one Playden can't write: it would refuse the others with it.
    if (!UsableName(*name) || name->find('"') != std::string::npos || SameName(*name, "Install Dir") || SameName(*name, "Locale") ||
        std::any_of(names->begin(), names->end(), [&](const std::string& had) { return SameName(had, *name); }))
      continue;
    names->push_back(*name);
  }
}

// The nested functions that follow a function's constants. False when they can't be read to their end: the names found
// before that stay. One function is held at a time.
bool ReadNested(Reader* in, std::size_t size_t_bytes, std::string_view key, int depth, int* functions,
                std::vector<std::string>* names) {
  std::uint64_t count = 0;
  if (!in->Unsigned(4, &count)) return false;
  for (std::uint64_t i = 0; i < count; ++i) {
    if (depth >= kMaxDepth || ++*functions > kMaxFunctions) return false;
    {
      Function nested;
      if (!ReadFunction(in, size_t_bytes, kMaxNestedConstants, &nested)) return false;
      FolderNamesIn(nested, key, names);
    }
    if (!ReadNested(in, size_t_bytes, key, depth + 1, functions, names) || !SkipDebugData(in, size_t_bytes)) return false;
  }
  return true;
}

// The key, and with `names` the names the game folder is written to under it.
std::string ReadTouchupData(std::string_view data, std::vector<std::string>* names) {
  if (data.size() > kMaxTouchupDataBytes || data.substr(0, kPrefix.size()) != kPrefix) return {};
  Reader in(data.substr(kPrefix.size()));
  std::size_t size_t_bytes = 0;
  std::string key;
  {
    Function main;
    if (!ReadHeader(&in, &size_t_bytes) || !ReadFunction(&in, size_t_bytes, kMaxTouchupDataBytes, &main)) return {};
    key = KeyFrom(main);
    if (key.empty() || !names) return key;
    FolderNamesIn(main, key, names);
  }
  int functions = 0;
  ReadNested(&in, size_t_bytes, key, 0, &functions, names);
  return key;
}

}  // namespace

std::string TouchupDataKey(std::string_view data) { return ReadTouchupData(data, nullptr); }

TouchupRegistry TouchupDataRegistryFor(std::string_view data, std::string_view locale,
                                       std::string_view windows_folder) {
  TouchupRegistry out;
  std::vector<std::string> names;
  out.key = ReadTouchupData(data, &names);
  if (out.key.empty()) return out;
  std::string folder(windows_folder);
  if (folder.empty() || folder.back() != '\\') folder += '\\';
  out.values.emplace_back("Install Dir", folder);
  if (!locale.empty()) out.values.emplace_back("Locale", std::string(locale));
  for (auto& name : names) out.values.emplace_back(std::move(name), folder);
  return out;
}

}  // namespace playden::ea
