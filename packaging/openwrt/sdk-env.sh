#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Resolve an OpenWRT SDK and export the cross-build environment for it. Sourced
# rather than executed, by openwrt-package.sh and test/selftest-qemu.sh.
#
# In:  SDK_ARG   — an architecture keyword (aarch64 | mipsel), an SDK URL, or
#                  an already-extracted SDK directory
#      REPO      — repository root
#      STAGE_SSL — "1" to stage libopenssl into the SDK (once per SDK)
#      STAGE_UCI — "1" to cross-build uci + jshn into the SDK (once per SDK)
#      OPENWRT_SDK_AARCH64, OPENWRT_SDK_MIPSEL — an extracted SDK directory the
#                  architecture keyword resolves to instead of the download,
#                  as the CI image sets
# Out: SDK, SDK_TARGET_ROOT, UCI_ROOT (empty unless STAGE_UCI populated one),
#      PKG_ARCH, QEMU_ARCH, plus the OPENWRT_* and STAGING_DIR variables
#      cmake/toolchain-openwrt.cmake reads.

SDK_CACHE="$REPO/.openwrt-sdk"

log() { printf '\n=== %s ===\n' "$*"; }

# Generic per-architecture SDKs, deliberately board-independent, so a lane built
# from them proves the architecture rather than one router. Same release and
# toolchain for both, so a difference between them is a difference in the arch.
OPENWRT_RELEASE="25.12.6"
OPENWRT_GCC="14.3.0"
openwrt_sdk_url() { # $1 = target path, $2 = target slug
    printf 'https://downloads.openwrt.org/releases/%s/targets/%s/openwrt-sdk-%s-%s_gcc-%s_musl.Linux-x86_64.tar.zst' \
        "$OPENWRT_RELEASE" "$1" "$OPENWRT_RELEASE" "$2" "$OPENWRT_GCC"
}
case "$SDK_ARG" in
    aarch64) SDK_ARG="${OPENWRT_SDK_AARCH64:-$(openwrt_sdk_url armsr/armv8 armsr-armv8)}" ;;
    mipsel)  SDK_ARG="${OPENWRT_SDK_MIPSEL:-$(openwrt_sdk_url malta/le malta-le)}" ;;
esac

# --- resolve the SDK (download+extract a URL, or use a directory) ---------
if [ -d "$SDK_ARG" ]; then
    SDK="$(cd "$SDK_ARG" && pwd)"
elif printf '%s' "$SDK_ARG" | grep -qE '^https?://'; then
    mkdir -p "$SDK_CACHE"
    fname="$(basename "$SDK_ARG")"
    dname="${fname%.tar.*}"
    SDK="$SDK_CACHE/$dname"
    if [ ! -d "$SDK" ]; then
        log "downloading SDK: $fname"
        # A silent several-hundred-MB download is indistinguishable from a hang.
        # Bar on a terminal, dots when piped so CI logs stay readable.
        if [ -t 2 ]; then
            wget -q --show-progress --progress=bar:force:noscroll \
                 -O "$SDK_CACHE/$fname" "$SDK_ARG"
        else
            wget --progress=dot:mega -O "$SDK_CACHE/$fname" "$SDK_ARG"
        fi
        # --no-same-owner: the SDK tarballs carry the build farm's uid, which
        # extracting as root preserves, leaving the SDK owned by a user that
        # does not exist here and breaking the OpenSSL stage below.
        log "extracting SDK ($(du -h "$SDK_CACHE/$fname" | cut -f1), takes a minute)"
        case "$fname" in
            *.tar.zst) tar --zstd --no-same-owner -xf "$SDK_CACHE/$fname" -C "$SDK_CACHE" ;;
            *.tar.xz)  tar --no-same-owner -xf "$SDK_CACHE/$fname" -C "$SDK_CACHE" ;;
            *) echo "unknown SDK archive type: $fname" >&2; return 1 ;;
        esac
        rm -f "$SDK_CACHE/$fname"
    else
        log "SDK already extracted: $dname"
    fi
else
    echo "SDK arg is neither a URL nor a directory: $SDK_ARG" >&2; return 1
fi

# --- auto-detect the target from the SDK layout ---------------------------
tc_dir="$(basename "$(ls -d "$SDK"/staging_dir/toolchain-* | head -1)")"
tgt_dir="$(basename "$(ls -d "$SDK"/staging_dir/target-* | head -1)")"
cross="$(basename "$(ls "$SDK/staging_dir/$tc_dir/bin/"*-openwrt-linux-*-gcc | head -1)")"
cross="${cross%-gcc}"
PKG_ARCH="${tgt_dir#target-}"; PKG_ARCH="${PKG_ARCH%_musl}"; PKG_ARCH="${PKG_ARCH%_glibc}"
case "$cross" in
    aarch64-*) wamr_arch=aarch64; QEMU_ARCH=aarch64 ;;
    mipsel-*)  wamr_arch=mips;    QEMU_ARCH=mipsel ;;
    mips-*)    wamr_arch=mips;    QEMU_ARCH=mips ;;
    *) echo "unsupported arch '$cross' — extend cmake/toolchain-openwrt.cmake and this case" >&2; return 1 ;;
esac
log "target: cross=$cross pkg_arch=$PKG_ARCH wamr_arch=$wamr_arch"

# Loader root for the cross-built binary, where qemu's -L resolves the dynamic
# linker and shared libraries: a board SDK's staged target rootfs when present,
# otherwise the toolchain sysroot. `|| true` or `pipefail` aborts on no match.
SDK_TARGET_ROOT="$(ls -d "$SDK/staging_dir/$tgt_dir"/root-* 2>/dev/null | head -1 || true)"
if [ -z "$SDK_TARGET_ROOT" ]; then
    SDK_TARGET_ROOT="$SDK/staging_dir/$tc_dir"
    log "no staged rootfs; using the toolchain sysroot as the loader root"
fi

# --- what still needs staging --------------------------------------------
need_ssl=0
if [ "${STAGE_SSL:-0}" = "1" ] &&
    ! ls "$SDK"/staging_dir/target-*/usr/lib/libssl.so.* >/dev/null 2>&1; then
    need_ssl=1
fi
need_uci=0
if [ "${STAGE_UCI:-0}" = "1" ] &&
    ! ls "$SDK"/staging_dir/target-*/root-*/sbin/uci >/dev/null 2>&1; then
    need_uci=1
fi

# --- shared helpers for staging a feed package into the SDK ---------------
# Only when a stage below runs: taking ownership of an SDK baked into an image
# would copy all of it into the container's writable layer.
if [ "$need_ssl" = "1" ] || [ "$need_uci" = "1" ]; then
    if ! awk 'BEGIN { a[1] = 1; asort(a) }' >/dev/null 2>&1; then
        echo "sdk-env: gawk (asort) missing — build image lacks the" >&2
        echo "  OpenWRT SDK prerequisites; see docker/Dockerfile." >&2
        return 1
    fi
    # OpenWRT refuses to build as root; drop privileges when we have them.
    if [ "$(id -u)" -eq 0 ]; then
        id owrt >/dev/null 2>&1 || useradd -m owrt
        chown -R owrt "$SDK"
        run_sdk() { gosu owrt bash -c "$1"; }
    else
        run_sdk() { bash -c "$1"; }
    fi
    mkdir -p "$SDK_CACHE"
fi

# $1 = log path, $2 = step label, $3 = command. Thousands of lines from a
# full package build: output to the log, step trace to the terminal, tail of
# the log on failure.
sdk_step() {
    printf '  --> %s\n' "$2"
    if ! run_sdk "cd '$SDK' && $3" >>"$1" 2>&1; then
        echo "sdk-env: $2 — failed. Last 40 lines of $1:" >&2
        tail -40 "$1" >&2
        echo "sdk-env: staging into the SDK failed." >&2
        echo "  A cached SDK extracted by an earlier, root-owned run may be" >&2
        echo "  unwritable; remove it from .openwrt-sdk/ and retry." >&2
        return 1
    fi
}

# --- stage libopenssl into the SDK (once) ---------------------------------
if [ "${STAGE_SSL:-0}" = "1" ]; then
    if [ "$need_ssl" = "0" ]; then
        log "OpenSSL already staged in SDK"
    else
        log "staging OpenSSL into SDK (one-time per SDK)"
        stage_log="$SDK_CACHE/openssl-stage.log"
        : > "$stage_log"
        sdk_step "$stage_log" "updating package feeds"     "./scripts/feeds update base" || return 1
        sdk_step "$stage_log" "installing libopenssl feed" "./scripts/feeds install libopenssl" || return 1
        sdk_step "$stage_log" "generating SDK config"      "make defconfig" || return 1
        sdk_step "$stage_log" "compiling OpenSSL (several minutes)" \
                 "make package/openssl/compile -j\$(nproc)" || return 1
    fi
fi

# --- stage uci + jshn into the SDK (once) ---------------------------------
# Cross-built for the target and run under qemu-user, not host tools: uci's
# behavior parsing a config file has nothing arch-specific about it, but
# these are the real binaries a device runs, not stand-ins. Populates a
# staging_dir/target-*/root-<board>/ skeleton (OpenWRT's own firmware-image
# staging convention) with sbin/uci, usr/bin/jshn, usr/share/libubox/jshn.sh
# and lib/config/uci.sh — exported as UCI_ROOT once done.
if [ "${STAGE_UCI:-0}" = "1" ]; then
    if [ "$need_uci" = "0" ]; then
        log "uci already staged in SDK"
    else
        log "staging uci + jshn into SDK (one-time per SDK)"
        stage_log="$SDK_CACHE/uci-stage.log"
        : > "$stage_log"
        sdk_step "$stage_log" "updating package feeds" "./scripts/feeds update base" || return 1
        sdk_step "$stage_log" "installing libubox/uci feeds" "./scripts/feeds install libubox uci" || return 1
        sdk_step "$stage_log" "generating SDK config" "make defconfig" || return 1
        sdk_step "$stage_log" "compiling libubox + uci" \
                 "make package/libubox/compile package/uci/compile -j\$(nproc)" || return 1
    fi
fi
UCI_ROOT="$(ls -d "$SDK"/staging_dir/target-*/root-* 2>/dev/null | head -1 || true)"

export STAGING_DIR="$SDK/staging_dir"
export OPENWRT_TOOLCHAIN="$SDK/staging_dir/$tc_dir"
export OPENWRT_CROSS="$cross"
export OPENWRT_SYSROOT="$SDK/staging_dir/$tgt_dir"
export OPENWRT_ARCH="$wamr_arch"
export UCI_ROOT
