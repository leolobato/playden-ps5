// SPDX-License-Identifier: GPL-3.0-or-later
// A Cloud save's zip unpacked from a file to a file (#1541): stored and deflated entries, and damaged ones refused.
#include "steam/backend/zip_file.h"

#include <miniz.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <unistd.h>

using playden::steam::UnzipFileResult;
using playden::steam::UnzipFirstEntryToFile;

#define CHECK(condition)                                                                 \
  do {                                                                                   \
    if (!(condition)) {                                                                  \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                      \
    }                                                                                    \
  } while (false)

namespace {

std::string Zip(const std::string& packed, std::size_t size, int method, const std::string& comment = {}) {
  std::string zip;
  const auto u16 = [&](std::size_t value) { zip += static_cast<char>(value & 0xff); zip += static_cast<char>((value >> 8) & 0xff); };
  const auto u32 = [&](std::size_t value) { u16(value & 0xffff); u16(value >> 16); };
  u32(0x04034b50); u16(20); u16(0); u16(method); u32(0); u32(0); u32(packed.size()); u32(size); u16(1); u16(0);
  zip += "f" + packed;
  const auto central = zip.size();
  u32(0x02014b50); u16(20); u16(20); u16(0); u16(method); u32(0); u32(0); u32(packed.size()); u32(size);
  u16(1); u16(0); u16(0); u16(0); u16(0); u32(0); u32(0);
  zip += "f";
  const auto length = zip.size() - central;
  u32(0x06054b50); u16(0); u16(0); u16(1); u16(1); u32(length); u32(central); u16(comment.size());
  return zip + comment;
}

std::string Deflate(const std::string& data) {
  size_t size = 0;
  void* packed = tdefl_compress_mem_to_heap(data.data(), data.size(), &size, TDEFL_DEFAULT_MAX_PROBES);
  CHECK(packed != nullptr);
  std::string out(static_cast<const char*>(packed), size);
  mz_free(packed);
  return out;
}

}  // namespace

int main() {
  const auto base = std::filesystem::temp_directory_path() / ("playden-zip-file-" + std::to_string(::getpid()));
  std::filesystem::create_directories(base);
  const auto zip = (base / "in.zip").string(), out = (base / "out").string();
  const auto unzip = [&](const std::string& bytes, std::uint64_t limit, const std::function<bool()>& tick = {}) {
    std::ofstream(zip, std::ios::binary) << bytes;
    return UnzipFirstEntryToFile(zip, out, limit, tick);
  };
  const auto text = [&] {
    std::ifstream file(out, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), {});
  };

  // Larger than the inflate window and the blocks, part repeating and part not.
  std::string save;
  std::uint32_t seed = 7;
  while (save.size() < 5'000'001) {
    seed = seed * 1103515245u + 12345u;
    save += save.size() % 3 ? std::string(200, static_cast<char>(seed >> 16)) : std::to_string(seed);
  }
  const auto packed = Deflate(save);
  CHECK(unzip(Zip(save, save.size(), 0), save.size()) == UnzipFileResult::kOk && text() == save);
  CHECK(unzip(Zip(packed, save.size(), 8), save.size()) == UnzipFileResult::kOk && text() == save);
  CHECK(unzip(Zip(packed, save.size(), 8, "a comment"), save.size()) == UnzipFileResult::kOk && text() == save);
  CHECK(unzip(Zip("", 0, 0), 0) == UnzipFileResult::kOk && text().empty());
  CHECK(unzip(Zip(Deflate(""), 0, 8), 0) == UnzipFileResult::kOk && text().empty());

  CHECK(unzip(Zip(packed, save.size(), 8), save.size() - 1) == UnzipFileResult::kDamaged);       // over the limit
  CHECK(unzip(Zip(packed, save.size() - 1, 8), save.size()) == UnzipFileResult::kDamaged);       // more than it says
  CHECK(unzip(Zip(packed, save.size() + 1, 8), save.size() + 1) == UnzipFileResult::kDamaged);   // less than it says
  CHECK(unzip(Zip(packed.substr(0, packed.size() / 2), save.size(), 8), save.size()) == UnzipFileResult::kDamaged);
  CHECK(unzip(Zip(std::string(1000, '\xff'), 1000, 8), 1000) == UnzipFileResult::kDamaged);
  CHECK(unzip(Zip(packed, save.size(), 9), save.size()) == UnzipFileResult::kDamaged);
  CHECK(unzip(Zip(packed, save.size(), 8).substr(10), save.size()) == UnzipFileResult::kDamaged);
  CHECK(unzip("PK", 10) == UnzipFileResult::kDamaged && unzip("", 10) == UnzipFileResult::kDamaged);

  CHECK(unzip(Zip(packed, save.size(), 8), save.size(), [] { return false; }) == UnzipFileResult::kStopped);
  CHECK(UnzipFirstEntryToFile((base / "none").string(), out, 10) == UnzipFileResult::kStorage);
  std::filesystem::remove_all(base);
  std::puts("steam zip file test passed");
}
