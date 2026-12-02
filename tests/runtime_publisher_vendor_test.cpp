// SPDX-License-Identifier: GPL-3.0-or-later
// A publisher's own files taken from its NSIS installer (runtime/publisher_vendor.h), with a made-up installer served
// by a fake ranged fetch. Also built as runtime_publisher_vendor_native_policy (PLAYDEN_PLATFORM_PS5=1): the console's
// ManagedDirectory backend, which opens every folder by absolute path.
#include "runtime/artifact_hash.h"
#include "runtime/publisher_vendor.h"

#include <miniz.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <unistd.h>
#include <vector>

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

namespace fs = std::filesystem;
using namespace playden::runtime;

namespace {

void PutU32(std::string* out, std::uint32_t value) {
  for (int i = 0; i < 4; ++i) out->push_back(static_cast<char>((value >> (8 * i)) & 0xff));
}

// A stub, the first header at 512, compressed blocks, a CRC.
std::string Installer(const std::vector<std::string>& blocks) {
  std::string out(512, 'S');
  std::string data;
  for (const auto& block : blocks) {
    std::size_t size = 0;
    void* heap = tdefl_compress_mem_to_heap(block.data(), block.size(), &size, 128);
    CHECK(heap);
    PutU32(&data, static_cast<std::uint32_t>(size) | 0x80000000u);
    data.append(static_cast<const char*>(heap), size);
    mz_free(heap);
  }
  PutU32(&out, 0);
  PutU32(&out, 0xDEADBEEFu);
  out += "NullsoftInst";
  PutU32(&out, 0);
  PutU32(&out, static_cast<std::uint32_t>(28 + data.size() + 4));
  return out + data + "CRC!";
}

std::string Read(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}

std::string Hash(const std::string& bytes) { return *HashArtifactBytes(bytes); }

struct Server {
  std::string file;
  int sizes = 0, ranges = 0;
  int fail_ranges = 0;  // the next ranges asked for that fail
  PublisherVendorFetch Fetch() {
    PublisherVendorFetch fetch;
    fetch.size = [this](const std::string& url, std::string*) -> std::optional<std::uint64_t> {
      CHECK(url == "https://example.com/setup.exe");
      ++sizes;
      return file.size();
    };
    fetch.range = [this](const std::string&, std::uint64_t offset, std::uint64_t length,
                         std::string* error) -> std::optional<std::string> {
      ++ranges;
      if (fail_ranges > 0) {
        --fail_ranges;
        *error = "status 503";
        return std::nullopt;
      }
      CHECK(offset + length <= file.size());
      return file.substr(offset, length);
    };
    return fetch;
  }
};

}  // namespace

int main() {
  char name[] = "/tmp/playden-vendor-XXXXXX";
  CHECK(::mkdtemp(name));
  const fs::path root = fs::canonical(name);
  const auto open_root = (root / "work").string();
  const auto directory = (root / "work/vendor/ubisoft").string();

  const std::string real = "real DLL " + std::string(4000, 'r');
  const std::string aux = "aux DLL";
  const std::string old_aux = "older aux DLL";
  PublisherVendorSpec spec;
  spec.label = "Example";
  spec.url = "https://example.com/setup.exe";
  spec.max_bytes = 1 << 20;
  spec.files = {{"real.dll", {Hash(real)}}, {"aux.dll", {Hash(old_aux), Hash(aux)}}};

  Server server;
  server.file = Installer({"script", real, "other", aux});
  std::vector<std::pair<std::uint64_t, std::uint64_t>> seen;
  const auto progress = [&](std::uint64_t done, std::uint64_t total) { seen.emplace_back(done, total); };

  // Not ready, and without a fetch nothing is downloaded.
  CHECK(!PublisherVendorReady(spec, directory));
  auto result = EnsurePublisherVendor(spec, open_root, directory, {}, progress, {});
  CHECK(!result.ok && result.reason == "this Playden can't download it" && !fs::exists(directory));

  // The download: both files taken, the installer removed, the folder open.
  result = EnsurePublisherVendor(spec, open_root, directory, server.Fetch(), progress, {});
  CHECK(result.ok && result.downloaded);
  CHECK((result.taken == std::vector<std::string>{"real.dll", "aux.dll"}));
  CHECK(Read(fs::path(directory) / "real.dll") == real && Read(fs::path(directory) / "aux.dll") == aux);
  CHECK(!fs::exists(fs::path(directory) / ".installer"));
  CHECK((fs::status(directory).permissions() & fs::perms::all) == fs::perms::all);
  CHECK(!seen.empty() && seen.back().first == seen.back().second);
  CHECK(PublisherVendorReady(spec, directory));

  // Ready: nothing fetched again.
  server.sizes = server.ranges = 0;
  result = EnsurePublisherVendor(spec, open_root, directory, server.Fetch(), progress, {});
  CHECK(result.ok && !result.downloaded && server.sizes == 0 && server.ranges == 0);

  // A file changed by hand is taken again.
  std::ofstream(fs::path(directory) / "aux.dll", std::ios::binary) << "edited";
  CHECK(!PublisherVendorReady(spec, directory));
  result = EnsurePublisherVendor(spec, open_root, directory, server.Fetch(), progress, {});
  CHECK(result.ok && result.downloaded && Read(fs::path(directory) / "aux.dll") == aux);

  // The same bytes twice: each file is placed once, and the walk stops once both are (the damaged block after them is
  // never read).
  fs::remove(fs::path(directory) / "real.dll");
  fs::remove(fs::path(directory) / "aux.dll");
  server.file = Installer({real, real, aux});
  server.file.replace(server.file.size() - 4, 4, "\xff\xff\xff\x7f");  // a block length past the data, where its CRC was
  server.file += "CRC!";
  {
    auto all = server.file.substr(512 + 24, 4);
    std::uint32_t value = 0;
    for (int i = 3; i >= 0; --i) value = value << 8 | static_cast<unsigned char>(all[i]);
    std::string bytes;
    PutU32(&bytes, value + 4);
    server.file.replace(512 + 24, 4, bytes);
  }
  result = EnsurePublisherVendor(spec, open_root, directory, server.Fetch(), progress, {});
  CHECK(result.ok && (result.taken == std::vector<std::string>{"real.dll", "aux.dll"}));
  server.file = Installer({"script", real, "other", aux});

  // An installer that no longer holds a file: refused, and the file stays missing.
  fs::remove(fs::path(directory) / "real.dll");
  server.file = Installer({"script", aux});
  result = EnsurePublisherVendor(spec, open_root, directory, server.Fetch(), progress, {});
  CHECK(!result.ok && result.reason == "the download no longer holds real.dll");
  CHECK(!fs::exists(fs::path(directory) / "real.dll") && !fs::exists(fs::path(directory) / ".installer"));

  // Too big, a failed range, not an installer, canceled.
  server.file = Installer({real, aux});
  spec.max_bytes = server.file.size() - 1;
  CHECK(EnsurePublisherVendor(spec, open_root, directory, server.Fetch(), progress, {}).reason == "the download is not the expected size");
  spec.max_bytes = 1 << 20;
  // A range that fails is asked for again; one that keeps failing ends the download.
  server.fail_ranges = 4;
  result = EnsurePublisherVendor(spec, open_root, directory, server.Fetch(), progress, {});
  CHECK(!result.ok && result.reason == "the download failed (status 503)" && server.fail_ranges == 0);
  server.fail_ranges = 3;
  fs::remove(fs::path(directory) / "real.dll");
  result = EnsurePublisherVendor(spec, open_root, directory, server.Fetch(), progress, {});
  CHECK(result.ok && result.downloaded && Read(fs::path(directory) / "real.dll") == real);
  fs::remove(fs::path(directory) / "real.dll");
  server.file = std::string(4096, 'x');
  result = EnsurePublisherVendor(spec, open_root, directory, server.Fetch(), progress, {});
  CHECK(!result.ok && result.reason.find("can't be read") != std::string::npos);
  server.file = Installer({real, aux});
  result = EnsurePublisherVendor(spec, open_root, directory, server.Fetch(), progress, [] { return true; });
  CHECK(!result.ok && result.reason == "canceled" && !fs::exists(fs::path(directory) / ".installer"));

  // A link in the folder's place is not written through.
  fs::remove_all(directory);
  fs::create_directories(root / "elsewhere");
  fs::create_directory_symlink(root / "elsewhere", directory);
  result = EnsurePublisherVendor(spec, open_root, directory, server.Fetch(), progress, {});
  CHECK(!result.ok && result.reason == "its folder can't be made" && fs::is_empty(root / "elsewhere"));

  fs::remove_all(root);
  std::printf("runtime_publisher_vendor: ok\n");
  return 0;
}
