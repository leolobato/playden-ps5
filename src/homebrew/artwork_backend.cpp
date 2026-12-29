#include "homebrew/artwork_backend.hpp"

#include "ea/art_url.h"
#include "epic/art_url.h"
#include "gog/art_url.h"
#include "platform/managed_directory.h"
#include "platform/ps5/title_allow_list.h"
#include "runtime/artifact_hash.h"
#include "steam/backend/http_client.h"

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstddef>
#include <cstdlib>
#include <cstdint>
#include <cerrno>
#include <ctime>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>

namespace {

struct DecodeBudget {
  std::size_t limit = 0;
  std::size_t outstanding = 0;
};

struct alignas(std::max_align_t) AllocationHeader {
  std::size_t size = 0;
  DecodeBudget* owner = nullptr;
};

thread_local DecodeBudget* g_decode_budget = nullptr;

void* ArtworkAllocate(std::size_t size) {
  DecodeBudget* budget = g_decode_budget;
  if (!budget || size > budget->limit -
                            std::min(budget->outstanding, budget->limit) ||
      size > std::numeric_limits<std::size_t>::max() - sizeof(AllocationHeader))
    return nullptr;
  auto* header = static_cast<AllocationHeader*>(
      std::malloc(sizeof(AllocationHeader) + size));
  if (!header) return nullptr;
  header->size = size;
  header->owner = budget;
  budget->outstanding += size;
  return header + 1;
}

void ArtworkFree(void* allocation) {
  if (!allocation) return;
  auto* header = static_cast<AllocationHeader*>(allocation) - 1;
  if (header->owner)
    header->owner->outstanding -=
        std::min(header->size, header->owner->outstanding);
  std::free(header);
}

void* ArtworkReallocate(void* allocation, std::size_t size) {
  if (!allocation) return ArtworkAllocate(size);
  if (size == 0) {
    ArtworkFree(allocation);
    return nullptr;
  }
  auto* old_header = static_cast<AllocationHeader*>(allocation) - 1;
  DecodeBudget* budget = old_header->owner;
  if (!budget ||
      (size > old_header->size &&
       size - old_header->size >
           budget->limit - std::min(budget->outstanding, budget->limit)) ||
      size > std::numeric_limits<std::size_t>::max() - sizeof(AllocationHeader))
    return nullptr;
  auto* header = static_cast<AllocationHeader*>(
      std::realloc(old_header, sizeof(AllocationHeader) + size));
  if (!header) return nullptr;
  if (size >= header->size) budget->outstanding += size - header->size;
  else budget->outstanding -= header->size - size;
  header->size = size;
  header->owner = budget;
  return header + 1;
}

class DecodeBudgetScope {
 public:
  explicit DecodeBudgetScope(std::size_t limit)
      : prior_(g_decode_budget), budget_{limit, 0} {
    g_decode_budget = &budget_;
  }
  ~DecodeBudgetScope() { g_decode_budget = prior_; }

 private:
  DecodeBudget* prior_;
  DecodeBudget budget_;
};

}  // namespace

#define STB_IMAGE_STATIC
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_MALLOC(size) ArtworkAllocate(size)
#define STBI_REALLOC(pointer, size) ArtworkReallocate(pointer, size)
#define STBI_FREE(pointer) ArtworkFree(pointer)
#define STB_IMAGE_IMPLEMENTATION
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "stb_image.h"
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace playden::homebrew {
namespace {

constexpr std::uint32_t kArtworkTimeoutMs = 10'000;
// An EA picture fetched as it is must decode here (ea/art_url.h).
static_assert(ea::kMaxEaOriginalSide <= kMaxArtworkDimension &&
              ea::kMaxEaOriginalPixels * 4 <= kMaxArtworkImageBytes);
// Cached artwork expires after 14 days so updated Steam covers refresh.
constexpr std::time_t kArtworkCacheTtlSeconds = 14 * 24 * 3600;

bool CheckedImageBytes(int width, int height, std::size_t& bytes) {
  if (width <= 0 || height <= 0 ||
      width > static_cast<int>(kMaxArtworkDimension) ||
      height > static_cast<int>(kMaxArtworkDimension)) return false;
  const std::uint64_t value = static_cast<std::uint64_t>(width) *
                              static_cast<std::uint64_t>(height) * 4u;
  if (value > kMaxArtworkImageBytes ||
      value > std::numeric_limits<std::size_t>::max()) return false;
  bytes = static_cast<std::size_t>(value);
  return true;
}

// The game's own CDN art: its cover, its library hero and its logo, and nothing else; a GOG game's gamesdb picture
// (gog/art_url.h); or a friend's medium avatar, keyed by its hash alone.
bool CanonicalKey(const ArtworkKey& key) {
  if (key.account_generation != 0 && key.game_id == GameId{} && IsAvatarArtworkSource(key.source)) return true;
  if (key.account_generation == 0 || !key.game_id.valid() ||
      key.source.size() > kMaxArtworkSourceBytes) return false;
  if (key.game_id.store == Store::kGog) return gog::IsArtUrl(key.source);
  if (key.game_id.store == Store::kEpic) return epic::IsEpicArtUrl(key.source);
  if (key.game_id.store == Store::kEa) return ea::IsEaArtUrl(key.source);
  if (key.game_id.store != Store::kSteam) return false;
  const std::string base = "https://cdn.cloudflare.steamstatic.com/steam/apps/" +
                           ToKey(key.game_id) + "/";
  for (const char* name : {"library_600x900.jpg", "library_hero.jpg", "logo.png"})
    if (key.source == base + name) return true;
  // Steam achievement badge icons for this game's app ID.
  const std::string badge_base = "https://shared.fastly.steamstatic.com/community_assets/images/apps/" +
                                 ToKey(key.game_id) + "/";
  if (key.source.rfind(badge_base, 0) == 0) {
    const std::string_view file(key.source.data() + badge_base.size(), key.source.size() - badge_base.size());
    if (!file.empty() && file.size() <= 160 && file != "." && file != ".." &&
        file.find("..") == std::string_view::npos) {
      bool safe = true;
      for (const char ch : file) {
        const auto u = static_cast<unsigned char>(ch);
        if (u <= 0x20u || ch == '/' || ch == '\\' || ch == '?' || ch == '#' || ch == '%') {
          safe = false;
          break;
        }
      }
      if (safe) return true;
    }
  }
  return false;
}

std::string CacheFileName(const ArtworkKey& key) {
  if (std::string hash; key.account_generation != 0 && key.game_id == GameId{} && IsAvatarArtworkSource(key.source, &hash))
    return "avatar_" + hash + ".jpg";
  if (key.account_generation == 0 || !key.game_id.valid() || key.source.empty()) return {};
  // Named by the picture's hash (GOG games share pictures, and the hash names the content) and its size.
  if (key.game_id.store == Store::kGog) {
    std::string_view hash;
    gog::ArtKind kind = gog::ArtKind::kCover;
    if (!gog::IsArtUrl(key.source, &hash, &kind)) return {};
    return "gog_" + std::string(hash) + (kind == gog::ArtKind::kHero ? "_hero.jpg" : ".jpg");
  }
  if (key.game_id.store == Store::kEpic) {
    epic::EpicArtKind kind = epic::EpicArtKind::kCover;
    if (!epic::IsEpicArtUrl(key.source, &kind)) return {};
    const auto digest = runtime::HashArtifactBytes(key.source);
    if (!digest || digest->size() < 32) return {};
    return "epic_" + digest->substr(0, 32) + (kind == epic::EpicArtKind::kHero ? "_hero.jpg" : ".jpg");
  }
  if (key.game_id.store == Store::kEa) {
    ea::EaArtKind kind = ea::EaArtKind::kCover;
    if (!ea::IsEaArtUrl(key.source, &kind)) return {};
    const auto digest = runtime::HashArtifactBytes(key.source);
    if (!digest || digest->size() < 32) return {};
    return "ea_" + digest->substr(0, 32) +
           (kind == ea::EaArtKind::kHero ? "_hero.jpg" : kind == ea::EaArtKind::kOriginal ? "_full.img" : ".jpg");
  }
  if (key.game_id.store != Store::kSteam) return {};
  const std::string id = ToKey(key.game_id);
  if (id.empty()) return {};
  if (key.source.find("library_600x900.jpg") != std::string::npos) return id + "_600x900.jpg";
  if (key.source.find("library_hero.jpg") != std::string::npos) return id + "_hero.jpg";
  if (key.source.find("logo.png") != std::string::npos) return id + "_logo.png";
  if (key.source.find("/community_assets/images/apps/") != std::string::npos) {
    const auto digest = runtime::HashArtifactBytes(key.source);
    if (!digest || digest->size() < 32) return {};
    return "steam_badge_" + id + "_" + digest->substr(0, 32) + ".img";
  }
  return {};
}

ArtworkImage FrameToPortrait(const ArtworkImage& src, std::uint32_t target_w = 600, std::uint32_t target_h = 900) {
  if (src.width == 0 || src.height == 0 || src.width <= src.height) return src;
  ArtworkImage out;
  out.width = target_w;
  out.height = target_h;
  out.rgba.resize(target_w * target_h * 4, 0);

  // At least one row, so a very wide image still shows its banner.
  const int banner_h = std::max(1, static_cast<int>(target_w * src.height / src.width));
  const int offset_y = static_cast<int>((target_h - banner_h) / 2);
  const int bottom_margin = static_cast<int>(target_h) - (offset_y + banner_h);

  for (std::uint32_t y = 0; y < target_h; ++y) {
    for (std::uint32_t x = 0; x < target_w; ++x) {
      const std::size_t out_idx = (y * target_w + x) * 4;
      if (static_cast<int>(y) >= offset_y && static_cast<int>(y) < offset_y + banner_h) {
        const std::uint32_t sx = std::min(x * src.width / target_w, src.width - 1);
        const std::uint32_t sy = std::min((y - offset_y) * src.height / banner_h, src.height - 1);
        const std::size_t in_idx = (sy * src.width + sx) * 4;
        out.rgba[out_idx] = src.rgba[in_idx];
        out.rgba[out_idx + 1] = src.rgba[in_idx + 1];
        out.rgba[out_idx + 2] = src.rgba[in_idx + 2];
        out.rgba[out_idx + 3] = 255;
      } else {
        const std::uint32_t sx = std::min(x * src.width / target_w, src.width - 1);
        const std::uint32_t sy = (static_cast<int>(y) < offset_y) ? 0 : (src.height - 1);
        const std::size_t in_idx = (sy * src.width + sx) * 4;
        const float factor = (static_cast<int>(y) < offset_y)
            ? (offset_y > 0 ? (0.4f * static_cast<float>(y) / static_cast<float>(offset_y)) : 0.0f)
            : (bottom_margin > 0 ? (0.4f * static_cast<float>(target_h - 1 - y) / static_cast<float>(bottom_margin)) : 0.0f);
        out.rgba[out_idx] = static_cast<std::uint8_t>(src.rgba[in_idx] * factor);
        out.rgba[out_idx + 1] = static_cast<std::uint8_t>(src.rgba[in_idx + 1] * factor);
        out.rgba[out_idx + 2] = static_cast<std::uint8_t>(src.rgba[in_idx + 2] * factor);
        out.rgba[out_idx + 3] = 255;
      }
    }
  }
  return out;
}

// A picture taller than a cover (EA's 9:16 pack art, fetched as it is): its middle at the cover's 2:3, which the
// Library draws in a 2:3 card. Any other picture is returned as it is.
ArtworkImage CropToPortrait(const ArtworkImage& src) {
  if (src.width == 0 || src.height == 0 ||
      static_cast<std::uint64_t>(src.height) * 2 <= static_cast<std::uint64_t>(src.width) * 3)
    return src;
  const std::uint32_t height = static_cast<std::uint32_t>(static_cast<std::uint64_t>(src.width) * 3 / 2);
  const std::uint32_t top = (src.height - height) / 2;
  ArtworkImage out;
  out.width = src.width;
  out.height = height;
  const std::size_t row = static_cast<std::size_t>(src.width) * 4;
  out.rgba.assign(src.rgba.begin() + static_cast<std::ptrdiff_t>(top * row),
                  src.rgba.begin() + static_cast<std::ptrdiff_t>((top + height) * row));
  return out;
}

}  // namespace

struct HttpArtworkBackend::Cache {
  std::mutex mutex;
  std::optional<platform::ManagedDirectory> dir;

  // Only a save creates the folder, while it holds the effective UID.
  bool EnsureDir(const std::string& path, bool create) {
    if (dir && dir->Validate()) return true;
    if (path.empty()) return false;
    const std::filesystem::path target = std::filesystem::path(path).lexically_normal();
    // Open to FTP (#868): the app user's at any mode, created 0777, files 0666.
    dir = platform::ManagedDirectory::Open(target, platform::DirectoryPolicy::kOpenTree);
    if (dir || !create) return dir.has_value();

    const auto parent_path = target.parent_path();
    const auto child_name = target.filename().string();
    auto parent = platform::ManagedDirectory::Open(parent_path, platform::DirectoryPolicy::kApprovedTree);
    if (parent) {
      dir = parent->OpenChild(child_name, platform::DirectoryPolicy::kOpenTree, /*create=*/true, 0777);
      if (dir) return true;
    }
    return false;
  }

  // The cached file's bytes, and whether it is younger than the TTL.
  std::optional<std::vector<std::uint8_t>> Read(const std::string& path, const std::string& name, bool* fresh) {
    *fresh = false;
    if (!EnsureDir(path, false)) return std::nullopt;
    // Size and age come from the opened file: another backend may rename a new copy over it.
    const int fd = dir->OpenRegularFile(name);
    if (fd < 0) return std::nullopt;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        static_cast<std::size_t>(st.st_size) > kMaxArtworkTransferBytes) {
      ::close(fd);
      return std::nullopt;
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(st.st_size));
    std::size_t offset = 0;
    while (offset < bytes.size()) {
      const auto count = ::read(fd, bytes.data() + offset, bytes.size() - offset);
      if (count < 0 && errno == EINTR) continue;
      if (count <= 0) break;
      offset += static_cast<std::size_t>(count);
    }
    ::close(fd);
    if (offset != bytes.size()) return std::nullopt;
    const std::time_t now = std::time(nullptr);
    *fresh = now < st.st_mtime || now - st.st_mtime < kArtworkCacheTtlSeconds;
    return bytes;
  }

  // Writes a unique temporary file and renames it over the cached one. The title-icon builder
  // has its own backend, so two writers can save the same file at once. Another thread's root raise
  // would leave a root-owned folder or file that the app user can never use again, so a save that
  // can't hold the effective UID right away is skipped; the next load downloads the cover again.
  void Save(const std::string& path, const std::string& name, const std::vector<std::uint8_t>& bytes) {
    if (bytes.empty() || bytes.size() > kMaxArtworkTransferBytes) return;
    const auto uid = ps5::TryHoldEffectiveUid();
    if (!uid || !EnsureDir(path, true)) return;
    static std::atomic<std::uint64_t> sequence{0};
    const std::string temp_name = "." + name + "." + std::to_string(::getpid()) + "." +
                                  std::to_string(sequence.fetch_add(1)) + ".tmp";
    const int fd = dir->CreateExclusiveFile(temp_name, 0666);
    if (fd < 0) return;
    std::size_t offset = 0;
    bool written = true;
    while (offset < bytes.size()) {
      const auto count = ::write(fd, bytes.data() + offset, bytes.size() - offset);
      if (count < 0 && errno == EINTR) continue;
      if (count <= 0) { written = false; break; }
      offset += static_cast<std::size_t>(count);
    }
    const bool synced = written && ::fsync(fd) == 0;
    const bool closed = ::close(fd) == 0;
    if (synced && closed && dir->RenameChild(temp_name, *dir, name, /*replace_existing=*/true)) {
      dir->Sync();
      return;
    }
    dir->RemoveRegularFile(temp_name);
  }
};

std::optional<ArtworkImage> artwork_internal::DecodeArtworkWithAllocationBudget(
    const std::vector<std::uint8_t>& encoded, std::size_t allocation_limit) {
  if (encoded.empty() || encoded.size() > kMaxArtworkTransferBytes ||
      encoded.size() > static_cast<std::size_t>(INT_MAX) || allocation_limit == 0 ||
      allocation_limit > kMaxArtworkDecodeAllocationBytes) return std::nullopt;
  DecodeBudgetScope budget(allocation_limit);

  int width = 0;
  int height = 0;
  int components = 0;
  if (!stbi_info_from_memory(encoded.data(), static_cast<int>(encoded.size()),
                             &width, &height, &components)) return std::nullopt;
  std::size_t bytes = 0;
  if (!CheckedImageBytes(width, height, bytes)) return std::nullopt;

  int decoded_width = 0;
  int decoded_height = 0;
  int decoded_components = 0;
  stbi_uc* decoded = stbi_load_from_memory(
      encoded.data(), static_cast<int>(encoded.size()), &decoded_width,
      &decoded_height, &decoded_components, 4);
  if (!decoded) return std::nullopt;
  std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> pixels(decoded,
                                                              stbi_image_free);
  std::size_t decoded_bytes = 0;
  if (decoded_width != width || decoded_height != height ||
      !CheckedImageBytes(decoded_width, decoded_height, decoded_bytes) ||
      decoded_bytes != bytes) return std::nullopt;

  ArtworkImage image;
  image.width = static_cast<std::uint32_t>(decoded_width);
  image.height = static_cast<std::uint32_t>(decoded_height);
  image.rgba.assign(pixels.get(), pixels.get() + decoded_bytes);
  return image;
}

PlayerArtCheck CheckPlayerArt(const std::vector<std::uint8_t>& encoded) {
  static constexpr unsigned char kPngSignature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
  if (encoded.size() < sizeof(kPngSignature) || !std::equal(kPngSignature, kPngSignature + 8, encoded.begin()))
    return PlayerArtCheck::kNotPng;
  if (encoded.size() > kMaxPlayerArtBytes) return PlayerArtCheck::kTooLarge;
  int width = 0, height = 0, components = 0;
  if (!stbi_info_from_memory(encoded.data(), static_cast<int>(encoded.size()), &width, &height, &components) ||
      width <= 0 || height <= 0)
    return PlayerArtCheck::kUnreadable;
  if (static_cast<std::uint32_t>(width) > kMaxPlayerArtSide || static_cast<std::uint32_t>(height) > kMaxPlayerArtSide ||
      static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) > kMaxPlayerArtPixels)
    return PlayerArtCheck::kTooLarge;
  return PlayerArtCheck::kOk;
}

std::optional<ArtworkImage> DecodePlayerArt(const std::vector<std::uint8_t>& encoded) {
  if (CheckPlayerArt(encoded) != PlayerArtCheck::kOk) return std::nullopt;
  int width = 0, height = 0, components = 0;
  if (!stbi_info_from_memory(encoded.data(), static_cast<int>(encoded.size()), &width, &height, &components))
    return std::nullopt;
  // What stb holds at once: the compressed data, the inflated rows (each interlace pass's too), the image at its own
  // depth (16-bit pictures are two bytes a channel) and its 8-bit RGBA copy. At most about 170 MB, for a 4K 16-bit one.
  const std::size_t area = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  const std::size_t depth = stbi_is_16_bit_from_memory(encoded.data(), static_cast<int>(encoded.size())) ? 2 : 1;
  const bool interlaced = encoded.size() > 28 && encoded[28] != 0;  // IHDR's interlace method
  DecodeBudgetScope budget(encoded.size() + area * 4 * depth * (interlaced ? 2 : 1) + area * 4 * depth + area * 4 +
                           (4u << 20));
  stbi_uc* decoded = stbi_load_from_memory(encoded.data(), static_cast<int>(encoded.size()), &width, &height,
                                           &components, 4);
  if (!decoded) return std::nullopt;
  std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> pixels(decoded, stbi_image_free);
  if (width <= 0 || height <= 0 || static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) > kMaxPlayerArtPixels)
    return std::nullopt;
  ArtworkImage image;
  image.width = static_cast<std::uint32_t>(width);
  image.height = static_cast<std::uint32_t>(height);
  image.rgba.assign(pixels.get(), pixels.get() + static_cast<std::size_t>(width) * height * 4);
  return image;
}

std::optional<ArtworkImage> DecodeArtwork(
    const std::vector<std::uint8_t>& encoded) {
  return artwork_internal::DecodeArtworkWithAllocationBudget(
      encoded, kMaxArtworkDecodeAllocationBytes);
}

HttpArtworkBackend::HttpArtworkBackend(std::string ca_bundle, std::string cache_dir)
    : cache_dir_(std::move(cache_dir)),
      http_(std::make_unique<steam::HttpClient>(std::move(ca_bundle))),
      perform_([client = http_.get()](const steam::HttpRequest& request, const std::atomic<bool>& cancel) {
        return client->Perform(request, cancel);
      }),
      cache_(cache_dir_.empty() ? nullptr : std::make_unique<Cache>()) {}

HttpArtworkBackend::HttpArtworkBackend(Perform perform, std::string cache_dir)
    : cache_dir_(std::move(cache_dir)),
      perform_(std::move(perform)),
      cache_(cache_dir_.empty() ? nullptr : std::make_unique<Cache>()) {}

HttpArtworkBackend::~HttpArtworkBackend() = default;

std::optional<ArtworkImage> HttpArtworkBackend::Load(
    const ArtworkKey& key, const std::atomic<bool>& cancel) {
  if (!CanonicalKey(key) || cancel.load(std::memory_order_acquire))
    return std::nullopt;

  const bool steam_cover = key.game_id.store == Store::kSteam &&
                           key.source.find("library_600x900.jpg") != std::string::npos;
  const bool cover = steam_cover ||
                     (key.game_id.store == Store::kEpic && epic::IsEpicArtUrl(key.source, epic::EpicArtKind::kCover)) ||
                     (key.game_id.store == Store::kEa && ea::IsEaArtUrl(key.source, ea::EaArtKind::kCover));
  // A wide image in the cover slot is the header.jpg fallback: frame it as a portrait card.
  // An EA picture fetched as it is may be a 9:16 cover: cropped to 2:3 (a hero is wide, and stays as it is).
  const bool ea_original = key.game_id.store == Store::kEa && ea::IsEaArtUrl(key.source, ea::EaArtKind::kOriginal);
  const auto framed = [cover, ea_original](std::optional<ArtworkImage> image) {
    if (image && cover && image->width > image->height) image = FrameToPortrait(*image);
    if (image && ea_original) image = CropToPortrait(*image);
    return image;
  };
  const std::string file_name = cache_ ? CacheFileName(key) : std::string{};

  // A fresh cached copy is used without asking the CDN.
  std::optional<std::vector<std::uint8_t>> cached;
  bool fresh = false;
  if (!file_name.empty()) {
    std::lock_guard<std::mutex> lock(cache_->mutex);
    cached = cache_->Read(cache_dir_, file_name, &fresh);
  }
  if (cached && fresh)
    if (auto image = DecodeArtwork(*cached)) return framed(std::move(image));
  if (cancel.load(std::memory_order_acquire)) return std::nullopt;

  steam::HttpRequest request;
  request.method = steam::HttpMethod::kGet;
  request.url = key.source;
  request.timeout_ms = kArtworkTimeoutMs;
  request.max_response_bytes = kMaxArtworkTransferBytes;
  auto response = perform_(request, cancel);

  // A game with no portrait cover (a real 404, not a timeout or a 5xx) uses its header.jpg banner.
  if (steam_cover && response.ok() && response.status_code == 404 && !cancel.load(std::memory_order_acquire)) {
    request.url = "https://cdn.cloudflare.steamstatic.com/steam/apps/" + ToKey(key.game_id) + "/header.jpg";
    response = perform_(request, cancel);
  }

  // Only bytes that decode replace the cached copy, so a bad response never overwrites a good cover.
  if (response.ok() && response.status_code == 200) {
    if (auto image = DecodeArtwork(response.body)) {
      if (!file_name.empty()) {
        std::lock_guard<std::mutex> lock(cache_->mutex);
        cache_->Save(cache_dir_, file_name, response.body);
      }
      return framed(std::move(image));
    }
  }

  // Offline, or the CDN failed: an expired cached copy is better than none.
  if (cached && !fresh) return framed(DecodeArtwork(*cached));
  return std::nullopt;
}

}  // namespace playden::homebrew
