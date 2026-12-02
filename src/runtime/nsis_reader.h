// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// nsis_reader.h - The data blocks of a non-solid NSIS installer, each inflated and hashed, without running it or
// reading its script: how Playden takes a publisher's files (Ubisoft Connect's SDK DLLs) out of the publisher's own
// installer by their SHA-256 alone.
// Copyright (c) 2026 Playden contributors

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace playden::runtime {

// A block bigger than this once inflated is skipped, not inflated to the end: no file Playden takes is that big.
inline constexpr std::size_t kNsisDefaultMaxBlockBytes = 16 * 1024 * 1024;
// The whole walk's limits: a size-compliant installer of many tiny blocks, or of many blocks that each inflate to the
// per-block limit, would otherwise take hours. Ubisoft Connect's installer (2026) has about 200 blocks and inflates to
// about 300 MB within the per-block limit.
inline constexpr std::size_t kNsisDefaultMaxBlocks = 4096;
inline constexpr std::uint64_t kNsisDefaultMaxInflatedBytes = 1024ull * 1024 * 1024;
// The first header is looked for at 512-byte steps in the first bytes of the file only: the stub before it is small.
inline constexpr std::uint64_t kNsisHeaderSearchBytes = 16 * 1024 * 1024;

struct NsisScanResult {
  bool ok = false;
  bool stopped = false;     // the block callback asked to stop
  bool canceled = false;
  std::size_t blocks = 0;   // blocks walked
  std::size_t skipped = 0;  // too big once inflated, or not raw Deflate
  std::string reason;       // when !ok
};

// One block, inflated: its SHA-256 (lowercase hex) and bytes. Returns false to stop the walk.
using NsisBlockCallback = std::function<bool(const std::string& sha256, std::string_view bytes)>;

// Walks the blocks of the NSIS installer at path: the first header (flags, 0xDEADBEEF, "NullsoftInst", header and data
// lengths) at a 512-byte boundary, then length-prefixed blocks (bit 31: compressed with raw Deflate) up to the end of
// the data, before its CRC32. Every length is checked against the data's end, and a block is inflated into a buffer
// of at most max_block_bytes (on the heap): a larger one, or one that isn't raw Deflate, is skipped by its length.
// Fails on a file without an NSIS header, a header whose data runs past the file, or a block length past the data, and
// once it walked more than max_blocks blocks or inflated more than max_inflated_bytes in all (counting what skipped
// blocks inflated before they were skipped). done/total: bytes of the file walked, for progress.
NsisScanResult ScanNsisBlocks(const std::string& path, const NsisBlockCallback& block,
                              std::size_t max_block_bytes = kNsisDefaultMaxBlockBytes,
                              const std::function<void(std::uint64_t done, std::uint64_t total)>& progress = {},
                              const std::function<bool()>& canceled = {},
                              std::size_t max_blocks = kNsisDefaultMaxBlocks,
                              std::uint64_t max_inflated_bytes = kNsisDefaultMaxInflatedBytes);

}  // namespace playden::runtime
