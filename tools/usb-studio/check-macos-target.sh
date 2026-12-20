#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Usage: check-macos-target.sh PlaydenUSBStudio.app
# Fails when any Mach-O in the bundle needs a newer macOS than STUDIO_MACOS_TARGET in
# CMakeLists.txt, or when Info.plist doesn't name that version. Run it on the built app and
# again after macdeployqt, which copies in Qt frameworks built for their own minimum.
set -eu
app=${1:?usage: check-macos-target.sh PlaydenUSBStudio.app}
here=$(cd "$(dirname "$0")" && pwd)
target=$(sed -n 's/^set(STUDIO_MACOS_TARGET \([0-9.]*\))$/\1/p' "$here/CMakeLists.txt")
[ -n "$target" ] || { echo "STUDIO_MACOS_TARGET not found in CMakeLists.txt" >&2; exit 2; }
[ -d "$app/Contents" ] || { echo "$app is not an app bundle" >&2; exit 2; }

# 0 when version $1 is newer than $2.
newer() {
    awk -v a="$1" -v b="$2" 'BEGIN {
        n = split(a, x, "."); m = split(b, y, "."); if (m > n) n = m
        for (i = 1; i <= n; i++) { if (x[i] + 0 > y[i] + 0) exit 0; if (x[i] + 0 < y[i] + 0) exit 1 }
        exit 1 }'
}

status=0
plist=$(/usr/libexec/PlistBuddy -c 'Print :LSMinimumSystemVersion' "$app/Contents/Info.plist" 2>/dev/null || true)
if [ "$plist" != "$target" ]; then
    echo "Info.plist LSMinimumSystemVersion is '${plist:-missing}', expected $target"
    status=1
fi
checked=0
list=$(mktemp)
trap 'rm -f "$list"' EXIT
find "$app" -type f > "$list"
while IFS= read -r file; do
    kind=$(file -b "$file") || { echo "${file#"$app"/}: file failed"; status=1; continue; }
    case $kind in *Mach-O*) ;; *) continue ;; esac
    checked=$((checked + 1))
    archs=$(lipo -archs "$file" 2>/dev/null) || { echo "${file#"$app"/}: lipo failed"; status=1; continue; }
    for arch in $archs; do
        # LC_BUILD_VERSION prints "minos X", the older LC_VERSION_MIN_MACOSX "version X".
        if ! build=$(vtool -arch "$arch" -show-build "$file" 2>/dev/null); then
            echo "${file#"$app"/} ($arch): vtool failed"
            status=1
            continue
        fi
        minos=$(printf '%s\n' "$build" |
            awk '/cmd LC_BUILD_VERSION|cmd LC_VERSION_MIN_MACOSX/ { want = 1 }
                 want && ($1 == "minos" || $1 == "version") { print $2; exit }')
        if [ -z "$minos" ]; then
            echo "${file#"$app"/} ($arch): no minimum macOS version"
            status=1
        elif newer "$minos" "$target"; then
            echo "${file#"$app"/} ($arch): needs macOS $minos, newer than $target"
            status=1
        fi
    done
done < "$list"
[ "$checked" -gt 0 ] || { echo "no Mach-O files in $app"; status=1; }
[ "$status" -ne 0 ] || echo "$checked Mach-O files open on macOS $target"
exit "$status"
