# WANTED engine as an ESP-IDF component. Mirrors the source set the NuttX
# built-in app compiles (third_party/nuttx-apps/system/wanted/Makefile). WAMR
# comes from the vendored esp-idf component (REQUIRES wamr).

set(ENGINE ${CMAKE_CURRENT_LIST_DIR}/../../../..)

set(core_srcs
    ${ENGINE}/src/wanted_malloc.c
    ${ENGINE}/src/wanted.c
    ${ENGINE}/src/wapp-burst.c
    ${ENGINE}/src/wanted_wasm_api.c
    ${ENGINE}/src/wanted-vfs-api.c
    ${ENGINE}/src/wanted-image-verify.c
    ${ENGINE}/src/registry.c
    ${ENGINE}/src/registry-record.c
    ${ENGINE}/src/wanted_hmac.c
    ${ENGINE}/src/log-store.c
    ${ENGINE}/src/version.c)

set(vfs_srcs
    vfs.c
    vfs-9p.c
    vfs-config.c
    vfs-devfs.c
    vfs-netfs.c
    vfs-null.c
    vfs-log.c
    vfs-logmount.c
    vfs-pipe.c
    vfs-procfs.c
    vfs-procfs-wapps.c
    vfs-procfs-net.c
    vfs-stdio.c
    vfs-tarfs.c
    vfs-socket.c
    vfs-wanted.c
    vfs-wanted-config.c
    vfs-wanted-wapps.c
    vfs-wanted-registry.c
    vfs-virtual.c
    vfs-sha256.c
    vfs-ed25519.c
    vfs-inflate.c)
list(TRANSFORM vfs_srcs PREPEND ${ENGINE}/src/vfs/)

set(wasi_srcs ${ENGINE}/src/wasi/wasi-vfs.c ${ENGINE}/src/wasi/wasi-poll.c)

set(vendor_srcs
    ${ENGINE}/vendor/tiny-json/tiny-json.c
    ${ENGINE}/vendor/c9/c9.c
    ${ENGINE}/vendor/cwalk/src/cwalk.c
    ${ENGINE}/vendor/uzlib/src/tinflate.c
    ${ENGINE}/vendor/uzlib/src/crc32.c
    ${ENGINE}/vendor/uzlib/src/adler32.c
    # ed25519 (orlp/ed25519), verification only: backs PlatformEd25519Verify
    # (crypto.c) -- no ECC peripheral / mbedTLS Ed25519 on this chip.
    ${ENGINE}/vendor/ed25519/src/verify.c
    ${ENGINE}/vendor/ed25519/src/sha512.c
    ${ENGINE}/vendor/ed25519/src/ge.c
    ${ENGINE}/vendor/ed25519/src/sc.c
    ${ENGINE}/vendor/ed25519/src/fe.c)

# Platform layer. Core primitives, the wapp lifecycle, the registry, sockets,
# crypto, and the extram (PSRAM) allocator are the real ESP-IDF implementations
# plus the shared POSIX layer.
set(platform_srcs
    # ESP-IDF core primitives + wapp lifecycle
    ${ENGINE}/platform/esp-idf/memory.c
    ${ENGINE}/platform/esp-idf/random.c
    ${ENGINE}/platform/chacha-rng/chacha-rng.c
    ${ENGINE}/platform/esp-idf/clock-sleep.c
    ${ENGINE}/platform/esp-idf/fs-volume.c
    ${ENGINE}/platform/esp-idf/wapps.c
    ${ENGINE}/platform/esp-idf/wake.c
    ${ENGINE}/platform/esp-idf/persist-mem.c
    ${ENGINE}/platform/esp-idf/reset-reason.c
    ${ENGINE}/platform/esp-idf/wdt-note.c
    ${ENGINE}/platform/esp-idf/platform.c
    ${ENGINE}/platform/esp-idf/registry_flash.c
    ${ENGINE}/platform/esp-idf/flash-guard.c
    ${ENGINE}/platform/esp-idf/flash-erase.c
    ${ENGINE}/platform/registry/registry-page.c
    ${ENGINE}/platform/posix/registry-files.c
    ${ENGINE}/platform/esp-idf/vfs/vfs-esp-idf.c
    ${ENGINE}/platform/esp-idf/vfs/vfs-wifi.c
    # Shared POSIX primitives (also compiled by Linux/NuttX). vfs-esp-idf.c
    # provides PlatformOpenStateDir/FsRename/FsMkdir natively: esp-idf's newlib
    # declares renameat/mkdirat but never links them.
    ${ENGINE}/platform/posix/clock.c
    ${ENGINE}/platform/posix/mutex.c
    ${ENGINE}/platform/esp-idf/thread.c
    ${ENGINE}/platform/posix/thread-data.c
    ${ENGINE}/platform/posix/ready-event.c
    ${ENGINE}/platform/posix/ready.c
    # lwIP exposes the same BSD socket API this file already targets (it is also
    # the NuttX platform's socket.c, unmodified); its TLS branches turn on with
    # SECURE_SOCKETS, set below from the engine's configuration.
    ${ENGINE}/platform/posix/socket.c
    # PlatformSha256* backed by mbedtls_sha256_context, transparently
    # accelerated by the ESP32-S3's SHA peripheral (on by default).
    ${ENGINE}/platform/esp-idf/sha256.c
    # PlatformEd25519Verify over the vendored ed25519 (in vendor_srcs), and the
    # /dev/crypto operations when that driver is built.
    ${ENGINE}/platform/esp-idf/crypto.c
    # PlatformExtram* routes WantedMalloc into PSRAM (heap_caps_malloc).
    ${ENGINE}/platform/esp-idf/extram.c)

# Engine version string (git-derived SemVer), surfaced at /proc/wanted. This
# component compiles the engine core itself, so nothing else supplies it —
# without it every board reports "unknown".
include(${ENGINE}/cmake/VersionFromGit.cmake)
version_from_git(TIMESTAMP "%Y%m%d%H%M%S")
if(NOT SEMVER)
    message(
        FATAL_ERROR
            "engine version unavailable: no git tag reachable from this checkout. "
            "A firmware that reports no version cannot be confirmed after an "
            "update -- tag the tree, or fetch its tags.")
endif()

# The idf.py build is not the engine's top-level project, so point the shared
# Kconfig step at the engine root and generate wanted-autoconf.h here —
# board-defconfig.cmake below then selects the same envelope.
set(WANTED_ENGINE_ROOT ${ENGINE})

# Board defconfig + OTA flash-layout: couples MAX_WAPPS, the registry image
# ceiling and the generated partitions.csv from one source.
include(${ENGINE}/platform/esp-idf/board-defconfig.cmake)

# The include above names the engine defconfig; generating it here is what makes
# CONFIG_WANTED_MAX_WAPPS below the same number the header carries.
include(${ENGINE}/cmake/Kconfig.cmake)

# sdkconfig builds WAMR, so its interpreter must be the one the engine names.
if((CONFIG_WANTED_WAMR_INTERP_FAST AND NOT CONFIG_WAMR_INTERP_FAST)
   OR (NOT CONFIG_WANTED_WAMR_INTERP_FAST AND CONFIG_WAMR_INTERP_FAST))
    message(
        FATAL_ERROR
            "CONFIG_WANTED_WAMR_INTERP_FAST='${CONFIG_WANTED_WAMR_INTERP_FAST}' "
            "in the engine configuration, but CONFIG_WAMR_INTERP_FAST="
            "'${CONFIG_WAMR_INTERP_FAST}' in sdkconfig. Build through "
            "`make build`, which sets sdkconfig from the board defconfig.")
endif()

# ESP-IDF's requirements pass runs before sdkconfig is read.
if(NOT CMAKE_BUILD_EARLY_EXPANSION AND NOT CONFIG_MBEDTLS_CHACHA20_C)
    message(
        FATAL_ERROR "random.c requires CONFIG_MBEDTLS_CHACHA20_C in sdkconfig")
endif()

# Configurable drivers, gated like src/CMakeLists.txt. Their component REQUIRES
# stay unconditional: ESP-IDF resolves REQUIRES before .config exists, so one
# gated on CONFIG_WANTED_VFS_* never reaches the resolver.
set(driver_requires esp_driver_gpio esp_driver_ledc esp_driver_uart app_update
                    bt)
if(CONFIG_WANTED_VFS_GPIO)
    list(APPEND vfs_srcs ${ENGINE}/src/vfs/vfs-gpio.c)
    list(APPEND platform_srcs ${ENGINE}/platform/esp-idf/gpio.c)
endif()
if(CONFIG_WANTED_VFS_UART)
    list(APPEND vfs_srcs ${ENGINE}/src/vfs/vfs-uart.c)
    list(APPEND platform_srcs ${ENGINE}/platform/esp-idf/uart.c)
endif()
if(CONFIG_WANTED_VFS_FB)
    list(APPEND vfs_srcs ${ENGINE}/src/vfs/vfs-fb.c)
endif()
if(CONFIG_WANTED_VFS_GRAPH)
    list(
        APPEND
        vfs_srcs
        ${ENGINE}/src/vfs/vfs-graph.c
        ${ENGINE}/src/graph/graph-list.c
        ${ENGINE}/src/graph/graph-font.c
        ${ENGINE}/src/graph/graph-font-data.c
        ${ENGINE}/src/graph/graph-raster.c
        ${ENGINE}/src/graph/graph-xform.c
        ${ENGINE}/src/graph/graph-core.c
        ${ENGINE}/src/graph/graph-frame.c)
    # The rasterizer loops are the render budget: build them at -O2.
    set_source_files_properties(
        ${ENGINE}/src/graph/graph-raster.c ${ENGINE}/src/graph/graph-frame.c
        ${ENGINE}/src/graph/graph-core.c ${ENGINE}/src/graph/graph-font.c
        PROPERTIES COMPILE_OPTIONS "-O2")
endif()
if(CONFIG_WANTED_VFS_INPUT)
    list(APPEND vfs_srcs ${ENGINE}/src/vfs/vfs-input.c)
endif()
if(CONFIG_WANTED_VFS_LED)
    list(APPEND vfs_srcs ${ENGINE}/src/vfs/vfs-led.c)
    list(APPEND platform_srcs ${ENGINE}/platform/esp-idf/led.c)
endif()
if(CONFIG_WANTED_VFS_HAPTIC)
    list(APPEND vfs_srcs ${ENGINE}/src/vfs/vfs-haptic.c)
    list(APPEND platform_srcs ${ENGINE}/platform/esp-idf/motor.c)
endif()
if(CONFIG_WANTED_VFS_WBUS)
    list(APPEND vfs_srcs ${ENGINE}/src/vfs/vfs-wbus.c)
endif()
if(CONFIG_WANTED_VFS_POWER)
    list(APPEND vfs_srcs ${ENGINE}/src/vfs/vfs-power.c)
    list(APPEND platform_srcs ${ENGINE}/platform/esp-idf/power.c)
endif()
if(CONFIG_WANTED_VFS_RTC)
    list(
        APPEND
        vfs_srcs
        ${ENGINE}/src/vfs/vfs-rtc.c
        ${ENGINE}/src/rtc/rtc-time.c
        ${ENGINE}/src/rtc/rtc-chip.c
        ${ENGINE}/src/rtc/pcf85063.c
        ${ENGINE}/src/rtc/pcf8563.c)
endif()
if(CONFIG_WANTED_VFS_LORA)
    list(APPEND vfs_srcs ${ENGINE}/src/vfs/vfs-lora.c)
endif()
if(CONFIG_WANTED_VFS_BLE)
    if(NOT CONFIG_BT_NIMBLE_ENABLED)
        message(
            FATAL_ERROR
                "CONFIG_WANTED_VFS_BLE requires CONFIG_BT_NIMBLE_ENABLED in sdkconfig"
        )
    endif()
    list(APPEND vfs_srcs ${ENGINE}/src/vfs/vfs-ble.c)
    if(CONFIG_WANTED_BLE_L2CAP AND CONFIG_WANTED_VFS_SOCKET)
        list(APPEND vfs_srcs ${ENGINE}/src/vfs/vfs-ble-sock.c)
    endif()
    list(APPEND platform_srcs ${ENGINE}/platform/esp-idf/ble.c)
endif()
if(CONFIG_WANTED_VFS_CRYPTO)
    if(NOT CONFIG_MBEDTLS_POLY1305_C)
        message(
            FATAL_ERROR
                "CONFIG_WANTED_VFS_CRYPTO requires CONFIG_MBEDTLS_POLY1305_C in sdkconfig"
        )
    endif()
    list(APPEND vfs_srcs ${ENGINE}/src/vfs/vfs-crypto.c)
    list(APPEND platform_srcs ${ENGINE}/platform/curve25519/curve25519.c)
    list(APPEND vendor_srcs ${ENGINE}/vendor/ed25519/src/sign.c
         ${ENGINE}/vendor/ed25519/src/keypair.c)
    # The curve arithmetic is the cost of a handshake: build it at -O2.
    set_source_files_properties(
        ${ENGINE}/platform/curve25519/curve25519.c
        ${ENGINE}/vendor/ed25519/src/fe.c ${ENGINE}/vendor/ed25519/src/ge.c
        ${ENGINE}/vendor/ed25519/src/sc.c ${ENGINE}/vendor/ed25519/src/sha512.c
        PROPERTIES COMPILE_OPTIONS "-O2")
endif()
if(CONFIG_WANTED_VFS_OTA)
    list(APPEND vfs_srcs ${ENGINE}/src/vfs/vfs-ota.c)
    list(APPEND platform_srcs ${ENGINE}/platform/esp-idf/ota.c)
endif()

# A board directory's sources supply the board.h hooks and ExtraDriverTable().
if(WANTED_BOARD_SRCS)
    list(APPEND core_srcs ${WANTED_BOARD_SRCS})
else()
    list(APPEND core_srcs ${ENGINE}/src/extra-drivers-none.c
         ${ENGINE}/platform/esp-idf/board-none.c)
endif()

# An app slot must be a multiple of 64 KiB, or the next partition pads up to the
# boundary and the table runs past the end of flash.
math(EXPR _app_slot_align "${WANTED_APP_SLOT_KB} % 64")
if(NOT _app_slot_align EQUAL 0)
    message(
        FATAL_ERROR
            "WANTED_APP_SLOT_KB=${WANTED_APP_SLOT_KB} is not a multiple of 64 KiB"
    )
endif()

if(NOT DEFINED WANTED_COREDUMP_KB)
    set(WANTED_COREDUMP_KB 0)
endif()
math(EXPR _coredump_align "${WANTED_COREDUMP_KB} % 4")
if(WANTED_COREDUMP_KB LESS 0 OR NOT _coredump_align EQUAL 0)
    message(
        FATAL_ERROR
            "WANTED_COREDUMP_KB=${WANTED_COREDUMP_KB} is not a non-negative multiple of 4 KiB"
    )
endif()
if(WANTED_COREDUMP_KB GREATER 0 AND WANTED_OTA_LAYOUT STREQUAL "factory")
    message(FATAL_ERROR "WANTED_COREDUMP_KB needs the A/B layout")
endif()

if(WANTED_OTA_LAYOUT STREQUAL "factory")
    # 64 KiB reserved, one factory app slot, no A/B; persist+wapps take the
    # rest.
    set(FACTORY_APP_KB ${WANTED_APP_SLOT_KB})
    math(EXPR OTA_POOL_KB "${WANTED_FLASH_KB} - 64 - ${FACTORY_APP_KB}")
    set(_partition_template
        ${ENGINE}/platform/esp-idf/project/partitions-factory.csv.in)
else()
    # 64 KiB reserved + otadata 8 KiB + two app slots + the optional core dump
    # partition; persist takes the rest.
    set(OTA_SLOT_KB ${WANTED_APP_SLOT_KB})
    set(COREDUMP_ROW "")
    if(WANTED_COREDUMP_KB GREATER 0)
        set(COREDUMP_ROW
            "coredump,   data, coredump, ,         ${WANTED_COREDUMP_KB}K,\n")
    endif()
    math(
        EXPR
        OTA_POOL_KB
        "${WANTED_FLASH_KB} - 64 - 8 - (2 * ${OTA_SLOT_KB}) - ${WANTED_COREDUMP_KB}"
    )
    set(_partition_template
        ${ENGINE}/platform/esp-idf/project/partitions.csv.in)
endif()

# wapps ends at the end of flash, so its size sets its start, which the page
# store needs on a 64 KiB page to map scattered blobs.
math(EXPR OTA_WAPPS_KB
     "${CONFIG_WANTED_MAX_WAPPS} * ${CONFIG_WANTED_MAX_WAPP_IMAGE_KB}")
math(EXPR WAPPS_PAGE_REMAINDER "${OTA_WAPPS_KB} % 64")
if(NOT WAPPS_PAGE_REMAINDER EQUAL 0)
    message(
        FATAL_ERROR
            "CONFIG_WANTED_MAX_WAPPS=${CONFIG_WANTED_MAX_WAPPS} at "
            "CONFIG_WANTED_MAX_WAPP_IMAGE_KB=${CONFIG_WANTED_MAX_WAPP_IMAGE_KB} "
            "sizes the wapps partition at ${OTA_WAPPS_KB} KiB, not a multiple of "
            "the 64 KiB page")
endif()

math(EXPR OTA_PERSIST_KB "${OTA_POOL_KB} - ${OTA_WAPPS_KB}")

# persist holds the registry records, so wapps must leave it some of the pool.
if(NOT OTA_WAPPS_KB LESS OTA_POOL_KB)
    message(
        FATAL_ERROR
            "WANTED_DEFCONFIG=${WANTED_DEFCONFIG}: CONFIG_WANTED_MAX_WAPPS=${CONFIG_WANTED_MAX_WAPPS} at "
            "CONFIG_WANTED_MAX_WAPP_IMAGE_KB=${CONFIG_WANTED_MAX_WAPP_IMAGE_KB} sizes the wapps partition at ${OTA_WAPPS_KB} KiB, "
            "leaving no persist partition in the ${OTA_POOL_KB} KiB persist+wapps pool"
    )
endif()

# Regenerated on every configure — a build artifact, not hand-maintained. Runs
# during cmake configure, before the ninja step reads
# CONFIG_PARTITION_TABLE_CUSTOM_FILENAME.
configure_file(${_partition_template}
               ${ENGINE}/platform/esp-idf/project/partitions.csv @ONLY)

# EMBED_FILES links the supervisor in as a linker section that PlatformWappLoad
# reads zero-copy. Embedded here, not by `main`, so the symbol shares
# platform.c's archive — a different one can't see it.
string(REGEX REPLACE "^\\./" "" _supervisor_rel
                     "${CONFIG_WANTED_SUPERVISOR_IMAGE}")
# Normalized: the path is registered twice as a configure dependency, and Ninja
# rejects two spellings of one file.
get_filename_component(_supervisor_tar "${_supervisor_rel}" ABSOLUTE BASE_DIR
                       "${ENGINE}")
# A board may supply its own supervisor image, relative to the board directory.
if(WANTED_BOARD_SUPERVISOR_TAR)
    get_filename_component(_supervisor_tar "${WANTED_BOARD_SUPERVISOR_TAR}"
                           ABSOLUTE BASE_DIR "${WANTED_BOARD_DIR}")
endif()
if(NOT EXISTS "${_supervisor_tar}")
    message(
        FATAL_ERROR
            "supervisor image missing: ${_supervisor_tar}\n"
            "Build it with `make sheriff`, or `make supervisor` for wsh/selftest."
    )
endif()
message(STATUS "Supervisor image: ${_supervisor_tar}")
# EMBED_FILES names symbols after the file; platform.c needs supervisor.tar.
set(_supervisor_embed "${CMAKE_CURRENT_BINARY_DIR}/supervisor.tar")
configure_file("${_supervisor_tar}" "${_supervisor_embed}" COPYONLY)

# app.version sits beside the image, written by the rule that built it. Absent
# for a supervisor whose build does not stamp one, which compares as unordered
# and leaves an installed supervisor in place.
get_filename_component(_supervisor_dir "${_supervisor_tar}" DIRECTORY)
set(_supervisor_version "")
if(EXISTS "${_supervisor_dir}/app.version")
    file(READ "${_supervisor_dir}/app.version" _supervisor_version)
    string(STRIP "${_supervisor_version}" _supervisor_version)
    set_property(
        DIRECTORY
        APPEND
        PROPERTY CMAKE_CONFIGURE_DEPENDS "${_supervisor_dir}/app.version")
endif()

# Sheriff starts the installer by its own version. A firmware whose two differ
# runs, but cannot install the next one. A board's own supervisor is not
# checked.
set(_flasher_version_file "${ENGINE}/wapps/flasher/flasher.version")
if(" ${CONFIG_WANTED_SEED_WAPPS} " MATCHES " flasher "
   AND NOT WANTED_BOARD_SUPERVISOR_TAR
   AND NOT _supervisor_version STREQUAL ""
   AND EXISTS "${_flasher_version_file}")
    file(READ "${_flasher_version_file}" _flasher_version)
    string(STRIP "${_flasher_version}" _flasher_version)
    if(NOT _supervisor_version STREQUAL _flasher_version)
        message(
            FATAL_ERROR
                "supervisor ${_supervisor_version} cannot start the seeded "
                "flasher ${_flasher_version}. Rebuild both: make wasm sheriff")
    endif()
endif()
# Both are read at configure time while EMBED_FILES re-links the tar at build
# time, so a rebuilt supervisor must force a reconfigure to keep the stamped
# version and the embedded image the same build.
set_property(
    DIRECTORY
    APPEND
    PROPERTY CMAKE_CONFIGURE_DEPENDS "${_supervisor_tar}")
message(STATUS "Supervisor version: ${_supervisor_version}")
idf_component_register(
    SRCS
    ${core_srcs}
    ${vfs_srcs}
    ${wasi_srcs}
    ${vendor_srcs}
    ${platform_srcs}
    INCLUDE_DIRS
    ${ENGINE}/include
    ${WANTED_AUTOCONF_DIR}
    PRIV_INCLUDE_DIRS
    ${ENGINE}/src/include
    ${ENGINE}/platform/include
    ${ENGINE}/platform/esp-idf/include
    ${ENGINE}/platform/curve25519
    ${ENGINE}/platform/chacha-rng
    ${ENGINE}/vendor/tiny-json
    ${ENGINE}/vendor/c9
    ${ENGINE}/vendor/cwalk/include
    ${ENGINE}/vendor/uzlib/src
    ${ENGINE}/vendor/ed25519/src
    ${WANTED_BOARD_INCLUDE_DIRS}
    REQUIRES
    ${WANTED_BOARD_REQUIRES}
    wamr
    esp_hw_support
    bootloader_support
    pthread
    esp_partition
    lwip
    esp_wifi
    esp_event
    nvs_flash
    mbedtls
    esp_timer
    joltwallet__littlefs
    ${driver_requires}
    LDFRAGMENTS
    flash-erase.lf
    EMBED_FILES
    ${_supervisor_embed})

target_compile_definitions(
    ${COMPONENT_LIB}
    PRIVATE WANTED_SUPERVISOR_BUNDLED_VERSION="${_supervisor_version}")

# TLS backend for this platform: the engine asks through its own Kconfig, and
# ESP-IDF answers with the mbedTLS it already ships.
if(CONFIG_WANTED_VFS_SOCKET_TLS)
    set(_secure_sockets 1)
    target_sources(${COMPONENT_LIB}
                   PRIVATE ${ENGINE}/platform/posix/ssocket-mbedtls.c)
else()
    set(_secure_sockets 0)
endif()

# Build-wide, not component-private: the host guard is reached from any source
# including wanted-api.h — app_main.c among them — and a component that saw the
# configuration symbol but not this define would fail the guard for no reason.
idf_build_set_property(COMPILE_DEFINITIONS "SECURE_SOCKETS=${_secure_sockets}"
                       APPEND)

target_compile_definitions(
    ${COMPONENT_LIB} PRIVATE WANTED_VERSION="${SEMVER}" PLATFORM_ESP_IDF=1
                             SUPERVISOR_IMAGE_PATH="embedded:supervisor.tar")
# A board names its firmware in board.cmake, relative to the board directory.
include(${ENGINE}/cmake/FirmwareStamp.cmake)
wanted_firmware_stamp(${COMPONENT_LIB} "${WANTED_BOARD_DIR}")
