/* SPDX-License-Identifier: Apache-2.0 */

/* selftest — the engine test supervisor. It runs as the boot supervisor and
 * exercises the engine from inside WASM, emitting TAP. Everything here is plain
 * WASI plus the VFS and control-plane ABI, so one image runs everywhere. */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wasi/libc.h>

#include "tap.h"
#include "wbus.h"

#define WANTED_CTL "/dev/wanted/ctl"
#define TRAPPER "trapper"
#define TRAPPER_CFG "/dev/wanted/wapps/" TRAPPER "/config"
#define TRAPPER_STATE "/dev/wanted/wapps/" TRAPPER "/state"
#define SUPERVISOR_STATE "/dev/wanted/wapps/supervisor/state"

#define OTA_CTL "/dev/ota"
#define OTA_SLOT OTA_CTL "/slot"
/* Holds the whole status block; the driver caps its own snapshot below this. */
#define OTA_STATUS_CAP 256

/* Launched test wapps get a null stdin and the "log" console, so their output
 * is captured per-wapp and a wapp's stdio teardown cannot close the
 * supervisor's stdout. No interior whitespace: the parser wants one value. */
#define LAUNCH_CFG                                                             \
    "{\"console\":{\"in\":{\"name\":\"null\"},"                                \
    "\"out\":{\"name\":\"log\"},\"err\":{\"name\":\"log\"}}}"

/* The same, with a 300 ms run budget in place of the engine default. */
#define BURST_CFG                                                              \
    "{\"burstMs\":300,\"console\":{\"in\":{\"name\":\"null\"},"              \
    "\"out\":{\"name\":\"log\"},\"err\":{\"name\":\"log\"}}}"

/* A launched wapp's captured stdout/stderr is read back through the `log` mount
 * the supervisor config binds at /log (one read-only node per wapp), not the
 * /dev/wanted control plane. */
#define LOG_MOUNT "/log"
#define TRAPPER_LOG LOG_MOUNT "/" TRAPPER
#define TRAPPER_MARKER "trapper-was-here"

#define LOOPER "looper"
#define LOOPER_CFG "/dev/wanted/wapps/" LOOPER "/config"
#define LOOPER_CTL "/dev/wanted/wapps/" LOOPER "/ctl"
#define LOOPER_STATE "/dev/wanted/wapps/" LOOPER "/state"

/* All-null console: every stdio slot discards/EOFs. A wapp still launches and
 * runs — it is just silent. No interior whitespace (see LAUNCH_CFG). */
#define NULL_CONSOLE_CFG                                                       \
    "{\"console\":{\"in\":{\"name\":\"null\"},"                                \
    "\"out\":{\"name\":\"null\"},\"err\":{\"name\":\"null\"}}}"

/* argenv prints its argv + environ to the log console and exits with code 7.
 * Its config passes known args and envs (no interior whitespace per LAUNCH_CFG)
 * so the supervisor can read them back from the log and assert passthrough. */
#define ARGENV "argenv"
#define ARGENV_CFG "/dev/wanted/wapps/" ARGENV "/config"
#define ARGENV_LOG LOG_MOUNT "/" ARGENV
#define ARGENV_EXIT "/proc/wapps/" ARGENV "/exit_code"
#define ARGENV_CFG_BODY                                                        \
    "{\"console\":{\"in\":{\"name\":\"null\"},"                                \
    "\"out\":{\"name\":\"log\"},\"err\":{\"name\":\"log\"}},"                  \
    "\"args\":[\"alpha\",\"beta\"],\"envs\":[\"FOO=bar\",\"BAZ=qux\"]}"

/* A `pipe` console streams a wapp's stdout live to a peer. argpipe runs the
 * argenv image with its stdout backed by one, and the supervisor reads the
 * output back from /dev/pipe/argpipe.out. */
#define ARGPIPE "argpipe"
#define ARGPIPE_CFG "/dev/wanted/wapps/" ARGPIPE "/config"
#define ARGPIPE_PIPE "/dev/pipe/" ARGPIPE ".out"
#define ARGPIPE_CFG_BODY                                                       \
    "{\"image\":\"argenv\",\"console\":{\"in\":{\"name\":\"null\"},"           \
    "\"out\":{\"name\":\"pipe\"},\"err\":{\"name\":\"null\"}},"                \
    "\"args\":[\"alpha\",\"beta\"]}"

/* volcheck mounts an engine-managed `volume` at /data, writing a marker on a
 * fresh store and reading it back on a populated one. Two runs of the same
 * instance prove the volume persists across a restart. */
#define VOLCHECK "volcheck"
#define VOLCHECK_CFG "/dev/wanted/wapps/" VOLCHECK "/config"
#define VOLCHECK_LOG LOG_MOUNT "/" VOLCHECK
#define VOLCHECK_PAYLOAD "persist-42"
#define VOLCHECK_CFG_BODY                                                      \
    "{\"console\":{\"in\":{\"name\":\"null\"},"                                \
    "\"out\":{\"name\":\"log\"},\"err\":{\"name\":\"log\"}},"                  \
    "\"mounts\":[{\"name\":\"volume\",\"path\":\"/data\"}]}"

/* A shared volume is one store two wapps reach by name. Two instances run the
 * volcheck image against the same `name=stream,shared` volume: one writes the
 * marker, the other re-opens it, proving the store crosses wapp bounds. */
#define VPROD "vprod"
#define VCONS "vcons"
#define VPROD_CFG "/dev/wanted/wapps/" VPROD "/config"
#define VCONS_CFG "/dev/wanted/wapps/" VCONS "/config"
#define VPROD_LOG LOG_MOUNT "/" VPROD
#define VCONS_LOG LOG_MOUNT "/" VCONS
#define SHARED_CFG_BODY                                                        \
    "{\"image\":\"volcheck\",\"console\":{\"in\":{\"name\":\"null\"},"         \
    "\"out\":{\"name\":\"log\"},\"err\":{\"name\":\"log\"}},"                  \
    "\"mounts\":[{\"name\":\"volume\",\"path\":\"/data\","                     \
    "\"options\":\"name=stream,shared\"}]}"

/* Isolation: a private and a shared volume of the same name must be different
 * stores. isoshr writes to a shared `name=iso`, then isoprv mounts a private
 * one; disjoint namespaces mean isoprv sees a fresh store and writes. */
#define ISO_SHARE "isoshr"
#define ISO_PRIV "isoprv"
#define ISO_SHARE_CFG "/dev/wanted/wapps/" ISO_SHARE "/config"
#define ISO_PRIV_CFG "/dev/wanted/wapps/" ISO_PRIV "/config"
#define ISO_SHARE_LOG LOG_MOUNT "/" ISO_SHARE
#define ISO_PRIV_LOG LOG_MOUNT "/" ISO_PRIV
#define ISO_SHARE_CFG_BODY                                                     \
    "{\"image\":\"volcheck\",\"console\":{\"in\":{\"name\":\"null\"},"         \
    "\"out\":{\"name\":\"log\"},\"err\":{\"name\":\"log\"}},"                  \
    "\"mounts\":[{\"name\":\"volume\",\"path\":\"/data\","                     \
    "\"options\":\"name=iso,shared\"}]}"
#define ISO_PRIV_CFG_BODY                                                      \
    "{\"image\":\"volcheck\",\"console\":{\"in\":{\"name\":\"null\"},"         \
    "\"out\":{\"name\":\"log\"},\"err\":{\"name\":\"log\"}},"                  \
    "\"mounts\":[{\"name\":\"volume\",\"path\":\"/data\","                     \
    "\"options\":\"name=iso\"}]}"

/* A read-only shared volume must deny writes. vroro mounts a fresh
 * `name=roonly,shared,ro` store; volcheck finds no marker, tries to create one,
 * and the ro grant refuses, so it reports "vol-fail". */
#define VRORO "vroro"
#define VRORO_CFG "/dev/wanted/wapps/" VRORO "/config"
#define VRORO_LOG LOG_MOUNT "/" VRORO
#define VRORO_CFG_BODY                                                         \
    "{\"image\":\"volcheck\",\"console\":{\"in\":{\"name\":\"null\"},"         \
    "\"out\":{\"name\":\"log\"},\"err\":{\"name\":\"log\"}},"                  \
    "\"mounts\":[{\"name\":\"volume\",\"path\":\"/data\","                     \
    "\"options\":\"name=roonly,shared,ro\"}]}"

/* observer has a `log` mount and the privileged /proc entries but no `wanted`
 * driver, so it watches the fleet and cannot command it; it logs each finding.
 * obsplain runs the same image without the privilege. */
#define OBSERVER "observer"
#define OBSERVER_CFG "/dev/wanted/wapps/" OBSERVER "/config"
#define OBSERVER_LOG LOG_MOUNT "/" OBSERVER
#define OBSERVER_PLAIN "obsplain"
#define OBSERVER_PLAIN_CFG "/dev/wanted/wapps/" OBSERVER_PLAIN "/config"
#define OBSERVER_PLAIN_LOG LOG_MOUNT "/" OBSERVER_PLAIN
#define OBSERVER_LAUNCH                                                        \
    "\"console\":{\"in\":{\"name\":\"null\"},"                                 \
    "\"out\":{\"name\":\"log\"},\"err\":{\"name\":\"log\"}},"                  \
    "\"mounts\":[{\"name\":\"log\",\"path\":\"/log\"}]}"
#define OBSERVER_CFG_BODY "{\"privileged\":true," OBSERVER_LAUNCH
#define OBSERVER_PLAIN_CFG_BODY "{\"image\":\"" OBSERVER "\"," OBSERVER_LAUNCH

/* fbcheck runs as a writer and as an observer polling the damage node. The
 * screen comes from `system.screens`, so a build without the fb driver skips
 * the check. */
#define FB_WATCH "fbwatch"
#define FB_DRAW "fbdraw"
#define FB_WATCH_LOG LOG_MOUNT "/" FB_WATCH
#define FB_CONSOLE_BODY                                                        \
    "\"console\":{\"in\":{\"name\":\"null\"},"                               \
    "\"out\":{\"name\":\"log\"},\"err\":{\"name\":\"log\"}}"
#define FB_WATCH_CFG_BODY                                                      \
    "{\"image\":\"fbcheck\"," FB_CONSOLE_BODY ",\"envs\":[\"ROLE=observer\"],"  \
    "\"drivers\":[{\"name\":\"fb\",\"options\":\"screens=main,observe\"}],"   \
    "\"sockets\":[{\"name\":\"peer\",\"address\":\"udp://127.0.0.1:8895\"}]}"
#define FB_DRAW_CFG_BODY                                                       \
    "{\"image\":\"fbcheck\"," FB_CONSOLE_BODY ",\"envs\":[\"ROLE=writer\"],"    \
    "\"drivers\":[{\"name\":\"fb\",\"options\":\"screens=main\"}]}"

/* graphcheck runs as a drawer holding the graph grant and as an observer of
 * the same screen waiting on its damage. Needs the fb and graph drivers. */
#define GR_WATCH "grwatch"
#define GR_DRAW "grdraw"
#define GR_WATCH_LOG LOG_MOUNT "/" GR_WATCH
#define GR_DRAW_LOG LOG_MOUNT "/" GR_DRAW
#define GR_CONSOLE_BODY                                                        \
    "\"console\":{\"in\":{\"name\":\"null\"},"                               \
    "\"out\":{\"name\":\"log\"},\"err\":{\"name\":\"log\"}}"
#define GR_WATCH_CFG_BODY                                                      \
    "{\"image\":\"graphcheck\"," GR_CONSOLE_BODY ",\"envs\":[\"ROLE=watch\"],"  \
    "\"drivers\":[{\"name\":\"fb\",\"options\":\"screens=main,observe\"}]}"
#define GR_DRAW_CFG_BODY                                                       \
    "{\"image\":\"graphcheck\"," GR_CONSOLE_BODY ",\"envs\":[\"ROLE=draw\"],"   \
    "\"drivers\":[{\"name\":\"graph\","                                    \
    "\"options\":\"screens=main,layers=2,list=256\"}]}"

/* inputcheck runs as an owner, an injector and a blocked reader. The devices
 * come from `system.inputs`, so a build without the input driver skips the
 * check. */
#define IN_OWN "inown"
#define IN_INJ "ininj"
#define IN_BLK "inblk"
#define IN_OWN_LOG LOG_MOUNT "/" IN_OWN
#define IN_BLK_LOG LOG_MOUNT "/" IN_BLK
#define IN_CONSOLE_BODY                                                        \
    "\"console\":{\"in\":{\"name\":\"null\"},"                               \
    "\"out\":{\"name\":\"log\"},\"err\":{\"name\":\"log\"}}"
#define IN_OWN_CFG_BODY                                                        \
    "{\"image\":\"inputcheck\"," IN_CONSOLE_BODY ",\"envs\":[\"ROLE=owner\"],"  \
    "\"drivers\":[{\"name\":\"input\",\"options\":\"devices=kbd,keymap=us\"}],"  \
    "\"sockets\":[{\"name\":\"peer\",\"address\":\"udp://127.0.0.1:8896\"}]}"
#define IN_INJ_CFG_BODY                                                        \
    "{\"image\":\"inputcheck\"," IN_CONSOLE_BODY ",\"envs\":[\"ROLE=injector\"],"  \
    "\"drivers\":[{\"name\":\"input\","                                      \
    "\"options\":\"devices=kbd,keymap=us,inject\"}]}"
#define IN_BLK_CFG_BODY                                                        \
    "{\"image\":\"inputcheck\"," IN_CONSOLE_BODY ",\"envs\":[\"ROLE=blocked\"],"   \
    "\"drivers\":[{\"name\":\"input\",\"options\":\"devices=kbd2,keymap=us\"}]}"

/* The supervisor's own launch config wires all three resource sections, so they
 * are verified in this namespace: a `config` map mounted outside /dev, a named
 * socket, and the `wanted` device driver. */
#define CFGMAP_PATH "/etc/config"
#define CFGMAP_MARKER "selftest-cfgmap-v1"
#define SOCKET_NAME "uplink"

/* The server/client pairs the listen checks use, wired by the listen variant
 * of the supervisor config: a TCP listener with two clients on its port, and a
 * bound datagram socket with one. */
#define SERVER_SOCKET "/net/server"
#define CLIENT_SOCKET "/net/client"
#define CLIENT2_SOCKET "/net/client2"
#define DGRAM_SOCKET "/net/dgram"
#define DCLIENT_SOCKET "/net/dclient"
#define LISTEN_REQ "ping"
#define LISTEN_REQ2 "ping2"
#define LISTEN_RES "pong"

/* A `platform` bind mount at /host, backed by a host dir the runner populates:
 * an in-bounds file reads back, but a symlink planted inside it pointing
 * outside must not resolve — the confinement a read-only flag cannot give. */
#define BIND_INSIDE "/host/inside/data.txt"
#define BIND_INSIDE_MARKER "in-bounds-ok"
#define BIND_ESCAPE "/host/escape"

/* Read up to cap-1 bytes of a path into buf (NUL-terminated). <0 on open
 * error, else byte count. */
static int read_path(const char *path, char *buf, int cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    int n = read(fd, buf, cap - 1);
    close(fd);
    if (n < 0)
        n = 0;
    buf[n] = '\0';
    return n;
}

/* Open path write-only and write s. <0 on error. */
static int write_path(const char *path, const char *s) {
    int fd = open(path, O_WRONLY);
    if (fd < 0)
        return -1;
    int n = write(fd, s, strlen(s));
    close(fd);
    return n;
}

/* Reserve a wapp namespace via the root ctl `create` verb. The per-wapp nodes
 * (config, ctl, ...) exist only after this, so every launch creates first. */
static int create_wapp(const char *name) {
    char cmd[64];
    snprintf(cmd, sizeof(cmd), "create %s", name);
    return write_path(WANTED_CTL, cmd) >= 0;
}

/* Launch an already-configured wapp through its own ctl node (defined below).
 */
static int start_wapp(const char *name);

/* Release a terminal wapp's slot via the root ctl (defined below). */
static int delete_wapp(const char *name);

/* True if directory `dir` contains an entry named `name`. */
static int dir_has(const char *dir, const char *name) {
    DIR *d = opendir(dir);
    if (!d)
        return 0;
    struct dirent *e;
    int found = 0;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, name) == 0) {
            found = 1;
            break;
        }
    }
    closedir(d);
    return found;
}

static void positive_checks(void) {
    /* Large enough for the full /proc/wanted dump, whose `drivers` field pushes
     * it past 256 B; the node is one-shot, so a short read truncates. */
    char buf[512];

    tap_ok(read_path("/app.wasm", buf, sizeof(buf)) > 0,
           "TarFS: /app.wasm is readable");
    tap_ok(dir_has("/dev", "wanted"),
           "VFS: /dev exposes the wanted control plane");
    tap_ok(dir_has("/dev", "pipe"), "VFS: /dev exposes pipe");
    tap_ok(dir_has("/proc", "wapps"), "VFS: /proc exposes wapps");

    /* /dev/null reads as EOF. */
    int fd = open("/dev/null", O_RDONLY);
    int n = (fd >= 0) ? read(fd, buf, sizeof(buf)) : -1;
    if (fd >= 0)
        close(fd);
    tap_ok(fd >= 0 && n == 0, "VFS: /dev/null reads as EOF");

    /* /proc/wapps is a directory: one subdirectory per running wapp, each with
     * read-only status leaves. It enumerates the running supervisor, and the
     * supervisor's state leaf reports it running. */
    tap_ok(dir_has("/proc/wapps", "supervisor"),
           "proc: /proc/wapps enumerates the supervisor");
    tap_ok(read_path("/proc/wapps/supervisor/state", buf, sizeof(buf)) > 0 &&
               strstr(buf, "running") != NULL,
           "proc: /proc/wapps/<name>/state reports the supervisor running");
    /* Per-wapp linear-memory accounting: a running wapp has committed at least
     * one page, so linear_cur and the page counts are present and non-empty. */
    tap_ok(read_path("/proc/wapps/supervisor/memory", buf, sizeof(buf)) > 0 &&
               strstr(buf, "linear_cur:") != NULL &&
               strstr(buf, "pages_cur:") != NULL,
           "proc: /proc/wapps/<name>/memory reports linear-memory accounting");

    /* /proc/wanted reports engine identity and the compile-time ceilings, and
     * is unprivileged. Platform and version vary by build, so only the stable
     * fields are asserted. */
    tap_ok(dir_has("/proc", "wanted"), "VFS: /proc exposes wanted");
    tap_ok(read_path("/proc/wanted", buf, sizeof(buf)) > 0 &&
               strstr(buf, "platform:") != NULL &&
               strstr(buf, "version:") != NULL &&
               strstr(buf, "max_wapps:\t3") != NULL &&
               strstr(buf, "wasm_max_pages:\t1") != NULL,
           "proc: /proc/wanted reports engine identity and limits");

    /* The drivers line lists this build's drivers. The node is read in one
     * shot and outgrows `buf`, so it gets a buffer that holds all of it. */
    static char info[2048];
    const char *drv = read_path("/proc/wanted", info, sizeof(info)) > 0
                          ? strstr(info, "\ndrivers:\t")
                          : NULL;
    const char *eol = drv != NULL ? strchr(drv + 1, '\n') : NULL;
    const char *core = drv != NULL ? strstr(drv, "wanted") : NULL;
    tap_ok(core != NULL && (eol == NULL || core < eol),
           "proc: /proc/wanted reports available drivers");

    /* The self-test hosts have no battery driver, so nothing is known. */
    tap_ok(read_path("/proc/power", buf, sizeof(buf)) > 0 &&
               strcmp(buf, "source:\tn/a\nlevel_pct:\tn/a\ncharging:\tn/a\n"
                           "wake_alarm_s:\tn/a\n") == 0,
           "proc: /proc/power reports n/a without a battery");

    /* Inter-wapp pipe round-trip within our own namespace. */
    write_path("/dev/pipe/selftest", "ping");
    tap_ok(read_path("/dev/pipe/selftest", buf, sizeof(buf)) > 0 &&
               strncmp(buf, "ping", 4) == 0,
           "pipe: /dev/pipe round-trip");

    /* TarFS is read-only: opening app.wasm for write must fail. */
    int wfd = open("/app.wasm", O_WRONLY);
    if (wfd >= 0)
        close(wfd);
    tap_ok(wfd < 0, "TarFS: /app.wasm is read-only (write rejected)");

    /* Sandbox: a path escaping the root must not resolve to the host. */
    int efd = open("/../../../../etc/passwd", O_RDONLY);
    if (efd >= 0)
        close(efd);
    tap_ok(efd < 0, "sandbox: parent-traversal past root is denied");

    /* Our own control-plane state reads running. */
    tap_ok(read_path(SUPERVISOR_STATE, buf, sizeof(buf)) > 0 &&
               strstr(buf, "running") != NULL,
           "control plane: supervisor state is running");
}

/* Launch the misbehaving wapp and assert the engine contains it. */
#define POLL_PIPE "/dev/pipe/wasipoll"

static long elapsed_ms(const struct timespec *t0) {
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    return (long)(t1.tv_sec - t0->tv_sec) * 1000 +
           (t1.tv_nsec - t0->tv_nsec) / 1000000;
}

/* Positional I/O and poll(), through wasi-libc into fd_pread, fd_pwrite and
 * poll_oneoff. */
static void wasi_io_checks(void) {
    char buf[8];
    struct timespec t0;

    int fd = open("/app.wasm", O_RDONLY);
    ssize_t pn = pread(fd, buf, 4, 4); /* the wasm version, 1 */
    ssize_t rn = read(fd, buf + 4, 4); /* the magic, still at offset 0 */
    close(fd);
    int magic = rn == 4 && memcmp(buf + 4, "\0asm", 4) == 0;
    tap_ok(pn == 4 && buf[0] == 1 && magic,
           "WASI: pread reads at an offset and leaves the position");

    int rd = open(POLL_PIPE, O_RDONLY);
    errno = 0;
    tap_ok(pwrite(rd, "x", 1, 0) < 0 && errno == ESPIPE,
           "WASI: pwrite on a pipe fails with ESPIPE");

    struct pollfd p = {.fd = rd, .events = POLLIN};
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int n = poll(&p, 1, 30);
    tap_ok(n == 0 && elapsed_ms(&t0) >= 25,
           "WASI: poll on an empty pipe times out");

    int wr = open(POLL_PIPE, O_WRONLY);
    write(wr, "hi", 2);
    n = poll(&p, 1, 1000);
    tap_ok(n == 1 && (p.revents & POLLIN), "WASI: poll wakes on pipe data");
    read(rd, buf, sizeof(buf));

    close(wr);
    n = poll(&p, 1, 1000);
    tap_ok(n == 1 && (p.revents & POLLHUP),
           "WASI: poll reports a closed writer as a hangup");
    close(rd);

    clock_gettime(CLOCK_MONOTONIC, &t0);
    n = poll(NULL, 0, 20);
    tap_ok(n == 0 && elapsed_ms(&t0) >= 15, "WASI: poll with no fds sleeps");
}

/* The functions the engine refuses have no libc caller worth the name, so the
 * check calls the imports themselves. */
#define WASI_IMPORT(name)                                                      \
    __attribute__((import_module("wasi_snapshot_preview1"),                    \
                   import_name(#name)))

WASI_IMPORT(path_link)
unsigned short wasi_path_link(int, int, const char *, int, int, const char *,
                              int);
WASI_IMPORT(path_symlink)
unsigned short wasi_path_symlink(const char *, int, int, const char *, int);
WASI_IMPORT(fd_filestat_set_times)
unsigned short wasi_fd_filestat_set_times(int, long long, long long, int);
WASI_IMPORT(path_filestat_set_times)
unsigned short wasi_path_filestat_set_times(int, int, const char *, int,
                                            long long, long long, int);
WASI_IMPORT(fd_fdstat_set_rights)
unsigned short wasi_fd_fdstat_set_rights(int, long long, long long);
WASI_IMPORT(proc_raise)
unsigned short wasi_proc_raise(int);

#define WASI_EPERM 63
#define WASI_ENOTSUP 58

#define FLAGS_PIPE "/dev/pipe/wasiflags"
#define RENUM_PIPE_A "/dev/pipe/renuma"
#define RENUM_PIPE_B "/dev/pipe/renumb"
#define TRUNC_FILE "/host/wasi-trunc"

/* The file-status half of preview1: flags, offsets, sync, sizes, advice,
 * links, yield, and renumbering. */
static void wasi_fs_checks(void) {
    char buf[8];

    int rd = open(FLAGS_PIPE, O_RDONLY);
    int set = fcntl(rd, F_SETFL, fcntl(rd, F_GETFL) | O_NONBLOCK);
    errno = 0;
    ssize_t n = read(rd, buf, 1);
    tap_ok(set == 0 && (fcntl(rd, F_GETFL) & O_NONBLOCK) && n < 0 &&
               errno == EAGAIN,
           "WASI: fcntl sets O_NONBLOCK on an open pipe");
    close(rd);

    int fd = open("/app.wasm", O_RDONLY);
    n = read(fd, buf, 8);
    tap_ok(n == 8 && __wasilibc_tell(fd) == 8, "WASI: tell reports the offset");
    tap_ok(fsync(fd) == 0, "WASI: fsync succeeds on a read-only file");
    errno = 0;
    tap_ok(ftruncate(fd, 0) < 0 && errno == EROFS,
           "WASI: ftruncate on TarFS fails with EROFS");
    tap_ok(posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL) == 0 &&
               posix_fadvise(fd, 0, 0, 99) == EINVAL,
           "WASI: posix_fadvise accepts valid advice only");
    close(fd);

    errno = 0;
    int nolink = readlink("/app.wasm", buf, sizeof(buf)) < 0 && errno == EINVAL;
    errno = 0;
    int nofile = readlink("/nope", buf, sizeof(buf)) < 0 && errno == ENOENT;
    tap_ok(nolink && nofile, "WASI: readlink finds no symlinks");
    tap_ok(sched_yield() == 0, "WASI: sched_yield succeeds");

    int a = open(RENUM_PIPE_A, O_RDONLY);
    int b = open(RENUM_PIPE_B, O_RDONLY);
    int w = open(RENUM_PIPE_A, O_WRONLY);
    write(w, "rn", 2);
    int moved = __wasilibc_fd_renumber(a, b) == 0;
    n = read(b, buf, sizeof(buf));
    tap_ok(moved && n == 2 && memcmp(buf, "rn", 2) == 0,
           "WASI: fd_renumber moves a descriptor");
    errno = 0;
    tap_ok(__wasilibc_fd_renumber(b, 1) < 0 && errno == ENOTSUP,
           "WASI: fd_renumber refuses a console slot");
    close(w);
    close(b);

    int fs = open("/app.wasm", O_RDONLY);
    tap_ok(wasi_path_link(fs, 0, "/app.wasm", 9, fs, "/l", 2) == WASI_EPERM &&
               wasi_path_symlink("/app.wasm", 9, fs, "/s", 2) == WASI_EPERM &&
               wasi_fd_filestat_set_times(fs, 0, 0, 0) == WASI_EPERM &&
               wasi_path_filestat_set_times(fs, 0, "/app.wasm", 9, 0, 0, 0) ==
                   WASI_EPERM,
           "WASI: links and file times are refused with EPERM");
    tap_ok(wasi_fd_fdstat_set_rights(fs, 0, 0) == WASI_ENOTSUP &&
               wasi_proc_raise(2) == WASI_ENOTSUP,
           "WASI: rights narrowing and proc_raise are refused with ENOTSUP");
    close(fs);

    fd = open(TRUNC_FILE, O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 0) {
        tap_diag("WASI: size checks skipped - no writable /host mount");
        return;
    }
    struct stat st;
    write(fd, "hello", 5);
    int cut = ftruncate(fd, 2) == 0 && fstat(fd, &st) == 0 && st.st_size == 2;
    int grew = posix_fallocate(fd, 0, 10) == 0 && fstat(fd, &st) == 0 &&
               st.st_size == 10;
    tap_ok(cut && grew && fsync(fd) == 0,
           "WASI: ftruncate and posix_fallocate set a file's size");
    close(fd);
    unlink(TRUNC_FILE);
}

static void robustness_checks(void) {
    char buf[64];

    int cfg_ok =
        create_wapp(TRAPPER) && write_path(TRAPPER_CFG, LAUNCH_CFG) >= 0;
    int start_ok = start_wapp(TRAPPER);
    tap_ok(cfg_ok && start_ok, "control plane: launched the " TRAPPER " wapp");

    /* Poll until it leaves starting/running, meaning the engine reaped the
     * trap. Bounded, so a hang fails rather than blocks. Both "failure" and
     * "exited" count as dead. */
    const char *state = "";
    int contained = 0;
    for (int i = 0; i < 10; i++) {
        sleep(1);
        if (read_path(TRAPPER_STATE, buf, sizeof(buf)) <= 0)
            continue;
        state = buf;
        if (strstr(buf, "running") == NULL && strstr(buf, "starting") == NULL) {
            contained = 1;
            break;
        }
    }
    tap_ok(contained && (strstr(state, "failure") || strstr(state, "exited")),
           "robustness: trapping wapp is contained (dead, not running)");

    /* The supervisor — this code — survived the misbehaving child. */
    tap_ok(read_path(SUPERVISOR_STATE, buf, sizeof(buf)) > 0 &&
               strstr(buf, "running") != NULL,
           "robustness: supervisor still running after the trap");

    /* The log console captured the wapp's output without touching the platform
     * console (this very TAP stream proves the supervisor's stdout survived).
     */
    tap_ok(read_path(TRAPPER_LOG, buf, sizeof(buf)) > 0 &&
               strstr(buf, TRAPPER_MARKER) != NULL,
           "log: supervisor reads the launched wapp's captured output");

    delete_wapp(TRAPPER);
}

/* Poll a wapp's state node until `want_running` matches, bounded to ~10 s.
 * An unreadable node counts as not-live, so a "wait until dead" poll on a
 * launch that never ran is satisfied at once rather than spinning out. */
static int wait_state(const char *state_path, int want_running) {
    char buf[64];
    for (int i = 0; i < 10; i++) {
        sleep(1);
        int n = read_path(state_path, buf, sizeof(buf));
        int live = (n > 0) && (strstr(buf, "running") != NULL ||
                               strstr(buf, "starting") != NULL);
        if (live == want_running)
            return 1;
    }
    return 0;
}

/* Build "/dev/wanted/wapps/<name>/<node>" into buf. */
static void wapp_node(char *buf, int cap, const char *name, const char *node) {
    snprintf(buf, cap, "/dev/wanted/wapps/%s/%s", name, node);
}

/* Build the wapp's log path under the `log` mount ("/log/<name>") into buf. */
static void log_path(char *buf, int cap, const char *name) {
    snprintf(buf, cap, LOG_MOUNT "/%s", name);
}

/* Launch an already-configured wapp through its own ctl node — the root ctl
 * does not start wapps (it only creates namespaces and drives power). Returns
 * true on a successful write. */
static int start_wapp(const char *name) {
    char ctl[96];
    wapp_node(ctl, sizeof(ctl), name, "ctl");
    return write_path(ctl, "start") >= 0;
}

/* Create the namespace, configure the wapp with the log console, and start it
 * via the control plane (the create → config → start lifecycle). Returns true
 * if every step succeeded. */
static int launch_with(const char *name, const char *cfg) {
    char path[96];
    if (!create_wapp(name))
        return 0;
    wapp_node(path, sizeof(path), name, "config");
    if (write_path(path, cfg) < 0)
        return 0;
    return start_wapp(name);
}

static int launch(const char *name) { return launch_with(name, LAUNCH_CFG); }

/* Poll a wapp's state until it reports a dead state (exited/failure), bounded
 * to ~10 s. Returns true once the engine has reaped it. */
static int wait_dead(const char *name) {
    char path[96];
    wapp_node(path, sizeof(path), name, "state");
    return wait_state(path, 0);
}

/* Launch each misbehaving wapp and assert the engine contains it: the wapp ends
 * dead on its own while this supervisor and the host survive. Covers the
 * stack-overflow and memory-exhaustion classes. */
static void containment_checks(void) {
    static const char *const wapps[] = {"stackbomb", "membomb"};
    char buf[64], desc[96];

    for (unsigned i = 0; i < sizeof(wapps) / sizeof(*wapps); i++) {
        int ok = launch(wapps[i]) && wait_dead(wapps[i]);
        snprintf(desc, sizeof(desc),
                 "robustness: %s is contained (dead, not running)", wapps[i]);
        tap_ok(ok, desc);
        delete_wapp(wapps[i]);
    }

    tap_ok(read_path(SUPERVISOR_STATE, buf, sizeof(buf)) > 0 &&
               strstr(buf, "running") != NULL,
           "robustness: supervisor still running after the misbehaving wapps");
}

/* The per-wapp linear-memory cap is enforced two ways: bigmem's grow past the
 * cap is refused at runtime, and biginit's oversized initial memory is refused
 * at load. Both assume the constrained default cap; a wider one admits them. */
static void memcap_checks(void) {
    char path[96], buf[64];

    int bm = launch("bigmem") && wait_dead("bigmem");
    log_path(path, sizeof(path), "bigmem");
    int bounded = bm && read_path(path, buf, sizeof(buf)) > 0 &&
                  strstr(buf, "bigmem-bounded") != NULL;
    tap_ok(bounded, "memcap: bigmem linear-memory growth is bounded at the cap");
    delete_wapp("bigmem");

    launch("biginit");
    wapp_node(path, sizeof(path), "biginit", "state");
    int refused = wait_dead("biginit") &&
                  read_path(path, buf, sizeof(buf)) > 0 &&
                  strstr(buf, "failure") != NULL;
    tap_ok(refused,
           "memcap: biginit (initial memory over the cap) is refused at load");
    delete_wapp("biginit");

    tap_ok(read_path(SUPERVISOR_STATE, buf, sizeof(buf)) > 0 &&
               strstr(buf, "running") != NULL,
           "memcap: supervisor still running after the capped wapps");
}

/* A never-yielding wapp must still be stoppable: WAMR's per-instruction
 * terminate check unwinds even a tight compute loop that never blocks. Start
 * cpuhog, confirm it runs, stop it, confirm the engine terminated it. */
static void cpuhog_check(void) {
    char state[96], ctl[96];
    wapp_node(state, sizeof(state), "cpuhog", "state");
    wapp_node(ctl, sizeof(ctl), "cpuhog", "ctl");

    int ran = launch("cpuhog") && wait_state(state, 1);
    int stopped = ran && write_path(ctl, "stop") >= 0 && wait_state(state, 0);
    tap_ok(stopped, "robustness: a never-yielding cpuhog is stoppable");
    delete_wapp("cpuhog");
}

/* The execution watchdog ends a wapp that runs too long without waiting, even
 * with no stop issued and even when each call returns at once, and leaves one
 * alone that waits between runs shorter than the budget. */
static void watchdog_checks(void) {
    static const char *const spinners[] = {"cpuhog", "pollspin"};
    char state[96], buf[64], desc[96];

    /* A build without the watchdog refuses any burstMs. */
    wapp_node(desc, sizeof(desc), "wdprobe", "config");
    int present =
        create_wapp("wdprobe") && write_path(desc, BURST_CFG) >= 0;
    delete_wapp("wdprobe");
    if (!present) {
        tap_skip("watchdog: runaway wapps are ended", "no execution watchdog");
        return;
    }

    for (unsigned i = 0; i < sizeof(spinners) / sizeof(*spinners); i++) {
        wapp_node(state, sizeof(state), spinners[i], "state");
        int ran = launch(spinners[i]) && wait_state(state, 1);
        int ended = ran && wait_state(state, 0) &&
                    read_path(state, buf, sizeof(buf)) > 0 &&
                    strstr(buf, "failure") != NULL;
        snprintf(desc, sizeof(desc),
                 "watchdog: %s is ended with no stop issued", spinners[i]);
        tap_ok(ended, desc);
        delete_wapp(spinners[i]);
    }

    wapp_node(state, sizeof(state), "slowloop", "state");
    int ran = launch("slowloop") && wait_state(state, 1);
    int done = ran && wait_state(state, 0) &&
               read_path(state, buf, sizeof(buf)) > 0 &&
               strstr(buf, "exited") != NULL;
    tap_ok(done, "watchdog: a wapp that waits between long runs is not ended");
    delete_wapp("slowloop");

    /* Its one-second runs are inside the default budget but not 300 ms. */
    int endedShort = launch_with("slowloop", BURST_CFG) &&
                     wait_state(state, 0) &&
                     read_path(state, buf, sizeof(buf)) > 0 &&
                     strstr(buf, "failure") != NULL;
    tap_ok(endedShort, "watchdog: a launch config's burstMs sets the budget");
    delete_wapp("slowloop");

    tap_ok(read_path(SUPERVISOR_STATE, buf, sizeof(buf)) > 0 &&
               strstr(buf, "running") != NULL,
           "watchdog: the supervisor is still running");
}

/* Launch a long-running wapp, confirm it runs concurrently with the
 * supervisor, then stop it via the control plane and confirm the engine
 * terminated it. */
static void lifecycle_checks(void) {
    create_wapp(LOOPER);
    write_path(LOOPER_CFG, LAUNCH_CFG);
    int started = start_wapp(LOOPER);
    tap_ok(started && wait_state(LOOPER_STATE, 1),
           "lifecycle: looper runs concurrently with the supervisor");

    int stopped =
        write_path(LOOPER_CTL, "stop") >= 0 && wait_state(LOOPER_STATE, 0);
    tap_ok(stopped, "lifecycle: control-plane stop terminates the looper");

    delete_wapp(LOOPER);
}

/* Console backing: a wapp's stdio slots default when the config omits them, and
 * an explicit all-null console is also valid. Either way it must launch, since
 * a wapp with unwired stdio fds fails to start. */
static void console_checks(void) {
    /* Empty config (no console block): the unset slots resolve to their
     * defaults. A start still requires a config to have been written, so the
     * empty object is the minimal "use all defaults" config. */
    int dflt = create_wapp(LOOPER) && write_path(LOOPER_CFG, "{}") >= 0 &&
               start_wapp(LOOPER) && wait_state(LOOPER_STATE, 1);
    tap_ok(dflt, "console: a wapp with no console config launches on defaults");
    if (dflt) {
        write_path(LOOPER_CTL, "stop");
        wait_state(LOOPER_STATE, 0);
    }
    delete_wapp(LOOPER);

    /* Explicit all-null console: silent, but still runs. */
    int nul = create_wapp(LOOPER) &&
              write_path(LOOPER_CFG, NULL_CONSOLE_CFG) >= 0 &&
              start_wapp(LOOPER) && wait_state(LOOPER_STATE, 1);
    tap_ok(nul, "console: an all-null console launches a (silent) wapp");
    if (nul) {
        write_path(LOOPER_CTL, "stop");
        wait_state(LOOPER_STATE, 0);
    }
    delete_wapp(LOOPER);
}

/* Stop verb on a wapp's control node. Returns the write result (<0 on error,
 * e.g. no such node). */
static int stop_wapp(const char *name) {
    char ctl[96];
    wapp_node(ctl, sizeof(ctl), name, "ctl");
    return write_path(ctl, "stop");
}

/* Release a terminal wapp's slot via the root ctl. Only two child slots exist,
 * so a finished name is freed before the next distinct name starts. */
static int delete_wapp(const char *name) {
    char cmd[64];
    snprintf(cmd, sizeof(cmd), "delete %s", name);
    return write_path(WANTED_CTL, cmd) >= 0;
}

/* Launch a wapp parked in a blocking host call, stop it, and report whether the
 * stop interrupted the call promptly. Promptness is judged in a 2 s window,
 * well under any self-return, so it isolates the interrupt path. */
static int stop_interrupts(const char *name, const char *cfg, int *alive_out) {
    char state[96], buf[64];
    wapp_node(state, sizeof(state), name, "state");

    launch_with(name, cfg);
    wait_state(state, 1); /* running, inside the blocking call */
    stop_wapp(name);

    int prompt = 0;
    for (int i = 0; i < 2; i++) {
        sleep(1);
        if (read_path(state, buf, sizeof(buf)) > 0 && !strstr(buf, "running") &&
            !strstr(buf, "starting")) {
            prompt = 1;
            break;
        }
    }
    if (!prompt)
        wait_dead(name); /* bound a stuck slot so the suite goes on */

    *alive_out = read_path(SUPERVISOR_STATE, buf, sizeof(buf)) > 0 &&
                 strstr(buf, "running") != NULL;

    printf("# %s: stop interrupts the blocked host call: %s\n", name,
           prompt ? "yes" : "no");
    fflush(stdout);
    return prompt;
}

/* blocker parks in a single timed sleep; the stop must interrupt that host call
 * (not wait it out) and the supervisor must survive. */
static void blocker_check(void) {
    int alive = 0;
    int prompt = stop_interrupts("blocker", LAUNCH_CFG, &alive);
    tap_ok(prompt && alive, "robustness: stop interrupts a sleep-blocked wapp "
                            "and reaps it promptly");
}

/* pblock parks in a read on an empty pipe that never completes on its own, so
 * it can only be ended by the stop interrupting the host call — the strict form
 * of the blocker check (no self-return to fall back on). */
#define PBLOCK_CFG                                                             \
    "{\"console\":{\"in\":{\"name\":\"null\"},"                                \
    "\"out\":{\"name\":\"log\"},\"err\":{\"name\":\"log\"}},"                  \
    "\"drivers\":[{\"name\":\"pipe\",\"options\":\"read=void\"}]}"

static void ioblock_check(void) {
    int alive = 0;
    int prompt = stop_interrupts("pblock", PBLOCK_CFG, &alive);
    tap_ok(prompt && alive, "robustness: stop interrupts an I/O-blocked wapp "
                            "(read on an empty pipe)");
    delete_wapp("pblock");
}

/* Control-plane edge cases that must not crash the engine: stopping a wapp that
 * has already exited, and stopping one that was never launched. */
static void edge_checks(void) {
    char buf[64];

    /* blocker is dead by now; stopping it again is a no-op, not a crash. */
    stop_wapp("blocker");
    tap_ok(read_path(SUPERVISOR_STATE, buf, sizeof(buf)) > 0 &&
               strstr(buf, "running") != NULL,
           "edge: stopping an already-dead wapp is harmless");

    /* No node exists for a wapp that was never launched, so the stop fails to
     * open cleanly and the supervisor keeps running. */
    int rc = stop_wapp("ghost");
    tap_ok(rc < 0 && read_path(SUPERVISOR_STATE, buf, sizeof(buf)) > 0 &&
               strstr(buf, "running") != NULL,
           "edge: stopping an unknown wapp errors cleanly");

    /* Free blocker's slot, held since blocker_check, after this phase's
     * already-dead re-stop check. */
    delete_wapp("blocker");
}

/* Launch a non-privileged wapp that tries to break out of its namespace and
 * assert every escape was denied. This probes the sandbox boundary from a
 * launched wapp, which is where it actually is. */
static void sandbox_check(void) {
    char log[96], buf[128];
    log_path(log, sizeof(log), "escaper");

    launch("escaper");
    wait_dead("escaper");

    int got = read_path(log, buf, sizeof(buf)) > 0;
    tap_ok(got && strstr(buf, "sandbox-OK") != NULL &&
               strstr(buf, "sandbox-LEAK") == NULL,
           "sandbox: a launched wapp cannot escape its namespace");

    delete_wapp("escaper");
}

/* Launch a wapp that exhausts its file descriptors and assert the abuse is
 * contained: the wapp is reaped and the supervisor survives. Whether the fd
 * table was bounded below the probe cap is a diagnostic. */
static void resource_check(void) {
    char log[96], verdict[64], buf[64];
    log_path(log, sizeof(log), "fdhog");

    launch("fdhog");
    int reaped = wait_dead("fdhog");

    verdict[0] = '\0';
    read_path(log, verdict, sizeof(verdict));
    int alive = read_path(SUPERVISOR_STATE, buf, sizeof(buf)) > 0 &&
                strstr(buf, "running") != NULL;

    printf("# fdhog: %s", verdict[0] ? verdict : "(no verdict)\n");
    fflush(stdout);

    tap_ok(reaped && alive,
           "robustness: fd exhaustion is contained to the wapp, host survives");

    delete_wapp("fdhog");
}

/* Try to start a battery of malformed registry images. The engine must reject
 * each cleanly and stay up: a crash in the loader would take the engine down
 * and the TAP plan would never print. */
static void malformed_check(void) {
    static const char *const bad[] = {"noappwasm", "badwasm", "truncated"};
    char state[96], cfg[96], buf[64];
    int contained = 1;

    for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
        /* create → config → start: the empty config satisfies the start gate so
         * the loader is actually reached and gets to reject the bad image. */
        create_wapp(bad[i]);
        wapp_node(cfg, sizeof(cfg), bad[i], "config");
        write_path(cfg, "{}");
        start_wapp(bad[i]);
        wapp_node(state, sizeof(state), bad[i], "state");
        wait_dead(bad[i]); /* never lingers running/starting */
        if (read_path(state, buf, sizeof(buf)) > 0 &&
            (strstr(buf, "running") || strstr(buf, "starting")))
            contained = 0;
        delete_wapp(bad[i]);
    }

    int alive = read_path(SUPERVISOR_STATE, buf, sizeof(buf)) > 0 &&
                strstr(buf, "running") != NULL;
    tap_ok(contained && alive, "robustness: malformed images are rejected "
                               "without crashing the engine");
}

/* Rapidly restart a wapp that dies the instant it starts. Each cycle must
 * reclaim the slot and complete, and the supervisor must stay healthy — the
 * start/reap path must not thrash or leak across a crash loop. */
#define CRASH_CYCLES 8
static void crashloop_check(void) {
    char buf[64];
    int cycles = 0;

    for (int i = 0; i < CRASH_CYCLES; i++) {
        if (!launch("crasher"))
            break;
        if (!wait_dead("crasher"))
            break;
        cycles++;
        delete_wapp("crasher");
    }

    int alive = read_path(SUPERVISOR_STATE, buf, sizeof(buf)) > 0 &&
                strstr(buf, "running") != NULL;
    tap_ok(
        cycles == CRASH_CYCLES && alive,
        "robustness: a crash-looping wapp does not thrash or wedge the engine");

    delete_wapp("crasher");
}

/* random_get, through wasi-libc's getentropy: it must return, and fill the
 * buffer. */
static void random_check(void) {
    unsigned char a[32] = {0};
    unsigned char b[32] = {0};
    static const unsigned char zero[32] = {0};

    int ra = getentropy(a, sizeof(a));
    int rb = getentropy(b, sizeof(b));
    tap_ok(ra == 0 && rb == 0, "random: random_get returns and succeeds");
    tap_ok(memcmp(a, zero, sizeof(a)) != 0 && memcmp(a, b, sizeof(a)) != 0,
           "random: two calls fill the buffer with different bytes");
}

/* Prove /dev/pipe is a process-wide channel between two distinct wapps. Two
 * instances run the single `duplex` image and pick their side from the ROLE env
 * var; the supervisor verifies the payload reached the reader's log. */
#define DUPLEX_PAYLOAD "duplex-ok"
#define READER_CFG "/dev/wanted/wapps/reader/config"
#define WRITER_CFG "/dev/wanted/wapps/writer/config"
#define READER_LOG LOG_MOUNT "/reader"
#define READER_CFG_BODY                                                        \
    "{\"image\":\"duplex\","                                                   \
    "\"console\":{\"in\":{\"name\":\"null\"},"                                 \
    "\"out\":{\"name\":\"log\"},\"err\":{\"name\":\"log\"}},"                  \
    "\"drivers\":[{\"name\":\"pipe\",\"options\":\"read=duplex\"}],"          \
    "\"envs\":[\"ROLE=reader\"]}"
/* writer pins the image by tag ("duplex:0.0.1-1") — exact resolution — while
 * reader uses the bare name ("duplex") — first-match. Both run the one image.
 * The version separator is '@' (VFAT-legal), not ':'. */
#define WRITER_CFG_BODY                                                        \
    "{\"image\":\"duplex:0.0.1-1\",\"envs\":[\"ROLE=writer\"],"                  \
    "\"drivers\":[{\"name\":\"pipe\",\"options\":\"write=duplex\"}]}"
/* /dev/ota wiring: every status field, a read-refusing image sink, and grammar
 * and subpath rejection. Asserts shape only, since the backing differs per
 * platform, and issues no command that mutates a slot. */
static void ota_check(void) {
    char buf[OTA_STATUS_CAP];

    int n = read_path(OTA_CTL, buf, sizeof(buf));
    tap_ok(n > 0 && strstr(buf, "active_slot: ") != NULL &&
               strstr(buf, "status: ") != NULL &&
               strstr(buf, "pending_slot: ") != NULL &&
               strstr(buf, "last_failed_slot: ") != NULL &&
               strstr(buf, "boot_attempts: ") != NULL,
           "ota: /dev/ota reports the full boot-state block");

    /* Echo what this platform's backing actually reports; the assertions here
     * only check the block's shape. Splits buf in place, which the re-read
     * below overwrites. */
    for (char *l = buf, *e; (e = strchr(l, '\n')) != NULL; l = e + 1) {
        *e = '\0';
        tap_diag(l);
    }

    /* A fresh snapshot per drain cycle, so a second reader is not served an
     * exhausted one. */
    tap_ok(read_path(OTA_CTL, buf, sizeof(buf)) == n,
           "ota: /dev/ota re-reads a fresh snapshot");

    /* The image sink takes bytes and never yields them back. */
    int sfd = open(OTA_SLOT, O_RDONLY);
    int sread = (sfd < 0) ? -1 : (int)read(sfd, buf, sizeof(buf));
    if (sfd >= 0)
        close(sfd);
    tap_ok(sread < 0, "ota: /dev/ota/slot refuses reads");

    tap_ok(write_path(OTA_CTL, "frobnicate\n") < 0,
           "ota: /dev/ota rejects an unknown command");

    int bfd = open(OTA_CTL "/bogus", O_RDONLY);
    if (bfd >= 0)
        close(bfd);
    tap_ok(bfd < 0, "ota: an unknown /dev/ota subpath does not resolve");
}

static void pipe_duplex_check(void) {
    char buf[128];

    create_wapp("reader");
    create_wapp("writer");
    write_path(READER_CFG, READER_CFG_BODY); /* log console + ROLE=reader */
    write_path(WRITER_CFG, WRITER_CFG_BODY); /* ROLE=writer */
    start_wapp("reader"); /* blocks reading /dev/pipe/duplex */
    start_wapp("writer"); /* writes the payload to it */
    wait_dead("reader");
    wait_dead("writer");

    int got = read_path(READER_LOG, buf, sizeof(buf)) > 0;
    tap_ok(got && strstr(buf, DUPLEX_PAYLOAD) != NULL,
           "pipe: a payload crosses between two wapps via /dev/pipe");

    delete_wapp("reader");
    delete_wapp("writer");
}

/* A `pipe` grant names each pipe and its direction. A reader with the right
 * name gets the payload; a reader granted another name, and a writer granted
 * only the read side, cannot open the pipe and exit 1. */
#define PG_WRITER "pgwriter"
#define PG_DENIED "pgdenied"
#define PG_READER "pgreader"
#define PG_RDONLY "pgrdonly"
#define PG_CFG(n) "/dev/wanted/wapps/" n "/config"
#define PG_EXIT(n) "/proc/wapps/" n "/exit_code"
#define PG_BODY(role, grant)                                                   \
    "{\"image\":\"duplex\",\"console\":{\"in\":{\"name\":\"null\"},"          \
    "\"out\":{\"name\":\"log\"},\"err\":{\"name\":\"log\"}},"                 \
    "\"envs\":[\"ROLE=" role "\"],"                                           \
    "\"drivers\":[{\"name\":\"pipe\",\"options\":\"" grant "\"}]}"

static int pg_run(const char *name, const char *cfg_path, const char *body) {
    int ok = create_wapp(name) && write_path(cfg_path, body) >= 0 &&
             start_wapp(name);
    wait_dead(name);
    return ok;
}

static int pg_exit_is(const char *path, const char *code) {
    char buf[32];
    return read_path(path, buf, sizeof(buf)) > 0 && strstr(buf, code) != NULL;
}

static void pipe_grant_check(void) {
    char buf[128];

    int ok = pg_run(PG_RDONLY, PG_CFG(PG_RDONLY),
                    PG_BODY("writer", "read=duplex"));
    tap_ok(ok && pg_exit_is(PG_EXIT(PG_RDONLY), "1"),
           "pipe grant: a name granted for reading cannot be opened to write");
    delete_wapp(PG_RDONLY);

    ok = pg_run(PG_WRITER, PG_CFG(PG_WRITER),
                PG_BODY("writer", "write=duplex"));
    tap_ok(ok && pg_exit_is(PG_EXIT(PG_WRITER), "0"),
           "pipe grant: a wapp writes the name it was granted");
    delete_wapp(PG_WRITER);

    ok = pg_run(PG_DENIED, PG_CFG(PG_DENIED),
                PG_BODY("reader", "read=elsewhere"));
    int leaked = read_path(LOG_MOUNT "/" PG_DENIED, buf, sizeof(buf)) > 0 &&
                 strstr(buf, DUPLEX_PAYLOAD) != NULL;
    tap_ok(ok && pg_exit_is(PG_EXIT(PG_DENIED), "1") && !leaked,
           "pipe grant: a wapp cannot open a name it was not granted");
    delete_wapp(PG_DENIED);

    ok = pg_run(PG_READER, PG_CFG(PG_READER),
                PG_BODY("reader", "read=duplex"));
    int got = read_path(LOG_MOUNT "/" PG_READER, buf, sizeof(buf)) > 0 &&
              strstr(buf, DUPLEX_PAYLOAD) != NULL;
    tap_ok(ok && got && pg_exit_is(PG_EXIT(PG_READER), "0"),
           "pipe grant: the granted reader receives what the writer sent");
    delete_wapp(PG_READER);
}

/* The supervisor grants a running wapp a pipe it could not open, the wapp reads
 * from it, and a revoke turns a later open of the name into a refusal. */
#define RT_READER "rtreader"
#define RT_WRITER "rtwriter"
#define RT_PIPES "/dev/wanted/wapps/" RT_READER "/pipes"

static void pipe_runtime_check(void) {
    char buf[128];

    int ok = create_wapp(RT_READER) &&
             write_path(PG_CFG(RT_READER),
                        PG_BODY("rtreader", "read=elsewhere")) >= 0 &&
             start_wapp(RT_READER);
    int granted = 0;
    for (int i = 0; i < 10 && !granted; i++) {
        granted = write_path(RT_PIPES, "grant read=duplex") >= 0;
        if (!granted)
            sleep(1);
    }
    int listed = read_path(RT_PIPES, buf, sizeof(buf)) > 0 &&
                 strstr(buf, "read=duplex") != NULL;
    int sent = pg_run(RT_WRITER, PG_CFG(RT_WRITER),
                      PG_BODY("writer", "write=duplex"));

    int got = 0;
    for (int i = 0; i < 6 && !got; i++) {
        got = read_path(LOG_MOUNT "/" RT_READER, buf, sizeof(buf)) > 0 &&
              strstr(buf, DUPLEX_PAYLOAD) != NULL;
        if (!got)
            sleep(1);
    }
    tap_ok(ok && granted && listed && sent && got,
           "pipe runtime: a pipe granted to a running wapp opens and carries "
           "data");

    int revoked = write_path(RT_PIPES, "revoke read=duplex") >= 0;
    wait_dead(RT_READER);
    int denied = read_path(LOG_MOUNT "/" RT_READER, buf, sizeof(buf)) > 0 &&
                 strstr(buf, "reopen: denied") != NULL;
    tap_ok(revoked && denied && pg_exit_is(PG_EXIT(RT_READER), "0"),
           "pipe runtime: after a revoke a new open of the name is refused");

    delete_wapp(RT_WRITER);
    delete_wapp(RT_READER);
}

/* argv and environ passthrough plus exit-code exposure. argenv prints its known
 * args and envs to its log and exits non-zero; assert the values reached it and
 * that the clean exit surfaces on exit_code, where a trap would leave -1. */
static void argenv_check(void) {
    char buf[256];

    int started = create_wapp(ARGENV) &&
                  write_path(ARGENV_CFG, ARGENV_CFG_BODY) >= 0 &&
                  start_wapp(ARGENV);
    wait_dead(ARGENV);

    int got = read_path(ARGENV_LOG, buf, sizeof(buf)) > 0;
    tap_ok(started && got &&
               strstr(buf, "arg 0=argenv") != NULL && /* engine-set argv[0] */
               strstr(buf, "arg 1=alpha") != NULL &&
               strstr(buf, "arg 2=beta") != NULL &&
               strstr(buf, "FOO=bar") != NULL && strstr(buf, "BAZ=qux") != NULL,
           "argv/env: configured args and envs reach the launched wapp");

    int n = read_path(ARGENV_EXIT, buf, sizeof(buf));
    tap_ok(n > 0 && strstr(buf, "7") != NULL,
           "exit_code: a clean non-zero exit surfaces on the exit_code node");

    delete_wapp(ARGENV);
}

/* observer reads /proc/wapps and tails logs while every control-plane access
 * is denied; obsplain sees no /proc/wapps; a non-boolean `privileged` is
 * refused. */
static void observer_check(void) {
    char buf[1024];

    int started = create_wapp(OBSERVER) &&
                  write_path(OBSERVER_CFG, OBSERVER_CFG_BODY) >= 0 &&
                  start_wapp(OBSERVER);
    wait_dead(OBSERVER);

    int got = read_path(OBSERVER_LOG, buf, sizeof(buf)) > 0;
    tap_ok(started && got && strstr(buf, "obs-wapp:supervisor=") != NULL,
           "observe: a non-control wapp reads the fleet via /proc/wapps");
    tap_ok(got && strstr(buf, "obs-control:denied") != NULL &&
               strstr(buf, "obs-control:reachable") == NULL,
           "observe: the control plane is unreachable without the wanted mount");
    tap_ok(got && strstr(buf, "obs-done") != NULL,
           "observe: the observability wapp ran to completion");

    delete_wapp(OBSERVER);

    started = create_wapp(OBSERVER_PLAIN) &&
              write_path(OBSERVER_PLAIN_CFG, OBSERVER_PLAIN_CFG_BODY) >= 0 &&
              start_wapp(OBSERVER_PLAIN);
    wait_dead(OBSERVER_PLAIN);

    got = read_path(OBSERVER_PLAIN_LOG, buf, sizeof(buf)) > 0;
    tap_ok(started && got && strstr(buf, "obs-proc:unavailable") != NULL &&
               strstr(buf, "obs-wapp:") == NULL,
           "observe: a wapp without privileged cannot read /proc/wapps");
    tap_ok(got && strstr(buf, "obs-power:source:\tn/a") != NULL &&
               strstr(buf, "level_pct:\tn/a") != NULL &&
               strstr(buf, "charging:\tn/a") != NULL,
           "observe: a wapp without privileged reads /proc/power");

    delete_wapp(OBSERVER_PLAIN);

    tap_ok(create_wapp(OBSERVER_PLAIN) &&
               write_path(OBSERVER_PLAIN_CFG, "{\"privileged\":\"yes\"}") < 0,
           "observe: a non-boolean privileged is refused");

    delete_wapp(OBSERVER_PLAIN);
}

/* A `pipe` console is a live stream to a peer. Launch argpipe with stdout
 * backed by one, then read its output from /dev/pipe/argpipe.out, proving a
 * wapp's stdout can be consumed live by another wapp. */
static void console_pipe_check(void) {
    char buf[256];

    int started = create_wapp(ARGPIPE) &&
                  write_path(ARGPIPE_CFG, ARGPIPE_CFG_BODY) >= 0 &&
                  start_wapp(ARGPIPE);
    wait_dead(ARGPIPE);

    int got = read_path(ARGPIPE_PIPE, buf, sizeof(buf)) > 0;
    tap_ok(started && got && strstr(buf, "arg 0=" ARGPIPE) != NULL &&
               strstr(buf, "arg 1=alpha") != NULL,
           "console: a pipe console streams a wapp's stdout to a peer reader");

    delete_wapp(ARGPIPE);
}

/* The launch-config resource sections, verified in the supervisor's own
 * namespace: a `config` map mounted outside /dev that also surfaces a synthetic
 * parent in the root listing, a socket at /net/<name>, and `wanted`. */
static void mounts_check(void) {
    char buf[256];

    int n = read_path(CFGMAP_PATH, buf, sizeof(buf));
    tap_ok(n > 0 && strstr(buf, CFGMAP_MARKER) != NULL,
           "mounts: config-map reads back its content at /etc/config (outside "
           "/dev)");

    tap_ok(dir_has("/", "etc"),
           "mounts: a deep mount surfaces a synthetic parent in ls /");

    /* A socket needs an IP netstack even to enumerate the node, because
     * listing /net stats each entry and stat'ing a socket opens it. A readdir
     * abort means no netstack and skips; enumerable but absent is a failure. */
    int found = 0, aborted = 0;
    DIR *nd = opendir("/net");
    if (nd) {
        struct dirent *e;
        for (;;) {
            errno = 0;
            e = readdir(nd);
            if (e == NULL) {
                aborted = (errno != 0);
                break;
            }
            if (strcmp(e->d_name, SOCKET_NAME) == 0)
                found = 1;
        }
        closedir(nd);
    } else {
        aborted = 1;
    }

    if (found || !aborted) {
        tap_ok(found, "sockets: a named socket is created at /net/<name>");
    } else {
        tap_diag("sockets: skipped — /net enumeration needs an IP netstack "
                 "(absent on this build, e.g. the sim:wanted board)");
    }
}

/* Serving from inside the sandbox: a granted listening socket binds at open and
 * accepts connections onto fds of their own, with the clients connecting back
 * to the same port. Skipped on a build without the listen role. */
static void listen_check(void) {
    char buf[64];

    int lfd = open(SERVER_SOCKET, O_RDWR);
    if (lfd < 0) {
        tap_diag("listen: skipped — no listening socket in this config "
                 "(engine built without the listen role)");
        return;
    }

    /* A stream listener carries no payload of its own. */
    tap_ok(read(lfd, buf, sizeof(buf)) < 0,
           "listen: reading the listener itself fails — only its connections "
           "carry data");

    struct pollfd lp = {.fd = lfd, .events = POLLIN};
    tap_ok(poll(&lp, 1, 0) == 0,
           "listen: poll on an idle listener reports nothing pending");

    /* The client's first write connects and queues a request the listener has
     * not accepted yet; accept then hands back the connection that carries it.
     */
    int cfd = open(CLIENT_SOCKET, O_RDWR);
    int wrote = cfd >= 0 && write(cfd, LISTEN_REQ, strlen(LISTEN_REQ)) > 0;

    tap_ok(poll(&lp, 1, 1000) == 1 && (lp.revents & POLLIN),
           "listen: poll wakes the listener on a pending connection");
    int afd = accept(lfd, NULL, NULL);
    tap_ok(wrote && afd >= 0, "listen: accept yields a connection fd");

    struct pollfd ap = {.fd = afd, .events = POLLIN};
    tap_ok(poll(&ap, 1, 1000) == 1 && (ap.revents & POLLIN),
           "listen: poll reports the accepted connection readable");

    int n = afd >= 0 ? (int)read(afd, buf, sizeof(buf) - 1) : -1;
    if (n > 0)
        buf[n] = '\0';
    tap_ok(n > 0 && strcmp(buf, LISTEN_REQ) == 0,
           "listen: the accepted connection reads what the client sent");

    if (afd >= 0)
        write(afd, LISTEN_RES, strlen(LISTEN_RES));
    n = cfd >= 0 ? (int)read(cfd, buf, sizeof(buf) - 1) : -1;
    if (n > 0)
        buf[n] = '\0';
    tap_ok(n > 0 && strcmp(buf, LISTEN_RES) == 0,
           "listen: the server's answer reaches the client (round trip)");

    /* A second client is served alongside the first: two live connections, two
     * fds, no cross-talk. */
    int c2fd = open(CLIENT2_SOCKET, O_RDWR);
    int wrote2 = c2fd >= 0 && write(c2fd, LISTEN_REQ2, strlen(LISTEN_REQ2)) > 0;
    int a2fd = accept(lfd, NULL, NULL);
    tap_ok(wrote2 && a2fd >= 0 && a2fd != afd,
           "listen: a second connection accepts onto an fd of its own");

    n = a2fd >= 0 ? (int)read(a2fd, buf, sizeof(buf) - 1) : -1;
    if (n > 0)
        buf[n] = '\0';
    tap_ok(n > 0 && strcmp(buf, LISTEN_REQ2) == 0,
           "listen: concurrent connections stay isolated");

    /* Closing one connection leaves the other serving. */
    if (afd >= 0)
        close(afd);
    struct pollfd cp = {.fd = cfd, .events = POLLIN};
    tap_ok(poll(&cp, 1, 1000) == 1 && (cp.revents & POLLHUP),
           "listen: poll reports a peer's close as a hangup");
    if (cfd >= 0)
        close(cfd);
    int served = a2fd >= 0 && write(a2fd, LISTEN_RES, strlen(LISTEN_RES)) > 0;
    n = c2fd >= 0 ? (int)read(c2fd, buf, sizeof(buf) - 1) : -1;
    if (n > 0)
        buf[n] = '\0';
    tap_ok(served && n > 0 && strcmp(buf, LISTEN_RES) == 0,
           "listen: closing one connection leaves the other serving");

    /* The first write can still pass, before the peer answers that it is gone. */
    if (c2fd >= 0)
        close(c2fd);
    int failed = 0;
    for (int i = 0; i < 20 && a2fd >= 0 && !failed; i++) {
        failed = write(a2fd, LISTEN_RES, strlen(LISTEN_RES)) < 0;
        usleep(10000);
    }
    tap_ok(failed, "listen: writing to a closed peer fails with an error");

    if (a2fd >= 0)
        close(a2fd);
    close(lfd);
}

/* A bound datagram socket serves without an accept step: it reads a datagram
 * and answers the sender on the socket itself. */
static void dgram_listen_check(void) {
    char buf[64];

    int sfd = open(DGRAM_SOCKET, O_RDWR);
    if (sfd < 0) {
        tap_diag("listen: skipped — no bound datagram socket in this config");
        return;
    }

    int cfd = open(DCLIENT_SOCKET, O_RDWR);
    int sent = cfd >= 0 && write(cfd, LISTEN_REQ, strlen(LISTEN_REQ)) > 0;

    int n = (int)read(sfd, buf, sizeof(buf) - 1);
    if (n > 0)
        buf[n] = '\0';
    tap_ok(sent && n > 0 && strcmp(buf, LISTEN_REQ) == 0,
           "listen: a bound datagram socket reads a datagram with no accept");

    write(sfd, LISTEN_RES, strlen(LISTEN_RES));
    n = cfd >= 0 ? (int)read(cfd, buf, sizeof(buf) - 1) : -1;
    if (n > 0)
        buf[n] = '\0';
    tap_ok(n > 0 && strcmp(buf, LISTEN_RES) == 0,
           "listen: the datagram answer reaches the sender");

    if (cfd >= 0)
        close(cfd);
    close(sfd);
}

/* A `platform` bind mount must confine path resolution to its host directory:
 * an in-bounds file reads back, a symlink pointing outside must not resolve.
 * A missing escape node is not a failure, since the setup needs symlinks. */
static void bind_mount_escape_check(void) {
    /* The /host bind mount is wired only in the Linux selftest config; a build
     * without it (e.g. the NuttX sim) has nothing to confine. */
    int probe = open("/host", O_RDONLY | O_DIRECTORY);
    if (probe < 0) {
        tap_diag("bind mount: skipped — no /host platform mount on this build");
        return;
    }
    close(probe);

    char buf[64];
    int n = read_path(BIND_INSIDE, buf, sizeof(buf));
    tap_ok(n > 0 && strstr(buf, BIND_INSIDE_MARKER) != NULL,
           "bind mount: an in-bounds file reads through the platform mount");

    int fd = open(BIND_ESCAPE, O_RDONLY);
    if (fd >= 0)
        close(fd);
    tap_ok(fd < 0, "bind mount: a symlink escaping the mount root is denied");
}

/* Configure instance `name` with `cfg` and return true if the engine rejected
 * it. Each `cfg` pins a known-good image, so the image loads and the only
 * failure source is the launch config itself. */
static int rejects_config(const char *name, const char *cfg) {
    char path[96], state[96], buf[64];
    if (!create_wapp(name))
        return 0;
    wapp_node(path, sizeof(path), name, "config");
    if (write_path(path, cfg) < 0)
        return 0;
    start_wapp(name);
    wapp_node(state, sizeof(state), name, "state");
    wait_dead(name);
    int n = read_path(state, buf, sizeof(buf));
    return !(n > 0 && (strstr(buf, "running") || strstr(buf, "starting")));
}

/* Per-section launch-config validation must fail loudly: a path on a device
 * driver or socket, a mount under a reserved namespace, and a malformed socket
 * address are each rejected at install, not left half-configured. */
static void launch_config_validation_check(void) {
    static const struct {
        const char *name, *cfg;
    } bad[] = {
        {"m_dev", "{\"image\":\"looper\",\"mounts\":[{\"name\":\"config\","
                  "\"path\":\"/dev/x\",\"options\":\"y\"}]}"},
        {"m_net", "{\"image\":\"looper\",\"mounts\":[{\"name\":\"config\","
                  "\"path\":\"/net/x\",\"options\":\"y\"}]}"},
        {"m_proc", "{\"image\":\"looper\",\"mounts\":[{\"name\":\"config\","
                   "\"path\":\"/proc/x\",\"options\":\"y\"}]}"},
        {"d_path", "{\"image\":\"looper\",\"drivers\":[{\"name\":\"null\","
                   "\"path\":\"/x\"}]}"},
        {"s_path",
         "{\"image\":\"looper\",\"sockets\":[{\"name\":\"s\",\"path\":\"/net/"
         "x\",\"address\":\"tcp://localhost:9999\"}]}"},
        {"s_addr", "{\"image\":\"looper\",\"sockets\":[{\"name\":\"s\","
                   "\"address\":\"bogus\"}]}"},
        {"m_psrc", "{\"image\":\"looper\",\"mounts\":[{\"name\":\"platform\","
                   "\"path\":\"/p\",\"options\":\"src=\"}]}"},
        {"m_popt", "{\"image\":\"looper\",\"mounts\":[{\"name\":\"platform\","
                   "\"path\":\"/p\",\"options\":\"bogus\"}]}"},
        {"m_vnam", "{\"image\":\"looper\",\"mounts\":[{\"name\":\"volume\","
                   "\"path\":\"/d\",\"options\":\"name=../escape\"}]}"},
        {"m_vopt", "{\"image\":\"looper\",\"mounts\":[{\"name\":\"volume\","
                   "\"path\":\"/d\",\"options\":\"bogus\"}]}"},
    };
    char buf[80], desc[96];
    int all = 1;

    for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
        int rejected = rejects_config(bad[i].name, bad[i].cfg);
        snprintf(desc, sizeof(desc), "launch-config reject %s: %s", bad[i].name,
                 rejected ? "ok" : "ACCEPTED");
        tap_diag(desc);
        if (!rejected)
            all = 0;
        delete_wapp(bad[i].name);
    }
    tap_ok(all, "launch config: malformed drivers/mounts/sockets are rejected "
                "at install");

    /* A run budget out of range or not an integer is refused when the config
     * is written, before any start. */
    static const char *const badBurst[] = {
        "{\"image\":\"looper\",\"burstMs\":50}",
        "{\"image\":\"looper\",\"burstMs\":99999999}",
        "{\"image\":\"looper\",\"burstMs\":\"1000\"}",
    };
    int refused = 1;

    for (unsigned i = 0; i < sizeof(badBurst) / sizeof(*badBurst); i++) {
        char node[96];
        wapp_node(node, sizeof(node), "burstbad", "config");
        refused &= create_wapp("burstbad") && write_path(node, badBurst[i]) < 0;
        delete_wapp("burstbad");
    }
    tap_ok(refused, "launch config: a burstMs out of range is refused");

    /* A valid config mount on a launched wapp must still come up. */
    int ok =
        create_wapp("cfgok") &&
        write_path("/dev/wanted/wapps/cfgok/config",
                   "{\"image\":\"looper\",\"mounts\":[{\"name\":\"config\","
                   "\"path\":\"/etc/cfg\",\"options\":\"z\"}]}") >= 0 &&
        start_wapp("cfgok") && wait_state("/dev/wanted/wapps/cfgok/state", 1);
    tap_ok(ok, "launch config: a valid config mount launches the wapp");
    if (ok) {
        write_path("/dev/wanted/wapps/cfgok/ctl", "stop");
        wait_state("/dev/wanted/wapps/cfgok/state", 0);
    }
    delete_wapp("cfgok");

    tap_ok(read_path(SUPERVISOR_STATE, buf, sizeof(buf)) > 0 &&
               strstr(buf, "running") != NULL,
           "launch config: supervisor survives the rejected configs");
}

/* An engine-managed `volume` is a writable, persistent, named store that
 * survives a wapp restart. Running volcheck twice as the same instance proves
 * the first run's write persists, and the payload reads back byte for byte. */
static void volume_check(void) {
    char buf[160];

    int r1 = create_wapp(VOLCHECK) &&
             write_path(VOLCHECK_CFG, VOLCHECK_CFG_BODY) >= 0 &&
             start_wapp(VOLCHECK) && wait_dead(VOLCHECK);
    int wrote = r1 && read_path(VOLCHECK_LOG, buf, sizeof(buf)) > 0 &&
                strstr(buf, "vol-wrote") != NULL;
    tap_ok(
        wrote,
        "volume: a fresh volume mounts writable and the wapp writes its state");

    /* The launch config is consumed on start, so re-arm it before relaunching
     * the same instance. The store is named by the instance, not the config,
     * so a delete + recreate of the same name still reaches the same volume. */
    delete_wapp(VOLCHECK);
    int r2 = create_wapp(VOLCHECK) &&
             write_path(VOLCHECK_CFG, VOLCHECK_CFG_BODY) >= 0 &&
             start_wapp(VOLCHECK) && wait_dead(VOLCHECK);
    int n = r2 ? read_path(VOLCHECK_LOG, buf, sizeof(buf)) : -1;

    tap_ok(n > 0 && strstr(buf, "vol-open") != NULL,
           "volume: state persists across a wapp restart (marker re-opens)");

    tap_ok(n > 0 && strstr(buf, "vol-read:" VOLCHECK_PAYLOAD) != NULL,
           "volume: the persisted bytes read back through the preopen");

    delete_wapp(VOLCHECK);
}

/* A shared volume crosses the wapp isolation boundary by design: two instances
 * naming the same `shared` volume see one store. The producer writes a marker,
 * the consumer re-opens it, and the payload is read back byte for byte. */
static void shared_volume_check(void) {
    char buf[160];

    int p = create_wapp(VPROD) && write_path(VPROD_CFG, SHARED_CFG_BODY) >= 0 &&
            start_wapp(VPROD) && wait_dead(VPROD);
    int wrote = p && read_path(VPROD_LOG, buf, sizeof(buf)) > 0 &&
                strstr(buf, "vol-wrote") != NULL;
    tap_ok(wrote, "shared volume: a producer writes to a fresh shared volume");
    delete_wapp(VPROD);

    /* A different instance names the same shared volume and must see the marker
     * the producer wrote — the store crossed the wapp boundary. */
    int c = create_wapp(VCONS) && write_path(VCONS_CFG, SHARED_CFG_BODY) >= 0 &&
            start_wapp(VCONS) && wait_dead(VCONS);
    int n = c ? read_path(VCONS_LOG, buf, sizeof(buf)) : -1;

    tap_ok(n > 0 && strstr(buf, "vol-open") != NULL,
           "shared volume: a second wapp reaches the producer's store "
           "(cross-wapp share)");

    tap_ok(n > 0 && strstr(buf, "vol-read:" VOLCHECK_PAYLOAD) != NULL,
           "shared volume: the shared bytes read back through the preopen");

    delete_wapp(VCONS);
}

/* Private and shared namespaces must never alias: a `name=iso` private volume
 * and a `name=iso` shared volume are different stores. The private instance
 * must see a fresh store; the shared marker there would be a leak. */
static void volume_isolation_check(void) {
    char buf[160];

    int s = create_wapp(ISO_SHARE) &&
            write_path(ISO_SHARE_CFG, ISO_SHARE_CFG_BODY) >= 0 &&
            start_wapp(ISO_SHARE) && wait_dead(ISO_SHARE);
    int shared_wrote = s && read_path(ISO_SHARE_LOG, buf, sizeof(buf)) > 0 &&
                       strstr(buf, "vol-wrote") != NULL;
    delete_wapp(ISO_SHARE);

    int p = create_wapp(ISO_PRIV) &&
            write_path(ISO_PRIV_CFG, ISO_PRIV_CFG_BODY) >= 0 &&
            start_wapp(ISO_PRIV) && wait_dead(ISO_PRIV);
    int priv_fresh = p && read_path(ISO_PRIV_LOG, buf, sizeof(buf)) > 0 &&
                     strstr(buf, "vol-wrote") != NULL &&
                     strstr(buf, "vol-open") == NULL;

    tap_ok(shared_wrote && priv_fresh, "volume: a private volume never aliases "
                                       "a shared volume of the same name");

    delete_wapp(ISO_PRIV);
}

/* `ro` is orthogonal to `shared`: a read-only shared volume is provisioned by
 * the engine but denies the wapp every write. vroro tries to create a marker on
 * a fresh ro shared store and is refused, reporting "vol-fail". */
static void volume_readonly_check(void) {
    char buf[160];

    int r = create_wapp(VRORO) && write_path(VRORO_CFG, VRORO_CFG_BODY) >= 0 &&
            start_wapp(VRORO) && wait_dead(VRORO);
    int denied = r && read_path(VRORO_LOG, buf, sizeof(buf)) > 0 &&
                 strstr(buf, "vol-fail") != NULL &&
                 strstr(buf, "vol-wrote") == NULL;
    tap_ok(denied, "volume: a read-only shared volume denies writes");

    delete_wapp(VRORO);
}

/* Multiple readers on one pipe. A named pipe is a single consume-once ring, so
 * with two readers blocked and one payload written, exactly one receives it and
 * the other reaches EOF: multi-reader attach is safe, each byte once. */
#define MREAD_A "mreadA"
#define MREAD_B "mreadB"
#define MREAD_A_LOG LOG_MOUNT "/" MREAD_A
#define MREAD_B_LOG LOG_MOUNT "/" MREAD_B
#define DUPLEX_CHAN "/dev/pipe/duplex"
static void multi_reader_pipe_check(void) {
    char buf[128];

    create_wapp(MREAD_A);
    create_wapp(MREAD_B);
    write_path("/dev/wanted/wapps/" MREAD_A "/config", READER_CFG_BODY);
    write_path("/dev/wanted/wapps/" MREAD_B "/config", READER_CFG_BODY);
    start_wapp(MREAD_A);
    start_wapp(MREAD_B);

    /* Both readers must be attached (blocked in their read) before the writer
     * closes, so the delivery is deterministic: one drains the payload, the
     * other sees the closed writer and gets EOF. */
    wait_state("/dev/wanted/wapps/" MREAD_A "/state", 1);
    wait_state("/dev/wanted/wapps/" MREAD_B "/state", 1);

    /* The supervisor is the single writer: one payload into the shared ring. */
    write_path(DUPLEX_CHAN, DUPLEX_PAYLOAD);

    wait_dead(MREAD_A);
    wait_dead(MREAD_B);

    int got_a = read_path(MREAD_A_LOG, buf, sizeof(buf)) > 0 &&
                strstr(buf, DUPLEX_PAYLOAD) != NULL;
    int got_b = read_path(MREAD_B_LOG, buf, sizeof(buf)) > 0 &&
                strstr(buf, DUPLEX_PAYLOAD) != NULL;
    tap_ok(got_a != got_b, "pipe: two readers on one pipe — payload reaches "
                           "exactly one (consume-once)");

    delete_wapp(MREAD_A);
    delete_wapp(MREAD_B);
}

/* True when /proc/wanted lists `name` among the resolvable drivers. */
static int has_driver(const char *name) {
    static char buf[1024]; /* off the 4 KiB wapp stack */
    if (read_path("/proc/wanted", buf, sizeof(buf)) <= 0)
        return 0;

    /* The newline keeps "max_drivers:" from matching. */
    char *line = strstr(buf, "\ndrivers:\t");
    if (line == NULL)
        return 0;
    line += strlen("\ndrivers:\t");
    char *end = strchr(line, '\n');
    if (end != NULL)
        *end = '\0';

    size_t len = strlen(name);
    for (char *t = line; *t != '\0';) {
        char *sp = strchr(t, ' ');
        size_t tl = sp != NULL ? (size_t)(sp - t) : strlen(t);
        if (tl == len && strncmp(t, name, len) == 0)
            return 1;
        if (sp == NULL)
            break;
        t = sp + 1;
    }
    return 0;
}

/* A platform with no crypto backing refuses the grant before the wapp runs.
 * The cryptocheck wapp covers the platforms that have one. */
#define CRYPTO_ENOSYS "38" /* the host's errno, not WASI's */

static void crypto_refusal_check(void) {
    static char buf[1024]; /* off the 4 KiB wapp stack */

    if (!has_driver("crypto") ||
        read_path("/proc/wanted", buf, sizeof(buf)) <= 0 ||
        strstr(buf, "platform:\tnuttx") == NULL) {
        tap_diag("crypto: skipped — no driver, or a platform that backs it");
        return;
    }
    launch_with("cryptono", "{\"image\":\"looper\",\"drivers\":[{\"name\":"
                            "\"crypto\",\"options\":\"ops=chacha20\"}]}");
    wait_dead("cryptono");
    int n = read_path("/proc/wapps/cryptono/launch_error", buf, sizeof(buf));
    tap_ok(n > 0 && strncmp(buf, CRYPTO_ENOSYS, 2) == 0,
           "crypto: a grant with no backing is refused with ENOSYS");
    delete_wapp("cryptono");
}

/* The supervisor serves an object on wbus and answers a call from a granted
 * wapp. A wapp holding a narrower grant is refused, and one with no grant has
 * no /dev/wbus at all. */
#define WB_CALLER "wbcaller"
#define WB_DENIED "wbdenied"
#define WB_PROBE "wbprobe"
#define WB_DRIVER(options) ",\"drivers\":[{\"name\":\"wbus\",\"options\":\"" options "\"}]"

static int wb_send(int fd, uint8_t type, const char *object, uint32_t id,
                   const char *payload) {
    uint8_t buf[WBUS_HEADER_SIZE + 8];
    wbus_header_t h;
    size_t len = payload != NULL ? strlen(payload) : 0;

    memset(&h, 0, sizeof(h));
    h.version = WBUS_VERSION;
    h.type = type;
    h.len = (uint16_t)len;
    h.id = id;
    strncpy(h.object, object, WBUS_NAME_MAX);
    memcpy(buf, &h, sizeof(h));
    if (len > 0)
        memcpy(buf + WBUS_HEADER_SIZE, payload, len);
    return (int)write(fd, buf, WBUS_HEADER_SIZE + len);
}

static int wb_run(const char *name, const char *role, const char *grant) {
    char cfg[320], path[64];
    snprintf(cfg, sizeof(cfg),
             "{\"image\":\"wbuscheck\",\"console\":{\"in\":{\"name\":\"null\"},"
             "\"out\":{\"name\":\"log\"},\"err\":{\"name\":\"log\"}},"
             "\"envs\":[\"ROLE=%s\"]%s}",
             role, grant);
    snprintf(path, sizeof(path), "/dev/wanted/wapps/%s/config", name);
    return create_wapp(name) && write_path(path, cfg) >= 0 && start_wapp(name);
}

static void wbus_check(void) {
    static uint8_t buf[WBUS_HEADER_SIZE + 8];
    wbus_header_t h;
    struct pollfd p;

    if (!has_driver("wbus")) {
        tap_diag("wbus: skipped — engine built without the wbus driver");
        return;
    }
    int fd = open(WBUS_MSG_PATH, O_RDWR);
    tap_ok(fd >= 0 && wb_send(fd, WBUS_SERVE, WBUS_SUPERVISOR, 0, NULL) > 0,
           "wbus: the supervisor serves its object");

    int ok = wb_run(WB_CALLER, "caller",
                    WB_DRIVER("call=supervisor.ping"));
    /* poll sleeps on the engine's ready event until the call arrives. */
    p.fd = fd;
    p.events = POLLIN;
    int ready = poll(&p, 1, 5000) == 1;
    int n = ready ? (int)read(fd, buf, sizeof(buf)) : -1;
    memset(&h, 0, sizeof(h));
    if (n >= WBUS_HEADER_SIZE)
        memcpy(&h, buf, sizeof(h));
    tap_ok(ok && n == WBUS_HEADER_SIZE + 4 && h.type == WBUS_CALL &&
               strncmp(h.member, "ping", WBUS_NAME_SIZE) == 0 &&
               strncmp(h.peer, WB_CALLER, WBUS_NAME_SIZE) == 0 &&
               memcmp(buf + WBUS_HEADER_SIZE, "ping", 4) == 0,
           "wbus: a call arrives stamped with the caller's name");
    tap_ok(n > 0 && wb_send(fd, WBUS_REPLY, "", h.id, "pong") > 0,
           "wbus: the supervisor answers it");
    wait_dead(WB_CALLER);
    tap_ok(pg_exit_is(PG_EXIT(WB_CALLER), "0"),
           "wbus: the caller got its own id back, with the supervisor as peer");
    delete_wapp(WB_CALLER);

    ok = wb_run(WB_DENIED, "denied", WB_DRIVER("call=supervisor.ping"));
    wait_dead(WB_DENIED);
    tap_ok(ok && pg_exit_is(PG_EXIT(WB_DENIED), "0"),
           "wbus: a call, a subscription or a serve outside the grant is "
           "refused");
    delete_wapp(WB_DENIED);

    ok = wb_run(WB_PROBE, "probe", "");
    wait_dead(WB_PROBE);
    tap_ok(ok && pg_exit_is(PG_EXIT(WB_PROBE), "0"),
           "wbus: a wapp with no grant has no /dev/wbus");
    delete_wapp(WB_PROBE);

    if (fd >= 0)
        close(fd);
}

/* One wapp draws and flushes; another, launched first and blocked in poll() on
 * damage and a socket, wakes on the flush and reads the flushed pixels. */
static void fb_check(void) {
    static char buf[512]; /* off the 4 KiB wapp stack */

    if (!has_driver("fb")) {
        tap_diag("fb: skipped — engine built without the fb driver");
        return;
    }

    create_wapp(FB_WATCH);
    create_wapp(FB_DRAW);
    int cfg = write_path("/dev/wanted/wapps/" FB_WATCH "/config",
                         FB_WATCH_CFG_BODY) >= 0 &&
              write_path("/dev/wanted/wapps/" FB_DRAW "/config",
                         FB_DRAW_CFG_BODY) >= 0;
    int up = cfg && start_wapp(FB_WATCH) &&
             wait_state("/dev/wanted/wapps/" FB_WATCH "/state", 1);
    int drew = up && start_wapp(FB_DRAW);
    wait_dead(FB_DRAW);
    wait_dead(FB_WATCH);

    int got = read_path(FB_WATCH_LOG, buf, sizeof(buf)) > 0;
    tap_ok(drew && got && strstr(buf, "fb-done") != NULL,
           "fb: the writer and the observer both ran to completion");
    tap_ok(got && strstr(buf, "fb-poll:woke-on-flush") != NULL,
           "fb: poll on damage and a socket wakes on a flush, and not before");
    tap_ok(got && strstr(buf, "fb-damage:rectangle") != NULL &&
               strstr(buf, "fb-damage:drained") != NULL,
           "fb: damage reports exactly the flushed rectangle");
    tap_ok(got && strstr(buf, "fb-data:pattern") != NULL,
           "fb: the observer reads the flushed pixels from data");
    tap_ok(got && strstr(buf, "fb-data:unflushed-hidden") != NULL,
           "fb: pixels the writer never flushed stay hidden from the observer");
    tap_ok(got && strstr(buf, "fb-ctl:denied") != NULL &&
               strstr(buf, "fb-write:denied") != NULL,
           "fb: an observer can neither flush nor draw");

    delete_wapp(FB_WATCH);
    delete_wapp(FB_DRAW);
}

/* A drawer submits two layers and commits; an observer of the same screen
 * wakes on the frame's damage and reads the rendered pixels. */
static void graph_check(void) {
    static char watch[512]; /* off the 4 KiB wapp stack */
    static char draw[512];

    if (!has_driver("fb") || !has_driver("graph")) {
        tap_diag("graph: skipped — engine built without the graph driver");
        return;
    }

    create_wapp(GR_WATCH);
    create_wapp(GR_DRAW);
    int cfg = write_path("/dev/wanted/wapps/" GR_WATCH "/config",
                         GR_WATCH_CFG_BODY) >= 0 &&
              write_path("/dev/wanted/wapps/" GR_DRAW "/config",
                         GR_DRAW_CFG_BODY) >= 0;
    int up = cfg && start_wapp(GR_WATCH) &&
             wait_state("/dev/wanted/wapps/" GR_WATCH "/state", 1);
    int drew = up && start_wapp(GR_DRAW);
    wait_dead(GR_DRAW);
    wait_dead(GR_WATCH);

    int w = read_path(GR_WATCH_LOG, watch, sizeof(watch)) > 0;
    int d = read_path(GR_DRAW_LOG, draw, sizeof(draw)) > 0;
    tap_ok(drew && w && d && strstr(draw, "graph-draw:done") != NULL &&
               strstr(watch, "graph-done") != NULL,
           "graph: the drawer and the observer both ran to completion");
    tap_ok(d && strstr(draw, "graph-staged") != NULL &&
               strstr(draw, "graph-committed") != NULL,
           "graph: two layers stage and commit through the nodes");
    tap_ok(d && strstr(draw, "graph-bad:einval") != NULL &&
               strstr(draw, "graph-big:enospc") != NULL,
           "graph: a malformed list is EINVAL and an oversized one ENOSPC");
    tap_ok(d && strstr(draw, "graph-xform:readback") != NULL,
           "graph: a staged transform reads back in the written format");
    tap_ok(w && strstr(watch, "graph-damage:records") != NULL,
           "graph: the observer receives damage records from the frames");
    tap_ok(w && strstr(watch, "graph-pixels:ok") != NULL,
           "graph: the observer reads the committed picture, transform "
           "included");
    tap_ok(d && strstr(draw, "graph-stats:frames") != NULL,
           "graph: stats count rendered frames");

    delete_wapp(GR_WATCH);
    delete_wapp(GR_DRAW);
}

/* An owner launched first, blocked in poll() on events and a socket, wakes on
 * the batch an injector queues, and reads it back byte for byte. A third wapp
 * parked in a read on an idle device ends promptly on a stop. */
static void input_check(void) {
    static char buf[512]; /* off the 4 KiB wapp stack */
    char state[96], blk[96];

    if (!has_driver("input")) {
        tap_diag("input: skipped — engine built without the input driver");
        return;
    }

    create_wapp(IN_OWN);
    create_wapp(IN_INJ);
    int cfg = write_path("/dev/wanted/wapps/" IN_OWN "/config",
                         IN_OWN_CFG_BODY) >= 0 &&
              write_path("/dev/wanted/wapps/" IN_INJ "/config",
                         IN_INJ_CFG_BODY) >= 0;
    int up = cfg && start_wapp(IN_OWN) &&
             wait_state("/dev/wanted/wapps/" IN_OWN "/state", 1);
    int injected = up && start_wapp(IN_INJ);
    wait_dead(IN_INJ);
    wait_dead(IN_OWN);

    int got = read_path(IN_OWN_LOG, buf, sizeof(buf)) > 0;
    tap_ok(injected && got && strstr(buf, "input-done") != NULL,
           "input: the owner and the injector both ran to completion");
    tap_ok(got && strstr(buf, "input-info:ok") != NULL,
           "input: info reports the declared types and keymap");
    tap_ok(got && strstr(buf, "input-poll:woke-on-inject") != NULL,
           "input: poll on events and a socket wakes on an injected record, "
           "and not before");
    tap_ok(got && strstr(buf, "input-records:ordered") != NULL &&
               strstr(buf, "input-events:drained") != NULL,
           "input: the injected batch arrives in order and nothing is left");
    tap_ok(got && strstr(buf, "input-inject:denied") != NULL,
           "input: an owner has no inject node");
    delete_wapp(IN_OWN);

    /* The injector's own log is on the same mount. */
    static char injlog[128];
    int injgot = read_path(LOG_MOUNT "/" IN_INJ, injlog, sizeof(injlog)) > 0;
    tap_ok(injgot && strstr(injlog, "input-events:denied") != NULL &&
               strstr(injlog, "input-injected") != NULL,
           "input: an inject grant writes records and has no events node");
    delete_wapp(IN_INJ);

    create_wapp(IN_BLK);
    wapp_node(state, sizeof(state), IN_BLK, "state");
    wapp_node(blk, sizeof(blk), IN_BLK, "config");
    int blocked = write_path(blk, IN_BLK_CFG_BODY) >= 0 && start_wapp(IN_BLK) &&
                  wait_state(state, 1);
    stop_wapp(IN_BLK);
    int prompt = 0;
    for (int i = 0; i < 2 && !prompt; i++) {
        sleep(1);
        prompt = read_path(state, buf, sizeof(buf)) > 0 &&
                 !strstr(buf, "running") && !strstr(buf, "starting");
    }
    if (!prompt)
        wait_dead(IN_BLK); /* bound a stuck slot so the suite goes on */
    int parked = read_path(IN_BLK_LOG, buf, sizeof(buf)) > 0 &&
                 strstr(buf, "input-blocked") != NULL;
    tap_ok(blocked && parked && prompt,
           "input: a stop ends a wapp blocked on events promptly");
    delete_wapp(IN_BLK);
}

int main(void) {
    /* Phases run in order, each announced with a current/total counter before
     * it runs, so a long mostly-sleeping check is visibly progressing. The
     * table is the single source for both the order and the total. */
    static const struct {
        const char *name;
        void (*run)(void);
    } phases[] = {
        {"positive_checks", positive_checks},
        {"wasi_io_checks", wasi_io_checks},
        {"wasi_fs_checks", wasi_fs_checks},
        {"mounts_check", mounts_check},
        {"bind_mount_escape_check", bind_mount_escape_check},
        {"listen_check", listen_check},
        {"dgram_listen_check", dgram_listen_check},
        {"random_check", random_check},
        {"ota_check", ota_check},
        {"fb_check", fb_check},
        {"graph_check", graph_check},
        {"input_check", input_check},
        {"pipe_duplex_check", pipe_duplex_check},
        {"pipe_grant_check", pipe_grant_check},
        {"pipe_runtime_check", pipe_runtime_check},
        {"multi_reader_pipe_check", multi_reader_pipe_check},
        {"wbus_check", wbus_check},
        {"crypto_refusal_check", crypto_refusal_check},
        {"robustness_checks", robustness_checks},
        {"containment_checks", containment_checks},
        {"memcap_checks", memcap_checks},
        {"cpuhog_check", cpuhog_check},
        {"watchdog_checks", watchdog_checks},
        {"console_checks", console_checks},
        {"argenv_check", argenv_check},
        {"observer_check", observer_check},
        {"console_pipe_check", console_pipe_check},
        {"lifecycle_checks", lifecycle_checks},
        {"blocker_check", blocker_check},
        {"ioblock_check", ioblock_check},
        {"edge_checks", edge_checks},
        {"sandbox_check", sandbox_check},
        {"resource_check", resource_check},
        {"malformed_check", malformed_check},
        {"crashloop_check", crashloop_check},
        {"launch_config_validation_check", launch_config_validation_check},
        {"volume_check", volume_check},
        {"shared_volume_check", shared_volume_check},
        {"volume_isolation_check", volume_isolation_check},
        {"volume_readonly_check", volume_readonly_check},
    };
    const int total = (int)(sizeof(phases) / sizeof(phases[0]));

    printf("# WANTED engine selftest\n");
    fflush(stdout);

    for (int i = 0; i < total; i++) {
        char label[64];
        snprintf(label, sizeof(label), "phase %d/%d: %s", i + 1, total,
                 phases[i].name);
        tap_diag(label);
        phases[i].run();
    }
    return tap_plan();
}
