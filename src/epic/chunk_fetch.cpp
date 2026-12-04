// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/chunk_fetch.h"

#include "platform/secret.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <thread>

namespace playden::epic {
namespace {

char LowerAscii(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

bool ContainsCaseInsensitive(std::string_view hay, std::string_view needle) {
  if (needle.empty() || hay.size() < needle.size()) return false;
  for (std::size_t i = 0; i + needle.size() <= hay.size(); ++i) {
    bool ok = true;
    for (std::size_t k = 0; k < needle.size(); ++k) {
      if (LowerAscii(hay[i + k]) != needle[k]) {
        ok = false;
        break;
      }
    }
    if (ok) return true;
  }
  return false;
}

std::string JoinCdnUrl(std::string_view base, std::string_view rel) {
  std::string_view query;
  if (const auto q = base.find('?'); q != std::string_view::npos) {
    query = base.substr(q);
    base = base.substr(0, q);
  }
  while (!base.empty() && base.back() == '/') base.remove_suffix(1);
  while (!rel.empty() && rel.front() == '/') rel.remove_prefix(1);
  std::string out;
  out.reserve(base.size() + 1 + rel.size() + query.size());
  out.append(base);
  out.push_back('/');
  out.append(rel);
  out.append(query);
  return out;
}

// The chunk GUID in the header (offset 16, after magic, version, header size and data size); false when too short.
bool HeaderGuid(const std::vector<std::uint8_t>& body, Guid* out) {
  if (body.size() < 32) return false;
  const auto le32 = [&](std::size_t o) {
    return std::uint32_t{body[o]} | (std::uint32_t{body[o + 1]} << 8) | (std::uint32_t{body[o + 2]} << 16) |
           (std::uint32_t{body[o + 3]} << 24);
  };
  *out = Guid{le32(16), le32(20), le32(24), le32(28)};
  return true;
}

// The file length the chunk's own header declares (header size + stored data size), or 0 when the header is unreadable.
std::uint64_t DeclaredChunkFileSize(const std::vector<std::uint8_t>& body) {
  if (body.size() < 16) return 0;
  const auto le32 = [&](std::size_t o) {
    return std::uint32_t{body[o]} | (std::uint32_t{body[o + 1]} << 8) | (std::uint32_t{body[o + 2]} << 16) |
           (std::uint32_t{body[o + 3]} << 24);
  };
  return std::uint64_t{le32(8)} + le32(12);
}

}  // namespace

std::size_t ChunkResponseCap(const ChunkFetchSpec& spec) {
  const std::uint64_t bound =
      std::max<std::uint64_t>(spec.compressed_size, spec.window_size) + kChunkFileSlackBytes;
  return static_cast<std::size_t>(std::min<std::uint64_t>(bound, kMaxCompressedChunkBytes));
}

const char* ChunkFetchKindName(ChunkFetchResult::Kind kind) {
  switch (kind) {
    case ChunkFetchResult::Kind::kOk: return "ok";
    case ChunkFetchResult::Kind::kCorrupt: return "corrupt";
    case ChunkFetchResult::Kind::kMissingKey: return "missing_key";
    case ChunkFetchResult::Kind::kExpired: return "expired";
    case ChunkFetchResult::Kind::kMissing: return "missing";
    case ChunkFetchResult::Kind::kNetwork: return "network";
    case ChunkFetchResult::Kind::kCanceled: return "canceled";
  }
  return "network";
}

const char* EndpointLabelForUrl(std::string_view base_url) {
  const auto scheme = base_url.find("://");
  std::string_view host = scheme == std::string_view::npos ? base_url : base_url.substr(scheme + 3);
  const auto slash = host.find('/');
  if (slash != std::string_view::npos) host = host.substr(0, slash);

  if (ContainsCaseInsensitive(host, "fastly")) return "fastly";
  if (ContainsCaseInsensitive(host, "akamai")) return "akamai";
  if (ContainsCaseInsensitive(host, "cloudflare")) return "cloudflare";
  if (ContainsCaseInsensitive(host, "epicgames.com")) return "epic";
  return "other";
}

void DefaultChunkPause(std::uint32_t ms, const std::atomic<bool>& cancel) {
  constexpr std::uint32_t kStepMs = 50;
  std::uint32_t elapsed = 0;
  while (elapsed < ms && !cancel.load()) {
    const std::uint32_t wait = (ms - elapsed < kStepMs) ? (ms - elapsed) : kStepMs;
    std::this_thread::sleep_for(std::chrono::milliseconds(wait));
    elapsed += wait;
  }
}

ChunkFetchResult FetchAndDecodeChunk(Transport& transport, const std::vector<std::string>& base_urls,
                                     const ChunkFetchSpec& spec, const std::map<std::string, std::string>& secrets,
                                     const ChunkPause& pause, const std::atomic<bool>& cancel) {
  ChunkFetchResult out;
  if (cancel.load()) {
    out.kind = ChunkFetchResult::Kind::kCanceled;
    return out;
  }
  if (spec.rel_path.empty() || spec.compressed_size == 0 || spec.compressed_size > kMaxCompressedChunkBytes ||
      spec.window_size == 0) {
    out.kind = ChunkFetchResult::Kind::kCorrupt;
    char text[96];
    std::snprintf(text, sizeof(text), "plan size=%llu window=%u",
                  static_cast<unsigned long long>(spec.compressed_size), spec.window_size);
    out.corrupt_check = text;
    return out;
  }
  if (!spec.secret_guid_hex.empty() && secrets.find(spec.secret_guid_hex) == secrets.end()) {
    out.kind = ChunkFetchResult::Kind::kMissingKey;
    return out;
  }
  if (base_urls.empty()) {
    out.kind = ChunkFetchResult::Kind::kNetwork;
    return out;
  }

  const auto wait_fn = pause ? pause : ChunkPause(DefaultChunkPause);
  bool saw_auth_expired = false;
  bool saw_network = false;
  int missing_answers = 0;  // 404 or 410

  // Every CDN gets at least one turn: a chunk one of them lacks can still be on another.
  const int attempts = std::max(kChunkAttempts, static_cast<int>(base_urls.size()));
  for (int attempt = 0; attempt < attempts; ++attempt) {
    if (cancel.load()) {
      out.kind = ChunkFetchResult::Kind::kCanceled;
      return out;
    }
    if (attempt > 0) {
      wait_fn(kChunkRetryPauseMs * static_cast<std::uint32_t>(attempt), cancel);
      if (cancel.load()) {
        out.kind = ChunkFetchResult::Kind::kCanceled;
        return out;
      }
    }

    const std::string& base = base_urls[static_cast<std::size_t>(attempt) % base_urls.size()];
    out.endpoint_label = EndpointLabelForUrl(base);
    ++out.attempts;

    steam::HttpRequest req;
    req.method = steam::HttpMethod::kGet;
    req.url = JoinCdnUrl(base, spec.rel_path);
    req.connect_timeout_ms = kChunkConnectTimeoutMs;
    req.timeout_ms = kChunkStallTimeoutMs;
    req.depot_manifest = true;  // allows > 8 MiB responses up to max_response_bytes
    const std::size_t cap = ChunkResponseCap(spec);
    req.max_response_bytes = cap;

    auto resp = transport(req, cancel);
    if (cancel.load() || resp.error == steam::HttpError::kCanceled) {
      out.kind = ChunkFetchResult::Kind::kCanceled;
      return out;
    }
    if (!resp.ok()) {
      out.last_failure = steam::HttpFailureName(resp);
      if (resp.error == steam::HttpError::kTimeout) ++out.stalls;
      else if (resp.error == steam::HttpError::kResponseTooLarge) {
        ++out.corrupt_attempts;
        char text[64];
        std::snprintf(text, sizeof(text), "size got>%zu", cap);
        out.corrupt_check = text;
        out.corrupt_endpoint = out.endpoint_label;
        continue;
      }
      saw_network = true;
      continue;
    }

    out.http_status = resp.status_code;
    if (resp.status_code != 200) out.last_failure = "status=" + std::to_string(resp.status_code);
    if (resp.status_code == 401 || resp.status_code == 403) {
      saw_auth_expired = true;
      continue;
    }
    if (resp.status_code == 404 || resp.status_code == 410) {
      ++missing_answers;
      continue;
    }
    if (resp.status_code != 200) {
      saw_network = true;
      continue;
    }
    // The chunk must be exactly as long as its header says: nothing cut off, nothing appended.
    const std::uint64_t declared = DeclaredChunkFileSize(resp.body);
    if (declared != resp.body.size()) {
      ++out.corrupt_attempts;
      char text[96];
      std::snprintf(text, sizeof(text), "size got=%zu header=%llu manifest=%llu", resp.body.size(),
                    static_cast<unsigned long long>(declared), static_cast<unsigned long long>(spec.compressed_size));
      out.corrupt_check = text;
      out.corrupt_endpoint = out.endpoint_label;
      continue;
    }

    // Another chunk (one a CDN mixed up) is corrupt before it is decoded, so a key it names that Playden lacks doesn't
    // stop the job while another CDN may still have the right one.
    Guid header_guid;
    if (!HeaderGuid(resp.body, &header_guid) || header_guid != spec.guid) {
      ++out.corrupt_attempts;
      out.corrupt_check = "guid";
      out.corrupt_endpoint = out.endpoint_label;
      continue;
    }

    DecodedChunk decoded;
    std::string reason;
    const auto status =
        DecodeChunk(resp.body.data(), resp.body.size(), secrets, &spec.expected_sha1, &decoded, &reason);
    if (status == ChunkStatus::kMissingKey) {
      out.kind = ChunkFetchResult::Kind::kMissingKey;
      return out;
    }
    if (status != ChunkStatus::kOk || decoded.guid != spec.guid || decoded.data.empty() ||
        decoded.data.size() > spec.window_size) {
      ++out.corrupt_attempts;
      if (status != ChunkStatus::kOk) {
        // The chunk's header version and storage flags say which format it came in.
        const auto* b = resp.body.data();
        const std::uint32_t version =
            resp.body.size() >= 8 ? std::uint32_t{b[4]} | (std::uint32_t{b[5]} << 8) | (std::uint32_t{b[6]} << 16) |
                                        (std::uint32_t{b[7]} << 24)
                                  : 0u;
        const unsigned stored = resp.body.size() > 40 ? b[40] : 0u;
        out.corrupt_check = "decode " + reason + " header=" + std::to_string(version) + " stored=" +
                            std::to_string(stored);
      } else if (decoded.guid != spec.guid) {
        out.corrupt_check = "guid";
      } else {
        char text[80];
        std::snprintf(text, sizeof(text), "window got=%zu want<=%u", decoded.data.size(), spec.window_size);
        out.corrupt_check = text;
      }
      out.corrupt_endpoint = out.endpoint_label;
      platform::ZeroizeSecret(decoded.data);
      continue;
    }

    out.kind = ChunkFetchResult::Kind::kOk;
    out.plain = std::move(decoded.data);
    return out;
  }

  if (missing_answers == out.attempts) {
    // Every CDN asked says it isn't there: retrying later won't change that.
    out.kind = ChunkFetchResult::Kind::kMissing;
  } else if (saw_auth_expired && out.corrupt_attempts == 0) {
    out.kind = ChunkFetchResult::Kind::kExpired;
  } else if (out.corrupt_attempts > 0 && !saw_network) {
    out.kind = ChunkFetchResult::Kind::kCorrupt;
  } else {
    out.kind = ChunkFetchResult::Kind::kNetwork;
  }
  return out;
}

}  // namespace playden::epic
