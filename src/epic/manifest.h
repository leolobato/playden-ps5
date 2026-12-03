// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Epic BuildPatch manifest reader (binary v0–v24+ including zlib and AES-GCM EncryptedData, plus legacy JSON)
// and chunk CDN relative path builder. No exceptions or RTTI.

#include "epic/hash.h"
#include "platform/storage.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace playden::epic {

struct Guid {
  std::uint32_t a = 0;
  std::uint32_t b = 0;
  std::uint32_t c = 0;
  std::uint32_t d = 0;

  bool is_zero() const { return a == 0 && b == 0 && c == 0 && d == 0; }
  std::string ToUpperHex() const;
  std::array<std::uint8_t, 16> LittleEndianBytes() const;
  static bool FromJsonHex(std::string_view hex, Guid* out);

  friend bool operator==(const Guid& lhs, const Guid& rhs) {
    return std::tie(lhs.a, lhs.b, lhs.c, lhs.d) == std::tie(rhs.a, rhs.b, rhs.c, rhs.d);
  }
  friend bool operator!=(const Guid& lhs, const Guid& rhs) { return !(lhs == rhs); }
  friend bool operator<(const Guid& lhs, const Guid& rhs) {
    return std::tie(lhs.a, lhs.b, lhs.c, lhs.d) < std::tie(rhs.a, rhs.b, rhs.c, rhs.d);
  }
};

// For unordered containers keyed by chunk GUID (no hex string per key).
struct GuidHash {
  std::size_t operator()(const Guid& g) const noexcept {
    std::uint64_t h = (static_cast<std::uint64_t>(g.a) << 32) ^ g.b;
    h ^= ((static_cast<std::uint64_t>(g.c) << 32) ^ g.d) * 0x9E3779B97F4A7C15ull;
    return static_cast<std::size_t>(h ^ (h >> 29));
  }
};

struct ManifestMeta {
  std::uint32_t feature_level = 0;
  bool is_file_data = false;
  std::uint32_t app_id = 0;
  std::string app_name;
  std::string build_version;
  std::string launch_exe;
  std::string launch_command;
  std::vector<std::string> prereq_ids;
  std::string prereq_name;
  std::string prereq_path;
  std::string prereq_args;
  std::string stored_build_id;
  std::string uninstall_action_path;
  std::string uninstall_action_args;

  std::string BuildId() const;
};

struct ChunkInfo {
  Guid guid;
  std::uint64_t rolling_hash = 0;
  Sha1Digest sha1{};
  std::uint8_t group_number = 0;
  std::uint32_t window_size = 0;        // uncompressed size
  std::uint64_t file_size = 0;          // compressed download size on CDN
  Guid secret_guid;                     // feature_level >= 22
  std::uint32_t window_size_compressed = 0;
  std::array<std::uint8_t, 16> encryption_tag{};
};

struct ChunkPart {
  Guid guid;
  std::uint32_t offset = 0;  // offset inside uncompressed chunk
  std::uint32_t size = 0;
  std::uint64_t file_offset = 0;
};

struct FileEntry {
  std::string filename;
  std::string symlink_target;
  Sha1Digest sha1{};
  std::uint8_t flags = 0;  // 0x1 read-only, 0x2 compressed, 0x4 executable
  std::vector<std::string> install_tags;
  std::vector<ChunkPart> chunk_parts;
  std::uint64_t file_size = 0;

  bool is_read_only() const { return (flags & 0x01u) != 0; }
  bool is_executable() const { return (flags & 0x04u) != 0; }
};

struct Manifest {
  std::uint32_t version = 0;
  ManifestMeta meta;
  std::vector<ChunkInfo> chunks;
  std::vector<FileEntry> files;
  std::map<std::string, std::string> custom_fields;

  std::uint64_t TotalDownloadBytes() const;
  std::uint64_t TotalInstallBytes() const;
  std::string ChunkPath(const ChunkInfo& chunk) const;
};

enum class ManifestStatus { kOk, kMalformed, kHashMismatch, kMissingKey };

ManifestStatus ParseManifest(const void* data, std::size_t size,
                             const std::map<std::string, std::string>& secrets, Manifest* out,
                             std::string* reason = nullptr);

std::string ChunkRelativePath(const ChunkInfo& chunk, std::uint32_t feature_level);
std::uint8_t JsonChunkGroupNumber(const Guid& guid);

// Whether the build has a file named one of `names` (lower-case file names), in any folder, case ignored.
bool ManifestHasProgram(const Manifest& manifest, const std::vector<std::string>& names);

}  // namespace playden::epic
