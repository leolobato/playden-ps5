// SPDX-License-Identifier: GPL-3.0-or-later
// The Epic install plan's memory on a very large game: a 100,000-part plan read back holds its parts and little
// else (no heap string per part), and the chunk paths rebuilt from the parts match the manifest's.
#include "epic/manifest.h"
#include "epic/plan_file.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <new>
#include <string>
#include <vector>

namespace {

std::atomic<std::size_t> g_live_bytes{0};
constexpr std::size_t kPrefix = 16;  // keeps max_align_t alignment

void* Allocate(std::size_t size) {
  auto* block = static_cast<unsigned char*>(std::malloc(size + kPrefix));
  if (!block) throw std::bad_alloc();
  *reinterpret_cast<std::size_t*>(block) = size;
  g_live_bytes += size;
  return block + kPrefix;
}

void Release(void* address) noexcept {
  if (!address) return;
  auto* block = static_cast<unsigned char*>(address) - kPrefix;
  g_live_bytes -= *reinterpret_cast<std::size_t*>(block);
  std::free(block);
}

}  // namespace

void* operator new(std::size_t size) { return Allocate(size); }
void* operator new[](std::size_t size) { return Allocate(size); }
void operator delete(void* address) noexcept { Release(address); }
void operator delete[](void* address) noexcept { Release(address); }
void operator delete(void* address, std::size_t) noexcept { Release(address); }
void operator delete[](void* address, std::size_t) noexcept { Release(address); }

namespace {

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

using namespace playden::epic;

constexpr std::size_t kParts = 100'000;
constexpr std::uint32_t kSlice = 1024;

}  // namespace

int main(int argc, char** argv) {
  CHECK(argc == 2);
  const std::filesystem::path root(argv[1]);
  std::filesystem::remove_all(root);
  std::filesystem::create_directories(root / ".playden-epic");

  // A part is a fixed-size record: no strings, so nothing on the heap per part.
  CHECK(sizeof(PlanPart) <= 112);

  // The path rebuilt from a part is the manifest's own, for both path schemes (with and without encryption).
  for (const std::uint32_t feature_level : {18u, 22u}) {
    ChunkInfo chunk;
    chunk.guid = Guid{0x11223344u, 0x55667788u, 0x99aabbccu, 0xddeeff00u};
    chunk.rolling_hash = 0x0123456789ABCDEFull;
    chunk.group_number = 42;
    if (feature_level >= 22) chunk.secret_guid = Guid{1u, 2u, 3u, 4u};
    PlanEntry entry;
    entry.feature_level = feature_level;
    PlanPart part;
    part.chunk_guid = chunk.guid;
    part.rolling_hash = chunk.rolling_hash;
    part.group_number = chunk.group_number;
    part.secret_guid = chunk.secret_guid;
    CHECK(PlanChunkPath(entry, part) == ChunkRelativePath(chunk, feature_level));
  }

  // One 100 MB file in 100,000 slices of different chunks (a 100 GB game has about as many).
  {
    std::vector<PlanEntry> entries(1);
    PlanEntry& file = entries[0];
    file.path = "Content/Paks/pakchunk0-WindowsNoEditor.pak";
    file.size = static_cast<std::uint64_t>(kParts) * kSlice;
    file.feature_level = 21;
    file.source_id = "2ba194d11eb24831b69c9de7a9706945";
    file.parts.resize(kParts);
    for (std::size_t i = 0; i < kParts; ++i) {
      PlanPart& part = file.parts[i];
      part.chunk_guid = Guid{static_cast<std::uint32_t>(i + 1), 7u, 8u, 9u};
      part.secret_guid = Guid{5u, 6u, 7u, 8u};
      part.rolling_hash = 0x1000ull + i;
      part.group_number = static_cast<std::uint8_t>(i % 100);
      part.compressed_size = 600 * 1024;
      part.window_size = 1024 * 1024;
      part.slice_offset = 0;
      part.slice_size = kSlice;
      part.file_offset = static_cast<std::uint64_t>(i) * kSlice;
    }
    PlanHeader header;
    header.build_version = "1.0";
    header.manifest_sha1 = "0123456789abcdef0123456789abcdef01234567";
    header.app_name = "Game";
    header.namespace_id = "ns";
    header.catalog_item_id = "2ba194d11eb24831b69c9de7a9706945";
    CHECK(WritePlanAtomically(InstallLayout(root.string()), header, entries));
  }

  // Read back: what stays held is the parts, a few hundred bytes of file and header, and nothing per part.
  {
    PlanHeader header;
    std::vector<PlanEntry> entries;
    const std::size_t before = g_live_bytes.load();
    CHECK(ReadPlan(InstallLayout(root.string()).plan, &header, &entries));
    const std::size_t held = g_live_bytes.load() - before;
    std::printf("plan of %zu parts holds %zu bytes (%zu per part)\n", kParts, held, held / kParts);
    CHECK(held <= kParts * sizeof(PlanPart) + 64 * 1024);
    CHECK(header.version == kPlanVersion && entries.size() == 1 && entries[0].parts.size() == kParts);
    CHECK(entries[0].feature_level == 21 && entries[0].source_id == "2ba194d11eb24831b69c9de7a9706945");
    const PlanPart& last = entries[0].parts.back();
    CHECK(last.chunk_guid == (Guid{static_cast<std::uint32_t>(kParts), 7u, 8u, 9u}));
    CHECK(last.rolling_hash == 0x1000ull + kParts - 1 && last.group_number == (kParts - 1) % 100);
    CHECK(last.secret_guid == (Guid{5u, 6u, 7u, 8u}));
  }

  // A plan of the earlier format (v1, a path and key text per part) isn't read: the install plans again.
  {
    const std::string plan = InstallLayout(root.string()).plan;
    std::FILE* file = std::fopen(plan.c_str(), "wb");
    CHECK(file);
    std::fputs("epic-plan\tv1\t1.0\t0123456789abcdef0123456789abcdef01234567\tGame\tns\t"
               "2ba194d11eb24831b69c9de7a9706945\t0\t0\n",
               file);
    std::fclose(file);
    PlanHeader header;
    std::vector<PlanEntry> entries;
    CHECK(!ReadPlan(plan, &header, &entries));
    CHECK(!ReadPlanHeader(plan));
  }

  std::filesystem::remove_all(root);
  std::puts("epic_plan_memory: ok");
  return 0;
}
