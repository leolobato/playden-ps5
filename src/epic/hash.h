// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Hashes, zlib streams, AES-GCM and encodings for Epic manifests, chunks and sessions.
// Uses Mbed TLS and miniz with heap state so PS5 worker stacks stay small.

#include "platform/storage.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace playden::epic {

using Sha1Digest = std::array<std::uint8_t, 20>;
using Sha256Digest = std::array<std::uint8_t, 32>;

class Sha1 {
 public:
  Sha1();
  ~Sha1();
  Sha1(const Sha1&) = delete;
  Sha1& operator=(const Sha1&) = delete;

  void Update(const void* data, std::size_t size);
  Sha1Digest FinalBytes();
  std::string FinalHex();

 private:
  struct State;
  std::unique_ptr<State> state_;
};

class Sha256 {
 public:
  Sha256();
  ~Sha256();
  Sha256(const Sha256&) = delete;
  Sha256& operator=(const Sha256&) = delete;

  void Update(const void* data, std::size_t size);
  Sha256Digest FinalBytes();
  std::string FinalHex();

 private:
  struct State;
  std::unique_ptr<State> state_;
};

Sha1Digest Sha1Of(const void* data, std::size_t size);
std::string Sha1HexOf(const void* data, std::size_t size);
std::string Sha256HexOf(const void* data, std::size_t size);

// IEEE 802.3 reflected CRC-32 (matches zlib crc32).
std::uint32_t Crc32(const void* data, std::size_t size);

std::string HexLower(const void* data, std::size_t size);
std::string HexUpper(const void* data, std::size_t size);
bool HexDecode(std::string_view hex, Bytes* out);

bool IsLowerHex(std::string_view text, std::size_t length);
bool IsSha1Hex(std::string_view text);
bool IsSha256Hex(std::string_view text);
bool IsCatalogItemId(std::string_view text);

std::string Base64Encode(const void* data, std::size_t size);
// URL-safe Base64 without '=' padding, as BuildPatch v22+ chunk paths and computed build IDs use.
std::string Base64UrlEncode(const void* data, std::size_t size);

// Inflates a complete zlib stream (header + deflate + Adler-32) of at most `max_output` bytes. When `exact_size` is
// true, the decompressed length must equal `max_output`. Rejects corrupt streams, bombs and trailing bytes.
bool InflateZlibBounded(const void* data, std::size_t size, std::size_t max_output, bool exact_size, Bytes* out);
bool DeflateZlib(const void* data, std::size_t size, Bytes* out);

// AES-GCM authenticated decryption and encryption (16- or 32-byte key, 16-byte tag).
bool AesGcmDecrypt(const void* ciphertext, std::size_t cipher_size, const void* key, std::size_t key_size,
                   const void* iv, std::size_t iv_size, const void* tag, std::size_t tag_size, Bytes* out);
bool AesGcmEncrypt(const void* plaintext, std::size_t plain_size, const void* key, std::size_t key_size,
                   const void* iv, std::size_t iv_size, Bytes* ciphertext_out, std::array<std::uint8_t, 16>* tag_out);

}  // namespace playden::epic
