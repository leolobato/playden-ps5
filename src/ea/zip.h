// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// EA's builds: each one is a single ZIP file on EA's CDN (the address downloadUrl answers, ea/api.h), read with HTTP
// range requests: its tail for the central directory's place, the central directory, then each file's local header
// and data. Entries are stored or raw-deflated, and checked by size and CRC-32. ZIP64 is read (EA's builds are
// larger than 4 GiB). Nothing here touches the network or the disk.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace playden::ea {

// The most a ZIP's tail can need: the end-of-central-directory record (22 bytes) with the longest comment
// (65535), and before it the ZIP64 locator (20) and the ZIP64 record (56, extensible data not read).
inline constexpr std::size_t kZipTailBytes = 22 + 65535 + 20 + 56;
// A central directory larger than this is refused (a game of 100,000 files needs about 10 MB).
inline constexpr std::uint64_t kMaxZipDirectoryBytes = 64ull * 1024 * 1024;
// The fixed part of a local file header; its name and extra field follow.
inline constexpr std::size_t kZipLocalHeaderBytes = 30;

struct ZipDirectoryLocation {
  std::uint64_t offset = 0;   // of the central directory's first byte in the file
  std::uint64_t size = 0;     // of the central directory
  std::uint64_t entries = 0;  // as the end record (or the ZIP64 record) counts them
  bool zip64 = false;
};

// Finds the central directory from the file's last `tail.size()` bytes (all of it when the file is smaller than
// kZipTailBytes). The end record is the last one whose comment ends at the file's end. With a ZIP64 locator, its
// record must lie inside the tail. The directory must end where the end records start (no data after it) and fit
// kMaxZipDirectoryBytes. Multi-disk archives are refused.
bool LocateZipDirectory(std::string_view tail, std::uint64_t file_size, ZipDirectoryLocation* location,
                        std::string* reason);

enum class ZipMethod : std::uint16_t { kStored = 0, kDeflate = 8 };

struct ZipEntry {
  std::string path;  // '/' separated, as stored (a folder ends with '/')
  ZipMethod method = ZipMethod::kStored;
  std::uint32_t crc32 = 0;
  std::uint64_t compressed_size = 0;
  std::uint64_t size = 0;
  std::uint64_t local_header_offset = 0;
  bool directory() const { return !path.empty() && path.back() == '/'; }
};

// Reads every entry of the central directory (`directory` is exactly location.size bytes). Refused: a count other
// than the location's, an encrypted entry, a method other than stored or deflate, a stored entry whose sizes differ,
// a path ZipPathAllowed refuses, the same path twice (case ignored, as on Windows), or a local header past the
// directory's start.
bool ParseZipDirectory(std::string_view directory, const ZipDirectoryLocation& location,
                       std::vector<ZipEntry>* entries, std::string* reason);

// Where an entry's data starts, from its local header (at least kZipLocalHeaderBytes; the name and extra field are
// counted from the header, not read). The header's signature is checked, and the data must end before `limit` (the
// central directory's offset).
bool ZipEntryDataOffset(std::string_view local_header, const ZipEntry& entry, std::uint64_t limit,
                        std::uint64_t* data_offset, std::string* reason);

// A relative path of at most 1024 bytes: '/' separators, no empty part (but a folder's trailing '/'), no "." or "..",
// no backslash, drive letter, colon or control character.
bool ZipPathAllowed(std::string_view path);

// One entry's data as it arrives, in pieces of any size: inflated when deflated, then handed to `out`. Finish checks
// that the input and output sizes and the CRC-32 match the entry. The inflated output never passes the entry's size.
class ZipEntryReader {
 public:
  enum class Status { kOk, kCorrupt, kTooLarge, kTruncated, kTrailing, kCrcMismatch, kRefused };
  using Output = std::function<bool(const std::uint8_t* data, std::size_t size)>;

  explicit ZipEntryReader(const ZipEntry& entry);
  ~ZipEntryReader();
  ZipEntryReader(const ZipEntryReader&) = delete;
  ZipEntryReader& operator=(const ZipEntryReader&) = delete;

  Status Feed(const std::uint8_t* data, std::size_t size, const Output& out);
  Status Finish();

  std::uint64_t total_in() const { return total_in_; }
  std::uint64_t total_out() const { return total_out_; }

 private:
  Status Emit(const std::uint8_t* data, std::size_t size, const Output& out);

  struct State;
  std::unique_ptr<State> state_;
  ZipEntry entry_;
  std::uint64_t total_in_ = 0;
  std::uint64_t total_out_ = 0;
  std::uint32_t crc_ = 0;
  bool ended_ = false;
  Status error_ = Status::kOk;
};

const char* ZipEntryStatusName(ZipEntryReader::Status status);

}  // namespace playden::ea
