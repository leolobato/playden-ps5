#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds Playden's Epic cold-start launcher from core/elc.c and win/launch.c with clang and lld-link (no Windows SDK
# or C runtime: kernel32, ntdll and winhttp import libraries come from the .def files here):
#   runtime/epic-launch/epic-launch.exe (64-bit).
# Needs LLVM 18 on PATH (or Homebrew llvm@18).
set -eu
if [ -d /opt/homebrew/opt/llvm@18/bin ]; then
  PATH="/opt/homebrew/opt/llvm@18/bin:$PATH"
  export PATH
fi
here=$(cd "$(dirname "$0")" && pwd)
dist="$here/../../runtime/epic-launch"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir -p "$dist"

llvm-dlltool -m i386:x86-64 -k -d "$here/kernel32.def" -l "$work/kernel32.lib"
llvm-dlltool -m i386:x86-64 -k -d "$here/ntdll.def" -l "$work/ntdll.lib"
llvm-dlltool -m i386:x86-64 -k -d "$here/winhttp.def" -l "$work/winhttp.lib"

flags="--target=x86_64-pc-windows-msvc -O2 -ffreestanding -fno-builtin -fno-stack-protector -mno-stack-arg-probe -Wall -Wextra -Werror"
objects=""
for source in "$here/core/elc.c" "$here/win/launch.c"; do
  object="$work/$(basename "$source" .c).o"
  # shellcheck disable=SC2086
  clang $flags -I"$here/core" -c "$source" -o "$object"
  objects="$objects $object"
done

# shellcheck disable=SC2086
lld-link /nodefaultlib /entry:Entry /subsystem:windows /brepro /opt:ref /debug:none \
  /out:"$dist/epic-launch.exe" $objects "$work/kernel32.lib" "$work/ntdll.lib" "$work/winhttp.lib"

shasum -a 256 "$dist/epic-launch.exe" 2>/dev/null || sha256sum "$dist/epic-launch.exe"
