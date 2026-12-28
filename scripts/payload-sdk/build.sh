#!/usr/bin/env bash
# Build the PS5 payload SDK archive that dependencies.lock.json pins: the SDK project's own build of `master` at dfcd88c5 with
# crt1.o rebuilt from the same commit plus crt-lazy-iommu.patch. Every other file is the project's. Only needed to
# change the pin; scripts/fetch-deps.sh downloads the result.
# Usage: build.sh UPSTREAM.zip OUTPUT.zip
# Needs LLVM and LLD 22: brew install llvm@22 lld@22, or set LLVM_BINDIR (a folder) and LLD (the ld.lld file).
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
revision=dfcd88c5b30c6afd60a8ee771e46fef23e6a6aa0
upstream_sha256=523c315edfd47edbd8d96c50f144cb056406182a14b0efd588a301384a958f77
[[ $# == 2 ]] || { sed -n '2,7s/^# //p' "$0" >&2; exit 2; }
upstream=$1 output=$2
[[ $(shasum -a 256 "$upstream" | cut -d' ' -f1) == "$upstream_sha256" ]] || { echo "$upstream is not the SDK build at $revision" >&2; exit 1; }
llvm=${LLVM_BINDIR:-$(brew --prefix llvm@22)/bin}
lld=${LLD:-$(brew --prefix lld@22)/bin/ld.lld}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
git init -q "$work/sdk"
git -C "$work/sdk" fetch -q --depth 1 https://github.com/ps5-payload-dev/sdk.git "$revision"
git -C "$work/sdk" checkout -q FETCH_HEAD
crt() {
    local goal
    for goal in clean crt1.o; do
        make -C "$work/sdk/crt" "$goal" CC="$llvm/clang" AR="$llvm/llvm-ar" LD="$lld" LLVM_CONFIG="$llvm/llvm-config" >"$work/log" 2>&1 ||
            { cat "$work/log" >&2; exit 1; }
    done
}
# code OBJECT OUTPUT: the object's machine code as text, without the line that names the file.
code() {
    "$llvm/llvm-objdump" -dr --no-addresses "$1" > "$2.full"
    tail -n +4 "$2.full" > "$2"
    grep -q '<__kernel_init>:' "$2" || { echo "No code read from $1" >&2; exit 1; }
}
# This compiler must give the project's own code for the unpatched crt, so the patch is the only difference.
crt
unzip -p "$upstream" ps5-payload-sdk/target/lib/crt1.o > "$work/upstream-crt1.o"
code "$work/sdk/crt/crt1.o" "$work/ours"
code "$work/upstream-crt1.o" "$work/theirs"
cmp "$work/ours" "$work/theirs" || { echo "This LLVM builds another crt1.o than the SDK project's" >&2; exit 1; }
git -C "$work/sdk" apply "$here/crt-lazy-iommu.patch"
crt
python3 - "$upstream" "$output" "$work/sdk/crt/crt1.o" <<'PY'
import sys, zipfile
upstream, output, crt = sys.argv[1:]
replaced = 0
with zipfile.ZipFile(upstream) as source, zipfile.ZipFile(output, "w", zipfile.ZIP_DEFLATED) as target:
    for item in source.infolist():
        data = source.read(item)
        if item.filename == "ps5-payload-sdk/target/lib/crt1.o":
            data = open(crt, "rb").read()
            replaced += 1
        target.writestr(item, data)
assert replaced == 1, "no crt1.o in the SDK archive"
PY
shasum -a 256 "$output"
