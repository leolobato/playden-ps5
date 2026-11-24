// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/hash.h"

#include "platform/secret.h"

#include <mbedtls/base64.h>
#include <mbedtls/gcm.h>
#include <mbedtls/sha1.h>
#include <mbedtls/sha256.h>
#include <miniz.h>

#include <climits>
#include <cstring>

namespace playden::epic {
namespace {

int HexNibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

std::string HexFormat(const void* data, std::size_t size, const char* digits) {
  const auto* bytes = static_cast<const std::uint8_t*>(data);
  std::string out(size * 2, '0');
  for (std::size_t i = 0; i < size; ++i) {
    out[i * 2] = digits[bytes[i] >> 4];
    out[i * 2 + 1] = digits[bytes[i] & 0x0f];
  }
  return out;
}

struct HeapInflate {
  mz_stream stream{};
  bool initialized = false;
  std::unique_ptr<std::uint8_t[]> scratch;

  HeapInflate() : scratch(new std::uint8_t[64 * 1024]) {
    initialized = mz_inflateInit(&stream) == MZ_OK;
  }
  ~HeapInflate() {
    if (initialized) mz_inflateEnd(&stream);
  }
};

}  // namespace

struct Sha1::State {
  mbedtls_sha1_context context;
};

Sha1::Sha1() : state_(new State) {
  mbedtls_sha1_init(&state_->context);
  mbedtls_sha1_starts(&state_->context);
}

Sha1::~Sha1() { mbedtls_sha1_free(&state_->context); }

void Sha1::Update(const void* data, std::size_t size) {
  if (size) mbedtls_sha1_update(&state_->context, static_cast<const unsigned char*>(data), size);
}

Sha1Digest Sha1::FinalBytes() {
  Sha1Digest digest{};
  mbedtls_sha1_finish(&state_->context, digest.data());
  mbedtls_sha1_starts(&state_->context);
  return digest;
}

std::string Sha1::FinalHex() {
  const auto digest = FinalBytes();
  return HexLower(digest.data(), digest.size());
}

struct Sha256::State {
  mbedtls_sha256_context context;
};

Sha256::Sha256() : state_(new State) {
  mbedtls_sha256_init(&state_->context);
  mbedtls_sha256_starts(&state_->context, 0);
}

Sha256::~Sha256() { mbedtls_sha256_free(&state_->context); }

void Sha256::Update(const void* data, std::size_t size) {
  if (size) mbedtls_sha256_update(&state_->context, static_cast<const unsigned char*>(data), size);
}

Sha256Digest Sha256::FinalBytes() {
  Sha256Digest digest{};
  mbedtls_sha256_finish(&state_->context, digest.data());
  mbedtls_sha256_starts(&state_->context, 0);
  return digest;
}

std::string Sha256::FinalHex() {
  const auto digest = FinalBytes();
  return HexLower(digest.data(), digest.size());
}

Sha1Digest Sha1Of(const void* data, std::size_t size) {
  Sha1 sha;
  sha.Update(data, size);
  return sha.FinalBytes();
}

std::string Sha1HexOf(const void* data, std::size_t size) {
  Sha1 sha;
  sha.Update(data, size);
  return sha.FinalHex();
}

std::string Sha256HexOf(const void* data, std::size_t size) {
  Sha256 sha;
  sha.Update(data, size);
  return sha.FinalHex();
}

std::uint32_t Crc32(const void* data, std::size_t size) {
  const auto* bytes = static_cast<const std::uint8_t*>(data);
  std::uint32_t crc = 0xFFFFFFFFu;
  for (std::size_t i = 0; i < size; ++i) {
    crc ^= bytes[i];
    for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  }
  return crc ^ 0xFFFFFFFFu;
}

std::string HexLower(const void* data, std::size_t size) { return HexFormat(data, size, "0123456789abcdef"); }
std::string HexUpper(const void* data, std::size_t size) { return HexFormat(data, size, "0123456789ABCDEF"); }

bool HexDecode(std::string_view hex, Bytes* out) {
  if (!out || (hex.size() % 2) != 0) return false;
  Bytes decoded;
  decoded.reserve(hex.size() / 2);
  for (std::size_t i = 0; i < hex.size(); i += 2) {
    const int high = HexNibble(hex[i]);
    const int low = HexNibble(hex[i + 1]);
    if (high < 0 || low < 0) {
      platform::ZeroizeSecret(decoded);
      return false;
    }
    decoded.push_back(static_cast<std::uint8_t>((high << 4) | low));
  }
  *out = std::move(decoded);
  return true;
}

bool IsLowerHex(std::string_view text, std::size_t length) {
  if (text.size() != length) return false;
  for (const char c : text) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

bool IsSha1Hex(std::string_view text) { return IsLowerHex(text, 40); }
bool IsSha256Hex(std::string_view text) { return IsLowerHex(text, 64); }
bool IsCatalogItemId(std::string_view text) { return IsLowerHex(text, 32); }

std::string Base64Encode(const void* data, std::size_t size) {
  if (size == 0) return {};
  std::size_t needed = 0;
  mbedtls_base64_encode(nullptr, 0, &needed, static_cast<const unsigned char*>(data), size);
  if (needed == 0) return {};
  std::string out(needed, '\0');
  std::size_t written = 0;
  if (mbedtls_base64_encode(reinterpret_cast<unsigned char*>(out.data()), out.size(), &written,
                            static_cast<const unsigned char*>(data), size) != 0) {
    platform::ZeroizeSecret(out);
    return {};
  }
  out.resize(written);
  return out;
}

std::string Base64UrlEncode(const void* data, std::size_t size) {
  std::string out = Base64Encode(data, size);
  for (char& c : out) {
    if (c == '+') c = '-';
    else if (c == '/') c = '_';
  }
  while (!out.empty() && out.back() == '=') out.pop_back();
  return out;
}

bool InflateZlibBounded(const void* data, std::size_t size, std::size_t max_output, bool exact_size, Bytes* out) {
  if (!out || size == 0) return false;
  HeapInflate inflater;
  if (!inflater.initialized) return false;

  Bytes decoded;
  if (exact_size) decoded.reserve(max_output);

  const auto* in = static_cast<const std::uint8_t*>(data);
  std::size_t remaining = size;
  bool ended = false;
  constexpr std::size_t kScratchBytes = 64 * 1024;

  while (remaining > 0 || !ended) {
    const std::size_t piece = remaining < static_cast<std::size_t>(UINT_MAX) ? remaining : static_cast<std::size_t>(UINT_MAX);
    inflater.stream.next_in = in;
    inflater.stream.avail_in = static_cast<unsigned int>(piece);
    inflater.stream.next_out = inflater.scratch.get();
    inflater.stream.avail_out = static_cast<unsigned int>(kScratchBytes);

    const int status = mz_inflate(&inflater.stream, MZ_SYNC_FLUSH);
    const std::size_t used = piece - inflater.stream.avail_in;
    in += used;
    remaining -= used;
    const std::size_t produced = kScratchBytes - inflater.stream.avail_out;

    if (status != MZ_OK && status != MZ_STREAM_END && status != MZ_BUF_ERROR) return false;
    if (produced > 0) {
      if (produced > max_output - decoded.size()) return false;
      decoded.insert(decoded.end(), inflater.scratch.get(), inflater.scratch.get() + produced);
    }
    if (status == MZ_STREAM_END) {
      ended = true;
      if (remaining != 0) return false;  // trailing bytes
      break;
    }
    if (produced == kScratchBytes) continue;
    if (remaining == 0 || (used == 0 && produced == 0)) return false;
  }

  if (!ended || (exact_size && decoded.size() != max_output)) return false;
  *out = std::move(decoded);
  return true;
}

bool DeflateZlib(const void* data, std::size_t size, Bytes* out) {
  if (!out) return false;
  mz_ulong bound = mz_compressBound(static_cast<mz_ulong>(size));
  Bytes compressed(bound ? bound : 16);
  mz_ulong dest_len = static_cast<mz_ulong>(compressed.size());
  if (mz_compress2(compressed.data(), &dest_len, static_cast<const unsigned char*>(data),
                   static_cast<mz_ulong>(size), MZ_DEFAULT_COMPRESSION) != MZ_OK) {
    return false;
  }
  compressed.resize(dest_len);
  *out = std::move(compressed);
  return true;
}

bool AesGcmDecrypt(const void* ciphertext, std::size_t cipher_size, const void* key, std::size_t key_size,
                   const void* iv, std::size_t iv_size, const void* tag, std::size_t tag_size, Bytes* out) {
  if (!out || (key_size != 16 && key_size != 24 && key_size != 32) || iv_size == 0 || tag_size != 16) return false;
  auto ctx = std::make_unique<mbedtls_gcm_context>();
  mbedtls_gcm_init(ctx.get());
  Bytes plain(cipher_size);
  const int set = mbedtls_gcm_setkey(ctx.get(), MBEDTLS_CIPHER_ID_AES, static_cast<const unsigned char*>(key),
                                     static_cast<unsigned int>(key_size * 8));
  const int rc = set == 0
                     ? mbedtls_gcm_auth_decrypt(ctx.get(), cipher_size, static_cast<const unsigned char*>(iv), iv_size,
                                                nullptr, 0, static_cast<const unsigned char*>(tag), tag_size,
                                                static_cast<const unsigned char*>(ciphertext),
                                                plain.empty() ? nullptr : plain.data())
                     : set;
  mbedtls_gcm_free(ctx.get());
  if (rc != 0) {
    platform::ZeroizeSecret(plain);
    return false;
  }
  *out = std::move(plain);
  return true;
}

bool AesGcmEncrypt(const void* plaintext, std::size_t plain_size, const void* key, std::size_t key_size,
                   const void* iv, std::size_t iv_size, Bytes* ciphertext_out, std::array<std::uint8_t, 16>* tag_out) {
  if (!ciphertext_out || !tag_out || (key_size != 16 && key_size != 24 && key_size != 32) || iv_size == 0) return false;
  auto ctx = std::make_unique<mbedtls_gcm_context>();
  mbedtls_gcm_init(ctx.get());
  Bytes cipher(plain_size);
  std::array<std::uint8_t, 16> tag{};
  const int set = mbedtls_gcm_setkey(ctx.get(), MBEDTLS_CIPHER_ID_AES, static_cast<const unsigned char*>(key),
                                     static_cast<unsigned int>(key_size * 8));
  const int rc = set == 0
                     ? mbedtls_gcm_crypt_and_tag(ctx.get(), MBEDTLS_GCM_ENCRYPT, plain_size,
                                                 static_cast<const unsigned char*>(iv), iv_size, nullptr, 0,
                                                 static_cast<const unsigned char*>(plaintext),
                                                 cipher.empty() ? nullptr : cipher.data(), tag.size(), tag.data())
                     : set;
  mbedtls_gcm_free(ctx.get());
  if (rc != 0) return false;
  *ciphertext_out = std::move(cipher);
  *tag_out = tag;
  return true;
}

}  // namespace playden::epic
