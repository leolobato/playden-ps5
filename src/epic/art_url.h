// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Epic Games Store artwork URLs: HTTPS addresses on Epic's image CDNs, plus the resized cover and hero shapes Playden
// asks for so decoded RGBA stays within the artwork decoder's 5 MiB / 1920px limits (Epic's raw DieselGameBox images
// are 2560x1440 and raw DieselGameBoxTall covers are 1200x1600).
//
// Header-only and without std::regex so the UI model and artwork cache can validate them without linking playden_epic.

#include <cstddef>
#include <string>
#include <string_view>

namespace playden::epic {

enum class EpicArtKind { kCover, kHero };

inline constexpr std::string_view kEpicCoverQuery = "?h=800&resize=1&w=600";
inline constexpr std::string_view kEpicHeroQuery = "?h=720&resize=1&w=1280";
inline constexpr std::size_t kMaxEpicArtUrlBytes = 1900;

namespace detail {

inline char LowerAsciiChar(char c) {
  return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

inline bool HostEndsWithLower(std::string_view host, std::string_view suffix) {
  if (host.size() < suffix.size()) return false;
  const std::size_t start = host.size() - suffix.size();
  for (std::size_t i = 0; i < suffix.size(); ++i) {
    if (LowerAsciiChar(host[start + i]) != suffix[i]) return false;
  }
  return true;
}

inline bool HostEqualsLower(std::string_view host, std::string_view expected) {
  return host.size() == expected.size() && HostEndsWithLower(host, expected);
}

}  // namespace detail

inline bool IsAllowedEpicImageUrl(std::string_view url) {
  constexpr std::string_view kScheme = "https://";
  if (url.size() <= kScheme.size() || url.size() > 4096 || url.substr(0, kScheme.size()) != kScheme) return false;
  for (const char c : url) {
    if (c <= ' ' || c > '~') return false;
  }
  const auto rest = url.substr(kScheme.size());
  const auto slash = rest.find_first_of("/?#");
  if (slash == std::string_view::npos || rest[slash] != '/') return false;
  const auto host = rest.substr(0, slash);
  if (host.empty() || host.find('@') != std::string_view::npos || host.find(':') != std::string_view::npos) {
    return false;
  }
  return detail::HostEqualsLower(host, "cdn1.epicgames.com") ||
         detail::HostEqualsLower(host, "cdn2.epicgames.com") ||
         detail::HostEndsWithLower(host, ".epicgames.com") ||
         detail::HostEndsWithLower(host, ".unrealengine.com") ||
         detail::HostEndsWithLower(host, ".epicgamescdn.com");
}

// Strips any query or fragment from an allowed Epic image URL and appends Playden's bounded resize query.
inline std::string MakeEpicArtUrl(std::string_view raw_url, EpicArtKind kind) {
  if (!IsAllowedEpicImageUrl(raw_url)) return {};
  const auto cut = raw_url.find_first_of("?#");
  const auto base = cut == std::string_view::npos ? raw_url : raw_url.substr(0, cut);
  const auto query = kind == EpicArtKind::kHero ? kEpicHeroQuery : kEpicCoverQuery;
  if (base.size() + query.size() > kMaxEpicArtUrlBytes) return {};
  std::string out;
  out.reserve(base.size() + query.size());
  out.append(base);
  out.append(query);
  return out;
}

// Checks whether `url` is a canonical resized Epic cover or hero URL produced by MakeEpicArtUrl.
inline bool IsEpicArtUrl(std::string_view url, EpicArtKind* kind = nullptr) {
  if (url.size() > kMaxEpicArtUrlBytes || url.find('#') != std::string_view::npos || !IsAllowedEpicImageUrl(url)) {
    return false;
  }
  const auto q = url.find('?');
  if (q == std::string_view::npos) return false;
  const auto query = url.substr(q);
  if (query == kEpicCoverQuery) {
    if (kind) *kind = EpicArtKind::kCover;
    return true;
  }
  if (query == kEpicHeroQuery) {
    if (kind) *kind = EpicArtKind::kHero;
    return true;
  }
  return false;
}

inline bool IsEpicArtUrl(std::string_view url, EpicArtKind expected) {
  EpicArtKind actual = EpicArtKind::kCover;
  return IsEpicArtUrl(url, &actual) && actual == expected;
}

}  // namespace playden::epic
