#!/usr/bin/env bash
# Download the prebuilt toolchain pieces the PS5 build uses into deps/, checking every archive and
# the files the build links against the SHA-256 values in dependencies.lock.json.
# Safe to re-run: a component whose stamp matches its pinned hash is skipped.
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
deps=${PLAYDEN_DEPS_DIR:-"$root/deps"}
downloads="$deps/downloads"
mkdir -p "$downloads"

lock() { python3 -c 'import json,sys
value=json.load(open(sys.argv[1]))
for key in sys.argv[2:]: value=value[key]
print(value)' "$root/dependencies.lock.json" "$@"; }
# lock_optional <key>...: like lock, but prints nothing when the last key is absent.
lock_optional() { python3 -c 'import json,sys
value=json.load(open(sys.argv[1]))
for key in sys.argv[2:-1]: value=value[key]
print(value.get(sys.argv[-1], ""))' "$root/dependencies.lock.json" "$@"; }
sha256() { shasum -a 256 "$1" | cut -d' ' -f1; }

# fetch <url> <sha256> <file name> [mirror url]: download once into deps/downloads and verify.
# The mirror is tried when the first URL fails or serves other bytes; the hash decides either way.
fetch() {
    local url=$1 expected=$2 file="$downloads/$3" mirror=${4:-} source
    if [[ -f $file && $(sha256 "$file") == "$expected" ]]; then
        return
    fi
    for source in "$url" $mirror; do
        echo "Downloading $source"
        if curl -fsSL --retry 3 -o "$file.part" "$source" && [[ $(sha256 "$file.part") == "$expected" ]]; then
            mv "$file.part" "$file"
            return
        fi
        echo "$3: $source failed, or its SHA-256 is not the pinned $expected" >&2
    done
    exit 1
}

# fresh <directory> <stamp>: true when the directory was unpacked from the archive with this hash.
fresh() { [[ -f $1/.playden-source-sha256 && $(<"$1/.playden-source-sha256") == "$2" ]]; }
stamp() { printf '%s\n' "$2" > "$1/.playden-source-sha256"; }

# unpack_sdk <directory> <url> <sha256> <archive name>: one ps5-payload-dev SDK release.
unpack_sdk() {
    local target=$1 url=$2 expected=$3 name=$4
    fresh "$target" "$expected" && return
    fetch "$url" "$expected" "$name"
    local work; work=$(mktemp -d "$deps/.unpack.XXXXXX")
    unzip -q "$downloads/$name" -d "$work"
    rm -rf "$target"
    mv "$work/ps5-payload-sdk" "$target"
    rmdir "$work"
    stamp "$target" "$expected"
    echo "Ready: $target"
}

# overlay_crt1 <sdk directory>: the SDK release stops at firmware 14.22; this crt1.o also knows 14.23.
# Checked on every run, so an SDK unpacked before the overlay gets it too.
overlay_crt1() {
    local source="$root/third_party/ps5-payload-sdk-crt1-14.23/crt1.o" target="$1/target/lib/crt1.o" expected
    expected=$(lock ps5_payload_sdk_crt1 sha256)
    [[ $(sha256 "$source") == "$expected" ]] || { echo "crt1.o hash mismatch" >&2; exit 1; }
    cmp -s "$source" "$target" || cp "$source" "$target"
}

unpack_sdk "$deps/ps5-payload-sdk" "$(lock ps5_payload_sdk url)" "$(lock ps5_payload_sdk sha256)" \
    "ps5-payload-sdk-$(lock ps5_payload_sdk version).zip"
overlay_crt1 "$deps/ps5-payload-sdk"
# The Lapy helper has its own SDK pin, so it can stay on another release than the rest.
unpack_sdk "$deps/ps5-payload-sdk-helper" "$(lock prospero_launcher_helper payload_sdk url)" \
    "$(lock prospero_launcher_helper payload_sdk sha256)" \
    "ps5-payload-sdk-$(lock prospero_launcher_helper payload_sdk version).zip"
overlay_crt1 "$deps/ps5-payload-sdk-helper"

gl_version=$(lock ps5_opengl version)
gl_sha=$(lock ps5_opengl sdk_sha256)
if ! fresh "$deps/ps5-opengl" "$gl_sha"; then
    fetch "$(lock ps5_opengl sdk_url)" "$gl_sha" "ps5-opengl-sdk-$gl_version.tar.gz" \
        "$(lock_optional ps5_opengl sdk_mirror_url)"
    rm -rf "$deps/ps5-opengl"
    mkdir -p "$deps/ps5-opengl"
    tar -xzf "$downloads/ps5-opengl-sdk-$gl_version.tar.gz" -C "$deps/ps5-opengl"
    stamp "$deps/ps5-opengl" "$gl_sha"
fi
gl_sdk="$deps/ps5-opengl/ps5-opengl-sdk-$gl_version/sdk"
[[ $(sha256 "$gl_sdk/lib/libPS5OpenGL.a") == "$(lock ps5_opengl libPS5OpenGL_sha256)" ]] || { echo "libPS5OpenGL.a hash mismatch" >&2; exit 1; }
# libPS5OpenGL.a only names the real libraries; the SDK's manifest lists every file with its hash.
[[ $(sha256 "$gl_sdk/manifest.sha256") == "$(lock ps5_opengl sdk_manifest_sha256)" ]] || { echo "ps5-opengl SDK manifest hash mismatch" >&2; exit 1; }
(cd "$gl_sdk" && shasum -a 256 -c --quiet manifest.sha256) || { echo "ps5-opengl SDK files do not match its manifest" >&2; exit 1; }
echo "Ready: $deps/ps5-opengl"

rt_sha=$(lock compiler_rt_builtins archive_sha256)
if ! fresh "$deps/compiler-rt" "$rt_sha"; then
    fetch "$(lock compiler_rt_builtins url)" "$rt_sha" "libclang-rt-18-dev.deb" \
        "$(lock_optional compiler_rt_builtins mirror_url)"
    work=$(mktemp -d "$deps/.unpack.XXXXXX")
    member=$(lock compiler_rt_builtins member)
    # macOS (bsd)tar reads the .deb (ar) container directly; GNU tar can't, so use ar there.
    if [[ $(uname) == Darwin ]]; then
        tar -xf "$downloads/libclang-rt-18-dev.deb" -C "$work" data.tar.zst
    else
        (cd "$work" && ar x "$downloads/libclang-rt-18-dev.deb" data.tar.zst)
    fi
    tar -xf "$work/data.tar.zst" -C "$work" "./$member"
    rm -rf "$deps/compiler-rt"
    mkdir -p "$deps/compiler-rt"
    mv "$work/$member" "$deps/compiler-rt/"
    rm -rf "$work"
    stamp "$deps/compiler-rt" "$rt_sha"
fi
[[ $(sha256 "$deps/compiler-rt/libclang_rt.builtins-x86_64.a") == "$(lock compiler_rt_builtins sha256)" ]] \
    || { echo "compiler-rt builtins hash mismatch" >&2; exit 1; }
echo "Ready: $deps/compiler-rt"
