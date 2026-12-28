/* SPDX-License-Identifier: Apache-2.0 */

#include "unity_fixture.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <wanted-api.h>

#include "dummy-fs.h"
#include "external_symbols.h"

/***************************************/
TEST_GROUP(wanted_api);
/***************************************/

TEST_SETUP(wanted_api) {}

TEST_TEAR_DOWN(wanted_api) {}

TEST(wanted_api, runSimpleWasm) {
    wapp_data_t ctx = {0};
    wapp_t w = {0};
    int ret;

    w.layers[0] = test_wasi;
    w.layer_lens[0] = test_wasi_len;
    w.layer_cnt = 1;
    strcpy(w.cfg.console[0].name, "null");
    strcpy(w.cfg.console[1].name, "null");
    strcpy(w.cfg.console[2].name, "null");

    ctx.id = 0;
    ctx.wapp = &w;

    ret = WantedWappRun(&ctx);
    TEST_ASSERT_EQUAL_INT(0, ret);
    ctx.lastStatus = ret;
    WantedWappStop(&ctx);
}

/* A sockets[] entry is served by the `socket` driver regardless of its own
 * name, which only labels the /net node. */
TEST(wanted_api, runWithNamedSocketGrant) {
    wapp_data_t ctx = {0};
    wapp_t w = {0};
    int ret;

    w.layers[0] = test_wasi;
    w.layer_lens[0] = test_wasi_len;
    w.layer_cnt = 1;
    strcpy(w.cfg.console[0].name, "null");
    strcpy(w.cfg.console[1].name, "null");
    strcpy(w.cfg.console[2].name, "null");

    /* Named anything but "socket", which is the whole point. */
    strcpy(w.cfg.sockets[0].name, "manager");
    strcpy(w.cfg.sockets[0].options, "tcp://127.0.0.1:9999");
    w.cfg.socketsCnt = 1;

    ctx.id = 0;
    ctx.wapp = &w;

    ret = WantedWappRun(&ctx);
    TEST_ASSERT_EQUAL_INT(0, ret);
    ctx.lastStatus = ret;
    WantedWappStop(&ctx);
}

#define TAR_BLOCK 512

/* One-entry ustar layer holding `wasm` as app.wasm. */
static void buildLayer(unsigned char *out, const unsigned char *wasm,
                       size_t len) {
    unsigned sum = 0;
    size_t i;

    memset(out, 0, 3 * TAR_BLOCK);
    memcpy(out, "app.wasm", 8);
    memcpy(out + 100, "0000644", 7);
    snprintf((char *)out + 124, 12, "%011o", (unsigned)len);
    out[156] = '0';
    memcpy(out + 257,
           "ustar\0"
           "00",
           8);
    memset(out + 148, ' ', 8);
    for (i = 0; i < TAR_BLOCK; i++)
        sum += out[i];
    snprintf((char *)out + 148, 7, "%06o", sum);
    out[155] = ' ';
    memcpy(out + TAR_BLOCK, wasm, len);
}

/* (func (export "entry") (param i32) <body>) */
#define ENTRY_MODULE(CODE_SECTION)                                             \
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,    \
        0x01, 0x7f, 0x00, 0x03, 0x02, 0x01, 0x00, 0x07, 0x09, 0x01, 0x05, 'e', \
        'n', 't', 'r', 'y', 0x00, 0x00, CODE_SECTION

static const unsigned char spinWasm[] = {ENTRY_MODULE(0x0a),
                                         0x09,
                                         0x01,
                                         0x07,
                                         0x00,
                                         0x03,
                                         0x40,
                                         0x0c,
                                         0x00,
                                         0x0b,
                                         0x0b};
static const unsigned char trapWasm[] = {
    ENTRY_MODULE(0x0a), 0x05, 0x01, 0x03, 0x00, 0x00, 0x0b};

typedef struct {
    wapp_data_t ctx;
    wapp_t wapp;
    unsigned char layer[3 * TAR_BLOCK];
    int ret;
    atomic_bool done;
} run_t;

static void *runWapp(void *arg) {
    run_t *r = arg;

    r->ret = WantedWappRun(&r->ctx);
    r->ctx.lastStatus = r->ret;
    WantedWappStop(&r->ctx);
    atomic_store(&r->done, true);
    return NULL;
}

static void prepareWapp(run_t *r, const char *name, const unsigned char *wasm,
                        size_t len) {
    memset(&r->wapp, 0, sizeof(r->wapp));
    buildLayer(r->layer, wasm, len);
    r->wapp.layers[0] = r->layer;
    r->wapp.layer_lens[0] = sizeof(r->layer);
    r->wapp.layer_cnt = 1;
    strcpy(r->wapp.name, name);
    strcpy(r->wapp.cfg.console[0].name, "null");
    strcpy(r->wapp.cfg.console[1].name, "null");
    strcpy(r->wapp.cfg.console[2].name, "null");
    r->ctx.id = 0;
    r->ctx.wapp = &r->wapp;
    atomic_store(&r->done, false);
}

static void startRun(run_t *r, const char *name, const unsigned char *wasm,
                     size_t len) {
    memset(r, 0, sizeof(*r));
    prepareWapp(r, name, wasm, len);
}

static void runAndSignal(run_t *r, void (*signalFn)(wapp_data_t *)) {
    pthread_t t;

    TEST_ASSERT_EQUAL_INT(0, pthread_create(&t, NULL, runWapp, r));
    /* The abort is lost if it lands before the call starts; repeat it. */
    for (int i = 0; i < 1000 && !atomic_load(&r->done); i++) {
        usleep(10000);
        signalFn(&r->ctx);
    }
    TEST_ASSERT_TRUE(atomic_load(&r->done));
    TEST_ASSERT_EQUAL_INT(0, pthread_join(t, NULL));
}

/* A requested stop ends the run cleanly, with no exit code. */
TEST(wanted_api, aRequestedStopIsNotATrap) {
    static run_t r;

    startRun(&r, "spin", spinWasm, sizeof(spinWasm));
    runAndSignal(&r, WantedWappTerminate);
    TEST_ASSERT_EQUAL_INT(0, r.ret);
    TEST_ASSERT_EQUAL_INT32(WAPP_EXIT_CODE_NONE, r.ctx.exit_code);
}

/* A fault/watchdog abort reports failure, with no exit code. */
TEST(wanted_api, anAbortReportsFailure) {
    static run_t r;

    startRun(&r, "spin", spinWasm, sizeof(spinWasm));
    runAndSignal(&r, WantedWappAbort);
    TEST_ASSERT_EQUAL_INT(-1, r.ret);
    TEST_ASSERT_EQUAL_INT32(WAPP_EXIT_CODE_NONE, r.ctx.exit_code);
}

/* A trap with no stop requested still reports failure. */
TEST(wanted_api, aTrapStillFails) {
    static run_t r;

    startRun(&r, "trap", trapWasm, sizeof(trapWasm));
    TEST_ASSERT_EQUAL_INT(-1, WantedWappRun(&r.ctx));
    TEST_ASSERT_EQUAL_INT32(WAPP_EXIT_CODE_NONE, r.ctx.exit_code);
}

/* A launch that ends before the wapp runs records why; a trap does not. */
TEST(wanted_api, aFailedLaunchRecordsItsErrno) {
    static run_t r;
    static const uint8_t junk[] = {1, 2, 3, 4, 5, 6, 7, 8};

    startRun(&r, "junk", junk, sizeof(junk));
    TEST_ASSERT_EQUAL_INT(-1, WantedWappRun(&r.ctx));
    TEST_ASSERT_EQUAL_INT32(ENOEXEC, r.ctx.launch_error);

    prepareWapp(&r, "trap", trapWasm, sizeof(trapWasm));
    TEST_ASSERT_EQUAL_INT(-1, WantedWappRun(&r.ctx));
    TEST_ASSERT_EQUAL_INT32(0, r.ctx.launch_error);
}

/* Each way a launch can end before the wapp runs leaves an errno. */
TEST(wanted_api, everyLaunchFailureLeavesAnErrno) {
    static run_t r;
    static const uint8_t noExport[] = {0x00, 0x61, 0x73, 0x6d,
                                       0x01, 0x00, 0x00, 0x00};

    /* An image whose only layer is empty. */
    startRun(&r, "empty", trapWasm, sizeof(trapWasm));
    r.wapp.layer_lens[0] = 0;
    TEST_ASSERT_EQUAL_INT(-1, WantedWappRun(&r.ctx));
    TEST_ASSERT_EQUAL_INT32(ENOEXEC, r.ctx.launch_error);

    /* A module that loads but exports neither entry nor _start. */
    prepareWapp(&r, "bare", noExport, sizeof(noExport));
    TEST_ASSERT_EQUAL_INT(-1, WantedWappRun(&r.ctx));
    TEST_ASSERT_EQUAL_INT32(ENOEXEC, r.ctx.launch_error);

    /* A pipe grant with no channels, which no grant path accepts. */
    prepareWapp(&r, "badgrant", trapWasm, sizeof(trapWasm));
    strcpy(r.wapp.cfg.drivers[0].name, "pipe");
    r.wapp.cfg.driversCnt = 1;
    TEST_ASSERT_TRUE(WantedWappRun(&r.ctx) < 0);
    TEST_ASSERT_EQUAL_INT32(EINVAL, r.ctx.launch_error);
}

/* A console pipe the engine has no memory for is not a full store. */
TEST(wanted_api, consolePipeWithoutMemoryRecordsEnomem) {
    static run_t r;

    startRun(&r, "nomem", trapWasm, sizeof(trapWasm));
    strcpy(r.wapp.cfg.console[1].name, "pipe");
    DummyExtramRefuse(CONFIG_WANTED_PIPE_BUF_SIZE, CONFIG_WANTED_PIPE_BUF_SIZE);
    int rc = WantedWappRun(&r.ctx);
    DummyExtramRefuse(0, 0);
    TEST_ASSERT_TRUE(rc < 0);
    TEST_ASSERT_EQUAL_INT32(ENOMEM, r.ctx.launch_error);
}

/* Reusing a previously stopped context clears stopRequested before the run. */
TEST(wanted_api, trapAfterStopStillFails) {
    static run_t r;

    startRun(&r, "spin", spinWasm, sizeof(spinWasm));
    runAndSignal(&r, WantedWappTerminate);
    TEST_ASSERT_EQUAL_INT(0, r.ret);
    TEST_ASSERT_EQUAL_INT32(WAPP_EXIT_CODE_NONE, r.ctx.exit_code);

    prepareWapp(&r, "trap", trapWasm, sizeof(trapWasm));
    TEST_ASSERT_EQUAL_INT(-1, WantedWappRun(&r.ctx));
    TEST_ASSERT_EQUAL_INT32(WAPP_EXIT_CODE_NONE, r.ctx.exit_code);
}

/* A running wapp's thread clock advances; a finished run's reads -1. */
TEST(wanted_api, cpuTimeFollowsTheRun) {
    static run_t r;
    wapp_state_t st;
    pthread_t t;

    startRun(&r, "spin", spinWasm, sizeof(spinWasm));
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&t, NULL, runWapp, &r));
    st.cpu_us = 0;
    for (int i = 0; i < 500 && st.cpu_us <= 0; i++) {
        usleep(10000);
        WantedWappCpuStats(&r.ctx, true, &st);
    }
    TEST_ASSERT_TRUE(st.cpu_us > 0);
    WantedWappCpuStats(&r.ctx, false, &st);
    TEST_ASSERT_EQUAL_INT64(-1, st.cpu_us);
    for (int i = 0; i < 1000 && !atomic_load(&r.done); i++) {
        WantedWappTerminate(&r.ctx);
        usleep(10000);
    }
    TEST_ASSERT_EQUAL_INT(0, pthread_join(t, NULL));
    WantedWappCpuStats(&r.ctx, true, &st);
    TEST_ASSERT_EQUAL_INT64(-1, st.cpu_us);
}

TEST_GROUP_RUNNER(wanted_api) {
    RUN_TEST_CASE(wanted_api, runSimpleWasm);
    RUN_TEST_CASE(wanted_api, runWithNamedSocketGrant);
    RUN_TEST_CASE(wanted_api, aRequestedStopIsNotATrap);
    RUN_TEST_CASE(wanted_api, anAbortReportsFailure);
    RUN_TEST_CASE(wanted_api, aTrapStillFails);
    RUN_TEST_CASE(wanted_api, trapAfterStopStillFails);
    RUN_TEST_CASE(wanted_api, aFailedLaunchRecordsItsErrno);
    RUN_TEST_CASE(wanted_api, everyLaunchFailureLeavesAnErrno);
    RUN_TEST_CASE(wanted_api, consolePipeWithoutMemoryRecordsEnomem);
    RUN_TEST_CASE(wanted_api, cpuTimeFollowsTheRun);
}
