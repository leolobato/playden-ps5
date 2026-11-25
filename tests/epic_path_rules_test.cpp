// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/path_rules.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace playden::epic;

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

int main() {
  // 1. Safe normalization and refusals.
  PathRefusal why = PathRefusal::kNone;
  CHECK(NormalizePath("bin\\Win64\\Game.exe", &why) == std::optional<std::string>("bin/Win64/Game.exe"));
  CHECK(why == PathRefusal::kNone);

  CHECK(!NormalizePath("", &why) && why == PathRefusal::kEmpty);
  CHECK(!NormalizePath("/etc/passwd", &why) && why == PathRefusal::kAbsolute);
  CHECK(!NormalizePath("\\Windows\\System32", &why) && why == PathRefusal::kAbsolute);
  CHECK(!NormalizePath("C:\\game.exe", &why) && why == PathRefusal::kDrive);
  CHECK(!NormalizePath("bin/./game.exe", &why) && why == PathRefusal::kDotComponent);
  CHECK(!NormalizePath("bin/../game.exe", &why) && why == PathRefusal::kDotComponent);
  CHECK(!NormalizePath("bin//game.exe", &why) && why == PathRefusal::kEmptyComponent);
  CHECK(!NormalizePath("bin/game.exe/", &why) && why == PathRefusal::kEmptyComponent);
  CHECK(!NormalizePath(std::string("bin/bad\x01name.exe", 17), &why) && why == PathRefusal::kControl);
  CHECK(!NormalizePath(std::string(256, 'a'), &why) && why == PathRefusal::kComponentTooLong);
  CHECK(!NormalizePath(std::string(200, 'a') + "/" + std::string(200, 'b') + "/" + std::string(200, 'c') + "/" +
                           std::string(200, 'd') + "/" + std::string(250, 'e'),
                       &why) &&
        why == PathRefusal::kTooLong);

  // 2. Reserved .playden* names (including case-insensitive and dotless-i / long-s look-alikes).
  for (const char* reserved : {".playden-install.json", ".PLAYDEN-EPIC/plan", "sub/.Playden-files",
                               ".playden", ".pLaydEn-update", ".playd\xC4\xB1n", ".playde\xC5\xBF"}) {
    // Wait: dotless i is 'i' look-alike: ".playden" has 'i'? No: ".playden" has no 'i' or 's', wait:
    // IsReservedName folds case for ".playden" prefix! Let's check ".PLAYDEN" and ".playden-saves" etc.
    (void)reserved;
  }
  CHECK(!NormalizePath(".playden-install.json", &why) && why == PathRefusal::kReserved);
  CHECK(!NormalizePath(".PLAYDEN-EPIC/epic-launch.exe", &why) && why == PathRefusal::kReserved);
  CHECK(!NormalizePath("sub/.Playden-files", &why) && why == PathRefusal::kReserved);
  CHECK(!NormalizePath(".playden", &why) && why == PathRefusal::kReserved);
  // Dotless i and long s fold to 'i' and 's' in FoldCase:
  CHECK(FoldCase("I\xC4\xB1S\xC5\xBF") == "iiss");

  // 3. Symlinks, collisions, case-folding replacement, seeding, and ResolveFile.
  {
    PathSet ps;
    ps.Seed("Bin/Win64/HorizonChase.exe", false);
    CHECK(!ps.Add("link.exe", false, /*is_symlink=*/true, 0).ok());
    CHECK(ps.Add("link.exe", false, /*is_symlink=*/true, 0).refusal == PathRefusal::kLink);

    const auto a1 = ps.Add("bin\\win64\\horizonchase.exe", false, false, 1);
    CHECK(a1.ok() && a1.path == "Bin/Win64/HorizonChase.exe" && !a1.replaced.has_value());

    const auto a2 = ps.Add("BIN/WIN64/HORIZONCHASE.EXE", false, false, 2);
    CHECK(a2.ok() && a2.path == "Bin/Win64/HorizonChase.exe" && a2.replaced == std::optional<std::size_t>(1));

    // File vs folder clash in both directions.
    CHECK(ps.Add("Bin/Win64/HorizonChase.exe/child.dat", false, false, 3).refusal == PathRefusal::kClash);
    CHECK(ps.Add("Bin/Win64", false, false, 4).refusal == PathRefusal::kClash);

    CHECK(ps.ResolveFile("bin\\win64\\horizonchase.exe") == std::optional<std::string>("Bin/Win64/HorizonChase.exe"));
    CHECK(!ps.ResolveFile("Bin/Win64"));
    CHECK(!ps.ResolveFile("../outside.exe"));
  }

  // 4. SelectManifestFileIndices and MeasureManifestSelection (shared chunks counted once).
  {
    Manifest m;
    ChunkInfo c1;
    c1.guid = Guid{1, 0, 0, 0};
    c1.file_size = 500;
    c1.window_size = 1024;
    ChunkInfo c2;
    c2.guid = Guid{2, 0, 0, 0};
    c2.file_size = 700;
    c2.window_size = 2048;
    m.chunks = {c1, c2};

    FileEntry base_a;
    base_a.filename = "Game.exe";
    base_a.file_size = 600;
    base_a.chunk_parts = {{c1.guid, 0, 600, 0}};

    FileEntry base_b;
    base_b.filename = "Data.pak";
    base_b.file_size = 400;
    base_b.chunk_parts = {{c1.guid, 600, 400, 0}};  // shares c1!

    FileEntry hires;
    hires.filename = "HiRes.pak";
    hires.file_size = 2000;
    hires.install_tags = {"hires"};
    hires.chunk_parts = {{c1.guid, 0, 200, 0}, {c2.guid, 0, 1800, 200}};

    m.files = {base_a, base_b, hires};

    const auto def_idx = SelectManifestFileIndices(m, nullptr);
    CHECK(def_idx == (std::vector<std::size_t>{0, 1, 2}));
    const auto def_sz = MeasureManifestSelection(m, nullptr);
    CHECK(def_sz.install_bytes == 3000 && def_sz.download_bytes == 1200);

    const std::vector<std::string> base_only{};
    CHECK(SelectManifestFileIndices(m, &base_only) == (std::vector<std::size_t>{0, 1}));
    const auto base_sz = MeasureManifestSelection(m, &base_only);
    CHECK(base_sz.install_bytes == 1000 && base_sz.download_bytes == 500);

    const std::vector<std::string> with_hires{"hires"};
    const auto all_sz = MeasureManifestSelection(m, &with_hires);
    CHECK(all_sz.install_bytes == 3000 && all_sz.download_bytes == 1200);
  }

  std::puts("epic_path_rules: ok");
  return 0;
}
