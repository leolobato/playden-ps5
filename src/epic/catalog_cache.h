// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Persistent Epic catalog item cache (<user root>/epic/catalog/<32 lowercase hex catalog_item_id>, durable files in an
// open 0777 folder, no symlink in any component) and deterministic Epic library filtering/deduplication.
//
// File layout: magic "PDEPICC\1", version u8 = 1, payload length u32 LE, CRC-32 of payload u32 LE, followed by the
// fields of CachedCatalogItem.

#include "epic/api.h"
#include "platform/storage.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playden::epic {

inline constexpr char kCatalogFolderName[] = "catalog";
inline constexpr std::size_t kMaxCachedCatalogBytes = 128 * 1024;
// Freshness window before re-querying Epic's catalog for an unchanged owned asset during library refresh.
inline constexpr std::uint64_t kCatalogCacheTtlSeconds = 24 * 3600;

struct CachedCatalogItem {
  std::uint64_t fetched_at_unix_seconds = 0;
  CatalogItem item;
  // False for an item saved before the cache kept program names (format 1): its process_names say nothing.
  bool process_names_known = true;
};

Bytes EncodeCatalogItem(const CachedCatalogItem& cached);
bool DecodeCatalogItem(const Bytes& bytes, CachedCatalogItem* cached);

class CatalogCache {
 public:
  explicit CatalogCache(std::string user_root);

  // Each waits for the effective UID (ps5::HoldEffectiveUid): while the runtime worker holds it for a batch (a
  // preparation, a delete, its startup), until the batch ends.
  std::optional<CachedCatalogItem> Load(std::string_view namespace_id, std::string_view catalog_item_id) const;
  bool Save(const CachedCatalogItem& cached) const;
  // As Load and Save, without waiting (ps5::TryHoldEffectiveUid): *busy is set, and nothing is read or written, while
  // another thread holds the effective UID. For a game's page, which asks Epic instead of waiting for a batch.
  std::optional<CachedCatalogItem> LoadIfFree(std::string_view namespace_id, std::string_view catalog_item_id,
                                              bool* busy) const;
  bool SaveIfFree(const CachedCatalogItem& cached, bool* busy) const;
  bool Remove(std::string_view catalog_item_id) const;
  bool Clear() const;

 private:
  // With the effective UID held by the caller.
  std::optional<CachedCatalogItem> LoadHeld(std::string_view namespace_id, std::string_view catalog_item_id) const;
  bool SaveHeld(const CachedCatalogItem& cached) const;

  std::string user_root_;
};

// An installed Epic game's asset binding, used to resolve duplicate catalogItemId claims without shifting an already
// installed game onto a sibling staging/edition asset.
struct InstalledAssetBinding {
  std::string namespace_id;
  std::string app_name;
};

struct SelectedEpicAsset {
  Asset asset;
  std::string sandbox_type;
  std::optional<std::uint64_t> acquired_at;  // unix seconds, from the library record; nothing when it has none
};

struct DuplicateCatalogClaim {
  std::string catalog_item_id;
  Asset kept;
  Asset skipped;
};

struct AssetSelectionResult {
  std::vector<SelectedEpicAsset> candidates;  // sorted deterministically by catalog_item_id
  std::vector<DuplicateCatalogClaim> duplicates;
  std::size_t filtered_non_game = 0;  // UE marketplace, Mods sandbox, invalid IDs
};

// Joins Windows Live assets with paged library records, hides Unreal Engine ("ue") and Mods sandboxes, and resolves
// duplicate claims on the same 32-hex catalog_item_id deterministically (preferring `installed` when present, never
// response order). Items present only in `records` with no Windows Live asset are omitted.
AssetSelectionResult SelectLibraryAssets(
    const std::vector<Asset>& windows_assets, const std::vector<LibraryRecord>& library_records,
    const std::map<std::string, InstalledAssetBinding>& installed = {});

// True when `item` is an owned base game tile to list in Playden's Library (not standalone DLC, mod, digital extra,
// Unreal Engine plugin/asset, or a partner-launcher stub without an independently playable Epic build).
bool IsVisibleLibraryGame(const CatalogItem& item);

}  // namespace playden::epic
