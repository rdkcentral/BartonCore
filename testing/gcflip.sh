#!/usr/bin/env bash
# ------------------------------ tabstop = 4 ----------------------------------
#
# If not stated otherwise in this file or this component's LICENSE file the
# following copyright and licenses apply:
#
# Copyright 2026 Comcast Cable Communications Management, LLC
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
# SPDX-License-Identifier: Apache-2.0
#
# ------------------------------ tabstop = 4 ----------------------------------
#
# gcflip.sh — flip the mquickjs DEBUG_GC build flag without any manual rebuild.
#
# DEBUG_GC is a COMPILE-TIME flag baked into libmquickjs.a (statically linked
# into libBartonCore.so), so switching it means rebuilding mquickjs, swapping the
# archive, and relinking BartonCore. Devs should never have to do that dance by
# hand — this script automates it and caches both built archives so every flip
# after the first is a fast archive swap + relink.
#
#   DEBUG_GC on  = dev default: GC before every allocation + a ~128 KB relocating
#                  dummy block. A use-after-move CORRECTNESS stress harness. Heap
#                  peak / GC rate / handler latency / driver load time here are
#                  NOT production-representative.
#   DEBUG_GC off = production/bellard default: lazy compacting GC. This is the
#                  build to use for prod-representative MAGNITUDE numbers.
#
# Counting/correctness metrics and the post-GC live_bytes gauge are valid under
# either build; only magnitude numbers differ.
#
# Usage:
#   testing/gcflip.sh status      # print the current DEBUG_GC state
#   testing/gcflip.sh on          # ensure DEBUG_GC-on build is installed
#   testing/gcflip.sh off         # ensure DEBUG_GC-off build is installed
#   testing/gcflip.sh prepare     # build/cache both variants without swapping
#
# Env:
#   GCFLIP_CACHE_DIR   where built archives are cached (default ~/.cache/bartoncore-gcflip)
#   GCFLIP_NO_RELINK=1 swap the archive but skip the BartonCore relink+install
#
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CACHE_DIR="${GCFLIP_CACHE_DIR:-$HOME/.cache/bartoncore-gcflip}"
INSTALLED_A="/usr/local/lib/libmquickjs.a"
PATCH_DIR="$REPO/docker/patches/mquickjs"
PIN="$(grep -oE 'MQUICKJS_GIT_TAG="[0-9a-f]+"' "$REPO/docker/Dockerfile" | head -1 | grep -oE '[0-9a-f]{40}')"

log() { printf '\033[1;36m[gcflip]\033[0m %s\n' "$*"; }
err() { printf '\033[1;31m[gcflip] ERROR:\033[0m %s\n' "$*" >&2; }

sha_of() { sha256sum "$1" 2>/dev/null | cut -d' ' -f1; }

# Copy $1 to $2 atomically: write a temp file next to the destination, then
# rename it into place, so an interrupted copy never leaves a truncated archive
# at $2 for the next link to pick up.
install_atomic() {
    local src="$1" dst="$2"
    local tmp="$dst.gcflip-tmp.$$"
    if ! cp "$src" "$tmp"; then
        rm -f "$tmp"
        return 1
    fi
    mv -f "$tmp" "$dst"
}

# A cache key covering everything that changes what gets built: the mquickjs
# pin, the variant (on|off), and the content of every file that feeds the
# build (patched CMakeLists.txt + all patches). If any of these change, the
# key changes, so a stale archive built from an older pin/patch set is never
# silently reused.
cache_key() {
    local variant="$1"
    cat "$PATCH_DIR/CMakeLists.txt" "$PATCH_DIR"/0001-*.patch "$PATCH_DIR"/0002-*.patch "$PATCH_DIR"/0003-*.patch 2>/dev/null \
        | sha256sum | cut -d' ' -f1 | { read -r patch_sha _; echo "${PIN}:${variant}:${patch_sha}"; }
}

# Build the mquickjs archive for a given variant (on|off) into the cache.
build_variant() {
    local variant="$1"
    local out="$CACHE_DIR/libmquickjs-$variant.a"
    local src="$CACHE_DIR/src-$variant"

    log "building DEBUG_GC-$variant mquickjs (pin ${PIN:0:12}) — one-time, then cached"
    rm -rf "$src"
    mkdir -p "$src"
    git clone --quiet --depth 1 https://github.com/bellard/mquickjs.git "$src"
    (
        cd "$src"
        git fetch --quiet --depth 1 origin "$PIN"
        git checkout --quiet "$PIN"
        cp "$PATCH_DIR/CMakeLists.txt" .
        if [[ "$variant" == "off" ]]; then
            # Strip the DEBUG_GC compile definition (its own line in the list).
            sed -i '/^[[:space:]]*DEBUG_GC[[:space:]]*$/d' CMakeLists.txt
        fi
        # Apply the repo patches in order (0001 memory API, 0002 exit status,
        # 0003 GC callback + root count). Verified to apply against the pin.
        for p in "$PATCH_DIR"/0001-*.patch "$PATCH_DIR"/0002-*.patch "$PATCH_DIR"/0003-*.patch; do
            git apply "$p"
        done
        mkdir -p build
        cd build
        cmake .. >/dev/null
        local build_log="$CACHE_DIR/build-$variant.log"
        if ! make >"$build_log" 2>&1; then
            err "mquickjs build failed for variant '$variant' — tail of $build_log:"
            tail -n 40 "$build_log" >&2
            exit 1
        fi
        local built; built="$(find . -name libmquickjs.a | head -n 1)"
        if [[ -z "$built" ]]; then
            err "build produced no libmquickjs.a for variant '$variant'"
            exit 1
        fi
        install_atomic "$built" "$out"
    )
    rm -rf "$src"
    [[ -f "$out" ]] || { err "build produced no libmquickjs.a for variant '$variant'"; exit 1; }
    local built_sha; built_sha="$(sha_of "$out")"
    echo "$built_sha" > "$out.sha"
    cache_key "$variant" > "$out.key"
    log "cached $out (sha ${built_sha:0:12})"
}

ensure_variant_cached() {
    local variant="$1"
    local out="$CACHE_DIR/libmquickjs-$variant.a"
    local key_file="$out.key"
    local want_key; want_key="$(cache_key "$variant")"

    if [[ -f "$out" && -f "$key_file" && "$(cat "$key_file")" == "$want_key" ]]; then
        return
    fi

    if [[ -f "$out" ]]; then
        log "cached DEBUG_GC-$variant archive is stale (pin/patch changed) — rebuilding"
    fi
    build_variant "$variant"
}

current_state() {
    # Returns on|off|unknown by matching the installed archive against caches.
    local cur; cur="$(sha_of "$INSTALLED_A")"
    [[ -z "$cur" ]] && { echo "unknown"; return; }
    for v in on off; do
        local c="$CACHE_DIR/libmquickjs-$v.a"
        if [[ -f "$c" && "$(sha_of "$c")" == "$cur" ]]; then echo "$v"; return; fi
    done
    echo "unknown"
}

# Records the sha of the archive BartonCore was last relinked and installed
# against. Written only after a successful relink, so a failed or interrupted
# relink leaves it stale and the next flip relinks again instead of treating
# the already-swapped archive as done.
LINKED_MARKER="$REPO/build/.gcflip-linked-archive.sha"

relink_bartoncore() {
    [[ "${GCFLIP_NO_RELINK:-0}" == "1" ]] && { log "GCFLIP_NO_RELINK=1 — skipping relink"; return; }
    log "relinking + installing BartonCore against the swapped archive"
    rm -f "$LINKED_MARKER"
    rm -f "$REPO"/build/core/libBartonCore.so*
    cmake --build "$REPO/build" --target BartonCore >/dev/null
    cmake --build "$REPO/build" --target install >/dev/null
    sha_of "$INSTALLED_A" > "$LINKED_MARKER"
    log "BartonCore relinked + installed"
}

# True when BartonCore was last relinked against the archive now installed.
linked_against_installed() {
    [[ -f "$LINKED_MARKER" && "$(cat "$LINKED_MARKER")" == "$(sha_of "$INSTALLED_A")" ]]
}

flip_to() {
    local variant="$1"
    mkdir -p "$CACHE_DIR"

    # Preserve the image/container-provided archive before the FIRST ever
    # overwrite, so there is always a way back to the pristine artifact even
    # though it won't byte-match either cached on/off variant.
    local original_backup="$CACHE_DIR/libmquickjs-original.a"
    if [[ ! -f "$original_backup" && -f "$INSTALLED_A" ]]; then
        install_atomic "$INSTALLED_A" "$original_backup"
        log "backed up pristine installed archive -> $original_backup"
    fi

    ensure_variant_cached "$variant"

    local target="$CACHE_DIR/libmquickjs-$variant.a"
    if [[ "$(sha_of "$INSTALLED_A")" == "$(sha_of "$target")" ]]; then
        if [[ "${GCFLIP_NO_RELINK:-0}" == "1" ]] || linked_against_installed; then
            log "already DEBUG_GC-$variant (installed archive matches cache) — nothing to do"
            return
        fi
        # The archive was swapped but the relink that should follow did not
        # complete (or predates this check); finish it now.
        log "DEBUG_GC-$variant archive installed but BartonCore not relinked against it — relinking"
        relink_bartoncore
        return
    fi

    log "swapping installed archive -> DEBUG_GC-$variant"
    install_atomic "$target" "$INSTALLED_A"
    relink_bartoncore
    local now_sha; now_sha="$(sha_of "$INSTALLED_A")"
    log "now DEBUG_GC-$variant (sha ${now_sha:0:12})"
}

# Serialize flips: two concurrent runs (e.g. two worktrees in one container)
# must not interleave the cache build, the archive swap, and the relink. The
# lock sits next to the shared installed archive, not in the cache dir, so runs
# with different GCFLIP_CACHE_DIR values still serialize on it.
FLIP_LOCK="$(dirname "$INSTALLED_A")/.libmquickjs.gcflip.lock"

with_flip_lock() {
    mkdir -p "$CACHE_DIR"
    exec 9>"$FLIP_LOCK"
    if ! flock -n 9; then
        log "another gcflip is running — waiting for it to finish"
        flock 9
    fi
    "$@"
}

# Cache both variants without touching the installed archive, so a later flip
# back to "on" is a local swap that cannot fail on a network rebuild.
prepare_all() {
    mkdir -p "$CACHE_DIR"
    ensure_variant_cached on
    ensure_variant_cached off
    log "both DEBUG_GC variants cached"
}

cmd="${1:-status}"
case "$cmd" in
    on|off) with_flip_lock flip_to "$cmd" ;;
    prepare) with_flip_lock prepare_all ;;
    status)
        st="$(current_state)"
        log "current DEBUG_GC state: $st"
        log "installed archive sha: $(sha_of "$INSTALLED_A")"
        [[ "$st" == "unknown" ]] && log "(no cached archive matches; run 'on' or 'off' to populate the cache)"
        ;;
    *) err "unknown command '$cmd' (use: on | off | prepare | status)"; exit 2 ;;
esac
