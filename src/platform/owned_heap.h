// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Live bytes in the PS5 app's owned heap: ps5-opengl's 128 MiB mspace (native-app/app_heap.c) that the app's
// allocations come from, and whose exhaustion ends the app. Read from its exported counter when the build links it.

#include <cstddef>
#include <optional>

#if defined(__ELF__)
extern "C" std::size_t ps5_opengl_heap_live_bytes(void) __attribute__((weak));
#endif

namespace playden::platform {

// Nothing on the Mac and in host tests (no owned heap there).
inline std::optional<std::size_t> OwnedHeapLiveBytes() {
#if defined(__ELF__)
  if (ps5_opengl_heap_live_bytes) return ps5_opengl_heap_live_bytes();
#endif
  return std::nullopt;
}

}  // namespace playden::platform
