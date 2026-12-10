// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The text of an EA installerdata.xml as UTF-8: EA writes some in UTF-16 (Bejeweled 3, Dead Space 2). Header-only, so
// the runtime's own reader (runtime/ea_installer.h) shares it without linking playden_ea.

#include <cstdint>
#include <string>
#include <string_view>

namespace playden::ea::text {

inline void AppendUtf8(std::string& out, std::uint32_t code) {
  if (code < 0x80) {
    out.push_back(static_cast<char>(code));
  } else if (code < 0x800) {
    out.push_back(static_cast<char>(0xC0 | (code >> 6)));
    out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
  } else if (code < 0x10000) {
    out.push_back(static_cast<char>(0xE0 | (code >> 12)));
    out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xF0 | (code >> 18)));
    out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
  }
}

// UTF-16 (little or big endian, with or without a byte order mark) to UTF-8. False on an odd size or a lone surrogate.
inline bool DecodeUtf16(std::string_view bytes, bool big_endian, std::string* out) {
  if (bytes.size() % 2 != 0) return false;
  out->clear();
  out->reserve(bytes.size() / 2);
  const auto unit = [&](std::size_t at) {
    const auto a = static_cast<unsigned char>(bytes[at]), b = static_cast<unsigned char>(bytes[at + 1]);
    return static_cast<std::uint32_t>(big_endian ? (a << 8) | b : (b << 8) | a);
  };
  for (std::size_t at = 0; at < bytes.size(); at += 2) {
    std::uint32_t code = unit(at);
    if (code >= 0xD800 && code <= 0xDBFF) {
      if (at + 2 >= bytes.size()) return false;
      const auto low = unit(at + 2);
      if (low < 0xDC00 || low > 0xDFFF) return false;
      code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
      at += 2;
    } else if (code >= 0xDC00 && code <= 0xDFFF) {
      return false;
    }
    AppendUtf8(*out, code);
  }
  return true;
}

// The manifest as UTF-8 text (a UTF-8 byte order mark dropped).
inline bool ToUtf8(std::string_view bytes, std::string* text) {
  if (bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFF && static_cast<unsigned char>(bytes[1]) == 0xFE)
    return DecodeUtf16(bytes.substr(2), false, text);
  if (bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFE && static_cast<unsigned char>(bytes[1]) == 0xFF)
    return DecodeUtf16(bytes.substr(2), true, text);
  if (bytes.size() >= 2 && bytes[0] == '<' && bytes[1] == '\0') return DecodeUtf16(bytes, false, text);
  if (bytes.size() >= 2 && bytes[0] == '\0' && bytes[1] == '<') return DecodeUtf16(bytes, true, text);
  if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF &&
      static_cast<unsigned char>(bytes[1]) == 0xBB && static_cast<unsigned char>(bytes[2]) == 0xBF)
    bytes.remove_prefix(3);
  text->assign(bytes);
  return true;
}

}  // namespace playden::ea::text
