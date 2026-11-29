#!/usr/bin/env bash
# Playden - Cross-build prospero-win's Wine for the PS5 (the runtime kit's Wine modules) on a Linux x86-64 builder.
# Copyright (C) 2026 Leo Lobato
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Usage, on the builder (a Linux x86-64 machine or VM; from a Mac: ssh <builder> '<checkout>/scripts/build-kit-cross.sh …'):
#   scripts/build-kit-cross.sh <prospero-win commit> [--jobs N|max] [--ccache] [--name NAME] [--no-reuse]
#
# The build uses every core of the builder by default (--jobs max). --jobs N sets the number of parallel jobs, for
# example half the cores to keep the machine (and, for a VM, the computer that hosts it) usable. A release kit is built
# with --no-reuse and without --ccache, in a new work folder.
#
# The commit is checked out into a clean clone (<work root>/source-<commit>). If a finished work folder under the work
# root has the same input key (tools/build_wine_ps5.sh --print-input-key: the same commit, toolchain and inputs), the
# script prints that folder and builds nothing, unless --no-reuse. Otherwise it builds into a new folder,
# <work root>/wine-ps5-<NAME>, NAME defaulting to <commit:7>-<UTC date>.<N>.
#
# The builder's inputs are named in a configuration file, PLAYDEN_KIT_CONFIG or ~/.config/playden/kit-build.conf, a
# shell file that sets:
#   PROSPERO_WIN_REPO   a prospero-win repository that has the commit (for example a Playden checkout's submodule)
#   KIT_WORK_ROOT       where the source clones and work folders go
#   WINE_SOURCE         the pinned Wine checkout (--source)
#   WINE_HOST_TOOLS     the host Wine build with winebuild and widl (--host-tools)
#   NATIVE_FOUNDATION   the title's foundation with the payload SDK (--foundation)
#   PRX_FOUNDATION      the foundation with module exports (--prx-foundation)
#   RADV                a PS5_Vulkan checkout with its RADV release (--radv)
#   PS5_MESA_REVISION   the PS5_Mesa commit that release must be built from, for a trial kit with another RADV
#                       (optional; the default is kit_radv.ps5_mesa_revision in dependencies.lock.json)
#   MEDIA_ROOT          the target media prefix (--media-root); empty builds without media
#   TLS_ROOT            build_tls_ps5.sh's root (PROSPERO_TLS_ROOT); empty builds without TLS
#   FREETYPE_TARBALL    a local FreeType 2.13.3 tarball (PROSPERO_FREETYPE_TARBALL); empty downloads it
#   PATH_PREFIX         directories put in front of PATH, such as compiler wrappers (optional)
#   LLVM_CONFIG         the LLVM 18 llvm-config (optional)
set -euo pipefail

usage() { sed -n 's/^#   //p' "$0" | head -n 1 >&2; exit 2; }
fail() { echo "build-kit-cross: $*" >&2; exit 1; }

[[ $# -ge 1 && $1 != -* ]] || usage
commit=$1
shift
jobs=
ccache=0
name=
reuse=1
while [[ $# -gt 0 ]]; do
    case $1 in
    --jobs) [[ $# -ge 2 ]] || usage; jobs=$2; shift ;;
    --ccache) ccache=1 ;;
    --name) [[ $# -ge 2 ]] || usage; name=$2; shift ;;
    --no-reuse) reuse=0 ;;
    *) usage ;;
    esac
    shift
done

cores=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)
case $jobs in
'' | max) jobs=$cores ;;
*[!0-9]* | 0) fail "--jobs takes a positive number or max, not $jobs" ;;
esac

config=${PLAYDEN_KIT_CONFIG:-$HOME/.config/playden/kit-build.conf}
[[ -f $config ]] || fail "no builder configuration at $config (see the top of $0)"
PROSPERO_WIN_REPO= KIT_WORK_ROOT= WINE_SOURCE= WINE_HOST_TOOLS= NATIVE_FOUNDATION= PRX_FOUNDATION= RADV=
MEDIA_ROOT= TLS_ROOT= FREETYPE_TARBALL= PATH_PREFIX= LLVM_CONFIG=${LLVM_CONFIG:-} PS5_MESA_REVISION=
# shellcheck source=/dev/null
. "$config"
for variable in PROSPERO_WIN_REPO KIT_WORK_ROOT WINE_SOURCE WINE_HOST_TOOLS NATIVE_FOUNDATION PRX_FOUNDATION; do
    [[ -n ${!variable} ]] || fail "$config does not set $variable"
done
# RADV comes prebuilt: PS5_Vulkan's tools/build-radv.sh names the PS5_Mesa commit it builds and records it in the
# release's PROVENANCE.txt. Nothing else would notice a release built from another commit, so check it here.
if [[ -n $RADV ]]; then
    root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
    [[ -n $PS5_MESA_REVISION ]] || PS5_MESA_REVISION=$(python3 -c 'import json, sys
print(json.load(open(sys.argv[1]))["kit_radv"]["ps5_mesa_revision"])' "$root/dependencies.lock.json") ||
        fail "$root/dependencies.lock.json has no kit_radv.ps5_mesa_revision"
    provenance=$RADV/.deps/native/radv-release/PROVENANCE.txt
    built=$(sed -n 's/^revision: //p' "$provenance" 2>/dev/null || true)
    [[ -n $built ]] || fail "no RADV release in $RADV: run tools/build-radv.sh release there"
    [[ $built == "$PS5_MESA_REVISION" ]] ||
        fail "the RADV release in $RADV is PS5_Mesa $built, not the pinned $PS5_MESA_REVISION"
fi
[[ -z $PATH_PREFIX ]] || export PATH="$PATH_PREFIX:$PATH"
# The build reads these from the environment; only the configuration and the options above set them, so a value left in
# the calling shell (a ccache switch, another TLS root) cannot change a build, a release build included.
unset PROSPERO_CCACHE PROSPERO_TLS_ROOT PROSPERO_CA_BUNDLE PROSPERO_MEDIA_ROOT PROSPERO_FREETYPE_TARBALL PROSPERO_RADV \
    PROSPERO_WINE_SOURCE PROSPERO_WINE_BUILD PROSPERO_WINE_PS5_WORK PS5_PAYLOAD_SDK PS5VK_SDK PS5_PRX_FOUNDATION \
    PS5_NATIVE_FOUNDATION SOURCE_DATE_EPOCH CFLAGS
[[ -z $LLVM_CONFIG ]] || export LLVM_CONFIG
export TZ=UTC LC_ALL=${LC_ALL:-C.UTF-8}

# A clean clone at the commit. Another run for the same commit may be setting it up: one at a time.
commit=$(git -C "$PROSPERO_WIN_REPO" rev-parse --verify "$commit^{commit}") || fail "$PROSPERO_WIN_REPO has no commit $commit"
source=$KIT_WORK_ROOT/source-$commit
mkdir -p "$KIT_WORK_ROOT"
lock=$KIT_WORK_ROOT/.lock-source-$commit
for _ in $(seq 600); do mkdir "$lock" 2>/dev/null && break; sleep 1; done
[[ -d $lock ]] || fail "another run holds $lock; remove it if no run is setting up $source"
trap 'rmdir "$lock" 2>/dev/null || true' EXIT
[[ -d $source/.git ]] || git clone -q --no-checkout "$PROSPERO_WIN_REPO" "$source"
git -C "$source" fetch -q "$PROSPERO_WIN_REPO" "$commit"
git -C "$source" checkout -q --force --detach "$commit"
git -C "$source" clean -q -fdx
[[ -z $(git -C "$source" status --porcelain) ]] || fail "$source is not clean"
rmdir "$lock"
trap - EXIT

arguments=(--source "$WINE_SOURCE" --host-tools "$WINE_HOST_TOOLS" --foundation "$NATIVE_FOUNDATION"
    --prx-foundation "$PRX_FOUNDATION" --jobs "$jobs")
[[ -z $RADV ]] || arguments+=(--radv "$RADV")
[[ -z $MEDIA_ROOT ]] || arguments+=(--media-root "$MEDIA_ROOT")
(( ! ccache )) || arguments+=(--ccache)
[[ -z $TLS_ROOT ]] || export PROSPERO_TLS_ROOT=$TLS_ROOT
[[ -z $FREETYPE_TARBALL ]] || export PROSPERO_FREETYPE_TARBALL=$FREETYPE_TARBALL

if (( reuse )); then
    key=$(cd "$source" && sh tools/build_wine_ps5.sh --print-input-key "${arguments[@]}" --work "$KIT_WORK_ROOT/.key")
    for found in "$KIT_WORK_ROOT"/wine-ps5-*/input-key; do
        if [[ -f $found && $(cat "$found") == "$key" ]]; then
            echo "build-kit-cross: reusing $(dirname "$found") (input key $key)"
            echo "work: $(dirname "$found")"
            exit 0
        fi
    done
fi

# The work folder is taken with mkdir, which only one run can win, so two runs never share one.
if [[ -z $name ]]; then
    stem=${commit:0:7}-$(date -u +%Y%m%d)
    number=1
    until mkdir "$KIT_WORK_ROOT/wine-ps5-$stem.$number" 2>/dev/null; do number=$((number + 1)); done
    work=$KIT_WORK_ROOT/wine-ps5-$stem.$number
else
    work=$KIT_WORK_ROOT/wine-ps5-$name
    mkdir "$work" 2>/dev/null || fail "$work exists; pick another --name"
fi
echo "build-kit-cross: building $commit in $work with $jobs of $cores cores$( (( ccache )) && echo ', through ccache')"
(cd "$source" && sh tools/build_wine_ps5.sh "${arguments[@]}" --work "$work")
echo "work: $work"
