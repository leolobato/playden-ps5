// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// For a test built with rename=playden_test_rename and the like. glibc's headers would declare the test's functions
// with noexcept under those macros, and libstdc++'s <cstdio> undefines rename. Included first, so the headers declare
// the real functions, and the sources see the test's.
#undef fsync
#undef openat
#undef rename
#undef renameat
#undef unlink
#undef unlinkat
#include <cstdio>
#include <fcntl.h>
#include <unistd.h>
extern "C" {
int playden_test_fsync(int fd);
int playden_test_openat(int directory, const char* path, int flags, ...);
int playden_test_rename(const char* from, const char* to);
int playden_test_renameat(int from_dir, const char* from, int to_dir, const char* to);
int playden_test_unlink(const char* path);
int playden_test_unlinkat(int directory, const char* path, int flags);
}
#define fsync playden_test_fsync
#define openat playden_test_openat
#define rename playden_test_rename
#define renameat playden_test_renameat
#define unlink playden_test_unlink
#define unlinkat playden_test_unlinkat
