#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Run the in-WASM selftest supervisor and check its TAP output. This runner
# stages the launched test wapps into the registry, boots the engine, and checks
# the TAP for a plan line and no `not ok`.
#
# Usage: test/selftest.sh [wanted-cli] [config]
set -u

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SCRIPT_DIR/.." && pwd)
cd "$ROOT" || exit
# shellcheck source=test/lib-wapp.sh
. "$SCRIPT_DIR/lib-wapp.sh"

WANTED=${1:-./build/cmd/wanted-cli}

# The supervisor config depends on what the engine under test can do: only a
# build carrying the listen role can be handed listening sockets, since a config
# naming one it cannot serve fails the launch by design.
default_config() {
    local cfgdir
    cfgdir=$(dirname "$(dirname "$WANTED")")
    if grep -qx 'CONFIG_WANTED_VFS_SOCKET_LISTEN=y' "$cfgdir/.config" 2>/dev/null
    then
        echo ./test/selftest-listen-config.json
    else
        echo ./test/selftest-config.json
    fi
}
CONFIG=${2:-$(default_config)}

# A build with the fb or input driver needs the screen and the devices the
# checks use, which only the engine config can declare; a build without a driver
# must not carry its key. The input check also needs CONFIG_WANTED_VFS_INPUT_INJECT.
with_devices() {
    local cfgdir out=/tmp/wanted-selftest-config.$$.json fb=0 input=0
    cfgdir=$(dirname "$(dirname "$WANTED")")
    grep -qx 'CONFIG_WANTED_VFS_FB=y' "$cfgdir/.config" 2>/dev/null && fb=1
    grep -qx 'CONFIG_WANTED_VFS_INPUT=y' "$cfgdir/.config" 2>/dev/null && input=1
    if [ "$fb$input" = 00 ]; then
        echo "$1"
        return
    fi
    python3 - "$1" "$out" "$fb" "$input" <<'PY'
import json, sys
cfg = json.load(open(sys.argv[1]))
if sys.argv[3] == "1":
    cfg["system"]["screens"] = [
        {"name": "main", "width": 16, "height": 8, "format": "rgb565"}]
if sys.argv[4] == "1":
    cfg["system"]["inputs"] = [
        {"name": n, "types": ["key", "text", "rel"], "keymap": "us"}
        for n in ("kbd", "kbd2")]
json.dump(cfg, open(sys.argv[2], "w"), separators=(",", ":"))
PY
    echo "$out"
}
CONFIG=$(with_devices "$CONFIG")
REGISTRY_ROOT=${REGISTRY_ROOT:-./registry}
VOLUME_ROOT=${VOLUME_ROOT:-./data}
# Host dir backing the /host `platform` bind mount, and a secret outside it that
# the planted symlink points at, for the bind-mount escape check. Must match
# `src=` in selftest-config.json.
BIND_HOST_DIR=${BIND_HOST_DIR:-/tmp/wanted-selftest-host}
BIND_SECRET=${BIND_SECRET:-/tmp/wanted-selftest-secret}

if [ ! -x "$WANTED" ]; then
    echo "FAIL: wanted-cli not found at $WANTED (run 'make build')"
    exit 1
fi

mkdir -p "$REGISTRY_ROOT"

# Launched test wapps, packaged into the registry as <name>@<version>.wapp. The
# `duplex` image is launched as two instances (reader/writer) by the supervisor
# via the config `image` field — it is staged once, not aliased.
TEST_WAPPS="trapper:0.0.1-1 looper:0.0.1-1 stackbomb:0.0.1-1 membomb:0.0.1-1 cpuhog:0.0.1-1 blocker:0.0.1-1 pblock:0.0.1-1 escaper:0.0.1-1 fdhog:0.0.1-1 crasher:0.0.1-1 argenv:0.0.1-1 duplex:0.0.1-1 volcheck:0.0.1-1 bigmem:0.0.1-1 biginit:0.0.1-1 observer:0.0.1-1 fbcheck:0.0.1-1 graphcheck:0.0.1-1 inputcheck:0.0.1-1 wbuscheck:0.0.1-1 slowloop:0.0.1-1 pollspin:0.0.1-1"

staged=""
# Package wapps/<name> into the registry as <name>@<ver>.wapp. An image is just
# app.wasm plus any TarFS payload, and identity comes from the filename.
#
# Usage: stage <name>:<ver>
stage() {
    local name=${1%%:*} ver=${1#*:}
    wapp_build "$name"
    local s img
    s=$(mktemp -d)
    img="$REGISTRY_ROOT/$name@$ver.wapp"
    cp "wapps/$name/$name.wasm" "$s/app.wasm"
    tar --format=ustar --owner=0 --group=0 --mtime='1970-01-01 00:00:00 UTC' \
        -C "$s" -cf "$img" app.wasm
    rm -rf "$s"
    staged="$staged $img"
}
malformed="noappwasm badwasm truncated"
cleanup() {
    rm -f "$staged" "/tmp/wanted-selftest-config.$$.json"
    for m in $malformed; do rm -f "$REGISTRY_ROOT/$m"@*.wapp; done
    rm -rf "$VOLUME_ROOT" "$BIND_HOST_DIR" "$BIND_SECRET"
}
trap cleanup EXIT

# The volume persistence check asserts a fresh store on its first run, so start
# from a clean volume root (a prior aborted run may have left one behind).
rm -rf "$VOLUME_ROOT"

# Populate the /host bind mount: an in-bounds file, plus a symlink inside the
# mount that points OUTSIDE it (to BIND_SECRET). The engine must read the former
# and refuse to resolve the latter through the mount.
rm -rf "$BIND_HOST_DIR" "$BIND_SECRET"
mkdir -p "$BIND_HOST_DIR/inside"
printf 'in-bounds-ok' > "$BIND_HOST_DIR/inside/data.txt"
printf 'top-secret' > "$BIND_SECRET"
ln -s "$(cd "$(dirname "$BIND_SECRET")" && pwd)/$(basename "$BIND_SECRET")" \
    "$BIND_HOST_DIR/escape"

for w in $TEST_WAPPS; do stage "$w"; done

# Hand-crafted malformed images for the loader-robustness check (reuse a valid
# wasm that the loop above already built).
./test/stage-malformed.sh "$REGISTRY_ROOT" wapps/trapper/trapper.wasm

# A cleanly exited supervisor is respawned, so the engine keeps running: run it
# in the background and stop as soon as the TAP plan line appears, with tail -f
# streaming the console live rather than buffering it.
LOG=$(mktemp)
"$WANTED" "$CONFIG" >"$LOG" 2>&1 &
WPID=$!
tail -n +1 -f "$LOG" 2>/dev/null &
TAILPID=$!
for _ in $(seq 1 150); do
    grep -qE '^1\.\.' "$LOG" 2>/dev/null && break
    kill -0 "$WPID" 2>/dev/null || break
    sleep 1
done
kill "$WPID" 2>/dev/null || true
wait "$WPID" 2>/dev/null || true
sleep 1                      # let tail flush the final lines
kill "$TAILPID" 2>/dev/null || true
wait "$TAILPID" 2>/dev/null || true
OUT=$(cat "$LOG"); rm -f "$LOG"

plan=$(printf '%s\n' "$OUT" | grep -E '^1\.\.[0-9]+' | head -1)
if [ -z "$plan" ]; then
    echo "FAIL: no TAP plan line (supervisor did not finish)"
    exit 1
fi
if printf '%s\n' "$OUT" | grep -q '^not ok'; then
    echo "FAIL: one or more checks failed"
    exit 1
fi
echo "PASS: selftest ($plan)"
exit 0
