// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/catalog_cache.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace playden;
using namespace playden::epic;

#define CHECK(condition)                                                                  \
  do {                                                                                    \
    if (!(condition)) {                                                                   \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (false)

namespace {

constexpr char kIdDelores[] = "0f8fad5bd9cb469fa16570867728950e";
constexpr char kIdDlc[] = "11111111111111111111111111111111";
constexpr char kIdSoundtrack[] = "22222222222222222222222222222222";
constexpr char kIdMod[] = "33333333333333333333333333333333";
constexpr char kIdPartner[] = "44444444444444444444444444444444";
constexpr char kIdMacOnly[] = "55555555555555555555555555555555";
constexpr char kIdDup[] = "66666666666666666666666666666666";

void TestDiskCacheAndSymlinkSafety(const std::filesystem::path& root) {
  std::filesystem::remove_all(root);
  std::filesystem::create_directories(root);
  ::chmod(root.c_str(), 0700);

  CatalogCache cache(root.string());
  CHECK(!cache.Load("ns_delores", kIdDelores).has_value());

  CachedCatalogItem entry;
  entry.fetched_at_unix_seconds = 1'700'000'123;
  entry.item.id = kIdDelores;
  entry.item.namespace_id = "ns_delores";
  entry.item.title = "Delores: A Thimbleweed Park Mini-Adventure";
  entry.item.description = "Point-and-click adventure.";
  entry.item.developer = "Terrible Toybox";
  entry.item.cover_url = "https://cdn1.epicgames.com/offer/ns_delores/tall.jpg";
  entry.item.hero_url = "https://cdn2.unrealengine.com/offer/ns_delores/wide.jpg";
  entry.item.categories = {"games", "applications"};
  entry.item.folder_name = "Delores";
  entry.item.process_names = {"leagueclientux.exe", "helper.exe"};
  entry.item.can_run_offline = true;
  entry.item.requires_ownership_token = false;

  CHECK(cache.Save(entry));

  struct stat dir_st{};
  CHECK(::stat((root / "epic" / "catalog").c_str(), &dir_st) == 0);
  CHECK((dir_st.st_mode & 0700) == 0700);

  const auto loaded = cache.Load("ns_delores", kIdDelores);
  CHECK(loaded.has_value());
  CHECK(loaded->fetched_at_unix_seconds == 1'700'000'123);
  CHECK(loaded->item.title == entry.item.title);
  CHECK(loaded->item.cover_url == entry.item.cover_url);
  CHECK(loaded->item.hero_url == entry.item.hero_url);
  CHECK(loaded->item.process_names == entry.item.process_names);
  CHECK(!cache.Load("other_namespace", kIdDelores).has_value());

  // Non-Epic image host is refused by EncodeCatalogItem.
  CachedCatalogItem bad_art = entry;
  bad_art.item.cover_url = "https://evil.example.com/tall.jpg";
  CHECK(EncodeCatalogItem(bad_art).empty());

  // A format 1 file (saved before program names) still reads, and says its program names are unknown.
  {
    CachedCatalogItem plain = entry;
    plain.item.process_names.clear();
    auto v1 = EncodeCatalogItem(plain);
    CHECK(v1.size() > 21 + 5);
    v1[8] = 1;                                      // format version
    v1.erase(v1.end() - 5, v1.end() - 1);           // the empty program list's count, before the flags byte
    const std::uint32_t payload = static_cast<std::uint32_t>(v1.size() - 17);
    for (int i = 0; i < 4; ++i) v1[9 + i] = static_cast<std::uint8_t>(payload >> (8 * i));
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 17; i < v1.size(); ++i) {
      crc ^= v1[i];
      for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    crc ^= 0xFFFFFFFFu;
    for (int i = 0; i < 4; ++i) v1[13 + i] = static_cast<std::uint8_t>(crc >> (8 * i));
    CachedCatalogItem old;
    CHECK(DecodeCatalogItem(v1, &old));
    CHECK(old.item.title == entry.item.title && old.item.process_names.empty() && !old.process_names_known);
    CachedCatalogItem current;
    CHECK(DecodeCatalogItem(EncodeCatalogItem(entry), &current) && current.process_names_known);
    v1[8] = 3;  // a format this Playden doesn't know is refused
    CHECK(!DecodeCatalogItem(v1, &old));
  }

  // Corrupt payload byte -> rejected by CRC-32.
  auto raw = EncodeCatalogItem(entry);
  CHECK(!raw.empty());
  raw.back() ^= 0x01u;
  CachedCatalogItem out;
  CHECK(!DecodeCatalogItem(raw, &out));

  // Symlink inside catalog/ must never be followed or removed by Load or Clear.
  const auto target = root / "outside.txt";
  {
    FILE* f = std::fopen(target.c_str(), "wb");
    CHECK(f != nullptr);
    std::fputs("keep", f);
    std::fclose(f);
  }
  const auto link_path = root / "epic" / "catalog" / kIdDlc;
  CHECK(::symlink(target.c_str(), link_path.c_str()) == 0);
  CHECK(!cache.Load("ns_delores", kIdDlc).has_value());
  CHECK(!cache.Clear());
  CHECK(std::filesystem::exists(target));
  CHECK(::unlink(link_path.c_str()) == 0);

  CHECK(cache.Clear());
  CHECK(!cache.Load("ns_delores", kIdDelores).has_value());
}

void TestFilteringAndDuplicateResolution() {
  std::vector<Asset> assets = {
      {"DeloresApp", "Live-Windows", "1.0", kIdDelores, "ns_delores", "DeloresApp", 0},
      {"UEAssetPack", "Live-Windows", "5.4", "77777777777777777777777777777777", "ue", "UEPack", 0},
      {"ModKit", "Live-Windows", "1.0", kIdMod, "ns_mod", "ModKit", 0},
      {"SoundtrackApp", "Live-Windows", "1.0", kIdSoundtrack, "ns_ost", "SoundtrackApp", 0},
      {"DlcPackApp", "Live-Windows", "1.0", kIdDlc, "ns_delores", "DlcPackApp", 0},
      {"EAStubApp", "Live-Windows", "1.0", kIdPartner, "ns_ea", "EAStubApp", 0},
      // Two distinct eligible apps claiming the same catalogItemId:
      {"GameStaging", "Live-Windows", "2.0", kIdDup, "ns_dup", "GameStaging", 0},
      {"GameMain", "Live-Windows", "1.9", kIdDup, "ns_dup", "GameMain", 0},
  };

  std::vector<LibraryRecord> records = {
      {"ns_delores", kIdDelores, "DeloresApp", "Public"},
      {"ns_mod", kIdMod, "ModKit", "Mods"},
      // Owned record with no Windows Live asset -> omitted:
      {"ns_mac", kIdMacOnly, "MacOnlyApp", "Public"},
  };

  const auto forward = SelectLibraryAssets(assets, records);
  std::vector<Asset> reversed_assets(assets.rbegin(), assets.rend());
  const auto backward = SelectLibraryAssets(reversed_assets, records);

  CHECK(forward.candidates.size() == backward.candidates.size());
  for (std::size_t i = 0; i < forward.candidates.size(); ++i) {
    CHECK(forward.candidates[i].asset.catalog_item_id == backward.candidates[i].asset.catalog_item_id);
    CHECK(forward.candidates[i].asset.app_name == backward.candidates[i].asset.app_name);
  }
  // Canonical tie-break chooses "GameMain" < "GameStaging" regardless of response order, and reports 1 duplicate.
  CHECK(forward.duplicates.size() == 1);
  CHECK(forward.duplicates[0].catalog_item_id == kIdDup);
  CHECK(forward.duplicates[0].kept.app_name == "GameMain");
  CHECK(forward.duplicates[0].skipped.app_name == "GameStaging");

  // If "GameStaging" is already installed on disk, SelectLibraryAssets keeps the installed binding instead!
  std::map<std::string, InstalledAssetBinding> installed{{kIdDup, {"ns_dup", "GameStaging"}}};
  const auto with_installed = SelectLibraryAssets(assets, records, installed);
  CHECK(with_installed.duplicates.size() == 1);
  CHECK(with_installed.duplicates[0].kept.app_name == "GameStaging");
  CHECK(with_installed.duplicates[0].skipped.app_name == "GameMain");

  // Catalog item visibility rules:
  CatalogItem base;
  base.id = kIdDelores;
  base.namespace_id = "ns_delores";
  base.title = "Delores";
  base.categories = {"games", "applications"};
  CHECK(IsVisibleLibraryGame(base));

  CatalogItem dlc = base;
  dlc.id = kIdDlc;
  dlc.main_game_catalog_id = kIdDelores;
  CHECK(!IsVisibleLibraryGame(dlc));

  CatalogItem ost = base;
  ost.id = kIdSoundtrack;
  ost.categories = {"digitalextras", "applications"};
  CHECK(!IsVisibleLibraryGame(ost));

  CatalogItem mod = base;
  mod.id = kIdMod;
  mod.categories = {"mods"};
  CHECK(!IsVisibleLibraryGame(mod));

  CatalogItem partner = base;
  partner.id = kIdPartner;
  partner.third_party_store = "The EA App";
  CHECK(!IsVisibleLibraryGame(partner));
}

}  // namespace

int main(int argc, char** argv) {
  CHECK(argc == 2);
  TestDiskCacheAndSymlinkSafety(std::filesystem::path(argv[1]));
  TestFilteringAndDuplicateResolution();
  std::puts("epic_catalog_cache: ok");
  return 0;
}
