#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Run the in-WASM selftest suite against an engine cross-built from an OpenWRT
# SDK, under qemu user-mode emulation: the non-x86 lane, without hardware. The
# suite is arch-independent, so only the engine binary changes.
#
# Usage: test/selftest-qemu.sh <sdk-url-or-dir> [config]
set -euo pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd)"
SDK_ARG="${1:?usage: selftest-qemu.sh <sdk-url-or-dir> [config]}"
CONFIG="${2:-$REPO/test/selftest-config.json}"

STAGE_UCI=1
# shellcheck source=packaging/openwrt/sdk-env.sh
. "$REPO/packaging/openwrt/sdk-env.sh"

QEMU="qemu-$QEMU_ARCH-static"
command -v "$QEMU" >/dev/null 2>&1 || {
    echo "selftest-qemu: $QEMU not found — the build image installs" >&2
    echo "  qemu-user-static; see docker/Dockerfile." >&2
    exit 1
}
[ -d "$SDK_TARGET_ROOT" ] || {
    echo "selftest-qemu: no target rootfs under $OPENWRT_SYSROOT" >&2
    exit 1
}

# TLS off: this lane exercises engine and wapp lifecycle, and skipping it avoids
# the SDK's one-time OpenSSL stage. Secure sockets are a configuration symbol,
# so they are turned off there.
log "cross-building selftest engine for $PKG_ARCH"
bdir="$REPO/build-selftest-$PKG_ARCH"
# WAMR detects stack overflow with guard pages and a SIGSEGV handler, which
# qemu-user emulates imperfectly, so the runtime can take a real SIGSEGV first.
# Software bound checking keeps the lane testing the engine, not the emulator.
# The SDK is baked into CMakeCache; a different one leaves it stale.
stamp="$bdir/.sdk"
if [ -f "$bdir/CMakeCache.txt" ] && [ "$(cat "$stamp" 2>/dev/null)" != "$SDK" ]; then
    log "SDK changed — discarding $bdir"
    rm -rf "$bdir"
fi
mkdir -p "$bdir"
printf '%s\n' "$SDK" > "$stamp"
PYTHONPATH="$REPO/tools/kconfiglib" KCONFIG_CONFIG="$bdir/.config" \
    python3 "$REPO/tools/kconfiglib/olddefconfig.py" "$REPO/Kconfig" >/dev/null
PYTHONPATH="$REPO/tools/kconfiglib" KCONFIG_CONFIG="$bdir/.config" \
    python3 "$REPO/tools/kconfiglib/setconfig.py" --kconfig "$REPO/Kconfig" \
    WANTED_VFS_SOCKET_TLS=n >/dev/null

cmake -B "$bdir" -S "$REPO" -G Ninja \
      -DCMAKE_TOOLCHAIN_FILE="$REPO/cmake/toolchain-openwrt.cmake" \
      -DBUILD_TESTING=OFF \
      -DWAMR_DISABLE_HW_BOUND_CHECK=1
cmake --build "$bdir" -j"$(nproc)"

# selftest.sh execs the engine directly, so hand it a wrapper rather than
# teaching it about emulation.
runner="$bdir/wanted-cli-qemu"
cat > "$runner" <<EOF
#!/bin/sh
exec $QEMU -L "$SDK_TARGET_ROOT" "$bdir/cmd/wanted-cli" "\$@"
EOF
chmod +x "$runner"

log "selftest under $QEMU ($PKG_ARCH)"
"$REPO/test/selftest.sh" "$runner" "$CONFIG"

log "packaging + init-script check under $QEMU ($PKG_ARCH)"
"$REPO/test/selftest-openwrt-init.sh" "$bdir/cmd/wanted-cli" "$QEMU" "$UCI_ROOT" "$PKG_ARCH" "$SDK"
