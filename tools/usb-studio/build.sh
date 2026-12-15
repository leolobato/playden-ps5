#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu
cd "$(dirname "$0")"
out=../../build/usb-studio
mkdir -p "$out"
name=Playden-USB-Studio.exe
"${CXX:-x86_64-w64-mingw32-g++}" -std=c++17 -O2 -Wall -Wextra -Werror \
    -municode -mwindows -static -s -Wl,--no-insert-timestamp \
    -o "$out/$name" main.cpp -lhid -ldinput8 -ldxguid -lcomdlg32 -lgdi32 -lshell32
cd "$out"
if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$name" > "$name.sha256"
else
    shasum -a 256 "$name" > "$name.sha256"
fi
