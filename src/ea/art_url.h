// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// EA app artwork URLs: HTTPS addresses on EA's image server (app-images.ea.com, the EA app's own). A picture EA says
// fits the artwork decoder's limits (sides and pixels within kMaxEaOriginalSide and kMaxEaOriginalPixels, a JPEG or PNG)
// is fetched as it is, with no
// query: the server answers it straight from its cache. Another gets a resize query, which the server works on before it
// answers (over a second the first time): a 9:16 pack art becomes a 600x900 cover, a 16:9 key art a 1280x720 hero.
// Any other query is refused, so an original's address carries none, and its kind isn't in it.
//
// Header-only and without std::regex so the UI model and artwork cache can validate them without linking playden_ea.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace playden::ea {

// kOriginal: a picture fetched as it is, cover or hero (a tall one is cropped to a cover's shape where it is decoded).
enum class EaArtKind { kCover, kHero, kOriginal };

inline constexpr std::string_view kEaImageHost = "app-images.ea.com";
inline constexpr std::string_view kEaCoverQuery = "?w=600&h=900&fm=jpg&fit=fill";
inline constexpr std::string_view kEaHeroQuery = "?w=1280&h=720&fm=jpg&fit=fill";
inline constexpr std::size_t kMaxEaArtUrlBytes = 1024;
// The artwork decoder's limits: on a side (kMaxArtworkDimension), and on the decoded picture, 4 bytes a pixel
// (kMaxArtworkImageBytes). A 1920x1080 key art is over the second: it is resized.
inline constexpr std::uint32_t kMaxEaOriginalSide = 1920;
inline constexpr std::uint64_t kMaxEaOriginalPixels = 5ull * 1024 * 1024 / 4;

// https://app-images.ea.com/<path>, the path printable ASCII without spaces, '\', '#' or "..".
inline bool IsAllowedEaImageUrl(std::string_view url) {
  constexpr std::string_view kPrefix = "https://app-images.ea.com/";
  if (url.size() <= kPrefix.size() || url.size() > kMaxEaArtUrlBytes || url.substr(0, kPrefix.size()) != kPrefix)
    return false;
  for (const char c : url)
    if (c <= ' ' || c > '~' || c == '\\' || c == '#') return false;
  return url.find("..") == std::string_view::npos;
}

// Whether a picture's address names a JPEG or PNG file (by its extension, any case).
inline bool EaImageExtensionDecodes(std::string_view base) {
  const auto slash = base.rfind('/');
  const auto dot = base.rfind('.');
  if (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash)) return false;
  std::string extension;
  for (const char c : base.substr(dot + 1)) extension.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c);
  return extension == "jpg" || extension == "jpeg" || extension == "png";
}

// The address Playden fetches an allowed EA image at, its query dropped: as it is when EA gives its size and it fits
// (`width`, `height` 1..kMaxEaOriginalSide, at most kMaxEaOriginalPixels, a JPEG or PNG), else with the resize query
// for its kind (kCover or kHero). Empty when the URL isn't allowed.
inline std::string MakeEaArtUrl(std::string_view raw_url, EaArtKind kind, std::uint32_t width = 0,
                                std::uint32_t height = 0) {
  if (!IsAllowedEaImageUrl(raw_url)) return {};
  const auto cut = raw_url.find('?');
  const auto base = cut == std::string_view::npos ? raw_url : raw_url.substr(0, cut);
  if (width > 0 && height > 0 && width <= kMaxEaOriginalSide && height <= kMaxEaOriginalSide &&
      static_cast<std::uint64_t>(width) * height <= kMaxEaOriginalPixels && EaImageExtensionDecodes(base))
    return std::string(base);
  const auto query = kind == EaArtKind::kHero ? kEaHeroQuery : kEaCoverQuery;
  if (base.size() + query.size() > kMaxEaArtUrlBytes) return {};
  std::string out;
  out.reserve(base.size() + query.size());
  out.append(base);
  out.append(query);
  return out;
}

// Whether url is an address MakeEaArtUrl makes: an original (kOriginal) or a resized cover or hero.
inline bool IsEaArtUrl(std::string_view url, EaArtKind* kind = nullptr) {
  if (!IsAllowedEaImageUrl(url)) return false;
  const auto q = url.find('?');
  if (q == std::string_view::npos) {
    if (!EaImageExtensionDecodes(url)) return false;
    if (kind) *kind = EaArtKind::kOriginal;
    return true;
  }
  const auto query = url.substr(q);
  if (query != kEaCoverQuery && query != kEaHeroQuery) return false;
  if (kind) *kind = query == kEaHeroQuery ? EaArtKind::kHero : EaArtKind::kCover;
  return true;
}

inline bool IsEaArtUrl(std::string_view url, EaArtKind expected) {
  EaArtKind actual = EaArtKind::kCover;
  return IsEaArtUrl(url, &actual) && actual == expected;
}

}  // namespace playden::ea
