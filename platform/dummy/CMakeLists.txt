set(sources
    dummy.c
    dummy-crypto.c
    dummy-fs.c
    dummy-gpio.c
    dummy-uart.c
    dummy-extram.c
    dummy-registry.c
    ${CMAKE_SOURCE_DIR}/platform/registry/registry-mem.c
    dummy-wake.c
    dummy-persist-mem.c
    dummy-power.c
    dummy-reset-reason.c
    dummy-wapps.c
    dummy-net.c
    dummy-ota.c
    ${CMAKE_SOURCE_DIR}/platform/posix/led-state.c
    ${CMAKE_SOURCE_DIR}/platform/posix/mutex.c
    ${CMAKE_SOURCE_DIR}/platform/posix/thread.c
    ${CMAKE_SOURCE_DIR}/platform/posix/thread-data.c
    ${CMAKE_SOURCE_DIR}/platform/posix/ready-event.c
    ${CMAKE_SOURCE_DIR}/platform/posix/motor-state.c
    ${CMAKE_SOURCE_DIR}/platform/posix/sha256.c)
add_library(platform_dummy STATIC ${sources})

target_compile_options(platform_dummy PRIVATE ${WANTED_STRICT_WARNINGS})

target_include_directories(
    platform_dummy
    PUBLIC ${CMAKE_SOURCE_DIR}/include
    PRIVATE ${CMAKE_SOURCE_DIR}/platform/include
    PRIVATE ${CMAKE_SOURCE_DIR}/src/include)

target_link_libraries(platform_dummy PUBLIC pthread)
