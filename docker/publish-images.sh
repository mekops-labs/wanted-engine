#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Build the toolchain images as multi-arch manifest lists and push them; CI has
# no Docker-in-Docker and only pulls them. Each version tag comes from the
# Containerfile's own `LABEL version=`, so it cannot drift. The `firmware`
# image is a built board binary instead: single-arch, one layer, rendered from
# docker/Containerfile.firmware.in per build, published as
# REGISTRY/wanted-engine:<release>-<board>[-<variant>] with matching
# firmware.board and firmware.variant labels. A tagged, clean tree publishes
# under the release tag; anything else publishes under a dev version — the
# nearest tag, short hash, build timestamp, and `dirty` if the tree is — that
# no real release will ever carry.
#
# Usage: docker/publish-images.sh [-a AUTHFILE] [-p] [-k] [-b BOARD -i BIN [-C CONFIG]] [image ...]
#   -a, --authfile AUTHFILE   podman --authfile to push with. Implies push.
#   -p, --push                push even without -a, e.g. a registry that
#                             takes anonymous pushes. Redundant with -a.
#   -k, --insecure            push over plain HTTP / with a self-signed cert
#                             (podman --tls-verify=false), for a local/dev
#                             registry that isn't in containers-registries.conf.
#   -b, --board BOARD         board name, in the tag and the firmware.board
#                             label.
#   -i, --bin BIN             path to the built firmware .bin.
#   -c, --variant VARIANT     configuration name, in the tag and the
#                             firmware.variant label.
#   -C, --config CONFIG       the .config the .bin was built from, hashed into
#                             the firmware.config label. Default: a .config
#                             beside the .bin, else build/.config.
#
#   docker/publish-images.sh                          # build + verify, no push
#   docker/publish-images.sh -a ~/auth.json           # ... and push all three
#   docker/publish-images.sh -a ~/auth.json wapp-sdk  # just the wapp SDK image
#   docker/publish-images.sh -a ~/auth.json esp-idf   # just the ESP-IDF image
#   docker/publish-images.sh -a ~/auth.json openwrt-sdk-aarch64  # amd64 only
#   docker/publish-images.sh -a ~/auth.json -b rp2350 -i wanted.bin firmware
#   docker/publish-images.sh -b rp2350 -i wanted.bin -c nowifi firmware
#   docker/publish-images.sh -p -k -b rp2350 -i wanted.bin firmware  # local registry, no auth
#   docker/publish-images.sh -b t_lorapager -i ota.bin -C build-tlp/.config firmware
set -euo pipefail

REGISTRY=${REGISTRY:-registry.gitlab.com/mekops/wanted/wanted-engine}
PLATFORMS=${PLATFORMS:-linux/amd64,linux/arm64}

ROOT=$(cd "$(dirname "$0")/.." && pwd)
CONTEXT=$ROOT/docker

usage() {
    echo "usage: docker/publish-images.sh [-a AUTHFILE] [-p] [-k] [-b BOARD -i BIN [-C CONFIG]] [build|wapp-sdk|esp-idf|openwrt-sdk-aarch64|firmware ...]" >&2
    exit 2
}

authfile=
push=false
insecure=false
board=
bin=
variant=
config=
args=()
while [ $# -gt 0 ]; do
    case $1 in
        -a|--authfile) authfile=$2; shift 2 ;;
        -p|--push) push=true; shift ;;
        -k|--insecure) insecure=true; shift ;;
        -b|--board) board=$2; shift 2 ;;
        -i|--bin) bin=$2; shift 2 ;;
        -c|--variant) variant=$2; shift 2 ;;
        -C|--config) config=$2; shift 2 ;;
        -h|--help) usage ;;
        --) shift; args+=("$@"); break ;;
        -*) usage ;;
        *) args+=("$1"); shift ;;
    esac
done
set -- "${args[@]}"

images=("$@")
if [ ${#images[@]} -eq 0 ]; then
    images=(build wapp-sdk esp-idf)
fi

if [ -n "$authfile" ] && [ ! -f "$authfile" ]; then
    echo "FAIL: authfile not found: $authfile" >&2
    exit 1
fi

if [ -n "$authfile" ]; then
    push=true
fi

# podman flags for a push/manifest-push to a plain-HTTP or self-signed
# registry that isn't listed as insecure in containers-registries.conf.
tls_flag=()
if $insecure; then
    tls_flag=(--tls-verify=false)
fi

# podman push/manifest push, with --authfile only when one was given, so an
# anonymous-push registry never gets an empty --authfile "".
push_image() {
    if [ -n "$authfile" ]; then
        podman push --authfile "$authfile" "${tls_flag[@]}" "$1"
    else
        podman push "${tls_flag[@]}" "$1"
    fi
}

push_manifest() {
    if [ -n "$authfile" ]; then
        podman manifest push --all --authfile "$authfile" "${tls_flag[@]}" "$1"
    else
        podman manifest push --all "${tls_flag[@]}" "$1"
    fi
}

# Map an image name to its Containerfile, relative to the repo root.
containerfile_for() {
    case $1 in
        build)    echo "docker/Dockerfile" ;;
        wapp-sdk) echo "docker/Containerfile.wapp-sdk" ;;
        esp-idf)  echo "docker/Containerfile.esp-idf" ;;
        openwrt-sdk-aarch64) echo "docker/Containerfile.openwrt-sdk-aarch64" ;;
        *)        echo "FAIL: unknown image '$1' (want: build, wapp-sdk, esp-idf, openwrt-sdk-aarch64, firmware)" >&2; return 1 ;;
    esac
}

# The platforms an image is built for. The OpenWrt SDK's toolchain runs on
# x86_64 only.
platforms_for() {
    case $1 in
        openwrt-sdk-aarch64) echo "linux/amd64" ;;
        *) echo "$PLATFORMS" ;;
    esac
}

# The version a firmware image publishes under. A tagged, clean tree
# publishes under the bare release tag.
#
# Off a tag, the .bin already carries the dev version WANTED_VERSION stamped
# into it at build time (cmake/VersionFromGit.cmake, the same git-derived
# scheme, computed at build rather than publish time) -- so that string is
# read back out of the artifact rather than deriving a second one now, which
# would timestamp differently from what the device itself reports at boot.
# SemVer's `+` before the hash/timestamp metadata is illegal in an OCI tag,
# so it becomes a dot, matching every other separator here; the rest is used
# verbatim. Falls back to deriving one locally only when nothing embedded
# matches -- an artifact built without a `+g<hash>.<timestamp>` engine
# version, for instance.
firmware_version() {
    local bin=$1 tag embedded hash dirty base
    if tag=$(git -C "$ROOT" describe --tags --exact-match 2>/dev/null) &&
        [ -z "$(git -C "$ROOT" status --porcelain)" ]; then
        echo "${tag#v}"
        return 0
    fi

    embedded=$(strings "$bin" 2>/dev/null |
        grep -E '^[0-9]+\.[0-9]+\.[0-9]+\+g[0-9a-f]+\.[0-9]{14}$' | head -1 || true)
    if [ -n "$embedded" ]; then
        echo "${embedded/+/.}"
        return 0
    fi

    hash=$(git -C "$ROOT" rev-parse --short=7 HEAD 2>/dev/null || echo 0000000)
    dirty=""
    [ -n "$(git -C "$ROOT" status --porcelain)" ] && dirty=".dirty"
    base=$(git -C "$ROOT" describe --tags --abbrev=0 2>/dev/null || echo v0.0.0)
    echo "${base#v}.dev.g${hash}${dirty}.$(date -u +%Y%m%d%H%M%S)"
}

# The tag a firmware image publishes under: <release>-<board>[-<variant>]. The
# board and an optional variant both go after the release, since that is what
# convergence judges. A release may itself hold a '-' (a pre-release tag such
# as 0.17.0-rc1), so verify_firmware recovers the release by removing the
# board/variant suffix it asked for.
firmware_tag() {
    local release=$1
    if ! [[ $release =~ ^[A-Za-z0-9._-]+$ ]]; then
        echo "FAIL: release '$release' must match [A-Za-z0-9._-]+ to be an OCI tag" >&2
        return 1
    fi
    if ! [[ $board =~ ^[A-Za-z0-9._]+$ ]]; then
        echo "FAIL: board '$board' must match [A-Za-z0-9._]+; a '-' or '+' would move the release core" >&2
        return 1
    fi
    if [ -z "$variant" ]; then
        echo "$release-$board"
        return 0
    fi
    if ! [[ $variant =~ ^[A-Za-z0-9._]+$ ]]; then
        echo "FAIL: variant '$variant' must match [A-Za-z0-9._]+; a '-' or '+' would move the release core" >&2
        return 1
    fi
    echo "$release-$board-$variant"
}

# The configuration the binary was built from, so the image records which one
# a variant name stands for. Empty where no build directory is at hand.
config_hash() {
    local cfg
    if [ -n "$config" ]; then
        sha256sum "$config" | cut -d' ' -f1
        return 0
    fi
    for cfg in "$(dirname "$1")/.config" "$ROOT/build/.config"; do
        if [ -f "$cfg" ]; then
            sha256sum "$cfg" | cut -d' ' -f1
            return 0
        fi
    done
    echo ""
}

# Render the firmware Containerfile for one .bin. The digest and size come from
# the artifact itself, so `version_of` reads the version back out of the render
# exactly as it does for a hand-written Containerfile.
render_firmware() {
    local ver=$1 image_bin=$2 board=$3 variant=$4 out=$5
    sed -e "s|@VERSION@|$ver|" \
        -e "s|@DIGEST@|sha256:$(sha256sum "$image_bin" | cut -d" " -f1)|" \
        -e "s|@SIZE@|$(stat -c %s "$image_bin")|" \
        -e "s|@CONFIG@|$(config_hash "$image_bin")|" \
        -e "s|@BOARD@|$board|" \
        -e "s|@VARIANT@|$variant|" \
        "$ROOT/docker/Containerfile.firmware.in" > "$out"
}

# One layer, a firmware.digest label that still matches the source .bin, a
# firmware.board/firmware.variant label matching what was asked for, and a tag
# whose release core, once the board/variant suffix is removed, is the release
# itself.
verify_firmware() {
    local image=$1 image_bin=$2 release=$3 board=$4 variant=$5
    local layers labelled actual tagged core label_board label_variant
    layers=$(podman image inspect --format '{{len .RootFS.Layers}}' "$image")
    if [ "$layers" != 1 ]; then
        echo "FAIL: $image has $layers layers, want 1" >&2
        return 1
    fi
    labelled=$(podman image inspect --format '{{index .Config.Labels "firmware.digest"}}' "$image")
    actual="sha256:$(sha256sum "$image_bin" | cut -d' ' -f1)"
    if [ "$labelled" != "$actual" ]; then
        echo "FAIL: $image labels $labelled, .bin hashes to $actual" >&2
        return 1
    fi
    tagged=$(podman image inspect --format '{{index .Config.Labels "version"}}' "$image")
    if [ -n "$variant" ]; then
        core=${tagged%-"$board"-"$variant"}
    else
        core=${tagged%-"$board"}
    fi
    if [ "$core" != "$release" ]; then
        echo "FAIL: $image tags release '$core', built from '$release'" >&2
        return 1
    fi
    label_board=$(podman image inspect --format '{{index .Config.Labels "firmware.board"}}' "$image")
    if [ "$label_board" != "$board" ]; then
        echo "FAIL: $image labels board '$label_board', built for '$board'" >&2
        return 1
    fi
    label_variant=$(podman image inspect --format '{{index .Config.Labels "firmware.variant"}}' "$image")
    if [ "$label_variant" != "$variant" ]; then
        echo "FAIL: $image labels variant '$label_variant', built for '$variant'" >&2
        return 1
    fi
    echo "  one layer, release $core, board $label_board, firmware.digest $labelled"
}

# Build and push one firmware image: single-arch, so none of the manifest-list
# machinery applies. Board and variant both live in the tag, not the path, so
# every board's images share the one wanted-engine repository.
publish_firmware() {
    local release ver cf image
    if [ -z "$board" ] || [ -z "$bin" ]; then
        echo "FAIL: firmware needs -b BOARD and -i BIN" >&2
        return 1
    fi
    if [ ! -f "$bin" ]; then
        echo "FAIL: firmware image not found: $bin" >&2
        return 1
    fi
    bin=$(cd "$(dirname "$bin")" && pwd)/$(basename "$bin")
    if [ -n "$config" ] && [ ! -f "$config" ]; then
        echo "FAIL: build configuration not found: $config" >&2
        return 1
    fi

    release=$(firmware_version "$bin")
    ver=$(firmware_tag "$release")
    cf=$(mktemp)
    trap 'rm -f "$cf"' RETURN
    render_firmware "$ver" "$bin" "$board" "$variant" "$cf"
    ver=$(version_of "$cf")
    image=$REGISTRY/wanted-engine:$ver

    echo "==> building $image"
    podman build -t "$image" --build-arg "BIN=$(basename "$bin")" -f "$cf" "$(dirname "$bin")"

    echo "==> verifying $image"
    verify_firmware "$image" "$bin" "$release" "$board" "$variant"

    if ! $push; then
        echo "==> not pushing $image (no -a AUTHFILE / -p)"
        return 0
    fi
    echo "==> pushing $image"
    push_image "$image"
}

# The image's own LABEL is the single source of truth for its version tag.
version_of() {
    local ver
    ver=$(sed -n 's/^LABEL version="\(.*\)"$/\1/p' "$1" | head -1)
    if [ -z "$ver" ]; then
        echo "FAIL: no 'LABEL version=\"...\"' in $1" >&2
        return 1
    fi
    echo "$ver"
}

# Assert the built tag really is a manifest list covering every requested
# platform, and that each leg runs and reports the arch it claims.
verify() {
    local image=$1 platforms=$2 arches arch uname_m
    arches=$(podman manifest inspect "$image" |
        sed -n 's/.*"architecture": "\([^"]*\)".*/\1/p' | sort -u | tr '\n' ' ')

    echo "  manifest list: ${arches% }"
    for platform in ${platforms//,/ }; do
        arch=${platform#*/}
        case " $arches " in
            *" $arch "*) ;;
            *) echo "FAIL: $image has no $arch leg" >&2; return 1 ;;
        esac
        uname_m=$(podman run --rm --platform "$platform" --entrypoint="" "$image" uname -m)
        echo "  $platform runs: $uname_m"
    done
}

for name in "${images[@]}"; do
    if [ "$name" = firmware ]; then
        publish_firmware
        continue
    fi

    cf=$(containerfile_for "$name")
    ver=$(version_of "$ROOT/$cf")
    image=$REGISTRY/$name:$ver
    platforms=$(platforms_for "$name")

    echo "==> building $image ($platforms)"
    podman build --platform "$platforms" --manifest "$image" -f "$ROOT/$cf" "$CONTEXT"
    podman tag "$image" "$REGISTRY/$name:latest"

    echo "==> verifying $image"
    verify "$image" "$platforms"

    if ! $push; then
        echo "==> not pushing $image (no -a AUTHFILE / -p)"
        continue
    fi

    for tag in "$ver" latest; do
        echo "==> pushing $REGISTRY/$name:$tag"
        push_manifest "$REGISTRY/$name:$tag"
    done
done

echo "done"
