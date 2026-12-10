// SPDX-License-Identifier: GPL-3.0-or-later
#include "ea/zip.h"

#include <miniz.h>

#include <climits>
#include <cstring>
#include <set>

namespace playden::ea {
namespace {

constexpr std::uint32_t kEndSignature = 0x06054b50;
constexpr std::uint32_t kZip64LocatorSignature = 0x07064b50;
constexpr std::uint32_t kZip64EndSignature = 0x06064b50;
constexpr std::uint32_t kCentralSignature = 0x02014b50;
constexpr std::uint32_t kLocalSignature = 0x04034b50;
constexpr std::size_t kEndBytes = 22;
constexpr std::size_t kZip64LocatorBytes = 20;
constexpr std::size_t kZip64EndBytes = 56;
constexpr std::size_t kCentralBytes = 46;
constexpr std::size_t kMaxPathBytes = 1024;
constexpr std::size_t kInflateBufferBytes = 64 * 1024;

std::uint16_t Le16(const char* p) {
  const auto* b = reinterpret_cast<const unsigned char*>(p);
  return static_cast<std::uint16_t>(b[0] | (b[1] << 8));
}

std::uint32_t Le32(const char* p) {
  const auto* b = reinterpret_cast<const unsigned char*>(p);
  return static_cast<std::uint32_t>(b[0]) | (static_cast<std::uint32_t>(b[1]) << 8) |
         (static_cast<std::uint32_t>(b[2]) << 16) | (static_cast<std::uint32_t>(b[3]) << 24);
}

std::uint64_t Le64(const char* p) { return Le32(p) | (static_cast<std::uint64_t>(Le32(p + 4)) << 32); }

bool Fail(std::string* reason, const char* why) {
  if (reason) *reason = why;
  return false;
}

std::string LowerAscii(std::string_view text) {
  std::string out(text);
  for (auto& c : out)
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  return out;
}

}  // namespace

bool LocateZipDirectory(std::string_view tail, std::uint64_t file_size, ZipDirectoryLocation* location,
                        std::string* reason) {
  const std::size_t n = tail.size();
  if (n < kEndBytes || n > file_size) return Fail(reason, "zip tail too short");
  const std::uint64_t tail_start = file_size - n;
  // The end record is the last one whose comment reaches exactly the file's end.
  std::size_t end = n;
  for (std::size_t p = n - kEndBytes + 1; p-- > 0;) {
    if (Le32(tail.data() + p) != kEndSignature) continue;
    if (p + kEndBytes + Le16(tail.data() + p + 20) == n) {
      end = p;
      break;
    }
    if (n - p > kEndBytes + 65535) break;
  }
  if (end == n) return Fail(reason, "no zip end record");
  const char* e = tail.data() + end;
  const std::uint16_t disk = Le16(e + 4), directory_disk = Le16(e + 6);
  std::uint64_t entries_on_disk = Le16(e + 8), entries = Le16(e + 10);
  std::uint64_t size = Le32(e + 12), offset = Le32(e + 16);
  std::uint64_t directory_end = tail_start + end;
  bool zip64 = false;
  if (end >= kZip64LocatorBytes && Le32(e - kZip64LocatorBytes) == kZip64LocatorSignature) {
    const char* l = e - kZip64LocatorBytes;
    if (Le32(l + 4) != 0 || Le32(l + 16) != 1) return Fail(reason, "multi-disk zip");
    const std::uint64_t record = Le64(l + 8);
    const std::uint64_t locator_at = tail_start + end - kZip64LocatorBytes;
    if (record < tail_start || record > locator_at || locator_at - record < kZip64EndBytes)
      return Fail(reason, "zip64 end record outside the tail");
    const char* r = tail.data() + (record - tail_start);
    if (Le32(r) != kZip64EndSignature) return Fail(reason, "bad zip64 end record");
    if (Le32(r + 16) != 0 || Le32(r + 20) != 0) return Fail(reason, "multi-disk zip");
    entries_on_disk = Le64(r + 24);
    entries = Le64(r + 32);
    size = Le64(r + 40);
    offset = Le64(r + 48);
    directory_end = record;
    zip64 = true;
  } else {
    if (disk != 0 || directory_disk != 0) return Fail(reason, "multi-disk zip");
    if (entries == 0xFFFF || size == 0xFFFFFFFFu || offset == 0xFFFFFFFFu)
      return Fail(reason, "zip64 values without a zip64 locator");
  }
  if (entries_on_disk != entries) return Fail(reason, "multi-disk zip");
  if (size > kMaxZipDirectoryBytes) return Fail(reason, "zip central directory too large");
  if (offset > directory_end || directory_end - offset != size)
    return Fail(reason, "zip central directory doesn't end at the end record");
  if (entries > size / kCentralBytes) return Fail(reason, "zip entry count larger than the directory");
  location->offset = offset;
  location->size = size;
  location->entries = entries;
  location->zip64 = zip64;
  return true;
}

bool ZipPathAllowed(std::string_view path) {
  if (path.empty() || path.size() > kMaxPathBytes || path.front() == '/') return false;
  std::size_t start = 0;
  while (start < path.size()) {
    std::size_t slash = path.find('/', start);
    if (slash == std::string_view::npos) slash = path.size();
    const auto part = path.substr(start, slash - start);
    if (part.empty() || part == "." || part == "..") return false;
    start = slash + 1;
  }
  for (const char c : path) {
    const auto u = static_cast<unsigned char>(c);
    if (u < 0x20 || u == 0x7f || c == '\\' || c == ':') return false;
  }
  return true;
}

bool ParseZipDirectory(std::string_view directory, const ZipDirectoryLocation& location,
                       std::vector<ZipEntry>* entries, std::string* reason) {
  if (directory.size() != location.size) return Fail(reason, "zip central directory size mismatch");
  std::vector<ZipEntry> out;
  out.reserve(static_cast<std::size_t>(location.entries));
  std::set<std::string> seen;
  std::size_t p = 0;
  while (p < directory.size()) {
    if (directory.size() - p < kCentralBytes) return Fail(reason, "truncated zip central header");
    const char* h = directory.data() + p;
    if (Le32(h) != kCentralSignature) return Fail(reason, "bad zip central header");
    const std::uint16_t flags = Le16(h + 8), method = Le16(h + 10);
    const std::size_t name_bytes = Le16(h + 28), extra_bytes = Le16(h + 30), comment_bytes = Le16(h + 32);
    const std::size_t total = kCentralBytes + name_bytes + extra_bytes + comment_bytes;
    if (directory.size() - p < total) return Fail(reason, "truncated zip central header");
    if (flags & 0x0001) return Fail(reason, "encrypted zip entry");
    if (method != 0 && method != 8) return Fail(reason, "unsupported zip compression method");
    ZipEntry entry;
    entry.method = static_cast<ZipMethod>(method);
    entry.crc32 = Le32(h + 16);
    entry.compressed_size = Le32(h + 20);
    entry.size = Le32(h + 24);
    entry.local_header_offset = Le32(h + 42);
    const std::uint16_t start_disk = Le16(h + 34);
    entry.path.assign(h + kCentralBytes, name_bytes);
    // ZIP64 extra field: the 64-bit values, in this order, for the fields that hold all ones.
    const char* x = h + kCentralBytes + name_bytes;
    std::size_t left = extra_bytes;
    bool need_size = entry.size == 0xFFFFFFFFu, need_compressed = entry.compressed_size == 0xFFFFFFFFu;
    bool need_offset = entry.local_header_offset == 0xFFFFFFFFu, need_disk = start_disk == 0xFFFF;
    while (left >= 4) {
      const std::uint16_t id = Le16(x), bytes = Le16(x + 2);
      if (bytes > left - 4) return Fail(reason, "bad zip extra field");
      if (id == 0x0001) {
        const char* v = x + 4;
        std::size_t vleft = bytes;
        auto take = [&](bool need, std::uint64_t* value) {
          if (!need) return true;
          if (vleft < 8) return false;
          *value = Le64(v);
          v += 8;
          vleft -= 8;
          return true;
        };
        std::uint64_t disk64 = 0;
        if (!take(need_size, &entry.size) || !take(need_compressed, &entry.compressed_size) ||
            !take(need_offset, &entry.local_header_offset))
          return Fail(reason, "short zip64 extra field");
        if (need_disk) {
          if (vleft < 4) return Fail(reason, "short zip64 extra field");
          disk64 = Le32(v);
        }
        if (disk64 != 0) return Fail(reason, "multi-disk zip");
        need_size = need_compressed = need_offset = need_disk = false;
      }
      x += 4 + bytes;
      left -= 4u + bytes;
    }
    if (need_size || need_compressed || need_offset) return Fail(reason, "zip64 values without a zip64 field");
    if (need_disk || (start_disk != 0 && start_disk != 0xFFFF)) return Fail(reason, "multi-disk zip");
    if (!ZipPathAllowed(entry.path)) return Fail(reason, "zip entry path not allowed");
    if (entry.method == ZipMethod::kStored && entry.size != entry.compressed_size)
      return Fail(reason, "stored zip entry with two sizes");
    if (entry.directory() && (entry.size != 0 || entry.compressed_size != 0))
      return Fail(reason, "zip folder entry with data");
    if (entry.local_header_offset >= location.offset ||
        location.offset - entry.local_header_offset < kZipLocalHeaderBytes ||
        location.offset - entry.local_header_offset - kZipLocalHeaderBytes < entry.compressed_size)
      return Fail(reason, "zip entry data past the central directory");
    auto key = LowerAscii(entry.directory() ? std::string_view(entry.path).substr(0, entry.path.size() - 1)
                                            : std::string_view(entry.path));
    if (!seen.insert(std::move(key)).second) return Fail(reason, "zip entry path listed twice");
    out.push_back(std::move(entry));
    p += total;
  }
  if (out.size() != location.entries) return Fail(reason, "zip entry count mismatch");
  *entries = std::move(out);
  return true;
}

bool ZipEntryDataOffset(std::string_view local_header, const ZipEntry& entry, std::uint64_t limit,
                        std::uint64_t* data_offset, std::string* reason) {
  if (local_header.size() < kZipLocalHeaderBytes) return Fail(reason, "truncated zip local header");
  const char* h = local_header.data();
  if (Le32(h) != kLocalSignature) return Fail(reason, "bad zip local header");
  if (Le16(h + 8) != static_cast<std::uint16_t>(entry.method)) return Fail(reason, "zip local header method differs");
  const std::uint64_t start = entry.local_header_offset + kZipLocalHeaderBytes + Le16(h + 26) + Le16(h + 28);
  if (start > limit || limit - start < entry.compressed_size) return Fail(reason, "zip entry data past its limit");
  *data_offset = start;
  return true;
}

struct ZipEntryReader::State {
  mz_stream stream;
  bool open = false;
  std::unique_ptr<std::uint8_t[]> buffer;
};

ZipEntryReader::ZipEntryReader(const ZipEntry& entry) : state_(new State), entry_(entry) {
  crc_ = static_cast<std::uint32_t>(mz_crc32(MZ_CRC32_INIT, nullptr, 0));
  if (entry_.method != ZipMethod::kDeflate) return;
  std::memset(&state_->stream, 0, sizeof(state_->stream));
  state_->buffer.reset(new std::uint8_t[kInflateBufferBytes]);
  // Negative window bits: a raw deflate stream, as ZIP stores it (no zlib header or Adler-32).
  state_->open = mz_inflateInit2(&state_->stream, -MZ_DEFAULT_WINDOW_BITS) == MZ_OK;
  if (!state_->open) error_ = Status::kCorrupt;
}

ZipEntryReader::~ZipEntryReader() {
  if (state_->open) mz_inflateEnd(&state_->stream);
}

ZipEntryReader::Status ZipEntryReader::Emit(const std::uint8_t* data, std::size_t size, const Output& out) {
  if (size == 0) return Status::kOk;
  if (size > entry_.size - total_out_) return error_ = Status::kTooLarge;
  total_out_ += size;
  crc_ = static_cast<std::uint32_t>(mz_crc32(crc_, data, size));
  if (out && !out(data, size)) return error_ = Status::kRefused;
  return Status::kOk;
}

ZipEntryReader::Status ZipEntryReader::Feed(const std::uint8_t* data, std::size_t size, const Output& out) {
  if (error_ != Status::kOk) return error_;
  if (size == 0) return Status::kOk;
  if (size > entry_.compressed_size - total_in_ || ended_) return error_ = Status::kTrailing;
  total_in_ += size;
  if (entry_.method == ZipMethod::kStored) return Emit(data, size, out);
  auto& stream = state_->stream;
  while (size > 0) {
    const std::size_t piece = size < static_cast<std::size_t>(UINT_MAX) ? size : static_cast<std::size_t>(UINT_MAX);
    stream.next_in = data;
    stream.avail_in = static_cast<unsigned int>(piece);
    stream.next_out = state_->buffer.get();
    stream.avail_out = static_cast<unsigned int>(kInflateBufferBytes);
    const int result = mz_inflate(&stream, MZ_SYNC_FLUSH);
    const std::size_t used = piece - stream.avail_in;
    data += used;
    size -= used;
    const std::size_t produced = kInflateBufferBytes - stream.avail_out;
    if (result != MZ_OK && result != MZ_STREAM_END && result != MZ_BUF_ERROR) return error_ = Status::kCorrupt;
    if (const auto status = Emit(state_->buffer.get(), produced, out); status != Status::kOk) return status;
    if (result == MZ_STREAM_END) {
      ended_ = true;
      if (size > 0) return error_ = Status::kTrailing;
      return Status::kOk;
    }
    // A full buffer may leave output in miniz's window: the next pass (or Finish) drains it.
    if (produced == kInflateBufferBytes) continue;
    if (size == 0) return Status::kOk;
    if (used == 0 && produced == 0) return error_ = Status::kCorrupt;
  }
  return Status::kOk;
}

ZipEntryReader::Status ZipEntryReader::Finish() {
  if (error_ != Status::kOk) return error_;
  if (entry_.method == ZipMethod::kDeflate && !ended_) {
    // A stream whose last output filled the buffer may still end with no more input.
    auto& stream = state_->stream;
    for (;;) {
      stream.next_in = nullptr;
      stream.avail_in = 0;
      stream.next_out = state_->buffer.get();
      stream.avail_out = static_cast<unsigned int>(kInflateBufferBytes);
      const int result = mz_inflate(&stream, MZ_SYNC_FLUSH);
      const std::size_t produced = kInflateBufferBytes - stream.avail_out;
      if (result != MZ_OK && result != MZ_STREAM_END && result != MZ_BUF_ERROR) return error_ = Status::kCorrupt;
      if (const auto status = Emit(state_->buffer.get(), produced, {}); status != Status::kOk) return status;
      if (result == MZ_STREAM_END) {
        ended_ = true;
        break;
      }
      if (produced == 0) return error_ = Status::kTruncated;
    }
  }
  if (total_in_ != entry_.compressed_size || total_out_ != entry_.size) return error_ = Status::kTruncated;
  if (crc_ != entry_.crc32) return error_ = Status::kCrcMismatch;
  return Status::kOk;
}

const char* ZipEntryStatusName(ZipEntryReader::Status status) {
  switch (status) {
    case ZipEntryReader::Status::kOk: return "ok";
    case ZipEntryReader::Status::kCorrupt: return "corrupt";
    case ZipEntryReader::Status::kTooLarge: return "too_large";
    case ZipEntryReader::Status::kTruncated: return "truncated";
    case ZipEntryReader::Status::kTrailing: return "trailing";
    case ZipEntryReader::Status::kCrcMismatch: return "crc_mismatch";
    case ZipEntryReader::Status::kRefused: return "refused";
  }
  return "corrupt";
}

}  // namespace playden::ea
