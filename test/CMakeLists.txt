enable_testing()

option(UNITY_EXTENSION_FIXTURE "Compiles Unity with the \"fixture\" extension."
       ON)
add_subdirectory(unity)

file(GLOB test_src "${CMAKE_CURRENT_SOURCE_DIR}/*.c")

# A test calls its driver's init directly, so a dropped driver drops its tests
# too — a minimal build shrinks the suite rather than failing to link.
function(_drop_test_src)
    foreach(_f IN LISTS ARGN)
        list(REMOVE_ITEM test_src "${CMAKE_CURRENT_SOURCE_DIR}/${_f}")
    endforeach()
    set(test_src
        "${test_src}"
        PARENT_SCOPE)
endfunction()

if(NOT CONFIG_WANTED_VFS_9P)
    _drop_test_src(test-vfs-9p.c test-vfs-9p-local.c)
endif()
if(NOT CONFIG_WANTED_VFS_CONFIG)
    _drop_test_src(test-vfs-config.c)
endif()
if(NOT CONFIG_WANTED_VFS_LOGMOUNT)
    _drop_test_src(test-logmount.c)
endif()
if(NOT CONFIG_WANTED_VFS_SOCKET)
    _drop_test_src(test-vfs-socket.c test-procfs-net.c)
endif()
if(NOT CONFIG_WANTED_VFS_SHA256)
    _drop_test_src(test-vfs-sha256.c)
endif()
if(NOT CONFIG_WANTED_VFS_ED25519)
    _drop_test_src(test-vfs-ed25519.c)
endif()
if(NOT CONFIG_WANTED_VFS_CRYPTO)
    _drop_test_src(test-vfs-crypto.c)
endif()
if(NOT CONFIG_WANTED_VFS_INFLATE)
    _drop_test_src(test-vfs-inflate.c)
endif()
if(NOT CONFIG_WANTED_VFS_GPIO)
    _drop_test_src(test-vfs-gpio.c)
endif()
if(NOT CONFIG_WANTED_VFS_UART)
    _drop_test_src(test-vfs-uart.c)
endif()
if(NOT CONFIG_WANTED_VFS_FB)
    _drop_test_src(test-vfs-fb.c)
endif()
if(NOT CONFIG_WANTED_VFS_GRAPH)
    _drop_test_src(test-graph-list.c test-graph-raster.c test-graph-core.c
                   test-graph-vfs.c)
endif()
if(NOT CONFIG_WANTED_VFS_INPUT)
    _drop_test_src(test-vfs-input.c)
endif()
if(NOT CONFIG_WANTED_VFS_HAPTIC)
    _drop_test_src(test-vfs-haptic.c)
endif()
if(NOT CONFIG_WANTED_VFS_POWER)
    _drop_test_src(test-vfs-power.c)
endif()
if(NOT CONFIG_WANTED_VFS_LED)
    _drop_test_src(test-vfs-led.c)
endif()
if(NOT CONFIG_WANTED_VFS_RTC)
    _drop_test_src(test-rtc-time.c test-vfs-rtc.c test-rtc-pcf85063.c
                   test-rtc-pcf8563.c)
endif()
if(NOT CONFIG_WANTED_VFS_LORA)
    _drop_test_src(test-vfs-lora.c)
endif()
if(NOT CONFIG_WANTED_VFS_BLE)
    _drop_test_src(test-vfs-ble.c)
endif()
if(NOT CONFIG_WANTED_VFS_OTA)
    _drop_test_src(test-vfs-ota.c)
endif()
if(NOT CONFIG_WANTED_VFS_WBUS)
    _drop_test_src(test-vfs-wbus.c)
endif()
if(NOT CONFIG_WANTED_VFS_WANTED)
    _drop_test_src(test-vfs-wanted-drivers.c test-vfs-wanted-registry.c
                   test-vfs-wanted-wapps.c)
endif()

# The runner is generated from the sources actually compiled.
set(_runner_inputs "")
foreach(_f IN LISTS test_src)
    get_filename_component(_n ${_f} NAME)
    list(APPEND _runner_inputs ${_n})
endforeach()

execute_process(
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/generate_runner.sh
            ${CMAKE_CURRENT_BINARY_DIR}/runner.c ${_runner_inputs})

set(tiny_json_src ${CMAKE_SOURCE_DIR}/vendor/tiny-json/tiny-json.c)

# vendor/ed25519, compiled here to validate it against RFC 8032 vectors
# directly. Not linked into libwanted.a — only the NuttX and ESP-IDF builds use
# it.
set(ed25519_vendor_src
    ${CMAKE_SOURCE_DIR}/vendor/ed25519/src/verify.c
    ${CMAKE_SOURCE_DIR}/vendor/ed25519/src/sign.c
    ${CMAKE_SOURCE_DIR}/vendor/ed25519/src/keypair.c
    ${CMAKE_SOURCE_DIR}/vendor/ed25519/src/sha512.c
    ${CMAKE_SOURCE_DIR}/vendor/ed25519/src/ge.c
    ${CMAKE_SOURCE_DIR}/vendor/ed25519/src/sc.c
    ${CMAKE_SOURCE_DIR}/vendor/ed25519/src/fe.c)

# Coverage instrumentation flags are applied at the top-level CMakeLists when
# CONFIG_WANTED_BUILD_COVERAGE is set. Here we only wire the `coverage` report
# target.
if(CONFIG_WANTED_BUILD_COVERAGE)
    include(${CMAKE_SOURCE_DIR}/cmake/CodeCoverage.cmake)
    setup_target_for_coverage_cobertura(coverage test/tests coverage)
endif()

add_subdirectory(${CMAKE_SOURCE_DIR}/platform/dummy
                 ${CMAKE_BINARY_DIR}/platform/dummy)

add_executable(
    tests
    ${test_src}
    ${tiny_json_src}
    ${ed25519_vendor_src}
    ${CMAKE_SOURCE_DIR}/platform/posix/registry-fs.c
    ${CMAKE_SOURCE_DIR}/platform/posix/file-map.c
    ${CMAKE_SOURCE_DIR}/platform/posix/registry-files.c
    ${CMAKE_SOURCE_DIR}/platform/registry/registry-page.c
    ${CMAKE_SOURCE_DIR}/platform/curve25519/curve25519.c
    ${CMAKE_SOURCE_DIR}/platform/chacha-rng/chacha-rng.c
    ${CMAKE_CURRENT_BINARY_DIR}/runner.c)
target_link_libraries(tests unity ${project} platform_dummy)
target_compile_definitions(
    tests PRIVATE WANTED_FIXTURE_DIR="${CMAKE_SOURCE_DIR}/test/fixtures")

execute_process(
    COMMAND grep TEST_GROUP ${CMAKE_CURRENT_BINARY_DIR}/runner.c
    COMMAND bash "-c" "sed -e 's/.*RUN_TEST_GROUP(\\(.*\\));/\\1/'"
    COMMAND xargs
    OUTPUT_VARIABLE TEST_LIST)

string(REPLACE " " ";" TEST_LIST "${TEST_LIST}")
string(REPLACE "\n" "" TEST_LIST "${TEST_LIST}")

foreach(TEST_NAME ${TEST_LIST})
    message("-- Testing: adding test group \"${TEST_NAME}\"")
    add_test(${TEST_NAME} tests -g ${TEST_NAME})
endforeach()

# The version stamp of the wasm built from the Sheriff submodule.
add_test(registry_version ${CMAKE_SOURCE_DIR}/test/registry-version.sh)

target_include_directories(tests PUBLIC ${unity_root}/src)
target_include_directories(tests PUBLIC ${CMAKE_SOURCE_DIR}/include)
target_include_directories(tests PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_include_directories(tests PUBLIC ${CMAKE_SOURCE_DIR}/src/include)
target_include_directories(tests PUBLIC ${CMAKE_SOURCE_DIR}/vendor/tiny-json)
# The 9P local-transport test forks the c9 server half.
target_include_directories(tests PUBLIC ${CMAKE_SOURCE_DIR}/vendor/c9)
target_include_directories(tests PUBLIC ${CMAKE_SOURCE_DIR}/vendor/ed25519/src)
target_include_directories(tests PUBLIC ${CMAKE_SOURCE_DIR}/platform/dummy)
target_include_directories(tests PUBLIC ${CMAKE_SOURCE_DIR}/platform/curve25519)
target_include_directories(tests PUBLIC ${CMAKE_SOURCE_DIR}/platform/chacha-rng)
# The stack-clearing test needs real frames; ASan's use-after-return fake frames
# sit off the stack. src/CMakeLists.txt does the same for vmlib.
if(CONFIG_WANTED_BUILD_SANITIZE)
    if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
        set(REAL_FRAMES --param=asan-use-after-return=0)
    else()
        set(REAL_FRAMES -fsanitize-address-use-after-return=never)
    endif()
    set_source_files_properties(
        ${CMAKE_SOURCE_DIR}/platform/curve25519/curve25519.c
        PROPERTIES COMPILE_OPTIONS ${REAL_FRAMES})
endif()
target_include_directories(tests PUBLIC ${CMAKE_SOURCE_DIR}/platform/include)
