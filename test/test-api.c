/* SPDX-License-Identifier: Apache-2.0 */

#include "unity_fixture.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <wanted-api.h>

#include "external_symbols.h"

/***************************************/
TEST_GROUP(wanted_api);
/***************************************/

TEST_SETUP(wanted_api) {}

TEST_TEAR_DOWN(wanted_api) {}

TEST(wanted_api, runSimpleWasm) {
    wapp_data_t ctx;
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
}

/* A sockets[] entry is served by the `socket` driver regardless of its own
 * name, which only labels the /net node. */
TEST(wanted_api, runWithNamedSocketGrant) {
    wapp_data_t ctx;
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
}

#define TAR_BLOCK 512
#define TAR_MAX_WASM 256

/* One-entry ustar layer holding `wasm` as app.wasm. */
static size_t buildLayer(unsigned char *out, const unsigned char *wasm,
                         size_t len) {
    unsigned sum = 0;
    size_t i;

    memset(out, 0, 2 * TAR_BLOCK);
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
    return 2 * TAR_BLOCK + TAR_BLOCK;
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
    atomic_store(&r->done, true);
    return NULL;
}

static void startRun(run_t *r, const unsigned char *wasm, size_t len) {
    memset(r, 0, sizeof(*r));
    buildLayer(r->layer, wasm, len);
    r->wapp.layers[0] = r->layer;
    r->wapp.layer_lens[0] = sizeof(r->layer);
    r->wapp.layer_cnt = 1;
    strcpy(r->wapp.name, "spin");
    strcpy(r->wapp.cfg.console[0].name, "null");
    strcpy(r->wapp.cfg.console[1].name, "null");
    strcpy(r->wapp.cfg.console[2].name, "null");
    r->ctx.id = 0;
    r->ctx.wapp = &r->wapp;
}

/* A requested stop ends the run cleanly, with no exit code. */
TEST(wanted_api, aRequestedStopIsNotATrap) {
    static run_t r;
    pthread_t t;

    startRun(&r, spinWasm, sizeof(spinWasm));
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&t, NULL, runWapp, &r));
    /* The abort is lost if it lands before the call starts; repeat it. */
    for (int i = 0; i < 1000 && !atomic_load(&r.done); i++) {
        usleep(10000);
        WantedWappTerminate(&r.ctx);
    }
    TEST_ASSERT_TRUE(atomic_load(&r.done));
    TEST_ASSERT_EQUAL_INT(0, pthread_join(t, NULL));
    TEST_ASSERT_EQUAL_INT(0, r.ret);
    TEST_ASSERT_EQUAL_INT32(WAPP_EXIT_CODE_NONE, r.ctx.exit_code);
    WantedWappStop(&r.ctx);
}

/* A trap with no stop requested still reports failure. */
TEST(wanted_api, aTrapStillFails) {
    static run_t r;

    startRun(&r, trapWasm, sizeof(trapWasm));
    TEST_ASSERT_EQUAL_INT(-1, WantedWappRun(&r.ctx));
    TEST_ASSERT_EQUAL_INT32(WAPP_EXIT_CODE_NONE, r.ctx.exit_code);
}

TEST_GROUP_RUNNER(wanted_api) {
    RUN_TEST_CASE(wanted_api, runSimpleWasm);
    RUN_TEST_CASE(wanted_api, runWithNamedSocketGrant);
    RUN_TEST_CASE(wanted_api, aRequestedStopIsNotATrap);
    RUN_TEST_CASE(wanted_api, aTrapStillFails);
}
