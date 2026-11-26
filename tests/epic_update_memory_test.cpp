// SPDX-License-Identifier: GPL-3.0-or-later
// An Epic update's memory on a game with very many files: the check before applying (EpicUpdateFoldersClear) and the
// apply itself read the old, new and staged lists of 100,000 long paths each. The old and new lists are held, each path
// once (not a copy per lookup set), and the staged list is read a line at a time. The title's heap is small (128 MiB on the console), and the apply runs while Playden holds the
// rest of its state.
#include "epic/plan_file.h"
#include "installs/install_record.h"
#include "stores/epic_update.h"

#include <sys/stat.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <new>
#include <string>

namespace {

std::atomic<std::size_t> g_live_bytes{0};
std::atomic<std::size_t> g_peak_bytes{0};
constexpr std::size_t kPrefix = 16;  // keeps max_align_t alignment

void* Allocate(std::size_t size) {
  auto* block = static_cast<unsigned char*>(std::malloc(size + kPrefix));
  if (!block) throw std::bad_alloc();
  *reinterpret_cast<std::size_t*>(block) = size;
  const std::size_t live = g_live_bytes += size;
  for (std::size_t peak = g_peak_bytes.load(); live > peak && !g_peak_bytes.compare_exchange_weak(peak, live);) {}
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

using namespace playden;
namespace fs = std::filesystem;

constexpr std::size_t kFiles = 100'000;

// A long path (about 240 bytes) two long folders down, 1,000 files per folder:
// Content/<long folder>-NN/<long folder>-NNNN/<long name>-<i>.uasset. Each file deleted has its folders looked at.
std::string PathOf(std::size_t i, char version) {
  char number[32];
  std::string path = "Content/" + std::string(50, 'p');
  std::snprintf(number, sizeof(number), "-%02zu/", i % 10);
  path += number + std::string(50, 'q');
  std::snprintf(number, sizeof(number), "-%04zu/", i % 100);
  path += number + std::string(100, version);
  std::snprintf(number, sizeof(number), "-%07zu.uasset", i);
  return path + number;
}

// The three lists as the staging writes them; returns the bytes of the old and new ones.
std::size_t WriteLists(const fs::path& work) {
  std::size_t bytes = 0;
  const auto write = [&bytes](const fs::path& path, char version, bool plain) {
    std::FILE* file = std::fopen(path.c_str(), "wb");
    CHECK(file);
    if (!plain) std::fputs("d\tContent\n", file);
    for (std::size_t i = 0; i < kFiles; ++i) {
      const std::string line = (plain ? "" : "f\t") + PathOf(i, version) + "\n";
      CHECK(std::fwrite(line.data(), 1, line.size(), file) == line.size());
    }
    CHECK(std::fclose(file) == 0);
    if (!plain) bytes += fs::file_size(path);
  };
  write(work / epic::kUpdateOldName, 'a', false);    // the installed build's files
  write(work / epic::kUpdateFilesName, 'b', false);  // the new build's: every file renamed
  write(work / epic::kUpdateStagedName, 'b', true);  // all of them staged
  return bytes;
}

}  // namespace

int main(int argc, char** argv) {
  CHECK(argc == 2);
  const fs::path root = fs::absolute(argv[1]);
  fs::remove_all(root);
  const fs::path work = root / epic::kUpdateDirName;
  fs::create_directories(work);
  const std::size_t list_bytes = WriteLists(work);
  // The new version's files in place (the apply notes each one) and the old version's folders, so the deleting step
  // looks at every old file and its folders.
  for (std::size_t i = 0; i < kFiles; ++i) {
    const fs::path file = root / PathOf(i, 'b');
    if (i < 100) fs::create_directories(file.parent_path());
    std::FILE* placed = std::fopen(file.c_str(), "wb");
    CHECK(placed && std::fclose(placed) == 0);
  }
  // What may be held at once: the old and new lists' text, a little per path for their lookups and per staged file for
  // what was replaced, and the staged list's current line.
  const std::size_t allowed = list_bytes + 3 * kFiles * 32 + 4 * 1024 * 1024;

  // The check before applying.
  {
    const std::size_t before = g_live_bytes.load();
    g_peak_bytes = before;
    CHECK(stores::EpicUpdateFoldersClear(root.string()));
    const std::size_t peak = g_peak_bytes.load() - before;
    std::printf("folders check: old and new lists %zu bytes, peak heap %zu bytes (allowed %zu)\n", list_bytes, peak, allowed);
    CHECK(peak <= allowed);
  }

  // The apply, carried on at its deleting step (the staged files already in place): it reads the same lists.
  {
    installs::UpdateState state;
    state.phase = installs::UpdatePhase::kDeleting;
    std::FILE* file = std::fopen((work / installs::kUpdateStateName).c_str(), "wb");
    CHECK(file);
    const std::string text = installs::FormatUpdateState(state);
    CHECK(std::fwrite(text.data(), 1, text.size(), file) == text.size());
    CHECK(std::fclose(file) == 0);
    std::atomic<bool> cancel{false};
    const std::size_t before = g_live_bytes.load();
    g_peak_bytes = before;
    const auto result = stores::ApplyEpicUpdate(root.string(), cancel);
    const std::size_t peak = g_peak_bytes.load() - before;
    std::printf("apply: peak heap %zu bytes (allowed %zu)\n", peak, allowed);
    CHECK(result.error == epic::EpicInstaller::Outcome::Error::kNone);
    CHECK(peak <= allowed);
    CHECK(!fs::exists(work));
    CHECK(fs::exists(root / PathOf(kFiles - 1, 'b')));
  }

  fs::remove_all(root);
  std::puts("epic_update_memory: ok");
  return 0;
}
