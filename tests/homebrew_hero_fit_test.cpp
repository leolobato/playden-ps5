// homebrew_hero_fit_test.cpp - A store hero fills the details band without stretching.
// Copyright (C) 2026 Leo Lobato
// SPDX-License-Identifier: GPL-3.0-or-later

#include "homebrew/hero_fit.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace {

#define CHECK(condition)                                                          \
  do {                                                                            \
    if (!(condition)) {                                                           \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #condition); \
      std::exit(1);                                                               \
    }                                                                             \
  } while (false)

bool Near(float a, float b) { return std::fabs(a - b) < 0.01F; }

}  // namespace

int main() {
  using playden::homebrew::HeroPicture;
  const hui::gfx::Rect band{0.0F, 0.0F, 1920.0F, 620.0F};

  // Epic's 16:9 hero (1280x720) is as wide as the band and taller, centred: its top and bottom are clipped.
  const auto epic = HeroPicture(band, 1280, 720);
  CHECK(Near(epic.w, 1920.0F) && Near(epic.h, 1080.0F));
  CHECK(Near(epic.x, 0.0F) && Near(epic.y, -230.0F));
  CHECK(Near(epic.w / epic.h, 1280.0F / 720.0F));

  // A picture wider than the band is as tall as the band, its sides clipped.
  const auto wide = HeroPicture(band, 3840, 620);
  CHECK(Near(wide.h, 620.0F) && Near(wide.w, 3840.0F) && Near(wide.x, -960.0F) && Near(wide.y, 0.0F));

  // A hero of the band's own shape (GOG's 1920x620 crop) fills it exactly.
  const auto same = HeroPicture(band, 1920, 620);
  CHECK(Near(same.x, 0.0F) && Near(same.y, 0.0F) && Near(same.w, 1920.0F) && Near(same.h, 620.0F));

  // EA's key art keeps more of its top: a quarter of the 460 px overflow above, the rest below.
  const auto ea = HeroPicture(band, 1280, 720, playden::homebrew::kEaHeroAbove);
  CHECK(Near(ea.w, 1920.0F) && Near(ea.h, 1080.0F) && Near(ea.x, 0.0F) && Near(ea.y, -115.0F));
  // Kept at its top, or a picture no taller than the band: nothing clipped above.
  CHECK(Near(HeroPicture(band, 1280, 720, 0.0F).y, 0.0F));
  CHECK(Near(HeroPicture(band, 3840, 620, 0.0F).y, 0.0F) && Near(HeroPicture(band, 3840, 620, 0.0F).x, -960.0F));

  // Unknown size: the band, as before.
  const auto unknown = HeroPicture(band, 0, 0);
  CHECK(Near(unknown.w, 1920.0F) && Near(unknown.h, 620.0F));

  std::puts("homebrew_hero_fit: ok");
  return 0;
}
