// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Downloads and decodes one Epic BuildPatch chunk across multiple CDN base URLs with retries, stall detection,
// link-expiry classification (401/403), and uncompressed SHA-1 verification. Never logs URLs or keys.

#include "epic/chunk.h"
#include "epic/http.h"
#include "epic/plan_file.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace playden::epic {

inline constexpr int kChunkAttempts = 5;
inline constexpr std::uint32_t kChunkStallTimeoutMs = 30'000;
inline constexpr std::uint32_t kChunkConnectTimeoutMs = 10'000;
inline constexpr std::uint32_t kChunkRetryPauseMs = 1'500;
inline constexpr std::size_t kMaxCompressedChunkBytes = 32 * 1024 * 1024;
// Room above a chunk's window for its file header and zlib's overhead on data that doesn't compress.
inline constexpr std::size_t kChunkFileSlackBytes = 64 * 1024;

struct ChunkFetchSpec {
  Guid guid;
  Sha1Digest expected_sha1{};
  std::string rel_path;
  // The chunk file's size as the manifest gives it. Epic's manifests can be a few bytes short of the file on the CDN
  // (League of Legends: 51 of 73 chunks are 4 bytes larger), so it is only a hint; the chunk's own header says how
  // long the file is.
  std::uint64_t compressed_size = 0;
  std::uint32_t window_size = 0;
  std::string secret_guid_hex;
};

struct ChunkFetchResult {
  enum class Kind {
    kOk,
    kCorrupt,     // downloaded bytes failed header/size/SHA-1/AES-GCM check across retries
    kMissingKey,  // encrypted chunk lacks its AES key in memory
    kExpired,     // HTTP 401 or 403 on CDN links -> refresh ManifestLocation
    kMissing,     // every attempt (each CDN in turn) answered 404 or 410: the chunk isn't there to download
    kNetwork,     // transient transport / 5xx / timeout failure
    kCanceled,
  };
  Kind kind = Kind::kNetwork;
  int attempts = 0;
  int corrupt_attempts = 0;
  int stalls = 0;
  long http_status = 0;
  std::string endpoint_label;  // sanitized CDN label ("epic", "fastly", "akamai", "cloudflare", "other")
  // For the log, never a URL or a key: the check the last corrupt answer failed ("size got=… want=…", "decode chunk
  // SHA-1 does not match CDL header=3 stored=1", …) and the CDN that sent it, and the last other failure (a
  // transport error or an HTTP status).
  std::string corrupt_check;
  std::string corrupt_endpoint;
  std::string last_failure;
  Bytes plain;                 // decoded uncompressed chunk bytes when kind == kOk
};

const char* ChunkFetchKindName(ChunkFetchResult::Kind kind);
// The most bytes a CDN answer for this chunk may hold: the larger of its window and the manifest's size, plus room for
// the header and zlib's overhead.
std::size_t ChunkResponseCap(const ChunkFetchSpec& spec);
const char* EndpointLabelForUrl(std::string_view base_url);

using ChunkPause = std::function<void(std::uint32_t ms, const std::atomic<bool>& cancel)>;
void DefaultChunkPause(std::uint32_t ms, const std::atomic<bool>& cancel);

ChunkFetchResult FetchAndDecodeChunk(Transport& transport, const std::vector<std::string>& base_urls,
                                     const ChunkFetchSpec& spec, const std::map<std::string, std::string>& secrets,
                                     const ChunkPause& pause, const std::atomic<bool>& cancel);

}  // namespace playden::epic
