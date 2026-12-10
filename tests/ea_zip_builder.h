// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Builds ZIP files laid out as EA's builds are, for the EA tests (ea_zip, ea_installer).

#include <miniz.h>

#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

namespace playden::ea::test {

inline void Put16(std::string& out, std::uint32_t v) {
  out.push_back(static_cast<char>(v & 0xFF));
  out.push_back(static_cast<char>((v >> 8) & 0xFF));
}
inline void Put32(std::string& out, std::uint32_t v) {
  Put16(out, v & 0xFFFF);
  Put16(out, v >> 16);
}
inline void Put64(std::string& out, std::uint64_t v) {
  Put32(out, static_cast<std::uint32_t>(v));
  Put32(out, static_cast<std::uint32_t>(v >> 32));
}

inline std::string RawDeflate(const std::string& data) {
  std::size_t out_len = 0;
  void* out = tdefl_compress_mem_to_heap(data.data(), data.size(), &out_len, TDEFL_DEFAULT_MAX_PROBES);
  if (!out) std::abort();
  std::string result(static_cast<const char*>(out), out_len);
  mz_free(out);
  return result;
}

struct Item {
  std::string path;
  std::string data;
  bool deflate = false;
};

struct Options {
  bool zip64 = false;
  std::string comment;
  std::string prefix;  // bytes before the first local header (a self-extractor's stub)
  bool utf8_flag = true;  // general purpose bit 11: names are UTF-8
};

// A ZIP the way EA's builds lay one out: local headers and data, the central directory, then the end records.
inline std::string MakeZip(const std::vector<Item>& items, const Options& options = {}) {
  std::string zip = options.prefix;
  std::string central;
  for (const auto& item : items) {
    const std::string stored = item.deflate ? RawDeflate(item.data) : item.data;
    const auto crc = static_cast<std::uint32_t>(mz_crc32(MZ_CRC32_INIT,
        reinterpret_cast<const unsigned char*>(item.data.data()), item.data.size()));
    const std::uint64_t offset = zip.size();
    const std::uint16_t method = item.deflate ? 8 : 0;
    Put32(zip, 0x04034b50);
    Put16(zip, 20);
    Put16(zip, 0);
    Put16(zip, method);
    Put32(zip, 0);
    Put32(zip, crc);
    Put32(zip, static_cast<std::uint32_t>(stored.size()));
    Put32(zip, static_cast<std::uint32_t>(item.data.size()));
    Put16(zip, static_cast<std::uint32_t>(item.path.size()));
    Put16(zip, 4);  // an extra field the reader skips
    zip += item.path;
    Put16(zip, 0xCAFE);
    Put16(zip, 0);
    zip += stored;

    Put32(central, 0x02014b50);
    Put16(central, 45);
    Put16(central, 45);
    Put16(central, options.utf8_flag ? 0x0800 : 0);
    Put16(central, method);
    Put32(central, 0);
    Put32(central, crc);
    Put32(central, options.zip64 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(stored.size()));
    Put32(central, options.zip64 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(item.data.size()));
    Put16(central, static_cast<std::uint32_t>(item.path.size()));
    Put16(central, options.zip64 ? 28 : 0);
    Put16(central, 0);
    Put16(central, 0);
    Put16(central, 0);
    Put32(central, 0);
    Put32(central, options.zip64 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(offset));
    central += item.path;
    if (options.zip64) {
      Put16(central, 0x0001);
      Put16(central, 24);
      Put64(central, item.data.size());
      Put64(central, stored.size());
      Put64(central, offset);
    }
  }
  const std::uint64_t directory_offset = zip.size();
  zip += central;
  if (options.zip64) {
    const std::uint64_t record = zip.size();
    Put32(zip, 0x06064b50);
    Put64(zip, 44);
    Put16(zip, 45);
    Put16(zip, 45);
    Put32(zip, 0);
    Put32(zip, 0);
    Put64(zip, items.size());
    Put64(zip, items.size());
    Put64(zip, central.size());
    Put64(zip, directory_offset);
    Put32(zip, 0x07064b50);
    Put32(zip, 0);
    Put64(zip, record);
    Put32(zip, 1);
  }
  Put32(zip, 0x06054b50);
  Put16(zip, 0);
  Put16(zip, 0);
  Put16(zip, options.zip64 ? 0xFFFF : static_cast<std::uint32_t>(items.size()));
  Put16(zip, options.zip64 ? 0xFFFF : static_cast<std::uint32_t>(items.size()));
  Put32(zip, options.zip64 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(central.size()));
  Put32(zip, options.zip64 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(directory_offset));
  Put16(zip, static_cast<std::uint32_t>(options.comment.size()));
  zip += options.comment;
  return zip;
}

}  // namespace playden::ea::test
