// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// The nanosecond times of a struct stat: macOS names them st_*timespec, Linux and the PS5 st_*tim.
#include <ctime>
#include <sys/stat.h>

namespace playden::platform {
#if defined(__APPLE__)
inline const struct timespec& ModifiedTime(const struct stat& info) { return info.st_mtimespec; }
inline const struct timespec& AccessedTime(const struct stat& info) { return info.st_atimespec; }
#else
inline const struct timespec& ModifiedTime(const struct stat& info) { return info.st_mtim; }
inline const struct timespec& AccessedTime(const struct stat& info) { return info.st_atim; }
#endif
}  // namespace playden::platform
