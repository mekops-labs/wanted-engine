#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# The version stamp of the wasm built from the Sheriff submodule: what
# registry-version.sh prints, and that a failed lookup stops the build.
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
SCRIPT=$ROOT/wapps/registry-version.sh
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1
export GIT_AUTHOR_NAME=t GIT_AUTHOR_EMAIL=t@example.com
export GIT_COMMITTER_NAME=t GIT_COMMITTER_EMAIL=t@example.com
fails=0

check() { # check <what> <got> <want>
    if [ "$2" = "$3" ]; then echo "ok: $1"; return; fi
    echo "FAIL: $1: got '$2', want '$3'"
    fails=$((fails + 1))
}

repo() { # repo <name>: one commit, tagged v1.2.3
    git init -q "$T/$1"
    git -C "$T/$1" commit -q --allow-empty -m one
    git -C "$T/$1" tag -a v1.2.3 -m v1.2.3
}

# Truncated rather than chmod 000, which root reads anyway.
break_object() { # break_object <repo> <rev>
    local id
    id=$(git -C "$T/$1" rev-parse "$2")
    chmod u+w "$T/$1/.git/objects/${id:0:2}/${id:2}"
    : >"$T/$1/.git/objects/${id:0:2}/${id:2}"
}

version() { "$SCRIPT" "$T/$1" 2>/dev/null || echo "exit"; }

repo tagged
check "at a tag" "$(version tagged)" 1.2.3

repo past
git -C "$T/past" commit -q --allow-empty -m two
check "past a tag" "$(version past)" \
    "1.2.3-$(git -C "$T/past" rev-parse --short=6 HEAD)"

repo untagged
git -C "$T/untagged" tag -d v1.2.3 >/dev/null
check "without a tag" "$(version untagged)" \
    "0.0.0-$(git -C "$T/untagged" rev-parse --short=6 HEAD)"

repo badtag
break_object badtag v1.2.3
check "unreadable tag" "$(version badtag)" exit

repo badcommit
break_object badcommit HEAD
check "unreadable commit" "$(version badcommit)" exit

# A stand-in for zig: records its arguments and writes the wasm.
cat >"$T/zig" <<'ZIG'
#!/bin/bash
mkdir -p zig-out/bin
echo "$*" >zig-out/args
echo wasm >zig-out/bin/x.wasm
ZIG
chmod +x "$T/zig"
cat >"$T/Makefile" <<MK
ZIG := $T/zig
all:
	\$(call sheriff-build,x.wasm,\$(OUT)/x.wasm,\$(OUT)/x.version)
include $ROOT/wapps/sheriff-wasm.mk
MK

mkdir "$T/out" "$T/badout"
make -s -C "$T" all SHERIFF_SRC="$T/tagged" OUT="$T/out" >/dev/null 2>&1
check "build succeeds" "$?" 0
check "version file" "$(cat "$T/out/x.version" 2>/dev/null)" 1.2.3
check "version compiled in" "$(cat "$T/tagged/zig-out/args" 2>/dev/null)" \
    "build -Dflasher-version=1.2.3"

make -s -C "$T" all SHERIFF_SRC="$T/badtag" OUT="$T/badout" >/dev/null 2>&1
check "build stops on a failed lookup" "$([ $? -ne 0 ] && echo stopped)" stopped
check "no output on a failed lookup" "$(ls "$T/badout")" ""

[ "$fails" -eq 0 ]
