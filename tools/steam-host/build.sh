#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds Playden's Steam hosts from core/shc.c and win/{host,ceg_host}.c with clang and lld-link (no Windows SDK or C
# runtime: the kernel32 and advapi32 import libraries come from the .def files here):
#   runtime/steam-host/steam.exe     (64-bit, normal Online games)
#   runtime/steam-host/steam-ceg.exe (32-bit, Steam CEG games: loads 32-bit SteamService.dll in-process)
# Needs LLVM 18 on PATH (PATH="$(brew --prefix llvm@18)/bin:$PATH").
# Reproducible: update kSteamHostSha256 and kSteamCegHostSha256 in src/runtime/steam_host.h after a change.
set -eu
# Prefer the documented LLVM 18 toolchain when installed via Homebrew so builds are bit-for-bit reproducible.
if [ -d /opt/homebrew/opt/llvm@18/bin ]; then
  PATH="/opt/homebrew/opt/llvm@18/bin:$PATH"
elif [ -d /usr/local/opt/llvm@18/bin ]; then
  PATH="/usr/local/opt/llvm@18/bin:$PATH"
fi
here=$(cd "$(dirname "$0")" && pwd)
dist="$here/../../runtime/steam-host"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir -p "$dist"

# 64-bit host (steam.exe)
llvm-dlltool -m i386:x86-64 -k -d "$here/kernel32.def" -l "$work/kernel32.lib"
llvm-dlltool -m i386:x86-64 -k -d "$here/advapi32.def" -l "$work/advapi32.lib"
flags64="--target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin -fno-stack-protector -mno-stack-arg-probe -Wall -Wextra -Werror"
objects64=""
for source in "$here/core/shc.c" "$here/win/host.c"; do
  object="$work/$(basename "$source" .c)_64.o"
  # shellcheck disable=SC2086
  clang $flags64 -I"$here/core" -c "$source" -o "$object"
  objects64="$objects64 $object"
done
# shellcheck disable=SC2086
lld-link /nodefaultlib /entry:Entry /subsystem:windows /brepro /opt:ref /debug:none \
  /out:"$dist/steam.exe" $objects64 "$work/kernel32.lib" "$work/advapi32.lib"

# 32-bit CEG host (steam-ceg.exe)
llvm-dlltool -m i386 -k -d "$here/kernel32_x86.def" -l "$work/kernel32_x86.lib"
llvm-dlltool -m i386 -k -d "$here/advapi32_x86.def" -l "$work/advapi32_x86.lib"
flags32="--target=i686-pc-windows-msvc -O2 -ffreestanding -fno-builtin -fno-stack-protector -mno-stack-arg-probe -Wall -Wextra -Werror"
objects32=""
for source in "$here/core/shc.c" "$here/win/ceg_host.c"; do
  object="$work/$(basename "$source" .c)_32.o"
  # shellcheck disable=SC2086
  clang $flags32 -I"$here/core" -c "$source" -o "$object"
  objects32="$objects32 $object"
done
# shellcheck disable=SC2086
lld-link /nodefaultlib /entry:Entry@0 /subsystem:windows /safeseh:no /machine:x86 /brepro /opt:ref /debug:none \
  /out:"$dist/steam-ceg.exe" $objects32 "$work/kernel32_x86.lib" "$work/advapi32_x86.lib"

shasum -a 256 "$dist/steam.exe" "$dist/steam-ceg.exe" 2>/dev/null || sha256sum "$dist/steam.exe" "$dist/steam-ceg.exe"
