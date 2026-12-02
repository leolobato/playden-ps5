// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Playden contributors
#include "runtime/nsis_reader.h"

#include "runtime/artifact_hash.h"

#include <miniz.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <new>
#include <sys/stat.h>
#include <unistd.h>

namespace playden::runtime {
namespace {

constexpr std::size_t kFirstHeaderBytes = 28;
constexpr std::size_t kInputBytes = 64 * 1024;
constexpr std::uint32_t kNoCrcFlag = 4;  // FH_FLAGS_NO_CRC: no CRC32 after the data
constexpr std::uint32_t kKnownFlags = 15;

std::uint32_t U32(const unsigned char* bytes) {
  return static_cast<std::uint32_t>(bytes[0]) | static_cast<std::uint32_t>(bytes[1]) << 8 |
         static_cast<std::uint32_t>(bytes[2]) << 16 | static_cast<std::uint32_t>(bytes[3]) << 24;
}

// Reads exactly size bytes at offset.
bool ReadAt(int fd, std::uint64_t offset, unsigned char* out, std::size_t size) {
  std::size_t done = 0;
  while (done < size) {
    const auto count = ::pread(fd, out + done, size - done, static_cast<off_t>(offset + done));
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) return false;
    done += static_cast<std::size_t>(count);
  }
  return true;
}

class Fd {
 public:
  explicit Fd(int fd) : fd_(fd) {}
  ~Fd() {
    if (fd_ >= 0) ::close(fd_);
  }
  Fd(const Fd&) = delete;
  Fd& operator=(const Fd&) = delete;
  int get() const { return fd_; }

 private:
  int fd_;
};

enum class Inflated { kDone, kTooBig, kNotDeflate, kReadFailed, kCanceled };

// Inflates the raw Deflate stream of `size` bytes at offset into out (capacity bytes, non-wrapping), stopping as soon
// as it would need more room than that.
Inflated Inflate(int fd, std::uint64_t offset, std::uint64_t size, tinfl_decompressor* state, unsigned char* input,
                 unsigned char* out, std::size_t capacity, std::size_t* produced,
                 const std::function<bool()>& canceled) {
  tinfl_init(state);
  std::uint64_t read = 0;
  std::size_t have = 0, used = 0;
  *produced = 0;
  for (;;) {
    if (canceled && canceled()) return Inflated::kCanceled;
    if (used == have && read < size) {
      const auto chunk = static_cast<std::size_t>(std::min<std::uint64_t>(kInputBytes, size - read));
      if (!ReadAt(fd, offset + read, input, chunk)) return Inflated::kReadFailed;
      read += chunk;
      have = chunk;
      used = 0;
    }
    std::size_t in_bytes = have - used;
    std::size_t out_bytes = capacity - *produced;
    const mz_uint32 flags = TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF | (read < size ? TINFL_FLAG_HAS_MORE_INPUT : 0);
    const auto status = tinfl_decompress(state, input + used, &in_bytes, out, out + *produced, &out_bytes, flags);
    used += in_bytes;
    *produced += out_bytes;
    if (status == TINFL_STATUS_DONE) return Inflated::kDone;
    if (status == TINFL_STATUS_HAS_MORE_OUTPUT) return Inflated::kTooBig;  // the buffer is full: bigger than the cap
    if (status == TINFL_STATUS_NEEDS_MORE_INPUT && (read < size || used < have)) continue;
    return Inflated::kNotDeflate;  // corrupt, or the stream runs past its block
  }
}

}  // namespace

NsisScanResult ScanNsisBlocks(const std::string& path, const NsisBlockCallback& block, std::size_t max_block_bytes,
                              const std::function<void(std::uint64_t, std::uint64_t)>& progress,
                              const std::function<bool()>& canceled, std::size_t max_blocks,
                              std::uint64_t max_inflated_bytes) {
  NsisScanResult result;
  const auto fail = [&](std::string reason) {
    result.reason = std::move(reason);
    return result;
  };
  if (max_block_bytes == 0) return fail("no room for a block");
  Fd fd(::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
  if (fd.get() < 0) return fail("cannot open the installer");
  struct stat info {};
  if (::fstat(fd.get(), &info) != 0 || !S_ISREG(info.st_mode)) return fail("the installer is not a plain file");
  const auto file_size = static_cast<std::uint64_t>(info.st_size);

  std::unique_ptr<unsigned char[]> input(new (std::nothrow) unsigned char[kInputBytes]);
  if (!input) return fail("out of memory");

  // The first header, at a 512-byte boundary.
  std::uint64_t header = file_size;
  unsigned char first[kFirstHeaderBytes];
  const auto search_end = std::min(file_size, kNsisHeaderSearchBytes);
  for (std::uint64_t chunk = 0; chunk < search_end && header == file_size; chunk += kInputBytes) {
    const auto size = static_cast<std::size_t>(std::min<std::uint64_t>(kInputBytes, file_size - chunk));
    if (!ReadAt(fd.get(), chunk, input.get(), size)) return fail("cannot read the installer");
    for (std::size_t at = 0; at + kFirstHeaderBytes <= size; at += 512)
      if (U32(input.get() + at + 4) == 0xDEADBEEFu && std::memcmp(input.get() + at + 8, "NullsoftInst", 12) == 0) {
        std::memcpy(first, input.get() + at, kFirstHeaderBytes);
        header = chunk + at;
        break;
      }
  }
  if (header == file_size) return fail("not an NSIS installer");
  const auto flags = U32(first);
  const std::uint64_t all = U32(first + 24);
  const std::uint64_t crc = (flags & kNoCrcFlag) ? 0 : 4;
  if ((flags & ~kKnownFlags) != 0 || all < kFirstHeaderBytes + crc || all > file_size - header)
    return fail("the NSIS header is damaged");
  const std::uint64_t end = header + all - crc;

  std::unique_ptr<tinfl_decompressor> state(new (std::nothrow) tinfl_decompressor);
  std::unique_ptr<unsigned char[]> out(new (std::nothrow) unsigned char[max_block_bytes]);
  if (!state || !out) return fail("out of memory");

  std::uint64_t at = header + kFirstHeaderBytes;
  std::uint64_t inflated_total = 0;
  while (at < end) {
    if (canceled && canceled()) {
      result.canceled = true;
      return fail("canceled");
    }
    if (progress) progress(at, file_size);
    unsigned char length_bytes[4];
    if (end - at < 4) return fail("a block length runs past the data");
    if (!ReadAt(fd.get(), at, length_bytes, 4)) return fail("cannot read the installer");
    const auto length = U32(length_bytes);
    const bool compressed = (length & 0x80000000u) != 0;
    const std::uint64_t size = length & 0x7fffffffu;
    const auto data = at + 4;
    if (size > end - data) return fail("a block runs past the data");
    if (++result.blocks > max_blocks) return fail("the installer has too many blocks");
    at = data + size;

    std::size_t produced = 0;
    if (!compressed) {
      if (size > max_block_bytes) {
        ++result.skipped;
        continue;
      }
      produced = static_cast<std::size_t>(size);
      inflated_total += produced;
      if (inflated_total > max_inflated_bytes) return fail("the installer inflates to too much");
      if (!ReadAt(fd.get(), data, out.get(), produced)) return fail("cannot read the installer");
    } else {
      const auto inflated =
          Inflate(fd.get(), data, size, state.get(), input.get(), out.get(), max_block_bytes, &produced, canceled);
      inflated_total += produced;
      if (inflated_total > max_inflated_bytes) return fail("the installer inflates to too much");
      if (inflated == Inflated::kCanceled) {
        result.canceled = true;
        return fail("canceled");
      }
      if (inflated == Inflated::kReadFailed) return fail("cannot read the installer");
      if (inflated != Inflated::kDone) {
        ++result.skipped;
        continue;
      }
    }
    const auto digest = HashArtifactBytes(std::string_view(reinterpret_cast<const char*>(out.get()), produced));
    if (!digest) return fail("cannot hash a block");
    if (!block(*digest, std::string_view(reinterpret_cast<const char*>(out.get()), produced))) {
      result.stopped = true;
      result.ok = true;
      return result;
    }
  }
  if (progress) progress(file_size, file_size);
  result.ok = true;
  return result;
}

}  // namespace playden::runtime
