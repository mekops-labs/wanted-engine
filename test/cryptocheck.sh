#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Boot the cryptocheck wapp as the supervisor with every /dev/crypto operation
# and /dev/ed25519 granted, and assert its TAP. Needs a build with CONFIG_WANTED_VFS_CRYPTO.
#
# Usage: test/cryptocheck.sh [wanted-cli]
set -u

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SCRIPT_DIR/.." && pwd)
cd "$ROOT" || exit
# shellcheck source=test/lib-wapp.sh
. "$SCRIPT_DIR/lib-wapp.sh"

WANTED=${1:-./build/cmd/wanted-cli}
CONFIG=./test/cryptocheck-config.json
SUP_DIR=./wasm/supervisor/cryptocheck

if [ ! -x "$WANTED" ]; then
    echo "FAIL: wanted-cli not found at $WANTED (run 'make build')"
    exit 1
fi

wapp_build cryptocheck
mkdir -p "$SUP_DIR"
cp wapps/cryptocheck/cryptocheck.wasm "$SUP_DIR/app.wasm"
tar --format=ustar --owner=0 --group=0 --mtime='1970-01-01 00:00:00 UTC' \
    -C "$SUP_DIR" -cf "$SUP_DIR/supervisor.tar" app.wasm

out=$(timeout 60 "$WANTED" "$CONFIG" 2>&1)
echo "$out"

if [ "$(echo "$out" | grep -c '^ok ')" = 13 ] &&
    ! echo "$out" | grep -q '^not ok'; then
    echo "PASS: every /dev/crypto check"
    exit 0
fi
echo "FAIL: cryptocheck reported failures (or did not run)"
exit 1
