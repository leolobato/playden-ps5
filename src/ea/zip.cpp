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

bool ValidUtf8(std::string_view text) {
  for (std::size_t i = 0; i < text.size();) {
    const auto c = static_cast<unsigned char>(text[i]);
    std::size_t extra = 0;
    std::uint32_t code = 0;
    if (c < 0x80) {
      ++i;
      continue;
    } else if (c >= 0xC2 && c <= 0xDF) {
      extra = 1, code = c & 0x1F;
    } else if (c >= 0xE0 && c <= 0xEF) {
      extra = 2, code = c & 0x0F;
    } else if (c >= 0xF0 && c <= 0xF4) {
      extra = 3, code = c & 0x07;
    } else {
      return false;
    }
    if (text.size() - i <= extra) return false;
    for (std::size_t k = 1; k <= extra; ++k) {
      const auto next = static_cast<unsigned char>(text[i + k]);
      if ((next & 0xC0) != 0x80) return false;
      code = (code << 6) | (next & 0x3F);
    }
    if ((extra == 2 && (code < 0x800 || (code >= 0xD800 && code <= 0xDFFF))) || (extra == 3 && (code < 0x10000 || code > 0x10FFFF)))
      return false;
    i += extra + 1;
  }
  return true;
}

// IBM code page 437's upper half, the encoding ZIP names have without the UTF-8 flag (bit 11).
constexpr std::uint16_t kCp437[128] = {0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7, 0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE, 0x00EC, 0x00C4, 0x00C5, 0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9, 0x00FF, 0x00D6, 0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0192, 0x00E1, 0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1, 0x00AA, 0x00BA, 0x00BF, 0x2310, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB, 0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556, 0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510, 0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F, 0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567, 0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B, 0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580, 0x03B1, 0x00DF, 0x0393, 0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4, 0x03A6, 0x0398, 0x03A9, 0x03B4, 0x221E, 0x03C6, 0x03B5, 0x2229, 0x2261, 0x00B1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00F7, 0x2248, 0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0};

std::string Cp437ToUtf8(std::string_view text) {
  std::string out;
  out.reserve(text.size() + 8);
  for (const char ch : text) {
    const auto c = static_cast<unsigned char>(ch);
    if (c < 0x80) {
      out.push_back(ch);
      continue;
    }
    const std::uint32_t code = kCp437[c - 0x80];
    if (code < 0x800) {
      out.push_back(static_cast<char>(0xC0 | (code >> 6)));
    } else {
      out.push_back(static_cast<char>(0xE0 | (code >> 12)));
      out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
    }
    out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
  }
  return out;
}

// A name Windows and exFAT refuse: CON, PRN, AUX, NUL, COM1-9 and LPT1-9, with or without an extension.
bool ReservedName(std::string_view part) {
  const auto base = LowerAscii(part.substr(0, part.find('.')));
  if (base == "con" || base == "prn" || base == "aux" || base == "nul") return true;
  return base.size() == 4 && (base.compare(0, 3, "com") == 0 || base.compare(0, 3, "lpt") == 0) && base[3] >= '1' &&
         base[3] <= '9';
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
    // Windows drops a trailing dot or space, so "a." and "a" would be one file; exFAT refuses them.
    if (part.back() == '.' || part.back() == ' ' || ReservedName(part)) return false;
    start = slash + 1;
  }
  for (const char c : path) {
    const auto u = static_cast<unsigned char>(c);
    if (u < 0x20 || u == 0x7f || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' ||
        c == '|')
      return false;
  }
  return ValidUtf8(path);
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
    // Without the UTF-8 flag a name is code page 437 (Bejeweled 3's "Asistencia T\x82cnica.rtf"), but many builds
    // write UTF-8 without the flag (Titanfall 2): a name that is valid UTF-8 is taken as UTF-8.
    if (!(flags & 0x0800) && !ValidUtf8(entry.path)) entry.path = Cp437ToUtf8(entry.path);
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

namespace {

constexpr char kResumeMagic[8] = {'P', 'L', 'D', 'Z', 'R', 'E', 'S', '1'};
constexpr std::size_t kDictBytes = TINFL_LZ_DICT_SIZE;
static_assert((kDictBytes & (kDictBytes - 1)) == 0, "tinfl's window must be a power of two");

void PutLe32(std::string& out, std::uint32_t v) {
  for (int i = 0; i < 4; ++i) out.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}
void PutLe64(std::string& out, std::uint64_t v) {
  PutLe32(out, static_cast<std::uint32_t>(v));
  PutLe32(out, static_cast<std::uint32_t>(v >> 32));
}

std::uint32_t Crc(std::string_view bytes) {
  return static_cast<std::uint32_t>(
      mz_crc32(MZ_CRC32_INIT, reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size()));
}

// What a resume point is bound to: the entry, and the decoder's build.
std::string ResumeKey(const ZipEntry& entry) {
  std::string key(kResumeMagic, sizeof(kResumeMagic));
  key += MZ_VERSION;
  key.push_back('\0');
  PutLe32(key, static_cast<std::uint32_t>(sizeof(tinfl_decompressor)));
  PutLe32(key, static_cast<std::uint32_t>(kDictBytes));
  PutLe32(key, static_cast<std::uint32_t>(entry.method));
  PutLe32(key, entry.crc32);
  PutLe64(key, entry.size);
  PutLe64(key, entry.compressed_size);
  PutLe64(key, entry.local_header_offset);
  PutLe32(key, Crc(entry.path));
  return key;
}

}  // namespace

// A deflated entry's decoder: tinfl with a 32 KiB wrapping window, as mz_inflate drives it, but with the state in
// view so Save can copy it. tinfl_decompressor holds no pointer: its place in the window is an offset.
struct ZipEntryReader::State {
  tinfl_decompressor decomp{};  // zeros: a resume point saves the whole decoder
  std::unique_ptr<std::uint8_t[]> dict;
  std::size_t dict_ofs = 0;
};

ZipEntryReader::ZipEntryReader(const ZipEntry& entry) : state_(new State), entry_(entry) {
  crc_ = static_cast<std::uint32_t>(mz_crc32(MZ_CRC32_INIT, nullptr, 0));
  if (entry_.method != ZipMethod::kDeflate) return;
  tinfl_init(&state_->decomp);
  state_->dict.reset(new std::uint8_t[kDictBytes]());  // zeros: a resume point saves the whole window
}

ZipEntryReader::~ZipEntryReader() = default;

ZipEntryReader::Status ZipEntryReader::Emit(const std::uint8_t* data, std::size_t size, const Output& out) {
  if (size == 0) return Status::kOk;
  if (size > entry_.size - total_out_) return error_ = Status::kTooLarge;
  total_out_ += size;
  crc_ = static_cast<std::uint32_t>(mz_crc32(crc_, data, size));
  if (out && !out(data, size)) return error_ = Status::kRefused;
  return Status::kOk;
}

// Runs tinfl over `size` bytes (none: drains what it holds). `more`: input may follow. Every byte it produces is
// emitted before this returns, unless it fails.
ZipEntryReader::Status ZipEntryReader::Inflate(const std::uint8_t* data, std::size_t size, bool more, const Output& out) {
  auto& st = *state_;
  for (;;) {
    std::size_t in_bytes = size;
    std::size_t out_bytes = kDictBytes - st.dict_ofs;
    // Raw deflate (no zlib header); the window wraps, so no TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF.
    const auto status = tinfl_decompress(&st.decomp, data, &in_bytes, st.dict.get(), st.dict.get() + st.dict_ofs,
                                         &out_bytes, more ? TINFL_FLAG_HAS_MORE_INPUT : 0);
    data += in_bytes;
    size -= in_bytes;
    if (const auto emitted = Emit(st.dict.get() + st.dict_ofs, out_bytes, out); emitted != Status::kOk) return emitted;
    st.dict_ofs = (st.dict_ofs + out_bytes) & (kDictBytes - 1);
    if (status < TINFL_STATUS_DONE) {
      // Out of input with none to come is a cut stream; anything else is damage.
      return error_ = status == TINFL_STATUS_FAILED_CANNOT_MAKE_PROGRESS ? Status::kTruncated : Status::kCorrupt;
    }
    if (status == TINFL_STATUS_DONE) {
      ended_ = true;
      return size > 0 ? error_ = Status::kTrailing : Status::kOk;
    }
    if (status == TINFL_STATUS_NEEDS_MORE_INPUT) {
      if (size == 0) return more ? Status::kOk : error_ = Status::kTruncated;
      if (in_bytes == 0 && out_bytes == 0) return error_ = Status::kCorrupt;
    }
    // TINFL_STATUS_HAS_MORE_OUTPUT: the window's end was reached; carry on from its start.
  }
}

ZipEntryReader::Status ZipEntryReader::Feed(const std::uint8_t* data, std::size_t size, const Output& out) {
  if (error_ != Status::kOk) return error_;
  if (size == 0) return Status::kOk;
  if (size > entry_.compressed_size - total_in_ || ended_) return error_ = Status::kTrailing;
  total_in_ += size;
  if (entry_.method == ZipMethod::kStored) return Emit(data, size, out);
  return Inflate(data, size, true, out);
}

ZipEntryReader::Status ZipEntryReader::Finish() {
  if (error_ != Status::kOk) return error_;
  if (entry_.method == ZipMethod::kDeflate && !ended_) {
    if (const auto status = Inflate(nullptr, 0, false, {}); status != Status::kOk) return status;
    if (!ended_) return error_ = Status::kTruncated;
  }
  if (total_in_ != entry_.compressed_size || total_out_ != entry_.size) return error_ = Status::kTruncated;
  if (crc_ != entry_.crc32) return error_ = Status::kCrcMismatch;
  return Status::kOk;
}

bool ZipEntryReader::Save(ZipResumePoint* point) const {
  if (error_ != Status::kOk || ended_ || total_in_ == 0) return false;
  point->in = total_in_;
  point->out = total_out_;
  point->crc32 = crc_;
  point->decoder.clear();
  if (entry_.method == ZipMethod::kDeflate) {
    const auto& st = *state_;
    point->decoder.reserve(8 + sizeof(st.decomp) + kDictBytes);
    PutLe64(point->decoder, st.dict_ofs);
    point->decoder.append(reinterpret_cast<const char*>(&st.decomp), sizeof(st.decomp));
    point->decoder.append(reinterpret_cast<const char*>(st.dict.get()), kDictBytes);
  }
  return true;
}

bool ZipEntryReader::Restore(const ZipResumePoint& point) {
  if (total_in_ != 0 || error_ != Status::kOk || ended_) return false;
  if (point.in == 0 || point.in >= entry_.compressed_size || point.out > entry_.size) return false;
  if (entry_.method == ZipMethod::kStored) {
    if (point.out != point.in || !point.decoder.empty()) return false;
  } else {
    if (point.decoder.size() != 8 + sizeof(tinfl_decompressor) + kDictBytes) return false;
    const auto dict_ofs = Le64(point.decoder.data());
    if (dict_ofs >= kDictBytes || dict_ofs != (point.out & (kDictBytes - 1))) return false;
    auto& st = *state_;
    st.dict_ofs = static_cast<std::size_t>(dict_ofs);
    std::memcpy(&st.decomp, point.decoder.data() + 8, sizeof(st.decomp));
    std::memcpy(st.dict.get(), point.decoder.data() + 8 + sizeof(st.decomp), kDictBytes);
  }
  total_in_ = point.in;
  total_out_ = point.out;
  crc_ = point.crc32;
  return true;
}

std::string EncodeZipResumePoint(const ZipEntry& entry, const ZipResumePoint& point) {
  std::string bytes = ResumeKey(entry);
  PutLe64(bytes, point.in);
  PutLe64(bytes, point.out);
  PutLe32(bytes, point.crc32);
  PutLe32(bytes, static_cast<std::uint32_t>(point.decoder.size()));
  bytes += point.decoder;
  PutLe32(bytes, Crc(bytes));
  return bytes;
}

bool DecodeZipResumePoint(std::string_view bytes, const ZipEntry& entry, ZipResumePoint* point) {
  const auto key = ResumeKey(entry);
  constexpr std::size_t kFixed = 8 + 8 + 4 + 4;
  if (bytes.size() < key.size() + kFixed + 4) return false;
  if (bytes.substr(0, key.size()) != key) return false;
  const auto body = bytes.substr(0, bytes.size() - 4);
  if (Le32(bytes.data() + bytes.size() - 4) != Crc(body)) return false;
  const char* p = bytes.data() + key.size();
  const std::uint32_t decoder_bytes = Le32(p + 20);
  if (decoder_bytes != body.size() - key.size() - kFixed) return false;
  point->in = Le64(p);
  point->out = Le64(p + 8);
  point->crc32 = Le32(p + 16);
  point->decoder.assign(p + kFixed, decoder_bytes);
  return true;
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
