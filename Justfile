# WANTED Engine — canonical command runner.
#
# Every build/test/lint recipe lives here and assumes it runs *inside* the
# standardized build container (toolchain on PATH, repo at the working dir).
# That is how CI and the devcontainer invoke them.
#
# Overrides are read from the environment so one recipe serves local + CI:
#   BUILD_DIR (default build) · DEFCONFIG (a name under configs/, sans suffix)
#   BOARD_DIR (out-of-tree ESP-IDF board, searched before configs/)
#   CC · CMAKE_EXTRA_ARGS · NUTTX_SKIP_BUILD · NUTTX_CLEAN

build_dir := env_var_or_default("BUILD_DIR", "build")
defconfig := env_var_or_default("DEFCONFIG", "")
board_dir := env_var_or_default("BOARD_DIR", "")
cmake_extra := env_var_or_default("CMAKE_EXTRA_ARGS", "")

# Optional board defconfig (configs/<name>_defconfig), used only when this build
# dir has no .config yet — an existing configuration is never overwritten by a
# build.
defconfig_arg := if defconfig != "" { "-DWANTED_DEFCONFIG=" + defconfig + "_defconfig" } else { "" }

# First-party C/H sources (vendored deps and generated trees are excluded).
src_dirs := "src platform cmd include test"
# clang-tidy reads flags per TU from this build's compile_commands.json.
tidy_build_dir := env_var_or_default("TIDY_BUILD_DIR", "build-clang")

# List available recipes.
default:
    @just --list

# Build the engine + CLI and run the unit suite.
all: build test

kconfig := "PYTHONPATH=" + justfile_directory() + "/tools/kconfiglib KCONFIG_CONFIG=" + build_dir + "/.config"
kcl := justfile_directory() + "/tools/kconfiglib"

# Path of defconfig <name> (sans suffix): BOARD_DIR/configs/ wins over configs/.
_defconfig_path name:
    #!/usr/bin/env bash
    if [ -n "{{ board_dir }}" ] && [ -f "{{ board_dir }}/configs/{{ name }}_defconfig" ]; then
        echo "{{ board_dir }}/configs/{{ name }}_defconfig"
    else
        echo "configs/{{ name }}_defconfig"
    fi

# Ensure this build dir has a .config, then carry it forward over Kconfig edits.
# A DEFCONFIG naming another profile re-seeds, on the marker cmake/Kconfig.cmake
# keeps and in the form it writes, so the two agree on a dir they share.
_config:
    #!/usr/bin/env bash
    set -euo pipefail
    mkdir -p {{ build_dir }}
    marker={{ build_dir }}/.wanted-defconfig-seeded
    want=""
    if [ -n "{{ defconfig }}" ]; then
        path=$(just _defconfig_path "{{ defconfig }}")
        # The marker names the defconfig and its digest, so an edit to the
        # defconfig re-seeds the build dir instead of keeping its old .config.
        want="{{ defconfig }}_defconfig"
        [ -f "$path" ] && want="$want $(sha256sum "$path" | cut -c1-64)"
    fi
    seeded=$(cat "$marker" 2>/dev/null || true)
    if [ -n "$want" ] && { [ ! -f {{ build_dir }}/.config ] || [ "$seeded" != "$want" ]; }; then
        if [ ! -f "$path" ]; then
            echo "kconfig: defconfig not found: $path" >&2
            exit 1
        fi
        echo "==> seeding {{ build_dir }}/.config from $path"
        {{ kconfig }} python3 {{ kcl }}/defconfig.py --kconfig Kconfig "$path"
        printf '%s' "$want" >"$marker"
    else
        {{ kconfig }} python3 {{ kcl }}/olddefconfig.py Kconfig
    fi

# Print one CONFIG_ value from this build dir's .config, or nothing if unset
_cfg sym:
    @sed -n 's/^{{ sym }}=//p' {{ build_dir }}/.config | tr -d '"'

# Each of these writes a .config, so each reports what it now costs.

# Edit this build dir's configuration in the terminal UI.
menuconfig:
    mkdir -p {{ build_dir }}
    {{ kconfig }} python3 {{ kcl }}/menuconfig.py Kconfig
    @just sizes current

# Write the minimal defconfig for this build dir's .config to configs/<name>.
savedefconfig name:
    {{ kconfig }} python3 {{ kcl }}/savedefconfig.py --kconfig Kconfig \
        --out configs/{{ name }}_defconfig

# Seed this build dir's .config from configs/<name>, replacing any existing one.
defconfig name:
    mkdir -p {{ build_dir }}
    {{ kconfig }} python3 {{ kcl }}/defconfig.py --kconfig Kconfig \
        "$(just _defconfig_path {{ name }})"
    @just sizes current

# Bring this build dir's .config forward over Kconfig edits
olddefconfig:
    mkdir -p {{ build_dir }}
    {{ kconfig }} python3 {{ kcl }}/olddefconfig.py Kconfig
    @just sizes current

# Select the supervisor image for this build dir (sheriff | wsh | selftest)
supervisor-variant name: _config
    {{ kconfig }} python3 {{ kcl }}/setconfig.py --kconfig Kconfig \
        WANTED_SUPERVISOR_$(echo {{ name }} | tr a-z A-Z)=y

# Select this build dir's target (linux | nuttx | esp-idf | openwrt) without opening menuconfig
target name: _config
    {{ kconfig }} python3 {{ kcl }}/setconfig.py --kconfig Kconfig \
        WANTED_TARGET_$(echo {{ name }} | tr 'a-z-' 'A-Z_')=y

# Select the OpenWrt SDK of this build dir: aarch64, mipsel, or the URL or directory of another
openwrt-sdk sdk: _config
    #!/usr/bin/env bash
    set -euo pipefail
    sdk={{ quote(sdk) }}
    case "$sdk" in
    aarch64) set -- WANTED_OPENWRT_SDK_AARCH64=y ;;
    mipsel) set -- WANTED_OPENWRT_SDK_MIPSEL=y ;;
    *) set -- WANTED_OPENWRT_SDK_CUSTOM=y "WANTED_TARGET_OPENWRT_SDK_URL=$sdk" ;;
    esac
    {{ kconfig }} python3 {{ kcl }}/setconfig.py --kconfig Kconfig "$@"

# Set one symbol in this build dir's .config, e.g.: setconfig 'WANTED_TARGET_ESP_IDF_CHIP="esp32"'
setconfig assignment: _config
    {{ kconfig }} python3 {{ kcl }}/setconfig.py --kconfig Kconfig {{ assignment }}

# Build the configured target [DEFCONFIG=... seeds a fresh .config].
build:
    #!/usr/bin/env bash
    set -euo pipefail
    just _config
    target=$(just _cfg CONFIG_WANTED_TARGET)
    cfg=$(just _cfg CONFIG_WANTED_DEFAULT_CONFIG)
    echo "==> building target: ${target:-linux}  (build dir: {{ build_dir }})"
    echo "==> default configuration: ${cfg}"
    # Validated before anything compiles: a JSON that does not parse is a node
    # that will not boot.
    ./utils/default-config.sh "{{ justfile_directory() }}" "$cfg" >/dev/null
    dist="{{ justfile_directory() }}/dist/${target:-linux}"
    case "${target:-linux}" in
    linux)
        cd {{ build_dir }} && cmake -GNinja {{ defconfig_arg }} {{ cmake_extra }} .. && ninja
        cd {{ justfile_directory() }}
        mkdir -p "$dist"
        install -m 0755 {{ build_dir }}/cmd/wanted-cli "$dist/wanted-cli"
        ./utils/default-config.sh "{{ justfile_directory() }}" "$cfg" "$dist/config.json" >/dev/null
        # Supervisor image at the relative path the config names, so dist/linux
        # runs without reaching back into the source tree. Absent is not fatal —
        # it is built separately, in the wapp SDK image.
        sup=$(just _cfg CONFIG_WANTED_SUPERVISOR_IMAGE)
        if [ -n "$sup" ] && [ -f "${sup#./}" ]; then
            install -D -m 0644 "${sup#./}" "$dist/${sup#./}"
            echo "==> dist: $dist/wanted-cli + config.json + ${sup#./}"
        else
            echo "==> dist: $dist/wanted-cli + config.json"
            echo "    (supervisor image ${sup:-unset} not built — \`make sheriff\` / \`make supervisor\`)"
        fi
        ;;
    nuttx)
        board=$(just _cfg CONFIG_WANTED_TARGET_NUTTX_BOARD)
        NUTTX_BOARD="$board" ./test/nuttx-sim.sh deps build
        # The sim builds an ELF, hardware boards a .bin/.uf2. Named per board,
        # or two boards overwrite each other.
        mkdir -p "$dist"
        for img in nuttx nuttx.bin nuttx.uf2 nuttx.hex; do
            [ -f "third_party/nuttx/$img" ] || continue
            install -m 0644 "third_party/nuttx/$img" "$dist/${board%%:*}-$img"
            echo "==> dist: $dist/${board%%:*}-$img"
        done
        ;;
    esp-idf)
        chip=$(just _cfg CONFIG_WANTED_TARGET_ESP_IDF_CHIP)
        # Board defconfig: DEFCONFIG wins; else this build's own default
        # (WANTED_TARGET_ESP_IDF_DEFCONFIG); else per chip.
        board_defconfig="{{ defconfig }}"
        if [ -z "$board_defconfig" ]; then
            board_defconfig=$(just _cfg CONFIG_WANTED_TARGET_ESP_IDF_DEFCONFIG)
        fi
        if [ -z "$board_defconfig" ]; then
            case "$chip" in
                esp32) board_defconfig="esp32-esp-idf" ;;
                *) board_defconfig="xiao_esp32s3" ;;
            esac
        fi
        board_dc=$(just _defconfig_path "$board_defconfig")
        case "$board_dc" in /*) ;; *) board_dc="{{ justfile_directory() }}/$board_dc" ;; esac
        cd platform/esp-idf/project
        # Chip-independent + chip-specific sdkconfig fragments (see
        # sdkconfig.defaults.<chip>); export so idf.py set-target picks the
        # same files a fresh build would configure with.
        export SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.$chip"
        # A board directory's own fragment applies last, over the chip's.
        if [ -n "{{ board_dir }}" ]; then
            export WANTED_BOARD_DIR="{{ board_dir }}"
            if [ -f "{{ board_dir }}/sdkconfig.defaults" ]; then
                SDKCONFIG_DEFAULTS="$SDKCONFIG_DEFAULTS;{{ board_dir }}/sdkconfig.defaults"
            fi
        fi
        # WAMR's interpreter follows the board defconfig's engine choice.
        if grep -qx 'CONFIG_WANTED_WAMR_INTERP_FAST=y' "$board_dc"; then
            echo 'CONFIG_WAMR_INTERP_FAST=y' >sdkconfig.wamr-interp
        else
            echo 'CONFIG_WAMR_INTERP_CLASSIC=y' >sdkconfig.wamr-interp
        fi
        SDKCONFIG_DEFAULTS="$SDKCONFIG_DEFAULTS;sdkconfig.wamr-interp"
        # NimBLE settings derived from the engine's BLE Kconfig options.
        ble_cfg=$(mktemp)
        PYTHONPATH="{{ kcl }}" KCONFIG_CONFIG="$ble_cfg" python3 "{{ kcl }}/defconfig.py" \
            --kconfig "{{ justfile_directory() }}/Kconfig.engine" "$board_dc" >/dev/null
        if grep -qx 'CONFIG_WANTED_VFS_BLE=y' "$ble_cfg"; then
            ble_val() { sed -n "s/^$1=//p" "$ble_cfg"; }
            {
                echo 'CONFIG_BT_ENABLED=y'
                echo 'CONFIG_BT_NIMBLE_ENABLED=y'
                echo 'CONFIG_BT_NIMBLE_SECURITY_ENABLE=y'
                echo 'CONFIG_BT_NIMBLE_SM_SC=y'
                echo 'CONFIG_BT_NIMBLE_NVS_PERSIST=y'
                echo 'CONFIG_BT_NIMBLE_HS_PVCY=y'
                echo "CONFIG_BT_NIMBLE_MAX_BONDS=$(ble_val CONFIG_WANTED_BLE_MAX_BONDS)"
                echo "CONFIG_BT_NIMBLE_ATT_PREFERRED_MTU=$(ble_val CONFIG_WANTED_BLE_PREFERRED_MTU)"
                echo "CONFIG_BT_NIMBLE_MAX_CONNECTIONS=$(ble_val CONFIG_WANTED_BLE_MAX_CONNECTIONS)"
                if grep -qx 'CONFIG_WANTED_BLE_L2CAP=y' "$ble_cfg"; then
                    echo "CONFIG_BT_NIMBLE_L2CAP_COC_MAX_NUM=$(ble_val CONFIG_WANTED_BLE_L2CAP_MAX_CHANNELS)"
                    # IDF's 12 small blocks, plus the ones ble.c keeps for credits.
                    echo "CONFIG_BT_NIMBLE_MSYS_1_BLOCK_COUNT=$((13 + $(ble_val CONFIG_WANTED_BLE_L2CAP_MAX_CHANNELS)))"
                    echo "CONFIG_BT_NIMBLE_MSYS_2_BLOCK_COUNT=$(ble_val CONFIG_WANTED_BLE_L2CAP_MSYS_BLOCKS)"
                fi
                if grep -qx 'CONFIG_WANTED_BLE_HOST_PSRAM=y' "$ble_cfg"; then
                    echo 'CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL=y'
                    echo '# CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_INTERNAL is not set'
                else
                    echo 'CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_INTERNAL=y'
                    echo '# CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL is not set'
                fi
                if grep -qx 'CONFIG_WANTED_BLE_CENTRAL=y' "$ble_cfg"; then
                    echo '# CONFIG_BT_NIMBLE_SM_SC_ONLY is not set'
                    echo 'CONFIG_BT_NIMBLE_SM_LEGACY=y'
                else
                    echo 'CONFIG_BT_NIMBLE_SM_SC_ONLY=1'
                    echo '# CONFIG_BT_NIMBLE_SM_LEGACY is not set'
                fi
                if grep -qx 'CONFIG_WANTED_BLE_GATT=y' "$ble_cfg"; then
                    echo 'CONFIG_BT_NIMBLE_ROLE_PERIPHERAL=y'
                    echo 'CONFIG_BT_NIMBLE_GATT_SERVER=y'
                else
                    echo '# CONFIG_BT_NIMBLE_ROLE_PERIPHERAL is not set'
                    echo '# CONFIG_BT_NIMBLE_GATT_SERVER is not set'
                fi
                if grep -qx 'CONFIG_WANTED_BLE_SCAN=y' "$ble_cfg"; then
                    echo 'CONFIG_BT_NIMBLE_ROLE_OBSERVER=y'
                    if [ "$chip" != "esp32" ]; then
                        echo 'CONFIG_BT_NIMBLE_EXT_ADV=y'
                        echo 'CONFIG_BT_NIMBLE_MAX_EXT_ADV_INSTANCES=1'
                    else
                        echo '# CONFIG_BT_NIMBLE_EXT_ADV is not set'
                    fi
                else
                    echo '# CONFIG_BT_NIMBLE_ROLE_OBSERVER is not set'
                    echo '# CONFIG_BT_NIMBLE_EXT_ADV is not set'
                fi
                echo '# CONFIG_BT_NIMBLE_ROLE_BROADCASTER is not set'
                if grep -qx 'CONFIG_WANTED_BLE_CENTRAL=y' "$ble_cfg"; then
                    echo 'CONFIG_BT_NIMBLE_ROLE_CENTRAL=y'
                    echo 'CONFIG_BT_NIMBLE_GATT_CLIENT=y'
                else
                    echo '# CONFIG_BT_NIMBLE_ROLE_CENTRAL is not set'
                    echo '# CONFIG_BT_NIMBLE_GATT_CLIENT is not set'
                fi
            } >sdkconfig.ble
        else
            echo '# BLE disabled in engine config' >sdkconfig.ble
        fi
        SDKCONFIG_DEFAULTS="$SDKCONFIG_DEFAULTS;sdkconfig.ble"
        # The mbedTLS module /dev/crypto adds; ChaCha20 is always on.
        if grep -qx 'CONFIG_WANTED_VFS_CRYPTO=y' "$ble_cfg"; then
            echo 'CONFIG_MBEDTLS_POLY1305_C=y' >sdkconfig.crypto
            SDKCONFIG_DEFAULTS="$SDKCONFIG_DEFAULTS;sdkconfig.crypto"
        fi
        rm -f "$ble_cfg"
        # sdkconfig is generated from the defaults only when absent, so drop it
        # when the defaults change — another board, or an edited fragment.
        stamp=$(IFS=';'; cat $SDKCONFIG_DEFAULTS | cksum)
        if [ "$(cat sdkconfig.stamp 2>/dev/null)" != "$stamp" ]; then
            rm -f sdkconfig
            printf '%s' "$stamp" >sdkconfig.stamp
        fi
        # set-target regenerates sdkconfig and clears the build dir, so run it
        # only when the chip actually changed — unconditionally would make every
        # build a cold one and discard any local sdkconfig edits.
        if ! grep -qx "CONFIG_IDF_TARGET=\"$chip\"" sdkconfig 2>/dev/null; then
            idf.py -DWANTED_DEFCONFIG="${board_defconfig}_defconfig" \
                set-target "$chip"
        fi
        # Passed in: embedded in a host tree the engine's .config is narrowed to
        # the engine half, which carries no build-host paths.
        idf.py -DWANTED_DEFAULT_CONFIG="$cfg" \
            -DWANTED_DEFCONFIG="${board_defconfig}_defconfig" build
        # Two artifacts, not interchangeable: the merged image is flashable at
        # offset 0 and is what a first flash takes, while an A/B slot takes the
        # app image alone and a merged one overruns it.
        mkdir -p "$dist"
        idf.py merge-bin -o "$dist/wanted-$chip-merged.bin" >/dev/null
        echo "==> dist: $dist/wanted-$chip-merged.bin"
        if grep -q '^ota_0' partitions.csv; then
            install -m 0644 build/wanted-esp-idf.bin "$dist/wanted-$chip-ota.bin"
            echo "==> dist: $dist/wanted-$chip-ota.bin"
        fi
        ;;
    openwrt)
        WANTED_CONFIG="{{ build_dir }}/.config" \
            packaging/openwrt/openwrt-package.sh "$(just _cfg CONFIG_WANTED_TARGET_OPENWRT_SDK)"
        ;;
    *)
        echo "build: unknown target '$target'" >&2; exit 1
        ;;
    esac

# Run the unit + smoke suite via ctest (JUnit report emitted for CI). Builds
# first: ctest runs whatever binary is already there, so a stale one silently
# passes a run it should fail.
test: build
    cd {{ build_dir }} && ctest -j"$(nproc)" --output-on-failure --output-junit rspec.xml

# Build and test with an out-of-tree driver tree linked in
test-extra-drivers:
    BUILD_DIR=build-extra-drivers just setconfig \
        'WANTED_EXTRA_DRIVERS_DIR="{{ justfile_directory() }}/test/extra-drivers"'
    BUILD_DIR=build-extra-drivers just build
    cd build-extra-drivers && ctest -j"$(nproc)" --output-on-failure -R driver_tables

# Cobertura coverage report (build with WANTED_BUILD_COVERAGE=y set first).
coverage:
    cd {{ build_dir }} && ninja coverage

# Boot the production supervisor and assert a clean instantiate.
smoke-engine:
    ./test/smoke-engine.sh ./{{ build_dir }}/cmd/wanted-cli

# Run the in-WASM selftest suite on Linux.
selftest:
    ./test/selftest.sh ./{{ build_dir }}/cmd/wanted-cli

# Build build-fast with the fast WAMR interpreter, then run the selftest suite
# on it (JUnit report for CI).
selftest-fast:
    BUILD_DIR=build-fast just setconfig WANTED_WAMR_INTERP_FAST=y
    BUILD_DIR=build-fast just build
    ./test/run-one-junit.sh build-fast/selftest-fast-junit.xml selftest-fast selftest -- ./test/selftest.sh ./build-fast/cmd/wanted-cli

# Run the in-WASM selftest suite against an OpenWRT cross-built engine under qemu (JUnit report for CI). sdk = aarch64 | mipsel | SDK URL | local SDK dir; cached under .openwrt-sdk/
selftest-openwrt-qemu sdk report="build-openwrt-qemu-junit.xml":
    ./test/run-one-junit.sh {{ report }} selftest-openwrt-qemu {{ sdk }} -- ./test/selftest-qemu.sh "{{ sdk }}"

# Registry image verification: every refusal state, enforcing and reporting.
image-verify:
    ./test/image-verify.sh ./{{ build_dir }}/cmd/wanted-cli

# The two states that need a key the firmware holds: an accepted image, and a
# valid signature presented under another identity. Builds its own engine,
# since the keyring is compiled in.
image-verify-keyed:
    BUILD_DIR=build-verify DEFCONFIG=imageverify just build
    ./test/image-verify.sh ./build-verify/cmd/wanted-cli --keyed

# Run every /dev/crypto node against its RFC vectors, from inside WASM. Needs a
# build with WANTED_VFS_CRYPTO.
cryptocheck:
    ./test/cryptocheck.sh ./{{ build_dir }}/cmd/wanted-cli

# Run the system-control (poweroff/reboot/exit) checks on Linux.
syscontrol:
    ./test/syscontrol.sh ./{{ build_dir }}/cmd/wanted-cli

# Swap the supervisor image under a running engine.
live-update:
    BUILD_DIR=build-wsh just supervisor-variant wsh
    BUILD_DIR=build-wsh just build
    ./test/live-update.sh ./build-wsh/cmd/wanted-cli

# Run the full Linux integration suite, emitting one JUnit report.
integration:
    ./test/run-integration.sh

# Negative test: WASM_MAX_MEMORY_PAGES bounds a wapp's linear-memory growth.
memcap:
    ./test/memcap.sh

# Memory footprint per defconfig, or `current` for this build dir alone.
sizes mode="all":
    ./utils/measure-sizes.sh {{ mode }}

# --- NuttX simulator ------------------------------------------------------
# The build/test recipe lives in test/nuttx-sim.sh (shared with CI); these
# recipes just dispatch to it. DEFCONFIG / NUTTX_SKIP_BUILD / NUTTX_CLEAN are read
# from the environment by the script.

# Link the engine app package into the checked-out nuttx-apps submodule.
nuttx-deps:
    ./test/nuttx-sim.sh deps

# Build just the sim kernel binary (no hostfs staging) — the split-CI artifact.
nuttx-kernel:
    ./test/nuttx-sim.sh kernel

# Run the in-WASM selftest suite on the NuttX sim (JUnit report for CI).
nuttx-selftest:
    ./test/run-one-junit.sh build-nuttx/selftest-junit.xml nuttx-selftest selftest -- ./test/nuttx-sim.sh selftest

# Run the system-control (poweroff/reboot/exit) checks on the NuttX sim (JUnit report for CI).
nuttx-syscontrol:
    ./test/run-one-junit.sh build-nuttx/syscontrol-junit.xml nuttx-syscontrol syscontrol -- ./test/nuttx-sim.sh syscontrol

# Run the wifi-mgr provisioning/join journey on the NuttX sim, driving Sheriff's
# own wapps (wapps/sheriff submodule) over the console.
nuttx-wifimgr:
    ./test/nuttx-sim.sh wifimgr

# Distclean the NuttX submodule tree.
nuttx-clean:
    ./test/nuttx-sim.sh clean

# --- clean ----------------------------------------------------------------

# Remove every build artifact (Linux + NuttX sim + wasm/wapps + submodule objects).
clean:
    rm -rf {{ build_dir }} build-nuttx registry
    # The ESP-IDF project keeps its own .config, and a stale tree carries a
    # profile a later DEFCONFIG cannot displace.
    rm -rf platform/esp-idf/project/build
    # Every supervisor app.wasm is a gitignored build output, sheriff's included.
    rm -f wasm/*.wasm* wasm/supervisor/*/supervisor.tar wasm/supervisor/*/app.wasm
    rm -f wapps/*/*.wasm wapps/*/*.wasm.h wapps/*/*.o
    # NuttX kernel objects + .config live in the submodule tree; an incremental
    # rebuild over a stale tree silently runs old code, so distclean it too.
    ./test/nuttx-sim.sh clean

distclean: clean
    rm -rf build-* dist

# --- lint / static analysis / security ------------------------------------

# All blocking lint checks.
lint: lint-format lint-shell lint-configs

# Prunes ESP-IDF's own build/vendored dirs under platform/esp-idf/project/
# (build/, managed_components/, .cache/ — gitignored, not our source; idf.py
# downloads and regenerates them, so linting them is both wrong and
# non-reproducible), and test/unity/ for the same reason.
#
# Three files carry data rather than code and are excluded by name:
# wanted-config.h, test_wasi.tar.c and boot-romfs.h are generated byte
# arrays, and ctrl-action.json.h holds JSON inside STRINGIFY() that
# clang-format reflows.

# Reject any formatting drift (clang-format config in .clang-format).
lint-format:
    find {{ src_dirs }} \( -name build -o -name 'build.*' -o -name managed_components -o -name .cache -o -name unity \) -prune -o \( -name '*.c' -o -name '*.h' \) ! -name wanted-config.h ! -name test_wasi.tar.c ! -name boot-romfs.h ! -name ctrl-action.json.h -print0 \
        | xargs -0 clang-format --dry-run --Werror

# Reformat the tree in place (developer helper; not run in CI).
format-fix:
    find {{ src_dirs }} \( -name build -o -name 'build.*' -o -name managed_components -o -name .cache -o -name unity \) -prune -o \( -name '*.c' -o -name '*.h' \) ! -name wanted-config.h ! -name test_wasi.tar.c ! -name boot-romfs.h ! -name ctrl-action.json.h -print0 \
        | xargs -0 clang-format -i

# Lint shell scripts. error severity only for now; ratchet down over time.
# A launch config must carry no device identity and no control-plane address:
# both come from a provisioning blob, and a config naming one is a template
# someone copies into a deployment.
lint-configs:
    python3 utils/lint-configs.py .

# The packaged init script carries no .sh suffix, so the find below cannot
# reach it by extension; it is named explicitly rather than left uncovered.
lint-shell:
    find . -name '*.sh' -not -path './vendor/*' -not -path './third_party/*' -not -path './build*/*' -not -path './.openwrt-sdk/*' -print0 \
        | xargs -0 shellcheck --severity=error
    shellcheck --severity=error --shell=ash packaging/openwrt/files/etc/init.d/wanted

# clang-tidy the compiled first-party sources
tidy:
    mkdir -p {{ tidy_build_dir }}
    cd {{ tidy_build_dir }} && CC=clang cmake -GNinja .. && ninja
    clang-tidy -p {{ tidy_build_dir }} --config-file=.clang-tidy --warnings-as-errors='*' \
        $(python3 -c "import json,os; print('\n'.join(sorted({os.path.relpath(e['file']) for e in json.load(open('{{ tidy_build_dir }}/compile_commands.json')) if os.path.relpath(e['file']).startswith(('src/','platform/linux/','cmd/'))})))")

# Excludes ESP-IDF's own downloaded/generated build/managed_components/.cache
# dirs (idf.py-owned, not our source — same reasoning as lint-format's prune).

# Static analysis across every platform; does its own parsing, so needs no build.
cppcheck:
    #!/bin/sh
    set -e
    excludes=""
    for d in $(find platform/esp-idf -type d \( -name build -o -name managed_components -o -name .cache \) 2>/dev/null); do
        excludes="$excludes -i$d"
    done
    # cppcheck parses without a build, so it has no generated configuration
    # header. Without one every CONFIG_WANTED_* reads as undefined: the host
    # guard's #error fires, and the configurable drivers analyse as absent.
    # Generate one from the Kconfig defaults (every driver on) into a scratch
    # dir so the analysis sees the code as it is actually built.
    cfg=$(mktemp -d); trap 'rm -rf "$cfg"' EXIT
    PYTHONPATH=tools/kconfiglib KCONFIG_CONFIG="$cfg/.config" \
        python3 tools/kconfiglib/olddefconfig.py Kconfig.engine >/dev/null
    PYTHONPATH=tools/kconfiglib KCONFIG_CONFIG="$cfg/.config" \
        python3 tools/kconfiglib/genconfig.py --header-path "$cfg/wanted-autoconf.h" \
        Kconfig.engine >/dev/null
    # SECURE_SOCKETS is a build-system define, not part of the generated header,
    # so derive it from the same .config — otherwise the analysis contradicts
    # itself and the host guard stops it.
    if grep -q '^CONFIG_WANTED_VFS_SOCKET_TLS=y$' "$cfg/.config"; then
        tls=1
    else
        tls=0
    fi
    cppcheck --enable=warning,style,performance,portability \
        --suppress=missingIncludeSystem --suppress=normalCheckLevelMaxBranches \
        --inline-suppr --error-exitcode=1 \
        -DSECURE_SOCKETS=$tls \
        -I include -I src/include -I platform/include -I "$cfg" \
        -DCONFIG_RP23XX_FLASH_MTD_MOUNTPOINT='"/mnt/flash"' \
        -DCONFIG_SYSTEM_WANTED_PROVISION_PROMPT \
        $excludes \
        src platform cmd

# gcc -fanalyzer: deep but slow/verbose — run out-of-band, not on every push.
analyze build_dir="build-analyze":
    mkdir -p {{ build_dir }}
    cd {{ build_dir }} && cmake -GNinja -DCMAKE_C_FLAGS="-fanalyzer" .. && ninja

# Pattern-based security scan (C/C++ ruleset).
semgrep:
    semgrep --config "p/c" --error --quiet {{ src_dirs }}

# Scan the build image definition and the working tree for CVEs and secrets.
scan-image:
    trivy config --severity HIGH,CRITICAL --exit-code 1 docker/Dockerfile
    trivy fs --severity HIGH,CRITICAL --scanners vuln,secret --skip-dirs vendor --skip-dirs third_party --exit-code 1 .
