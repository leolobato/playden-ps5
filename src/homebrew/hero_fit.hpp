// hero_fit.hpp - Where a store's hero picture goes in a band of another shape.
// Copyright (C) 2026 Leo Lobato
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui/components/layout.hpp"

#include <cstdint>

namespace playden::homebrew {

// The rectangle a width x height hero is drawn into so it fills `band` without stretching: centred and as small as
// covers the band, for the caller to clip to the band. Heroes differ in shape by store (Steam's is about 3.1:1,
// Epic's 16:9) and the details band is 1920x620. An unknown size fills the band as before.
// `above`: the share of a taller picture's overflow clipped above the band (0.5 centres it, 0 keeps its top).
inline hui::gfx::Rect HeroPicture(const hui::gfx::Rect& band, std::uint32_t width, std::uint32_t height,
                                  float above = 0.5F) {
  if (width == 0 || height == 0) return band;
  auto picture = hui::ui::aspect_fill(band, static_cast<float>(width) / static_cast<float>(height));
  if (picture.h > band.h) picture.y = band.y - (picture.h - band.h) * above;
  return picture;
}

// EA's key art is a 16:9 poster whose faces and logo sit high: a quarter of its overflow is clipped above the band,
// three quarters below.
inline constexpr float kEaHeroAbove = 0.25F;

}  // namespace playden::homebrew
