// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// EA app artwork URLs: HTTPS addresses on EA's image server (app-images.ea.com, the EA app's own), plus the resized
// cover and hero shapes Playden asks for, so decoded RGBA stays within the artwork decoder's limits. The server resizes
// on request (w, h, fit) and answers JPEG with fm=jpg: a 9:16 pack art becomes a 600x900 cover, a 16:9 key art a
// 1280x720 hero.
//
// Header-only and without std::regex so the UI model and artwork cache can validate them without linking playden_ea.

#include <cstddef>
#include <string>
#include <string_view>

namespace playden::ea {

enum class EaArtKind { kCover, kHero };

inline constexpr std::string_view kEaImageHost = "app-images.ea.com";
inline constexpr std::string_view kEaCoverQuery = "?w=600&h=900&fm=jpg&fit=fill";
inline constexpr std::string_view kEaHeroQuery = "?w=1280&h=720&fm=jpg&fit=fill";
inline constexpr std::size_t kMaxEaArtUrlBytes = 1024;

// https://app-images.ea.com/<path>, the path printable ASCII without spaces, '\', '#' or "..".
inline bool IsAllowedEaImageUrl(std::string_view url) {
  constexpr std::string_view kPrefix = "https://app-images.ea.com/";
  if (url.size() <= kPrefix.size() || url.size() > kMaxEaArtUrlBytes || url.substr(0, kPrefix.size()) != kPrefix)
    return false;
  for (const char c : url)
    if (c <= ' ' || c > '~' || c == '\\' || c == '#') return false;
  return url.find("..") == std::string_view::npos;
}

// Strips any query from an allowed EA image URL and appends Playden's resize query; empty when not allowed.
inline std::string MakeEaArtUrl(std::string_view raw_url, EaArtKind kind) {
  if (!IsAllowedEaImageUrl(raw_url)) return {};
  const auto cut = raw_url.find('?');
  const auto base = cut == std::string_view::npos ? raw_url : raw_url.substr(0, cut);
  const auto query = kind == EaArtKind::kHero ? kEaHeroQuery : kEaCoverQuery;
  if (base.size() + query.size() > kMaxEaArtUrlBytes) return {};
  std::string out;
  out.reserve(base.size() + query.size());
  out.append(base);
  out.append(query);
  return out;
}

// Whether url is a resized EA cover or hero URL as MakeEaArtUrl makes them.
inline bool IsEaArtUrl(std::string_view url, EaArtKind* kind = nullptr) {
  if (!IsAllowedEaImageUrl(url)) return false;
  const auto q = url.find('?');
  if (q == std::string_view::npos) return false;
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
