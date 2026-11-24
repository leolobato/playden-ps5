// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Epic BuildPatch chunk decoder (header v1–v4, optional AES-GCM + zlib, uncompressed SHA-1 verification)
// and test chunk encoder.

#include "epic/hash.h"
#include "epic/manifest.h"
#include "platform/storage.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>

namespace playden::epic {

struct DecodedChunk {
  Guid guid;
  std::uint64_t rolling_hash = 0;
  std::optional<Sha1Digest> header_sha1;
  Bytes data;
};

enum class ChunkStatus { kOk, kMalformed, kHashMismatch, kMissingKey };

ChunkStatus DecodeChunk(const void* raw, std::size_t raw_size, const std::map<std::string, std::string>& secrets,
                        const Sha1Digest* expected_sha1, DecodedChunk* out, std::string* reason = nullptr);

// Encodes a header-v3 (or v4 when `secret_key` is non-empty) chunk for tests.
bool EncodeTestChunk(const Guid& guid, const void* plain, std::size_t plain_size, std::uint64_t rolling_hash,
                     bool compress, const Guid* secret_guid, const Bytes* secret_key, Bytes* out);

}  // namespace playden::epic
