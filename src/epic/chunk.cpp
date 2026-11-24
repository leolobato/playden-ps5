// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/chunk.h"

#include "platform/secret.h"

#include <array>
#include <cstring>

namespace playden::epic {
namespace {

constexpr std::uint32_t kChunkMagic = 0xB1FE3AA2u;
constexpr std::size_t kMaxChunkUncompressedBytes = 64 * 1024 * 1024;

bool ReadLe32(const std::uint8_t* p, std::size_t rem, std::size_t* off, std::uint32_t* out) {
  if (rem - *off < 4) return false;
  const std::uint8_t* b = p + *off;
  *out = std::uint32_t{b[0]} | (std::uint32_t{b[1]} << 8) | (std::uint32_t{b[2]} << 16) | (std::uint32_t{b[3]} << 24);
  *off += 4;
  return true;
}

void PutLe32(Bytes& out, std::uint32_t v) {
  for (int s = 0; s < 32; s += 8) out.push_back(static_cast<std::uint8_t>(v >> s));
}

void PutLe64(Bytes& out, std::uint64_t v) {
  for (int s = 0; s < 64; s += 8) out.push_back(static_cast<std::uint8_t>(v >> s));
}

ChunkStatus FailChunk(ChunkStatus status, std::string* reason, const char* msg) {
  if (reason) *reason = msg;
  return status;
}

}  // namespace

ChunkStatus DecodeChunk(const void* raw, std::size_t raw_size, const std::map<std::string, std::string>& secrets,
                        const Sha1Digest* expected_sha1, DecodedChunk* out, std::string* reason) {
  if (!raw || !out || raw_size < 41) return FailChunk(ChunkStatus::kMalformed, reason, "chunk too short");
  const auto* p = static_cast<const std::uint8_t*>(raw);
  std::size_t off = 0;

  std::uint32_t magic = 0, header_version = 0, header_size = 0, compressed_size = 0;
  Guid guid;
  std::uint32_t hash_lo = 0, hash_hi = 0;
  if (!ReadLe32(p, raw_size, &off, &magic) || magic != kChunkMagic ||
      !ReadLe32(p, raw_size, &off, &header_version) || header_version < 1 || header_version > 16 ||
      !ReadLe32(p, raw_size, &off, &header_size) || header_size < 41 || header_size > raw_size ||
      !ReadLe32(p, raw_size, &off, &compressed_size) ||
      !ReadLe32(p, raw_size, &off, &guid.a) || !ReadLe32(p, raw_size, &off, &guid.b) ||
      !ReadLe32(p, raw_size, &off, &guid.c) || !ReadLe32(p, raw_size, &off, &guid.d) ||
      !ReadLe32(p, raw_size, &off, &hash_lo) || !ReadLe32(p, raw_size, &off, &hash_hi) || raw_size - off < 1) {
    return FailChunk(ChunkStatus::kMalformed, reason, "chunk v1 header");
  }
  const std::uint64_t rolling_hash = std::uint64_t{hash_lo} | (std::uint64_t{hash_hi} << 32);
  const std::uint8_t stored_as = p[off++];
  if ((stored_as & ~0x03u) != 0) return FailChunk(ChunkStatus::kMalformed, reason, "unknown chunk storage flags");

  std::optional<Sha1Digest> header_sha1;
  std::uint32_t uncompressed_size = 1024 * 1024;
  Guid secret_guid;
  std::array<std::uint8_t, 16> tag{};

  if (header_version >= 2) {
    if (header_size < 62 || raw_size - off < 21) return FailChunk(ChunkStatus::kMalformed, reason, "chunk v2 header");
    Sha1Digest sha{};
    std::memcpy(sha.data(), p + off, 20);
    header_sha1 = sha;
    off += 21;  // 20-byte SHA-1 + 1-byte hash_type
  }
  if (header_version >= 3) {
    if (header_size < 66 || !ReadLe32(p, raw_size, &off, &uncompressed_size) ||
        uncompressed_size > kMaxChunkUncompressedBytes) {
      return FailChunk(ChunkStatus::kMalformed, reason, "chunk v3 uncompressed size");
    }
  }
  if (header_version >= 4) {
    if (header_size < 98 || !ReadLe32(p, raw_size, &off, &secret_guid.a) ||
        !ReadLe32(p, raw_size, &off, &secret_guid.b) || !ReadLe32(p, raw_size, &off, &secret_guid.c) ||
        !ReadLe32(p, raw_size, &off, &secret_guid.d) || raw_size - off < 16) {
      return FailChunk(ChunkStatus::kMalformed, reason, "chunk v4 encryption header");
    }
    std::memcpy(tag.data(), p + off, 16);
    off += 16;
  }
  if (off > header_size) return FailChunk(ChunkStatus::kMalformed, reason, "chunk header offset overflow");
  off = header_size;
  if (compressed_size > raw_size - off) return FailChunk(ChunkStatus::kMalformed, reason, "chunk body truncated");

  const std::uint8_t* payload = p + off;
  std::size_t payload_len = compressed_size;
  Bytes decrypted;

  if ((stored_as & 0x02u) != 0) {
    if (header_version < 4 || !header_sha1) {
      return FailChunk(ChunkStatus::kMalformed, reason, "encrypted chunk missing v4 header or SHA-1 nonce");
    }
    const std::string key_id = secret_guid.ToUpperHex();
    const auto it = secrets.find(key_id);
    if (it == secrets.end()) return FailChunk(ChunkStatus::kMissingKey, reason, "missing chunk decryption key");
    Bytes key;
    if (!HexDecode(it->second, &key)) return FailChunk(ChunkStatus::kMalformed, reason, "bad chunk key hex");
    const bool ok =
        AesGcmDecrypt(payload, payload_len, key.data(), key.size(), header_sha1->data(), 12, tag.data(), 16, &decrypted);
    platform::ZeroizeSecret(key);
    if (!ok) return FailChunk(ChunkStatus::kHashMismatch, reason, "chunk AES-GCM authentication failed");
    payload = decrypted.data();
    payload_len = decrypted.size();
  }

  Bytes decoded;
  if ((stored_as & 0x01u) != 0) {
    const bool exact = header_version >= 3;
    const std::size_t cap = exact ? uncompressed_size : kMaxChunkUncompressedBytes;
    if (!InflateZlibBounded(payload, payload_len, cap, exact, &decoded)) {
      return FailChunk(ChunkStatus::kMalformed, reason, "chunk zlib inflate failed");
    }
  } else {
    if (header_version >= 3 && payload_len != uncompressed_size) {
      return FailChunk(ChunkStatus::kMalformed, reason, "uncompressed chunk length mismatch");
    }
    decoded.assign(payload, payload + payload_len);
  }

  const Sha1Digest actual_sha = Sha1Of(decoded.data(), decoded.size());
  if (expected_sha1 && actual_sha != *expected_sha1) {
    return FailChunk(ChunkStatus::kHashMismatch, reason, "chunk SHA-1 does not match CDL");
  }
  if (!expected_sha1 && header_sha1 && actual_sha != *header_sha1) {
    return FailChunk(ChunkStatus::kHashMismatch, reason, "chunk SHA-1 does not match header");
  }

  out->guid = guid;
  out->rolling_hash = rolling_hash;
  out->header_sha1 = header_sha1;
  out->data = std::move(decoded);
  return ChunkStatus::kOk;
}

bool EncodeTestChunk(const Guid& guid, const void* plain, std::size_t plain_size, std::uint64_t rolling_hash,
                     bool compress, const Guid* secret_guid, const Bytes* secret_key, Bytes* out) {
  if (!out || plain_size > kMaxChunkUncompressedBytes) return false;
  const Sha1Digest sha = Sha1Of(plain, plain_size);
  Bytes body;
  if (compress) {
    if (!DeflateZlib(plain, plain_size, &body)) return false;
  } else {
    const auto* b = static_cast<const std::uint8_t*>(plain);
    body.assign(b, b + plain_size);
  }

  const bool encrypt = secret_guid != nullptr && secret_key != nullptr && !secret_key->empty();
  std::array<std::uint8_t, 16> tag{};
  if (encrypt) {
    Bytes cipher;
    if (!AesGcmEncrypt(body.data(), body.size(), secret_key->data(), secret_key->size(), sha.data(), 12, &cipher, &tag))
      return false;
    body = std::move(cipher);
  }

  const std::uint32_t header_version = encrypt ? 4u : 3u;
  const std::uint32_t header_size = encrypt ? 98u : 66u;
  const std::uint8_t stored_as = static_cast<std::uint8_t>((compress ? 0x01u : 0u) | (encrypt ? 0x02u : 0u));

  out->clear();
  out->reserve(header_size + body.size());
  PutLe32(*out, kChunkMagic);
  PutLe32(*out, header_version);
  PutLe32(*out, header_size);
  PutLe32(*out, static_cast<std::uint32_t>(body.size()));
  const auto guid_bytes = guid.LittleEndianBytes();
  out->insert(out->end(), guid_bytes.begin(), guid_bytes.end());
  PutLe64(*out, rolling_hash);
  out->push_back(stored_as);
  out->insert(out->end(), sha.begin(), sha.end());
  out->push_back(0x02u);  // hash_type = sha1
  PutLe32(*out, static_cast<std::uint32_t>(plain_size));
  if (encrypt) {
    const auto sec_bytes = secret_guid->LittleEndianBytes();
    out->insert(out->end(), sec_bytes.begin(), sec_bytes.end());
    out->insert(out->end(), tag.begin(), tag.end());
  }
  out->insert(out->end(), body.begin(), body.end());
  return true;
}

}  // namespace playden::epic
