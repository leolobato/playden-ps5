// SPDX-License-Identifier: GPL-3.0-or-later
#include "epic/catalog_cache.h"

#include "epic/session_store.h"
#include "library/store.h"
#include "platform/directory_walk.h"
#include "platform/managed_directory.h"
#include "platform/ps5/title_allow_list.h"

#include <algorithm>
#include <cerrno>
#include <dirent.h>
#include <filesystem>
#include <map>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>
#include <utility>

namespace playden::epic {
namespace {

namespace fs = std::filesystem;
using platform::DirectoryPolicy;
using platform::ManagedDirectory;

constexpr std::uint8_t kMagic[8] = {'P', 'D', 'E', 'P', 'I', 'C', 'C', 1};
// 2: the catalog item's program names. A format 1 file still reads, without them.
constexpr std::uint8_t kVersion = 2;
constexpr std::uint8_t kVersionWithoutProcessNames = 1;
constexpr std::size_t kHeaderBytes = sizeof(kMagic) + 1 + 4 + 4;
constexpr std::size_t kMaxTitleBytes = 512;
constexpr std::size_t kMaxDescriptionBytes = 16 * 1024;
constexpr std::size_t kMaxDeveloperBytes = 512;
constexpr std::size_t kMaxFieldBytes = 1024;
constexpr std::size_t kMaxListEntries = 512;

std::uint32_t Crc32(const std::uint8_t* data, std::size_t size) {
  std::uint32_t crc = 0xFFFFFFFFu;
  for (std::size_t i = 0; i < size; ++i) {
    crc ^= data[i];
    for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  }
  return crc ^ 0xFFFFFFFFu;
}

void Put32(Bytes& out, std::uint32_t value) {
  for (int shift = 0; shift < 32; shift += 8) out.push_back(static_cast<std::uint8_t>(value >> shift));
}

void Put64(Bytes& out, std::uint64_t value) {
  for (int shift = 0; shift < 64; shift += 8) out.push_back(static_cast<std::uint8_t>(value >> shift));
}

std::uint32_t Get32(const std::uint8_t* data) {
  return std::uint32_t{data[0]} | (std::uint32_t{data[1]} << 8) | (std::uint32_t{data[2]} << 16) |
         (std::uint32_t{data[3]} << 24);
}

std::uint64_t Get64(const std::uint8_t* data) {
  return static_cast<std::uint64_t>(Get32(data)) | (static_cast<std::uint64_t>(Get32(data + 4)) << 32);
}

void PutString(Bytes& out, const std::string& text) {
  Put32(out, static_cast<std::uint32_t>(text.size()));
  out.insert(out.end(), text.begin(), text.end());
}

bool TakeString(const Bytes& bytes, std::size_t* offset, std::size_t max, std::string* out) {
  if (bytes.size() - *offset < 4) return false;
  const std::size_t size = Get32(bytes.data() + *offset);
  *offset += 4;
  if (size > max || bytes.size() - *offset < size) return false;
  out->assign(reinterpret_cast<const char*>(bytes.data() + *offset), size);
  *offset += size;
  return true;
}

void PutStringList(Bytes& out, const std::vector<std::string>& items) {
  Put32(out, static_cast<std::uint32_t>(items.size()));
  for (const auto& s : items) PutString(out, s);
}

bool TakeStringList(const Bytes& bytes, std::size_t* offset, std::size_t max_items, std::size_t max_each,
                    std::vector<std::string>* out) {
  if (bytes.size() - *offset < 4) return false;
  const std::size_t count = Get32(bytes.data() + *offset);
  *offset += 4;
  if (count > max_items) return false;
  out->clear();
  out->reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    std::string entry;
    if (!TakeString(bytes, offset, max_each, &entry)) return false;
    out->push_back(std::move(entry));
  }
  return true;
}

bool ValidCatalogId(std::string_view id) { return GameId{Store::kEpic, std::string(id)}.valid(); }

bool SafeNamespace(std::string_view ns) {
  if (ns.empty() || ns.size() > 128) return false;
  for (const char c : ns) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
                    c == '_' || c == '.';
    if (!ok) return false;
  }
  return ns != "." && ns != "..";
}

bool Blank(std::string_view text) {
  for (const char c : text) {
    if (c != ' ' && c != '\t' && c != '\n' && c != '\r') return false;
  }
  return true;
}

std::string LowerAscii(std::string_view text) {
  std::string out(text);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

bool ValidCached(const CachedCatalogItem& cached) {
  const auto& item = cached.item;
  if (!ValidCatalogId(item.id) || !SafeNamespace(item.namespace_id) || Blank(item.title)) return false;
  if (item.title.size() > kMaxTitleBytes || item.description.size() > kMaxDescriptionBytes ||
      item.developer.size() > kMaxDeveloperBytes || item.main_game_catalog_id.size() > 64 ||
      item.folder_name.size() > kMaxFieldBytes || item.third_party_store.size() > kMaxFieldBytes ||
      item.additional_command_line.size() > kMaxFieldBytes) {
    return false;
  }
  if (!item.cover_url.empty() && (!IsAllowedEpicImageUrl(item.cover_url) || item.cover_url.size() > kMaxFieldBytes * 2))
    return false;
  if (!item.hero_url.empty() && (!IsAllowedEpicImageUrl(item.hero_url) || item.hero_url.size() > kMaxFieldBytes * 2))
    return false;
  if (item.dlc_catalog_ids.size() > kMaxListEntries || item.categories.size() > kMaxListEntries) return false;
  for (const auto& dlc : item.dlc_catalog_ids) {
    if (!ValidCatalogId(dlc)) return false;
  }
  for (const auto& cat : item.categories) {
    if (cat.empty() || cat.size() > 256) return false;
  }
  if (item.process_names.size() > kMaxProcessNames) return false;
  for (const auto& name : item.process_names) {
    if (name.empty() || name.size() > kMaxProcessNameBytes || name != LowerAscii(name)) return false;
  }
  return true;
}

enum class FolderState { kOpen, kMissing, kUnsafe };

FolderState OpenCatalogFolder(const std::string& user_root, bool create, std::optional<ManagedDirectory>* out) {
  const fs::path root(user_root);
  if (user_root.empty() || user_root.find('\0') != std::string::npos || !root.is_absolute() ||
      root.lexically_normal() != root || !root.has_filename()) {
    return FolderState::kUnsafe;
  }
  errno = 0;
  auto folder = ManagedDirectory::Open(root, DirectoryPolicy::kApprovedTree);
  if (!folder) return errno == ENOENT ? FolderState::kMissing : FolderState::kUnsafe;
  for (const char* name : {kSessionFolderName, kCatalogFolderName}) {
    struct stat seen{};
    const bool existed = folder->InspectChild(name, &seen);
    if (!existed) {
      if (errno != ENOENT) return FolderState::kUnsafe;
      if (!create) return FolderState::kMissing;
    }
    auto child = folder->OpenChild(name, DirectoryPolicy::kOpenTree, create, 0777);
    if (!child) return FolderState::kUnsafe;
    if (!existed && (!child->Sync() || !folder->Sync())) return FolderState::kUnsafe;
    folder = std::move(child);
  }
  *out = std::move(folder);
  return FolderState::kOpen;
}

bool HasCategoryPrefixOrExact(const CatalogItem& item, std::string_view target) {
  for (const auto& cat : item.categories) {
    const auto lower = LowerAscii(cat);
    if (lower == target) return true;
    if (lower.size() > target.size() && lower.substr(0, target.size()) == target && lower[target.size()] == '/') {
      return true;
    }
  }
  return false;
}

}  // namespace

Bytes EncodeCatalogItem(const CachedCatalogItem& cached) {
  if (!ValidCached(cached)) return {};
  const auto& item = cached.item;
  Bytes payload;
  payload.reserve(512);
  Put64(payload, cached.fetched_at_unix_seconds);
  PutString(payload, item.id);
  PutString(payload, item.namespace_id);
  PutString(payload, item.title);
  PutString(payload, item.description);
  PutString(payload, item.developer);
  PutString(payload, item.cover_url);
  PutString(payload, item.hero_url);
  PutString(payload, item.main_game_catalog_id);
  PutStringList(payload, item.dlc_catalog_ids);
  PutStringList(payload, item.categories);
  PutString(payload, item.folder_name);
  PutString(payload, item.third_party_store);
  PutString(payload, item.additional_command_line);
  PutStringList(payload, item.process_names);
  const std::uint8_t flags =
      (item.can_run_offline ? 0x01u : 0u) | (item.requires_ownership_token ? 0x02u : 0u);
  payload.push_back(flags);

  if (kHeaderBytes + payload.size() > kMaxCachedCatalogBytes) return {};

  Bytes out;
  out.reserve(kHeaderBytes + payload.size());
  out.insert(out.end(), std::begin(kMagic), std::end(kMagic));
  out.push_back(kVersion);
  Put32(out, static_cast<std::uint32_t>(payload.size()));
  Put32(out, Crc32(payload.data(), payload.size()));
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}

bool DecodeCatalogItem(const Bytes& bytes, CachedCatalogItem* cached) {
  if (!cached || bytes.size() < kHeaderBytes || bytes.size() > kMaxCachedCatalogBytes) return false;
  for (std::size_t i = 0; i < sizeof(kMagic); ++i) {
    if (bytes[i] != kMagic[i]) return false;
  }
  const std::uint8_t version = bytes[sizeof(kMagic)];
  if (version != kVersion && version != kVersionWithoutProcessNames) return false;
  const std::uint32_t payload_size = Get32(bytes.data() + sizeof(kMagic) + 1);
  const std::uint32_t crc = Get32(bytes.data() + sizeof(kMagic) + 5);
  if (payload_size != bytes.size() - kHeaderBytes) return false;
  if (Crc32(bytes.data() + kHeaderBytes, payload_size) != crc) return false;

  std::size_t offset = kHeaderBytes;
  if (bytes.size() - offset < 8) return false;
  CachedCatalogItem decoded;
  decoded.fetched_at_unix_seconds = Get64(bytes.data() + offset);
  offset += 8;

  auto& item = decoded.item;
  if (!TakeString(bytes, &offset, 64, &item.id) ||
      !TakeString(bytes, &offset, 128, &item.namespace_id) ||
      !TakeString(bytes, &offset, kMaxTitleBytes, &item.title) ||
      !TakeString(bytes, &offset, kMaxDescriptionBytes, &item.description) ||
      !TakeString(bytes, &offset, kMaxDeveloperBytes, &item.developer) ||
      !TakeString(bytes, &offset, kMaxFieldBytes * 2, &item.cover_url) ||
      !TakeString(bytes, &offset, kMaxFieldBytes * 2, &item.hero_url) ||
      !TakeString(bytes, &offset, 64, &item.main_game_catalog_id) ||
      !TakeStringList(bytes, &offset, kMaxListEntries, 64, &item.dlc_catalog_ids) ||
      !TakeStringList(bytes, &offset, kMaxListEntries, 256, &item.categories) ||
      !TakeString(bytes, &offset, kMaxFieldBytes, &item.folder_name) ||
      !TakeString(bytes, &offset, kMaxFieldBytes, &item.third_party_store) ||
      !TakeString(bytes, &offset, kMaxFieldBytes, &item.additional_command_line) ||
      (version == kVersion &&
       !TakeStringList(bytes, &offset, kMaxProcessNames, kMaxProcessNameBytes, &item.process_names)) ||
      bytes.size() - offset != 1) {
    return false;
  }
  const std::uint8_t flags = bytes[offset++];
  if ((flags & ~0x03u) != 0) return false;
  item.can_run_offline = (flags & 0x01u) != 0;
  item.requires_ownership_token = (flags & 0x02u) != 0;
  decoded.process_names_known = version == kVersion;
  if (!ValidCached(decoded)) return false;
  *cached = std::move(decoded);
  return true;
}

CatalogCache::CatalogCache(std::string user_root) : user_root_(std::move(user_root)) {}

std::optional<CachedCatalogItem> CatalogCache::Load(std::string_view namespace_id,
                                                    std::string_view catalog_item_id) const {
  if (!ValidCatalogId(catalog_item_id) || !SafeNamespace(namespace_id)) return std::nullopt;
  const auto uid = ps5::HoldEffectiveUid();
  return LoadHeld(namespace_id, catalog_item_id);
}

std::optional<CachedCatalogItem> CatalogCache::LoadIfFree(std::string_view namespace_id,
                                                          std::string_view catalog_item_id, bool* busy) const {
  *busy = false;
  if (!ValidCatalogId(catalog_item_id) || !SafeNamespace(namespace_id)) return std::nullopt;
  const auto uid = ps5::TryHoldEffectiveUid();
  if (!uid) {
    *busy = true;
    return std::nullopt;
  }
  return LoadHeld(namespace_id, catalog_item_id);
}

std::optional<CachedCatalogItem> CatalogCache::LoadHeld(std::string_view namespace_id,
                                                        std::string_view catalog_item_id) const {
  std::optional<ManagedDirectory> folder;
  if (OpenCatalogFolder(user_root_, false, &folder) != FolderState::kOpen) return std::nullopt;

  const int fd = folder->OpenRegularFile(std::string(catalog_item_id), true);
  if (fd < 0) return std::nullopt;
  struct stat info{};
  bool valid = ::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size >= 0 &&
               info.st_uid == ::geteuid() &&
               static_cast<std::uint64_t>(info.st_size) <= kMaxCachedCatalogBytes;
  Bytes bytes;
  std::uint8_t buffer[4096];
  while (valid) {
    const auto count = ::read(fd, buffer, sizeof(buffer));
    if (count < 0 && errno == EINTR) continue;
    if (count < 0 || static_cast<std::size_t>(count) > kMaxCachedCatalogBytes - bytes.size()) {
      valid = false;
      break;
    }
    if (count == 0) break;
    bytes.insert(bytes.end(), buffer, buffer + count);
  }
  ::close(fd);
  CachedCatalogItem decoded;
  if (!valid || !DecodeCatalogItem(bytes, &decoded) || decoded.item.namespace_id != namespace_id ||
      decoded.item.id != catalog_item_id) {
    return std::nullopt;
  }
  return decoded;
}

bool CatalogCache::Save(const CachedCatalogItem& cached) const {
  const auto uid = ps5::HoldEffectiveUid();
  return SaveHeld(cached);
}

bool CatalogCache::SaveIfFree(const CachedCatalogItem& cached, bool* busy) const {
  *busy = false;
  const auto uid = ps5::TryHoldEffectiveUid();
  if (!uid) {
    *busy = true;
    return false;
  }
  return SaveHeld(cached);
}

bool CatalogCache::SaveHeld(const CachedCatalogItem& cached) const {
  const Bytes bytes = EncodeCatalogItem(cached);
  if (bytes.empty()) return false;
  std::optional<ManagedDirectory> folder;
  if (OpenCatalogFolder(user_root_, true, &folder) != FolderState::kOpen) return false;
  return Storage(folder->path().string()).OpenTree().WriteDurable(cached.item.id, bytes).ok();
}

bool CatalogCache::Remove(std::string_view catalog_item_id) const {
  if (!ValidCatalogId(catalog_item_id)) return false;
  const auto uid = ps5::HoldEffectiveUid();
  std::optional<ManagedDirectory> folder;
  switch (OpenCatalogFolder(user_root_, false, &folder)) {
    case FolderState::kMissing: return true;
    case FolderState::kUnsafe: return false;
    case FolderState::kOpen: break;
  }
  const std::string name(catalog_item_id);
  struct stat info{};
  if (!folder->InspectChild(name, &info)) return errno == ENOENT;
  if (!S_ISREG(info.st_mode)) return false;
  return folder->RemoveRegularFile(name) && folder->Sync();
}

bool CatalogCache::Clear() const {
  const auto uid = ps5::HoldEffectiveUid();
  std::optional<ManagedDirectory> folder;
  switch (OpenCatalogFolder(user_root_, false, &folder)) {
    case FolderState::kMissing: return true;
    case FolderState::kUnsafe: return false;
    case FolderState::kOpen: break;
  }
  const int walk = platform::OpenDirectoryWalk(folder->path());
  if (walk < 0) return false;
  struct stat walked{}, held{};
  if (::fstat(walk, &walked) != 0 || ::fstat(folder->fd(), &held) != 0 || walked.st_dev != held.st_dev ||
      walked.st_ino != held.st_ino) {
    ::close(walk);
    return false;
  }
  DIR* listing = ::fdopendir(walk);
  if (!listing) {
    ::close(walk);
    return false;
  }
  std::vector<std::string> names;
  bool ok = true;
  for (;;) {
    errno = 0;
    const dirent* entry = ::readdir(listing);
    if (!entry) {
      if (errno != 0) ok = false;
      break;
    }
    const std::string name = entry->d_name;
    if (name != "." && name != "..") names.push_back(name);
  }
  ::closedir(listing);
  bool removed = false;
  for (const auto& name : names) {
    struct stat info{};
    if (!folder->InspectChild(name, &info)) {
      if (errno != ENOENT) ok = false;
      continue;
    }
    if (!S_ISREG(info.st_mode) || !folder->RemoveRegularFile(name)) {
      ok = false;
      continue;
    }
    removed = true;
  }
  if (removed && !folder->Sync()) ok = false;
  return ok;
}

AssetSelectionResult SelectLibraryAssets(const std::vector<Asset>& windows_assets,
                                         const std::vector<LibraryRecord>& library_records,
                                         const std::map<std::string, InstalledAssetBinding>& installed) {
  AssetSelectionResult out;

  // Map (namespace, catalog_item_id, app_name) and (namespace, catalog_item_id) to sandbox_type from library records.
  std::map<std::tuple<std::string, std::string, std::string>, std::string> exact_sandbox;
  std::map<std::pair<std::string, std::string>, std::string> item_sandbox;
  // The same for the acquisition date: the earliest one when an item has several records. By item only from a record
  // that names no app: one that names another app dates that one.
  std::map<std::tuple<std::string, std::string, std::string>, std::uint64_t> exact_acquired;
  std::map<std::pair<std::string, std::string>, std::uint64_t> item_acquired;
  const auto keep_earliest = [](auto& dates, auto key, std::uint64_t date) {
    const auto [entry, inserted] = dates.emplace(std::move(key), date);
    if (!inserted) entry->second = std::min(entry->second, date);
  };
  for (const auto& rec : library_records) {
    const std::string cid = LowerAscii(rec.catalog_item_id);
    if (rec.acquired_at) {
      if (!rec.app_name.empty())
        keep_earliest(exact_acquired, std::tuple(rec.namespace_id, cid, rec.app_name), *rec.acquired_at);
      else if (LowerAscii(rec.sandbox_type) != "mods")
        keep_earliest(item_acquired, std::pair(rec.namespace_id, cid), *rec.acquired_at);
    }
    if (!rec.app_name.empty()) exact_sandbox[{rec.namespace_id, cid, rec.app_name}] = rec.sandbox_type;
    if (!rec.sandbox_type.empty()) item_sandbox[{rec.namespace_id, cid}] = rec.sandbox_type;
  }

  std::map<std::string, std::vector<SelectedEpicAsset>> by_catalog_id;
  for (const auto& raw : windows_assets) {
    Asset asset = raw;
    asset.catalog_item_id = LowerAscii(asset.catalog_item_id);
    if (!ValidCatalogId(asset.catalog_item_id) || !SafeNamespace(asset.namespace_id) || asset.app_name.empty() ||
        LowerAscii(asset.namespace_id) == "ue") {
      ++out.filtered_non_game;
      continue;
    }
    std::string sandbox;
    if (const auto it = exact_sandbox.find({asset.namespace_id, asset.catalog_item_id, asset.app_name});
        it != exact_sandbox.end()) {
      sandbox = it->second;
    } else if (const auto it2 = item_sandbox.find({asset.namespace_id, asset.catalog_item_id});
               it2 != item_sandbox.end()) {
      sandbox = it2->second;
    }
    if (LowerAscii(sandbox) == "mods") {
      ++out.filtered_non_game;
      continue;
    }
    std::optional<std::uint64_t> acquired;
    if (const auto it = exact_acquired.find({asset.namespace_id, asset.catalog_item_id, asset.app_name});
        it != exact_acquired.end()) {
      acquired = it->second;
    } else if (const auto it2 = item_acquired.find({asset.namespace_id, asset.catalog_item_id});
               it2 != item_acquired.end()) {
      acquired = it2->second;
    }
    by_catalog_id[asset.catalog_item_id].push_back(SelectedEpicAsset{std::move(asset), std::move(sandbox), acquired});
  }

  for (auto& [cid, group] : by_catalog_id) {
    // Sort canonically so response order can never affect which asset wins.
    std::sort(group.begin(), group.end(), [](const SelectedEpicAsset& a, const SelectedEpicAsset& b) {
      return std::tie(a.asset.namespace_id, a.asset.app_name, a.asset.asset_id, a.asset.build_version) <
             std::tie(b.asset.namespace_id, b.asset.app_name, b.asset.asset_id, b.asset.build_version);
    });
    // Drop identical (namespace_id, app_name) repeats returned by the API.
    group.erase(std::unique(group.begin(), group.end(),
                            [](const SelectedEpicAsset& a, const SelectedEpicAsset& b) {
                              return a.asset.namespace_id == b.asset.namespace_id &&
                                     a.asset.app_name == b.asset.app_name;
                            }),
                group.end());

    std::size_t chosen = 0;
    if (group.size() > 1) {
      if (const auto bound = installed.find(cid); bound != installed.end()) {
        for (std::size_t i = 0; i < group.size(); ++i) {
          if (group[i].asset.namespace_id == bound->second.namespace_id &&
              group[i].asset.app_name == bound->second.app_name) {
            chosen = i;
            break;
          }
        }
      }
      for (std::size_t i = 0; i < group.size(); ++i) {
        if (i != chosen) out.duplicates.push_back(DuplicateCatalogClaim{cid, group[chosen].asset, group[i].asset});
      }
    }
    out.candidates.push_back(std::move(group[chosen]));
  }

  return out;
}

bool IsVisibleLibraryGame(const CatalogItem& item) {
  if (!ValidCatalogId(item.id) || Blank(item.title)) return false;
  if (LowerAscii(item.namespace_id) == "ue") return false;
  if (item.is_dlc()) return false;
  if (!item.third_party_store.empty()) return false;
  if (HasCategoryPrefixOrExact(item, "mods") || HasCategoryPrefixOrExact(item, "digitalextras") ||
      HasCategoryPrefixOrExact(item, "engines") || HasCategoryPrefixOrExact(item, "plugins") ||
      HasCategoryPrefixOrExact(item, "projects") || HasCategoryPrefixOrExact(item, "assets") ||
      HasCategoryPrefixOrExact(item, "codeplugins")) {
    return false;
  }
  if (HasCategoryPrefixOrExact(item, "addons") && !HasCategoryPrefixOrExact(item, "games")) return false;
  return true;
}

}  // namespace playden::epic
