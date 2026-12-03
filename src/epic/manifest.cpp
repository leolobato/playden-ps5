// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/manifest.h"

#include "platform/secret.h"
#include "steam/backend/json.h"

#include <cstdio>
#include <cstring>
#include <limits>
#include <unordered_map>

namespace playden::epic {
namespace {

namespace json = steam::json;

constexpr std::uint32_t kBinaryManifestMagic = 0x44BEC00Cu;
constexpr std::size_t kMaxDecompressedManifestBytes = 128 * 1024 * 1024;
constexpr std::uint32_t kMaxManifestCount = 500'000;
constexpr std::uint32_t kMaxFStringChars = 16 * 1024;
constexpr std::uint32_t kMaxChunkWindowBytes = 64 * 1024 * 1024;

bool ValidUtf8(std::string_view text) {
  std::size_t i = 0;
  while (i < text.size()) {
    const auto b0 = static_cast<unsigned char>(text[i]);
    if (b0 < 0x80) {
      ++i;
      continue;
    }
    std::size_t len = 0;
    std::uint32_t cp = 0;
    std::uint32_t min_cp = 0;
    if ((b0 & 0xE0u) == 0xC0u) {
      len = 2;
      cp = b0 & 0x1Fu;
      min_cp = 0x80u;
    } else if ((b0 & 0xF0u) == 0xE0u) {
      len = 3;
      cp = b0 & 0x0Fu;
      min_cp = 0x800u;
    } else if ((b0 & 0xF8u) == 0xF0u) {
      len = 4;
      cp = b0 & 0x07u;
      min_cp = 0x10000u;
    } else {
      return false;
    }
    if (i + len > text.size()) return false;
    for (std::size_t k = 1; k < len; ++k) {
      const auto bk = static_cast<unsigned char>(text[i + k]);
      if ((bk & 0xC0u) != 0x80u) return false;
      cp = (cp << 6) | (bk & 0x3Fu);
    }
    if (cp < min_cp || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) return false;
    i += len;
  }
  return true;
}

void AppendCodePointUtf8(std::string& out, std::uint32_t cp) {
  if (cp < 0x80u) {
    out.push_back(static_cast<char>(cp));
  } else if (cp < 0x800u) {
    out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  } else if (cp < 0x10000u) {
    out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  } else {
    out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  }
}

class BinaryCursor {
 public:
  BinaryCursor(const std::uint8_t* data, std::size_t size) : data_(data), size_(size) {}

  std::size_t offset() const { return offset_; }
  std::size_t size() const { return size_; }
  std::size_t remaining() const { return size_ - offset_; }

  bool Seek(std::size_t pos) {
    if (pos > size_) return false;
    offset_ = pos;
    return true;
  }

  bool ReadBytes(void* out, std::size_t count) {
    if (count > remaining()) return false;
    if (count > 0) std::memcpy(out, data_ + offset_, count);
    offset_ += count;
    return true;
  }

  const std::uint8_t* TakeSpan(std::size_t count) {
    if (count > remaining()) return nullptr;
    const std::uint8_t* ptr = data_ + offset_;
    offset_ += count;
    return ptr;
  }

  bool ReadU8(std::uint8_t* out) { return ReadBytes(out, 1); }

  bool ReadU32(std::uint32_t* out) {
    std::uint8_t b[4];
    if (!ReadBytes(b, 4)) return false;
    *out = std::uint32_t{b[0]} | (std::uint32_t{b[1]} << 8) | (std::uint32_t{b[2]} << 16) | (std::uint32_t{b[3]} << 24);
    return true;
  }

  bool ReadI32(std::int32_t* out) {
    std::uint32_t u = 0;
    if (!ReadU32(&u)) return false;
    *out = static_cast<std::int32_t>(u);
    return true;
  }

  bool ReadU64(std::uint64_t* out) {
    std::uint32_t lo = 0, hi = 0;
    if (!ReadU32(&lo) || !ReadU32(&hi)) return false;
    *out = std::uint64_t{lo} | (std::uint64_t{hi} << 32);
    return true;
  }

  bool ReadI64(std::int64_t* out) {
    std::uint64_t u = 0;
    if (!ReadU64(&u)) return false;
    *out = static_cast<std::int64_t>(u);
    return true;
  }

  bool ReadGuid(Guid* out) {
    return ReadU32(&out->a) && ReadU32(&out->b) && ReadU32(&out->c) && ReadU32(&out->d);
  }

  bool ReadFString(std::string* out) {
    std::int32_t len = 0;
    if (!ReadI32(&len)) return false;
    if (len == 0) {
      out->clear();
      return true;
    }
    if (len > 0) {
      const auto n = static_cast<std::uint32_t>(len);
      if (n > kMaxFStringChars) return false;
      const auto* raw = TakeSpan(n);
      if (!raw) return false;
      std::size_t actual = 0;
      while (actual < n && raw[actual] != 0) ++actual;
      out->assign(reinterpret_cast<const char*>(raw), actual);
      return ValidUtf8(*out);
    }
    if (len == std::numeric_limits<std::int32_t>::min()) return false;
    const auto units = static_cast<std::uint32_t>(-len);
    if (units > kMaxFStringChars || units > remaining() / 2) return false;
    const auto* raw = TakeSpan(static_cast<std::size_t>(units) * 2);
    if (!raw) return false;
    out->clear();
    out->reserve(units);
    for (std::uint32_t i = 0; i < units; ++i) {
      const std::uint16_t u1 = std::uint16_t{raw[i * 2]} | static_cast<std::uint16_t>(std::uint16_t{raw[i * 2 + 1]} << 8);
      if (u1 == 0) break;
      std::uint32_t cp = u1;
      if (u1 >= 0xD800 && u1 <= 0xDBFF) {
        if (i + 1 >= units) return false;
        const std::uint16_t u2 =
            std::uint16_t{raw[(i + 1) * 2]} | static_cast<std::uint16_t>(std::uint16_t{raw[(i + 1) * 2 + 1]} << 8);
        if (u2 < 0xDC00 || u2 > 0xDFFF) return false;
        cp = 0x10000u + ((static_cast<std::uint32_t>(u1 - 0xD800u) << 10) | static_cast<std::uint32_t>(u2 - 0xDC00u));
        ++i;
      } else if (u1 >= 0xDC00 && u1 <= 0xDFFF) {
        return false;
      }
      AppendCodePointUtf8(*out, cp);
    }
    return true;
  }

 private:
  const std::uint8_t* data_ = nullptr;
  std::size_t size_ = 0;
  std::size_t offset_ = 0;
};

struct SectionBounds {
  std::size_t start = 0;
  std::size_t end = 0;
  std::uint8_t version = 0;
};

bool BeginSection(BinaryCursor& r, SectionBounds* s) {
  s->start = r.offset();
  std::uint32_t size = 0;
  if (!r.ReadU32(&size) || size < 5 || size - 4 > r.remaining() + 4) return false;
  if (size > r.size() - s->start) return false;
  s->end = s->start + size;
  return r.ReadU8(&s->version);
}

bool EndSection(BinaryCursor& r, const SectionBounds& s) {
  return r.offset() <= s.end && r.Seek(s.end);
}

ManifestStatus Fail(ManifestStatus status, std::string* reason, const char* msg) {
  if (reason) *reason = msg;
  return status;
}

bool ReadMetaSection(BinaryCursor& r, ManifestMeta* meta) {
  SectionBounds s;
  if (!BeginSection(r, &s)) return false;
  std::uint8_t is_file = 0;
  std::uint32_t prereq_count = 0;
  if (!r.ReadU32(&meta->feature_level) || !r.ReadU8(&is_file) || !r.ReadU32(&meta->app_id) ||
      !r.ReadFString(&meta->app_name) || !r.ReadFString(&meta->build_version) || !r.ReadFString(&meta->launch_exe) ||
      !r.ReadFString(&meta->launch_command) || !r.ReadU32(&prereq_count) || prereq_count > 1024) {
    return false;
  }
  meta->is_file_data = (is_file == 1);
  meta->prereq_ids.resize(prereq_count);
  for (std::uint32_t i = 0; i < prereq_count; ++i) {
    if (!r.ReadFString(&meta->prereq_ids[i])) return false;
  }
  if (!r.ReadFString(&meta->prereq_name) || !r.ReadFString(&meta->prereq_path) || !r.ReadFString(&meta->prereq_args)) {
    return false;
  }
  if (s.version >= 1 && !r.ReadFString(&meta->stored_build_id)) return false;
  if (s.version >= 2 && (!r.ReadFString(&meta->uninstall_action_path) || !r.ReadFString(&meta->uninstall_action_args))) {
    return false;
  }
  return ValidUtf8(meta->app_name) && ValidUtf8(meta->launch_exe) && ValidUtf8(meta->launch_command) &&
         EndSection(r, s);
}

bool ReadChunksSection(BinaryCursor& r, std::uint32_t feature_level, std::vector<ChunkInfo>* chunks) {
  SectionBounds s;
  if (!BeginSection(r, &s)) return false;
  std::uint32_t count = 0;
  if (!r.ReadU32(&count) || count > kMaxManifestCount) return false;
  chunks->assign(count, ChunkInfo{});
  for (std::uint32_t i = 0; i < count; ++i) {
    if (!r.ReadGuid(&(*chunks)[i].guid)) return false;
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    if (!r.ReadU64(&(*chunks)[i].rolling_hash)) return false;
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    if (!r.ReadBytes((*chunks)[i].sha1.data(), 20)) return false;
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    if (!r.ReadU8(&(*chunks)[i].group_number)) return false;
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    if (!r.ReadU32(&(*chunks)[i].window_size) || (*chunks)[i].window_size > kMaxChunkWindowBytes) return false;
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    std::int64_t fsize = 0;
    if (!r.ReadI64(&fsize) || fsize < 0 || static_cast<std::uint64_t>(fsize) > kMaxChunkWindowBytes) return false;
    (*chunks)[i].file_size = static_cast<std::uint64_t>(fsize);
  }
  if (feature_level >= 22) {
    for (std::uint32_t i = 0; i < count; ++i) {
      if (!r.ReadGuid(&(*chunks)[i].secret_guid)) return false;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
      if (!r.ReadU32(&(*chunks)[i].window_size_compressed)) return false;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
      if (!r.ReadBytes((*chunks)[i].encryption_tag.data(), 16)) return false;
    }
  }
  return EndSection(r, s);
}

bool ReadFilesSection(BinaryCursor& r, std::vector<FileEntry>* files) {
  SectionBounds s;
  if (!BeginSection(r, &s)) return false;
  std::uint32_t count = 0;
  if (!r.ReadU32(&count) || count > kMaxManifestCount) return false;
  files->assign(count, FileEntry{});
  for (std::uint32_t i = 0; i < count; ++i) {
    if (!r.ReadFString(&(*files)[i].filename) || !ValidUtf8((*files)[i].filename)) return false;
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    if (!r.ReadFString(&(*files)[i].symlink_target) || !ValidUtf8((*files)[i].symlink_target)) return false;
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    if (!r.ReadBytes((*files)[i].sha1.data(), 20)) return false;
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    if (!r.ReadU8(&(*files)[i].flags)) return false;
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    std::uint32_t tags = 0;
    if (!r.ReadU32(&tags) || tags > 256) return false;
    (*files)[i].install_tags.resize(tags);
    for (std::uint32_t t = 0; t < tags; ++t) {
      if (!r.ReadFString(&(*files)[i].install_tags[t]) || !ValidUtf8((*files)[i].install_tags[t])) return false;
    }
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    std::uint32_t parts = 0;
    if (!r.ReadU32(&parts) || parts > kMaxManifestCount) return false;
    (*files)[i].chunk_parts.reserve(parts);
    std::uint64_t file_offset = 0;
    for (std::uint32_t p = 0; p < parts; ++p) {
      const std::size_t part_start = r.offset();
      std::uint32_t part_size = 0;
      ChunkPart part;
      if (!r.ReadU32(&part_size) || part_size < 28 || part_size > 1024 || part_start + part_size > s.end ||
          !r.ReadGuid(&part.guid) || !r.ReadU32(&part.offset) || !r.ReadU32(&part.size) ||
          !r.Seek(part_start + part_size)) {
        return false;
      }
      if (part.size > std::numeric_limits<std::uint64_t>::max() - file_offset) return false;
      part.file_offset = file_offset;
      file_offset += part.size;
      (*files)[i].chunk_parts.push_back(part);
    }
    (*files)[i].file_size = file_offset;
  }
  return EndSection(r, s);
}

bool ReadCustomFieldsSection(BinaryCursor& r, std::map<std::string, std::string>* fields) {
  if (r.remaining() == 0) return true;
  SectionBounds s;
  if (!BeginSection(r, &s)) return false;
  std::uint32_t count = 0;
  if (!r.ReadU32(&count) || count > 4096) return false;
  std::vector<std::string> keys(count);
  for (std::uint32_t i = 0; i < count; ++i) {
    if (!r.ReadFString(&keys[i])) return false;
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    std::string val;
    if (!r.ReadFString(&val)) return false;
    (*fields)[std::move(keys[i])] = std::move(val);
  }
  return EndSection(r, s);
}

ManifestStatus DecryptEncryptedSection(BinaryCursor& r, const Guid& secret_guid,
                                       const std::array<std::uint8_t, 16>& tag,
                                       const std::map<std::string, std::string>& secrets, ManifestMeta* meta,
                                       std::vector<FileEntry>* files, std::string* reason) {
  SectionBounds s;
  if (!BeginSection(r, &s)) return Fail(ManifestStatus::kMalformed, reason, "encrypted section header");
  std::uint32_t cipher_block_size = 0;
  if (!r.ReadU32(&cipher_block_size) || cipher_block_size > r.remaining()) {
    return Fail(ManifestStatus::kMalformed, reason, "encrypted block size");
  }
  const auto* block_bytes = r.TakeSpan(cipher_block_size);
  if (!block_bytes || !EndSection(r, s)) return Fail(ManifestStatus::kMalformed, reason, "encrypted section bounds");

  BinaryCursor block(block_bytes, cipher_block_size);
  const std::size_t hdr_start = block.offset();
  std::uint32_t hdr_size = 0, hdr_ver = 0, uncompressed = 0, compressed = 0, iv_len = 0, ct_size = 0;
  std::uint8_t stored_as = 0;
  if (!block.ReadU32(&hdr_size) || hdr_size < 21 || hdr_size > cipher_block_size || !block.ReadU32(&hdr_ver) ||
      !block.ReadU8(&stored_as) || !block.ReadU32(&uncompressed) || uncompressed > kMaxDecompressedManifestBytes ||
      !block.ReadU32(&compressed) || !block.ReadU32(&iv_len) || iv_len == 0 || iv_len > 64) {
    return Fail(ManifestStatus::kMalformed, reason, "encrypted inner header");
  }
  const auto* iv = block.TakeSpan(iv_len);
  if (!iv || !block.Seek(hdr_start + hdr_size) || !block.ReadU32(&ct_size)) {
    return Fail(ManifestStatus::kMalformed, reason, "encrypted iv/ciphertext header");
  }
  const auto* ciphertext = block.TakeSpan(ct_size);
  if (!ciphertext) return Fail(ManifestStatus::kMalformed, reason, "encrypted ciphertext truncated");

  const std::string key_id = secret_guid.ToUpperHex();
  const auto it = secrets.find(key_id);
  if (it == secrets.end()) return Fail(ManifestStatus::kMissingKey, reason, "missing manifest decryption key");

  Bytes key;
  if (!HexDecode(it->second, &key)) return Fail(ManifestStatus::kMalformed, reason, "bad manifest key hex");

  Bytes plain;
  const bool ok = AesGcmDecrypt(ciphertext, ct_size, key.data(), key.size(), iv, iv_len, tag.data(), tag.size(), &plain);
  platform::ZeroizeSecret(key);
  if (!ok) return Fail(ManifestStatus::kHashMismatch, reason, "manifest AES-GCM authentication failed");

  if ((stored_as & 0x01u) != 0) {
    Bytes inflated;
    if (!InflateZlibBounded(plain.data(), plain.size(), uncompressed, true, &inflated)) {
      return Fail(ManifestStatus::kMalformed, reason, "encrypted manifest inflate failed");
    }
    plain = std::move(inflated);
  }

  BinaryCursor p(plain.data(), plain.size());
  std::uint32_t prereq_count = 0;
  if (!p.ReadFString(&meta->launch_exe) || !p.ReadFString(&meta->launch_command) || !p.ReadU32(&prereq_count) ||
      prereq_count > 1024) {
    return Fail(ManifestStatus::kMalformed, reason, "decrypted meta strings");
  }
  meta->prereq_ids.resize(prereq_count);
  for (std::uint32_t i = 0; i < prereq_count; ++i) {
    if (!p.ReadFString(&meta->prereq_ids[i])) return Fail(ManifestStatus::kMalformed, reason, "decrypted prereq id");
  }
  if (!p.ReadFString(&meta->prereq_name) || !p.ReadFString(&meta->prereq_path) || !p.ReadFString(&meta->prereq_args) ||
      !p.ReadFString(&meta->uninstall_action_path) || !p.ReadFString(&meta->uninstall_action_args) ||
      !ValidUtf8(meta->launch_exe) || !ValidUtf8(meta->launch_command)) {
    return Fail(ManifestStatus::kMalformed, reason, "decrypted meta fields");
  }
  for (auto& file : *files) {
    if (!p.ReadFString(&file.filename) || !p.ReadFString(&file.symlink_target) || !ValidUtf8(file.filename) ||
        !ValidUtf8(file.symlink_target)) {
      return Fail(ManifestStatus::kMalformed, reason, "decrypted file entry");
    }
  }
  return ManifestStatus::kOk;
}

struct GuidHasher {
  std::size_t operator()(const Guid& g) const noexcept {
    return (static_cast<std::size_t>(g.a) << 32) ^ static_cast<std::size_t>(g.b) ^
           (static_cast<std::size_t>(g.c) << 16) ^ static_cast<std::size_t>(g.d);
  }
};

bool ValidateChunkReferences(const Manifest& m) {
  std::unordered_map<Guid, std::uint32_t, GuidHasher> windows;
  windows.reserve(m.chunks.size());
  for (const auto& c : m.chunks) windows[c.guid] = c.window_size;
  for (const auto& f : m.files) {
    if (f.filename.empty()) return false;
    for (const auto& part : f.chunk_parts) {
      const auto it = windows.find(part.guid);
      if (it == windows.end()) return false;
      if (part.offset > it->second || part.size > it->second - part.offset) return false;
    }
  }
  return true;
}

bool ParseBlobBytes(std::string_view blob, Bytes* out) {
  if ((blob.size() % 3) != 0) return false;
  out->clear();
  out->reserve(blob.size() / 3);
  for (std::size_t i = 0; i < blob.size(); i += 3) {
    if (blob[i] < '0' || blob[i] > '9' || blob[i + 1] < '0' || blob[i + 1] > '9' || blob[i + 2] < '0' ||
        blob[i + 2] > '9') {
      return false;
    }
    const unsigned val =
        static_cast<unsigned>(blob[i] - '0') * 100u + static_cast<unsigned>(blob[i + 1] - '0') * 10u +
        static_cast<unsigned>(blob[i + 2] - '0');
    if (val > 255u) return false;
    out->push_back(static_cast<std::uint8_t>(val));
  }
  return true;
}

bool ParseBlobU64(std::string_view blob, std::uint64_t* out) {
  Bytes bytes;
  if (!ParseBlobBytes(blob, &bytes)) return false;
  std::uint64_t value = 0;
  const std::size_t n = bytes.size() < 8 ? bytes.size() : 8;
  for (std::size_t i = 0; i < n; ++i) value |= std::uint64_t{bytes[i]} << (8 * i);
  for (std::size_t i = 8; i < bytes.size(); ++i) {
    if (bytes[i] != 0) return false;
  }
  *out = value;
  return true;
}

// Direct single-pass RFC 8259 scanner for legacy JSON manifests: avoids DOM allocation and O(N^2) object-key scans
// on games with tens of thousands of chunks.
class JsonScanner {
 public:
  JsonScanner(const char* data, std::size_t size) : data_(data), size_(size) {}

  void SkipWs() {
    while (pos_ < size_) {
      const char c = data_[pos_];
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos_;
      else break;
    }
  }

  bool AtEnd() {
    SkipWs();
    return pos_ == size_;
  }

  char Peek() {
    SkipWs();
    return pos_ < size_ ? data_[pos_] : '\0';
  }

  bool Consume(char expected) {
    SkipWs();
    if (pos_ >= size_ || data_[pos_] != expected) return false;
    ++pos_;
    return true;
  }

  bool ReadBool(bool* out) {
    SkipWs();
    if (size_ - pos_ >= 4 && std::memcmp(data_ + pos_, "true", 4) == 0) {
      pos_ += 4;
      *out = true;
      return true;
    }
    if (size_ - pos_ >= 5 && std::memcmp(data_ + pos_, "false", 5) == 0) {
      pos_ += 5;
      *out = false;
      return true;
    }
    return false;
  }

  bool ReadString(std::string* out) {
    if (!Consume('"')) return false;
    out->clear();
    while (pos_ < size_) {
      const unsigned char b = static_cast<unsigned char>(data_[pos_++]);
      if (b == '"') return ValidUtf8(*out);
      if (b < 0x20) return false;
      if (b != '\\') {
        out->push_back(static_cast<char>(b));
        if (out->size() > kMaxFStringChars * 4) return false;
        continue;
      }
      if (pos_ >= size_) return false;
      const char esc = data_[pos_++];
      switch (esc) {
        case '"': case '\\': case '/': out->push_back(esc); break;
        case 'b': out->push_back('\b'); break;
        case 'f': out->push_back('\f'); break;
        case 'n': out->push_back('\n'); break;
        case 'r': out->push_back('\r'); break;
        case 't': out->push_back('\t'); break;
        case 'u': {
          std::uint32_t u1 = 0;
          if (!ReadHex4(&u1)) return false;
          if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
            if (size_ - pos_ < 2 || data_[pos_] != '\\' || data_[pos_ + 1] != 'u') return false;
            pos_ += 2;
            std::uint32_t u2 = 0;
            if (!ReadHex4(&u2) || u2 < 0xDC00u || u2 > 0xDFFFu) return false;
            u1 = 0x10000u + (((u1 - 0xD800u) << 10) | (u2 - 0xDC00u));
          } else if (u1 >= 0xDC00u && u1 <= 0xDFFFu) {
            return false;
          }
          AppendCodePointUtf8(*out, u1);
          break;
        }
        default: return false;
      }
      if (out->size() > kMaxFStringChars * 4) return false;
    }
    return false;
  }

  bool SkipValue(int depth = 0) {
    if (depth > 24) return false;
    const char c = Peek();
    if (c == '"') {
      std::string ignored;
      return ReadString(&ignored);
    }
    if (c == 't' || c == 'f') {
      bool ignored = false;
      return ReadBool(&ignored);
    }
    if (c == 'n') {
      SkipWs();
      if (size_ - pos_ < 4 || std::memcmp(data_ + pos_, "null", 4) != 0) return false;
      pos_ += 4;
      return true;
    }
    if (c == '[') {
      ++pos_;
      if (Consume(']')) return true;
      for (;;) {
        if (!SkipValue(depth + 1)) return false;
        if (Consume(']')) return true;
        if (!Consume(',')) return false;
      }
    }
    if (c == '{') {
      ++pos_;
      if (Consume('}')) return true;
      for (;;) {
        std::string key;
        if (!ReadString(&key) || !Consume(':') || !SkipValue(depth + 1)) return false;
        if (Consume('}')) return true;
        if (!Consume(',')) return false;
      }
    }
    // Number
    SkipWs();
    const std::size_t start = pos_;
    if (pos_ < size_ && data_[pos_] == '-') ++pos_;
    while (pos_ < size_ && data_[pos_] >= '0' && data_[pos_] <= '9') ++pos_;
    if (pos_ < size_ && data_[pos_] == '.') {
      ++pos_;
      while (pos_ < size_ && data_[pos_] >= '0' && data_[pos_] <= '9') ++pos_;
    }
    if (pos_ < size_ && (data_[pos_] == 'e' || data_[pos_] == 'E')) {
      ++pos_;
      if (pos_ < size_ && (data_[pos_] == '+' || data_[pos_] == '-')) ++pos_;
      while (pos_ < size_ && data_[pos_] >= '0' && data_[pos_] <= '9') ++pos_;
    }
    return pos_ > start;
  }

 private:
  bool ReadHex4(std::uint32_t* out) {
    if (size_ - pos_ < 4) return false;
    std::uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
      const char c = data_[pos_++];
      unsigned d = 0;
      if (c >= '0' && c <= '9') d = static_cast<unsigned>(c - '0');
      else if (c >= 'a' && c <= 'f') d = static_cast<unsigned>(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') d = static_cast<unsigned>(c - 'A' + 10);
      else return false;
      v = (v << 4) | d;
    }
    *out = v;
    return true;
  }

  const char* data_ = nullptr;
  std::size_t size_ = 0;
  std::size_t pos_ = 0;
};

ManifestStatus ParseJsonManifest(const std::uint8_t* data, std::size_t size, Manifest* out, std::string* reason) {
  if (size > kMaxDecompressedManifestBytes) return Fail(ManifestStatus::kMalformed, reason, "JSON manifest too large");
  JsonScanner js(reinterpret_cast<const char*>(data), size);
  if (!js.Consume('{')) return Fail(ManifestStatus::kMalformed, reason, "JSON manifest root");

  Manifest m;
  m.version = 13;
  m.meta.feature_level = 13;

  std::unordered_map<Guid, std::size_t, GuidHasher> chunk_index;
  auto ensure_chunk = [&](const std::string& guid_hex) -> ChunkInfo* {
    Guid g;
    if (!Guid::FromJsonHex(guid_hex, &g)) return nullptr;
    const auto it = chunk_index.find(g);
    if (it != chunk_index.end()) return &m.chunks[it->second];
    if (m.chunks.size() >= kMaxManifestCount) return nullptr;
    ChunkInfo c;
    c.guid = g;
    c.window_size = 1024 * 1024;
    c.group_number = JsonChunkGroupNumber(g);
    chunk_index.emplace(g, m.chunks.size());
    m.chunks.push_back(c);
    return &m.chunks.back();
  };

  auto read_string_array = [&](std::vector<std::string>* vec) -> bool {
    if (!js.Consume('[')) return false;
    if (js.Consume(']')) return true;
    for (;;) {
      std::string s;
      if (!js.ReadString(&s) || vec->size() >= 4096) return false;
      vec->push_back(std::move(s));
      if (js.Consume(']')) return true;
      if (!js.Consume(',')) return false;
    }
  };

  if (!js.Consume('}')) {
    for (;;) {
      std::string key;
      if (!js.ReadString(&key) || !js.Consume(':')) return Fail(ManifestStatus::kMalformed, reason, "JSON root field");

      if (key == "ManifestFileVersion") {
        std::string blob;
        std::uint64_t v = 0;
        if (!js.ReadString(&blob) || !ParseBlobU64(blob, &v) || v > UINT32_MAX) {
          return Fail(ManifestStatus::kMalformed, reason, "JSON ManifestFileVersion");
        }
        m.version = static_cast<std::uint32_t>(v);
        m.meta.feature_level = m.version;
      } else if (key == "bIsFileData") {
        if (!js.ReadBool(&m.meta.is_file_data)) return Fail(ManifestStatus::kMalformed, reason, "JSON bIsFileData");
      } else if (key == "AppID") {
        std::string blob;
        std::uint64_t v = 0;
        if (!js.ReadString(&blob) || !ParseBlobU64(blob, &v)) return Fail(ManifestStatus::kMalformed, reason, "JSON AppID");
        m.meta.app_id = static_cast<std::uint32_t>(v);
      } else if (key == "AppNameString") {
        if (!js.ReadString(&m.meta.app_name)) return Fail(ManifestStatus::kMalformed, reason, "JSON AppNameString");
      } else if (key == "BuildVersionString") {
        if (!js.ReadString(&m.meta.build_version)) return Fail(ManifestStatus::kMalformed, reason, "JSON BuildVersion");
      } else if (key == "LaunchExeString") {
        if (!js.ReadString(&m.meta.launch_exe)) return Fail(ManifestStatus::kMalformed, reason, "JSON LaunchExeString");
      } else if (key == "LaunchCommand") {
        if (!js.ReadString(&m.meta.launch_command)) return Fail(ManifestStatus::kMalformed, reason, "JSON LaunchCommand");
      } else if (key == "PrereqName") {
        if (!js.ReadString(&m.meta.prereq_name)) return Fail(ManifestStatus::kMalformed, reason, "JSON PrereqName");
      } else if (key == "PrereqPath") {
        if (!js.ReadString(&m.meta.prereq_path)) return Fail(ManifestStatus::kMalformed, reason, "JSON PrereqPath");
      } else if (key == "PrereqArgs") {
        if (!js.ReadString(&m.meta.prereq_args)) return Fail(ManifestStatus::kMalformed, reason, "JSON PrereqArgs");
      } else if (key == "PrereqIds") {
        if (!read_string_array(&m.meta.prereq_ids)) return Fail(ManifestStatus::kMalformed, reason, "JSON PrereqIds");
      } else if (key == "ChunkFilesizeList" || key == "ChunkWindowSizeList" || key == "ChunkHashList" ||
                 key == "ChunkShaList" || key == "DataGroupList") {
        if (!js.Consume('{')) return Fail(ManifestStatus::kMalformed, reason, "JSON chunk map");
        if (!js.Consume('}')) {
          for (;;) {
            std::string ghex, val;
            if (!js.ReadString(&ghex) || !js.Consume(':') || !js.ReadString(&val)) {
              return Fail(ManifestStatus::kMalformed, reason, "JSON chunk map entry");
            }
            ChunkInfo* c = ensure_chunk(ghex);
            if (!c) return Fail(ManifestStatus::kMalformed, reason, "JSON chunk GUID");
            if (key == "ChunkFilesizeList") {
              std::uint64_t fsize = 0;
              if (!ParseBlobU64(val, &fsize) || fsize > kMaxChunkWindowBytes) {
                return Fail(ManifestStatus::kMalformed, reason, "JSON chunk filesize");
              }
              c->file_size = fsize;
            } else if (key == "ChunkWindowSizeList") {
              std::uint64_t wsize = 0;
              if (!ParseBlobU64(val, &wsize) || wsize == 0 || wsize > kMaxChunkWindowBytes) {
                return Fail(ManifestStatus::kMalformed, reason, "JSON chunk windowsize");
              }
              c->window_size = static_cast<std::uint32_t>(wsize);
            } else if (key == "ChunkHashList") {
              if (!ParseBlobU64(val, &c->rolling_hash)) {
                return Fail(ManifestStatus::kMalformed, reason, "JSON chunk hash");
              }
            } else if (key == "ChunkShaList") {
              Bytes digest;
              if (!HexDecode(val, &digest) || digest.size() != 20) {
                return Fail(ManifestStatus::kMalformed, reason, "JSON chunk sha1");
              }
              std::memcpy(c->sha1.data(), digest.data(), 20);
            } else {
              std::uint64_t grp = 0;
              if (!ParseBlobU64(val, &grp) || grp > 255) {
                return Fail(ManifestStatus::kMalformed, reason, "JSON chunk group");
              }
              c->group_number = static_cast<std::uint8_t>(grp);
            }
            if (js.Consume('}')) break;
            if (!js.Consume(',')) return Fail(ManifestStatus::kMalformed, reason, "JSON chunk map comma");
          }
        }
      } else if (key == "FileManifestList") {
        if (!js.Consume('[')) return Fail(ManifestStatus::kMalformed, reason, "JSON FileManifestList");
        if (!js.Consume(']')) {
          for (;;) {
            if (!js.Consume('{') || m.files.size() >= kMaxManifestCount) {
              return Fail(ManifestStatus::kMalformed, reason, "JSON file object");
            }
            FileEntry fe;
            bool has_hash = false;
            if (!js.Consume('}')) {
              for (;;) {
                std::string fkey;
                if (!js.ReadString(&fkey) || !js.Consume(':')) {
                  return Fail(ManifestStatus::kMalformed, reason, "JSON file field");
                }
                if (fkey == "Filename") {
                  if (!js.ReadString(&fe.filename)) return Fail(ManifestStatus::kMalformed, reason, "JSON Filename");
                } else if (fkey == "FileHash") {
                  std::string blob;
                  Bytes fhash;
                  if (!js.ReadString(&blob) || !ParseBlobBytes(blob, &fhash) || fhash.size() != 20) {
                    return Fail(ManifestStatus::kMalformed, reason, "JSON FileHash");
                  }
                  std::memcpy(fe.sha1.data(), fhash.data(), 20);
                  has_hash = true;
                } else if (fkey == "bIsReadOnly") {
                  bool b = false;
                  if (!js.ReadBool(&b)) return Fail(ManifestStatus::kMalformed, reason, "JSON bIsReadOnly");
                  if (b) fe.flags |= 0x01u;
                } else if (fkey == "bIsCompressed") {
                  bool b = false;
                  if (!js.ReadBool(&b)) return Fail(ManifestStatus::kMalformed, reason, "JSON bIsCompressed");
                  if (b) fe.flags |= 0x02u;
                } else if (fkey == "bIsUnixExecutable") {
                  bool b = false;
                  if (!js.ReadBool(&b)) return Fail(ManifestStatus::kMalformed, reason, "JSON bIsUnixExecutable");
                  if (b) fe.flags |= 0x04u;
                } else if (fkey == "InstallTags") {
                  if (!read_string_array(&fe.install_tags)) {
                    return Fail(ManifestStatus::kMalformed, reason, "JSON InstallTags");
                  }
                } else if (fkey == "FileChunkParts") {
                  if (!js.Consume('[')) return Fail(ManifestStatus::kMalformed, reason, "JSON FileChunkParts");
                  std::uint64_t file_offset = 0;
                  if (!js.Consume(']')) {
                    for (;;) {
                      if (!js.Consume('{') || fe.chunk_parts.size() >= kMaxManifestCount) {
                        return Fail(ManifestStatus::kMalformed, reason, "JSON part object");
                      }
                      ChunkPart cp;
                      bool has_guid = false, has_off = false, has_sz = false;
                      if (!js.Consume('}')) {
                        for (;;) {
                          std::string pkey, pval;
                          if (!js.ReadString(&pkey) || !js.Consume(':')) {
                            return Fail(ManifestStatus::kMalformed, reason, "JSON part field");
                          }
                          if (pkey == "Guid") {
                            if (!js.ReadString(&pval) || !Guid::FromJsonHex(pval, &cp.guid)) {
                              return Fail(ManifestStatus::kMalformed, reason, "JSON part Guid");
                            }
                            has_guid = true;
                          } else if (pkey == "Offset") {
                            std::uint64_t off64 = 0;
                            if (!js.ReadString(&pval) || !ParseBlobU64(pval, &off64) || off64 > UINT32_MAX) {
                              return Fail(ManifestStatus::kMalformed, reason, "JSON part Offset");
                            }
                            cp.offset = static_cast<std::uint32_t>(off64);
                            has_off = true;
                          } else if (pkey == "Size") {
                            std::uint64_t sz64 = 0;
                            if (!js.ReadString(&pval) || !ParseBlobU64(pval, &sz64) || sz64 > UINT32_MAX) {
                              return Fail(ManifestStatus::kMalformed, reason, "JSON part Size");
                            }
                            cp.size = static_cast<std::uint32_t>(sz64);
                            has_sz = true;
                          } else if (!js.SkipValue()) {
                            return Fail(ManifestStatus::kMalformed, reason, "JSON part skip");
                          }
                          if (js.Consume('}')) break;
                          if (!js.Consume(',')) return Fail(ManifestStatus::kMalformed, reason, "JSON part comma");
                        }
                      }
                      if (!has_guid || !has_off || !has_sz ||
                          cp.size > std::numeric_limits<std::uint64_t>::max() - file_offset) {
                        return Fail(ManifestStatus::kMalformed, reason, "JSON part incomplete");
                      }
                      cp.file_offset = file_offset;
                      file_offset += cp.size;
                      fe.chunk_parts.push_back(cp);
                      if (js.Consume(']')) break;
                      if (!js.Consume(',')) return Fail(ManifestStatus::kMalformed, reason, "JSON parts comma");
                    }
                  }
                  fe.file_size = file_offset;
                } else if (!js.SkipValue()) {
                  return Fail(ManifestStatus::kMalformed, reason, "JSON file skip");
                }
                if (js.Consume('}')) break;
                if (!js.Consume(',')) return Fail(ManifestStatus::kMalformed, reason, "JSON file comma");
              }
            }
            if (fe.filename.empty() || !has_hash) return Fail(ManifestStatus::kMalformed, reason, "JSON file missing fields");
            m.files.push_back(std::move(fe));
            if (js.Consume(']')) break;
            if (!js.Consume(',')) return Fail(ManifestStatus::kMalformed, reason, "JSON files comma");
          }
        }
      } else if (key == "CustomFields") {
        if (!js.Consume('{')) return Fail(ManifestStatus::kMalformed, reason, "JSON CustomFields");
        if (!js.Consume('}')) {
          for (;;) {
            std::string ck, cv;
            if (!js.ReadString(&ck) || !js.Consume(':') || !js.ReadString(&cv) || m.custom_fields.size() >= 4096) {
              return Fail(ManifestStatus::kMalformed, reason, "JSON CustomField entry");
            }
            m.custom_fields.emplace(std::move(ck), std::move(cv));
            if (js.Consume('}')) break;
            if (!js.Consume(',')) return Fail(ManifestStatus::kMalformed, reason, "JSON CustomField comma");
          }
        }
      } else if (!js.SkipValue()) {
        return Fail(ManifestStatus::kMalformed, reason, "JSON unknown field");
      }

      if (js.Consume('}')) break;
      if (!js.Consume(',')) return Fail(ManifestStatus::kMalformed, reason, "JSON root comma");
    }
  }
  if (!js.AtEnd()) return Fail(ManifestStatus::kMalformed, reason, "JSON trailing bytes");
  if (!ValidateChunkReferences(m)) return Fail(ManifestStatus::kMalformed, reason, "JSON chunk reference out of bounds");
  *out = std::move(m);
  return ManifestStatus::kOk;
}

}  // namespace

std::string Guid::ToUpperHex() const {
  char buf[33];
  std::snprintf(buf, sizeof(buf), "%08X%08X%08X%08X", a, b, c, d);
  return std::string(buf, 32);
}

std::array<std::uint8_t, 16> Guid::LittleEndianBytes() const {
  std::array<std::uint8_t, 16> out{};
  const std::uint32_t words[4] = {a, b, c, d};
  for (int i = 0; i < 4; ++i) {
    out[i * 4 + 0] = static_cast<std::uint8_t>(words[i]);
    out[i * 4 + 1] = static_cast<std::uint8_t>(words[i] >> 8);
    out[i * 4 + 2] = static_cast<std::uint8_t>(words[i] >> 16);
    out[i * 4 + 3] = static_cast<std::uint8_t>(words[i] >> 24);
  }
  return out;
}

bool Guid::FromJsonHex(std::string_view hex, Guid* out) {
  Bytes bytes;
  if (!out || hex.size() != 32 || !HexDecode(hex, &bytes) || bytes.size() != 16) return false;
  auto word = [&](std::size_t off) {
    return (std::uint32_t{bytes[off]} << 24) | (std::uint32_t{bytes[off + 1]} << 16) |
           (std::uint32_t{bytes[off + 2]} << 8) | std::uint32_t{bytes[off + 3]};
  };
  out->a = word(0);
  out->b = word(4);
  out->c = word(8);
  out->d = word(12);
  return true;
}

std::string ManifestMeta::BuildId() const {
  if (!stored_build_id.empty()) return stored_build_id;
  Sha1 sha;
  const std::uint8_t id_le[4] = {
      static_cast<std::uint8_t>(app_id),
      static_cast<std::uint8_t>(app_id >> 8),
      static_cast<std::uint8_t>(app_id >> 16),
      static_cast<std::uint8_t>(app_id >> 24),
  };
  sha.Update(id_le, 4);
  sha.Update(app_name.data(), app_name.size());
  sha.Update(build_version.data(), build_version.size());
  sha.Update(launch_exe.data(), launch_exe.size());
  sha.Update(launch_command.data(), launch_command.size());
  const auto digest = sha.FinalBytes();
  return Base64UrlEncode(digest.data(), digest.size());
}

std::uint8_t JsonChunkGroupNumber(const Guid& guid) {
  const auto le = guid.LittleEndianBytes();
  return static_cast<std::uint8_t>(Crc32(le.data(), le.size()) % 100u);
}

std::string ChunkRelativePath(const ChunkInfo& chunk, std::uint32_t feature_level) {
  const char* dir = feature_level >= 22   ? "ChunksV5"
                    : feature_level >= 15 ? "ChunksV4"
                    : feature_level >= 6  ? "ChunksV3"
                    : feature_level >= 3  ? "ChunksV2"
                                          : "Chunks";
  char group[8];
  std::snprintf(group, sizeof(group), "%02u", static_cast<unsigned>(chunk.group_number));

  if (feature_level >= 22) {
    std::string secret = "plain";
    if (!chunk.secret_guid.is_zero()) {
      const auto secret_bytes = chunk.secret_guid.LittleEndianBytes();
      secret = Base64UrlEncode(secret_bytes.data(), secret_bytes.size());
    }
    std::uint8_t hash_le[8];
    for (int i = 0; i < 8; ++i) hash_le[i] = static_cast<std::uint8_t>(chunk.rolling_hash >> (8 * i));
    const auto guid_bytes = chunk.guid.LittleEndianBytes();
    return std::string(dir) + "/" + secret + "/" + group + "/" + Base64UrlEncode(hash_le, 8) + "_" +
           Base64UrlEncode(guid_bytes.data(), guid_bytes.size()) + ".chunk";
  }

  char hash_hex[17];
  std::snprintf(hash_hex, sizeof(hash_hex), "%016llX", static_cast<unsigned long long>(chunk.rolling_hash));
  return std::string(dir) + "/" + group + "/" + hash_hex + "_" + chunk.guid.ToUpperHex() + ".chunk";
}

std::uint64_t Manifest::TotalDownloadBytes() const {
  std::uint64_t sum = 0;
  for (const auto& c : chunks) sum += c.file_size;
  return sum;
}

std::uint64_t Manifest::TotalInstallBytes() const {
  std::uint64_t sum = 0;
  for (const auto& f : files) sum += f.file_size;
  return sum;
}

bool ManifestHasProgram(const Manifest& manifest, const std::vector<std::string>& names) {
  for (const auto& file : manifest.files) {
    const auto slash = file.filename.find_last_of("/\\");
    const std::string_view base =
        slash == std::string::npos ? std::string_view(file.filename) : std::string_view(file.filename).substr(slash + 1);
    for (const auto& name : names) {
      if (name.size() != base.size()) continue;
      bool same = true;
      for (std::size_t i = 0; i < base.size() && same; ++i) {
        char c = base[i];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        same = c == name[i];
      }
      if (same) return true;
    }
  }
  return false;
}

std::string Manifest::ChunkPath(const ChunkInfo& chunk) const {
  return ChunkRelativePath(chunk, meta.feature_level);
}

ManifestStatus ParseManifest(const void* data, std::size_t size,
                             const std::map<std::string, std::string>& secrets, Manifest* out, std::string* reason) {
  if (!data || !out || size == 0) return Fail(ManifestStatus::kMalformed, reason, "empty manifest");
  const auto* bytes = static_cast<const std::uint8_t*>(data);
  if (bytes[0] == '{') return ParseJsonManifest(bytes, size, out, reason);

  BinaryCursor hdr(bytes, size);
  std::uint32_t magic = 0, header_size = 0, uncompressed_size = 0, compressed_size = 0, version = 0;
  Sha1Digest expected_body_sha{};
  std::uint8_t stored_as = 0;
  Guid secret_guid;
  std::array<std::uint8_t, 16> encryption_tag{};

  if (!hdr.ReadU32(&magic) || magic != kBinaryManifestMagic || !hdr.ReadU32(&header_size) || header_size < 41 ||
      header_size > size || !hdr.ReadU32(&uncompressed_size) || uncompressed_size > kMaxDecompressedManifestBytes ||
      !hdr.ReadU32(&compressed_size) || !hdr.ReadBytes(expected_body_sha.data(), 20) || !hdr.ReadU8(&stored_as) ||
      !hdr.ReadU32(&version)) {
    return Fail(ManifestStatus::kMalformed, reason, "binary manifest header");
  }
  if (version >= 22) {
    if (header_size < 73 || !hdr.ReadGuid(&secret_guid) || !hdr.ReadBytes(encryption_tag.data(), 16)) {
      return Fail(ManifestStatus::kMalformed, reason, "v22+ manifest encryption header");
    }
  }
  if (!hdr.Seek(header_size)) return Fail(ManifestStatus::kMalformed, reason, "manifest header seek");

  const std::size_t payload_size = hdr.remaining();
  const auto* payload = hdr.TakeSpan(payload_size);
  Bytes inflated_body;
  const std::uint8_t* body_ptr = payload;
  std::size_t body_len = payload_size;

  if ((stored_as & 0x01u) != 0) {
    if (!InflateZlibBounded(payload, payload_size, uncompressed_size, true, &inflated_body)) {
      return Fail(ManifestStatus::kMalformed, reason, "manifest body zlib inflate failed");
    }
    body_ptr = inflated_body.data();
    body_len = inflated_body.size();
  } else if (uncompressed_size != 0 && payload_size != uncompressed_size) {
    return Fail(ManifestStatus::kMalformed, reason, "uncompressed manifest body size mismatch");
  }

  if (Sha1Of(body_ptr, body_len) != expected_body_sha) {
    return Fail(ManifestStatus::kHashMismatch, reason, "manifest body SHA-1 mismatch");
  }

  BinaryCursor body(body_ptr, body_len);
  Manifest m;
  m.version = version;
  if (!ReadMetaSection(body, &m.meta) || !ReadChunksSection(body, m.meta.feature_level, &m.chunks) ||
      !ReadFilesSection(body, &m.files) || !ReadCustomFieldsSection(body, &m.custom_fields)) {
    return Fail(ManifestStatus::kMalformed, reason, "manifest section parse failed");
  }

  if ((stored_as & 0x02u) != 0) {
    if (m.meta.feature_level < 24) {
      return Fail(ManifestStatus::kMalformed, reason, "encrypted manifest below feature level 24");
    }
    const auto status =
        DecryptEncryptedSection(body, secret_guid, encryption_tag, secrets, &m.meta, &m.files, reason);
    if (status != ManifestStatus::kOk) return status;
  }

  if (!ValidateChunkReferences(m)) {
    return Fail(ManifestStatus::kMalformed, reason, "chunk part reference out of bounds");
  }
  *out = std::move(m);
  return ManifestStatus::kOk;
}

}  // namespace playden::epic
