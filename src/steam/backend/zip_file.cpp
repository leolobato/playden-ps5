#include "steam/backend/zip_file.h"

#include <miniz.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <memory>
#include <utility>
#include <vector>

namespace playden::steam {
namespace {

constexpr std::size_t kBlock = 64 * 1024;

struct File {
  int fd;
  explicit File(int opened) : fd(opened) {}
  File(const File&) = delete;
  File& operator=(const File&) = delete;
  ~File() {
    if (fd < 0) return;
    const int kept = errno;
    ::close(fd);
    errno = kept;
  }
};

std::uint32_t Le16(const std::uint8_t* p) { return p[0] | (std::uint32_t{p[1]} << 8); }
std::uint32_t Le32(const std::uint8_t* p) { return Le16(p) | (Le16(p + 2) << 16); }

bool ReadAt(int fd, std::uint64_t offset, std::uint8_t* out, std::size_t size) {
  while (size) {
    const auto got = ::pread(fd, out, size, static_cast<off_t>(offset));
    if (got < 0 && errno == EINTR) continue;
    if (got <= 0) {
      if (got == 0) errno = EIO;
      return false;
    }
    out += got;
    offset += static_cast<std::uint64_t>(got);
    size -= static_cast<std::size_t>(got);
  }
  return true;
}

bool WriteAll(int fd, const std::uint8_t* data, std::size_t size) {
  while (size) {
    const auto put = ::write(fd, data, size);
    if (put < 0 && errno == EINTR) continue;
    if (put <= 0) {
      if (put == 0) errno = EIO;
      return false;
    }
    data += put;
    size -= static_cast<std::size_t>(put);
  }
  return true;
}

// The state is large (its 32 KiB window): on the heap, for the console's small worker stacks.
struct Inflater {
  mz_stream stream{};
  bool open = mz_inflateInit2(&stream, -MZ_DEFAULT_WINDOW_BITS) == MZ_OK;
  Inflater() = default;
  Inflater(const Inflater&) = delete;
  Inflater& operator=(const Inflater&) = delete;
  ~Inflater() {
    if (open) mz_inflateEnd(&stream);
  }
};

}  // namespace

UnzipFileResult UnzipFirstEntryToFile(const std::string& zip, const std::string& target, std::uint64_t max_bytes,
                                      const std::function<bool()>& tick) {
  File in(::open(zip.c_str(), O_RDONLY));
  struct stat info {};
  if (in.fd < 0 || ::fstat(in.fd, &info) != 0) return UnzipFileResult::kStorage;
  const auto size = static_cast<std::uint64_t>(info.st_size);
  if (size < 22) return UnzipFileResult::kDamaged;

  // End of central directory (PK\x05\x06), scanning back over a trailing comment.
  std::vector<std::uint8_t> tail(static_cast<std::size_t>(std::min<std::uint64_t>(size, 22 + 0xFFFF)));
  if (!ReadAt(in.fd, size - tail.size(), tail.data(), tail.size())) return UnzipFileResult::kStorage;
  std::size_t eocd = tail.size();
  for (std::size_t i = tail.size() - 22 + 1; i-- > 0;)
    if (Le32(tail.data() + i) == 0x06054B50u) {
      eocd = i;
      break;
    }
  if (eocd == tail.size() || Le16(tail.data() + eocd + 10) == 0) return UnzipFileResult::kDamaged;
  const std::uint64_t central = Le32(tail.data() + eocd + 16);
  std::uint8_t header[46];
  if (central > size || size - central < 46) return UnzipFileResult::kDamaged;
  if (!ReadAt(in.fd, central, header, 46)) return UnzipFileResult::kStorage;
  if (Le32(header) != 0x02014B50u) return UnzipFileResult::kDamaged;
  const auto flags = Le16(header + 8), method = Le16(header + 10);
  const std::uint64_t packed = Le32(header + 20), unpacked = Le32(header + 24), local = Le32(header + 42);
  if ((flags & 1) || packed == 0xFFFFFFFFu || unpacked == 0xFFFFFFFFu || local == 0xFFFFFFFFu ||  // encrypted, zip64
      unpacked > max_bytes || (method != 0 && method != 8) || (method == 0 && packed != unpacked) ||
      local > size || size - local < 30)
    return UnzipFileResult::kDamaged;
  if (!ReadAt(in.fd, local, header, 30)) return UnzipFileResult::kStorage;
  if (Le32(header) != 0x04034B50u) return UnzipFileResult::kDamaged;
  const std::uint64_t start = local + 30 + Le16(header + 26) + Le16(header + 28);
  if (start > size || packed > size - start) return UnzipFileResult::kDamaged;

  File out(::open(target.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666));
  if (out.fd < 0) return UnzipFileResult::kStorage;
  std::vector<std::uint8_t> input(kBlock), output(kBlock);
  std::unique_ptr<Inflater> inflater;
  if (method == 8) {
    inflater = std::make_unique<Inflater>();
    if (!inflater->open) {
      errno = ENOMEM;
      return UnzipFileResult::kStorage;
    }
  }
  std::uint64_t left = packed, written = 0;
  bool done = method == 0 && packed == 0;
  while (!done) {
    if (tick && !tick()) return UnzipFileResult::kStopped;
    const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(left, input.size()));
    if (!ReadAt(in.fd, start + packed - left, input.data(), want)) return UnzipFileResult::kStorage;
    left -= want;
    if (method == 0) {
      if (!WriteAll(out.fd, input.data(), want)) return UnzipFileResult::kStorage;
      written += want;
      done = left == 0;
      continue;
    }
    auto& stream = inflater->stream;
    stream.next_in = input.data();
    stream.avail_in = static_cast<unsigned int>(want);
    for (;;) {
      if (tick && !tick()) return UnzipFileResult::kStopped;  // one block can hold many of output
      stream.next_out = output.data();
      stream.avail_out = static_cast<unsigned int>(output.size());
      const auto before = stream.avail_in;
      const int result = mz_inflate(&stream, MZ_SYNC_FLUSH);
      const auto made = output.size() - stream.avail_out;
      if (made > unpacked - written) return UnzipFileResult::kDamaged;
      if (!WriteAll(out.fd, output.data(), made)) return UnzipFileResult::kStorage;
      written += made;
      if (result == MZ_STREAM_END) {
        done = true;
        break;
      }
      if (result != MZ_OK && result != MZ_BUF_ERROR) return UnzipFileResult::kDamaged;
      // Room left in the output doesn't mean this input is used up: mz_inflate also returns after handing over what its
      // window still held.
      if (made == 0 && stream.avail_in == 0) break;
      if (made == 0 && stream.avail_in == before) return UnzipFileResult::kDamaged;
    }
    if (!done && left == 0) return UnzipFileResult::kDamaged;  // the stream has no end
  }
  if (::close(std::exchange(out.fd, -1)) != 0) return UnzipFileResult::kStorage;
  return written == unpacked ? UnzipFileResult::kOk : UnzipFileResult::kDamaged;
}

}  // namespace playden::steam
