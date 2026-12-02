// SPDX-License-Identifier: GPL-3.0-or-later
// The NSIS block reader on synthetic installers, and, when a helper-tools checkout with its downloaded Ubisoft Connect
// installer is passed (argv[1]), on that installer against helper-tools' vendor.lock.json.
#include "runtime/artifact_hash.h"
#include "runtime/nsis_reader.h"
#include "steam/backend/json.h"

#include <miniz.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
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

std::string Deflate(const std::string& bytes) {
  std::size_t size = 0;
  void* heap = tdefl_compress_mem_to_heap(bytes.data(), bytes.size(), &size, 128);  // raw Deflate, no zlib header
  CHECK(heap);
  std::string out(static_cast<const char*>(heap), size);
  mz_free(heap);
  return out;
}

struct Block {
  std::string bytes;
  bool compressed = true;
  bool raw = false;  // bytes are already the block's data (a damaged stream)
};

// A stub, the first header at header_at (512-aligned in a real one), the blocks, a CRC and a signature after the data.
std::string Installer(const std::vector<Block>& blocks, std::size_t header_at = 1024, std::uint32_t flags = 0,
                      std::int64_t all_delta = 0) {
  std::string out(header_at, 'S');
  std::memcpy(out.data(), "MZ", 2);
  std::string data;
  for (const auto& block : blocks) {
    const auto payload = block.raw || !block.compressed ? block.bytes : Deflate(block.bytes);
    PutU32(&data, static_cast<std::uint32_t>(payload.size()) | (block.compressed ? 0x80000000u : 0));
    data += payload;
  }
  const std::uint32_t crc = (flags & 4) ? 0 : 4;
  PutU32(&out, flags);
  PutU32(&out, 0xDEADBEEFu);
  out += "NullsoftInst";
  PutU32(&out, 1234);  // the header's inflated length: not used
  PutU32(&out, static_cast<std::uint32_t>(28 + data.size() + crc + all_delta));
  out += data;
  if (crc) out += "CRC!";
  out += std::string(300, 'X');  // an Authenticode signature
  return out;
}

std::string Hash(const std::string& bytes) { return *HashArtifactBytes(bytes); }

struct Seen {
  std::vector<std::string> hashes;
  NsisScanResult result;
};

Seen Scan(const fs::path& path, std::size_t cap = 1024 * 1024, std::size_t stop_after = 0) {
  Seen seen;
  seen.result = ScanNsisBlocks(path.string(), [&](const std::string& sha, std::string_view bytes) {
    CHECK(Hash(std::string(bytes)) == sha);
    seen.hashes.push_back(sha);
    return stop_after == 0 || seen.hashes.size() < stop_after;
  }, cap);
  return seen;
}

void Write(const fs::path& path, const std::string& bytes) { std::ofstream(path, std::ios::binary) << bytes; }

std::string Random(std::size_t size, unsigned seed) {
  std::string out(size, '\0');
  for (auto& c : out) {
    seed = seed * 1103515245u + 12345u;
    c = static_cast<char>(seed >> 16);
  }
  return out;
}

// helper-tools' downloaded installer, checked against its vendor.lock.json: every locked DLL is one of the blocks.
void RealInstaller(const fs::path& tools) {
  std::ifstream lock_file(tools / "vendor.lock.json");
  if (!lock_file) {
    std::printf("runtime_nsis_reader: no helper-tools checkout at %s, real installer not checked\n", tools.c_str());
    return;
  }
  const std::string text((std::istreambuf_iterator<char>(lock_file)), {});
  const auto lock = playden::steam::json::Parse(text);
  CHECK(lock && lock->is_object());
  const auto* ubisoft = lock->Find("ubisoft");
  CHECK(ubisoft && ubisoft->Find("installer_sha256") && ubisoft->Find("dlls"));
  const auto installer = tools / "downloads/ubisoft" /
                         ("UbisoftConnectInstaller-" + ubisoft->Find("installer_sha256")->text().substr(0, 16) + ".exe");
  if (!fs::exists(installer)) {
    std::printf("runtime_nsis_reader: %s not downloaded, real installer not checked\n", installer.c_str());
    return;
  }
  std::set<std::string> wanted;
  for (const auto& [name, sha] : ubisoft->Find("dlls")->object()) wanted.insert(sha.text());
  const auto seen = Scan(installer, kNsisDefaultMaxBlockBytes);
  CHECK(seen.result.ok && seen.result.blocks > 100 && seen.result.skipped >= 1);  // the biggest block is skipped
  for (const auto& sha : seen.hashes) wanted.erase(sha);
  CHECK(wanted.empty());
  std::printf("runtime_nsis_reader: real installer ok (%zu blocks, %zu skipped)\n", seen.result.blocks,
              seen.result.skipped);
}

}  // namespace

int main(int argc, char** argv) {
  char name[] = "/tmp/playden-nsis-XXXXXX";
  CHECK(::mkdtemp(name));
  const fs::path root = fs::canonical(name);
  const auto file = root / "setup.exe";

  const std::string alpha = "alpha DLL bytes " + std::string(5000, 'a');
  const std::string beta = "beta, stored";
  const std::string gamma = Random(200000, 7);
  const std::string big = std::string(3 * 1024 * 1024, 'b');

  // Compressed and stored blocks come back with their hashes; one bigger than the cap and a damaged stream are skipped.
  Write(file, Installer({{alpha}, {beta, false}, {big}, {"not deflate at all", true, true}, {gamma}, {"", false}}));
  auto seen = Scan(file);
  CHECK(seen.result.ok && !seen.result.stopped && seen.result.blocks == 6 && seen.result.skipped == 2);
  CHECK((seen.hashes == std::vector<std::string>{Hash(alpha), Hash(beta), Hash(gamma), Hash("")}));
  // With a larger cap the big block is read as well.
  seen = Scan(file, 4 * 1024 * 1024);
  CHECK(seen.result.ok && seen.result.skipped == 1 && seen.hashes.size() == 5 && seen.hashes[2] == Hash(big));
  // A stored block larger than the cap is skipped by its length (and alpha, 5 KB inflated, is too big as well).
  Write(file, Installer({{std::string(2048, 's'), false}, {alpha}}));
  seen = Scan(file, 1024);
  CHECK(seen.result.ok && seen.result.skipped == 2 && seen.hashes.empty());
  seen = Scan(file, 8192);
  CHECK(seen.result.ok && seen.hashes.size() == 2);

  // The callback stops the walk.
  Write(file, Installer({{alpha}, {beta, false}, {gamma}}));
  seen = Scan(file, 1024 * 1024, 2);
  CHECK(seen.result.ok && seen.result.stopped && seen.hashes.size() == 2);

  // Without a CRC (flag 4) the data runs to the end the header gives.
  Write(file, Installer({{alpha}, {beta, false}}, 512, 4));
  seen = Scan(file);
  CHECK(seen.result.ok && seen.hashes.size() == 2);

  // The header is only looked for at 512-byte boundaries.
  Write(file, Installer({{alpha}}, 1000));
  CHECK(!Scan(file).result.ok);
  // Not an installer, or an empty file.
  Write(file, Random(70000, 3));
  CHECK(Scan(file).result.reason == "not an NSIS installer");
  Write(file, "");
  CHECK(!Scan(file).result.ok);
  // Data past the end of the file, or unknown flags.
  Write(file, Installer({{alpha}}, 1024, 0, 100000));
  CHECK(Scan(file).result.reason == "the NSIS header is damaged");
  Write(file, Installer({{alpha}}, 1024, 0x100));
  CHECK(Scan(file).result.reason == "the NSIS header is damaged");
  // A block whose length runs past the data (into the CRC and the signature) is refused, not read.
  {
    auto bytes = Installer({{alpha}, {beta, false}});
    const auto at = 1024 + 28 + 4 + Deflate(alpha).size();  // the second block's length
    bytes[at] = static_cast<char>(beta.size() + 2);
    Write(file, bytes);
    seen = Scan(file);
    CHECK(!seen.result.ok && seen.result.reason == "a block runs past the data" && seen.hashes.size() == 1);
  }
  // Data that ends inside a block length.
  {
    auto bytes = Installer({{alpha}}, 1024, 4, 2);
    Write(file, bytes);
    CHECK(!Scan(file).result.ok);
  }
  // The whole walk is limited: more blocks than allowed, or more inflated in all (what a skipped block inflated before
  // it was skipped counts too). Within the limits, the same installer is walked.
  {
    const auto limited = [&](std::size_t max_blocks, std::uint64_t max_inflated) {
      return ScanNsisBlocks(file.string(), [](const std::string&, std::string_view) { return true; }, 1024 * 1024, {},
                            {}, max_blocks, max_inflated);
    };
    Write(file, Installer({{alpha}, {beta, false}, {gamma}}));
    CHECK(limited(3, 1 << 20).ok);
    CHECK(limited(2, 1 << 20).reason == "the installer has too many blocks");
    const std::uint64_t all = alpha.size() + beta.size() + gamma.size();
    CHECK(limited(3, all).ok);
    CHECK(limited(3, all - 1).reason == "the installer inflates to too much");
    Write(file, Installer({{big}, {alpha}}));  // big is skipped at the 1 MiB cap, after inflating 1 MiB of it
    CHECK(limited(2, 1024 * 1024 + alpha.size()).ok);
    CHECK(limited(2, 1024 * 1024 + alpha.size() - 1).reason == "the installer inflates to too much");
  }

  // A link is not followed.
  Write(file, Installer({{alpha}}));
  fs::create_symlink(file, root / "link.exe");
  CHECK(Scan(root / "link.exe").result.reason == "cannot open the installer");

  fs::remove_all(root);
  if (argc > 1) RealInstaller(argv[1]);
  std::printf("runtime_nsis_reader: ok\n");
  return 0;
}
