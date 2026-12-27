---
title: "Wapp Authoring"
date: 2026-06-09T20:00:00+01:00
weight: 30
toc: true
description: "Writing a wapp: package layout, image identity, the WASI ABI, filesystem and IPC, and building the image."
---

A wapp is a WebAssembly module (`app.wasm`) packaged into a TAR image. It runs in its own WASM linear memory and reaches the outside world **only** through the VFS the engine grants it — there is no ambient host access. This page is the reference for authoring one. See [Architecture](architecture.md) for the runtime model and [VFS Reference](vfs-reference.md) for the exhaustive path list.

The `hello` sample is the running example throughout:

```c
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

int main(void) {
    const char *msg = "hello-wapp: alive\n";
    write(STDOUT_FILENO, msg, strlen(msg));
    return 0;
}
```

## Package layout

A wapp image is a POSIX **ustar** TAR. The engine's TarFS mounts it read-only as the wapp's root filesystem (`/`), and the loader looks for the entrypoint by exact name at the archive root:

```
hello@0.0.1-1.wapp           # the TAR (registry filename: <name>@<version>-<package>.wapp)
├── app.wasm                 # required — the compiled module (the only mandatory member)
└── assets/logo.png          # optional — any data files become the read-only rootfs
```

- **`app.wasm`** is the only mandatory entry; it is always named `app.wasm` *inside* the package regardless of its source filename. An image is just code plus optional data.
- Every other entry appears to the wapp at its archived path. An asset at `assets/logo.png` is readable as `/assets/logo.png`.
- The root is **read-only** (`EROFS` on write). Writable storage is a [preopen](#preopens), not a packaged file.
- Multiple stacked layers merge newest-over-oldest, with `.wh.<name>` whiteouts and `.wh..wh..opq` opaque directories; see [VFS Reference → TarFS](vfs-reference.md#--tarfs-application-space). A single-layer image — one TAR — is the common case.

## Image identity

A wapp image has **no embedded metadata** — its identity is the registry filename. Installing the TAR as `registry/<name>@<version>-<package>.wapp` is what gives the image its name and version; the loader reads both back from the registry entry, and the `/proc/wapps/<name>/` status nodes (`image`, `version`, …) report them. A missing or unreadable `app.wasm` rejects the image at load.

**Instance identity is separate from image identity.** A running wapp is an *instance*, created by `create <instance>` on the control plane; the *image* it runs is named by the instance's launch config (`"image": "<name>"`, defaulting to the instance name) or by an explicit `start <image>`. One image can therefore run as N independent instances — the engine reports each under its instance name and records the image it runs on the per-instance `image` node. See [Control Plane Reference](control-plane-reference.md).

## The WASI ABI

Wapps target **`wasm32-wasi`** and link against WASI `snapshot_preview1`. The engine implements the bridge itself — it does not embed WAMR's libc-wasi — and registers the host functions below. Every `snapshot_preview1` function is registered.

| Host function | Status | Notes |
|---------------|--------|-------|
| `fd_read`, `fd_write`, `fd_close`, `fd_seek` | full | Core I/O, routed through the VFS. |
| `fd_pread`, `fd_pwrite` | full | Transfer at an offset without moving the fd's own offset. `ESPIPE` on an fd that cannot seek (a pipe, a socket, stdio). `fd_pwrite` on an `O_APPEND` fd appends. |
| `fd_readdir` | full | Directory enumeration on preopens. |
| `path_open` | full | Opens any VFS path the wapp is granted. |
| `path_create_directory`, `path_rename`, `path_unlink_file` | full on preopens | Mutating paths require a writable [preopen](#preopens); the TARFS root returns `EROFS`. |
| `fd_prestat_get`, `fd_prestat_dir_name` | full | Preopen discovery (how libc finds your mounted dirs). The root `/` always has the lowest preopen fd: some wasi-libc toolchains resolve an absolute path against the lowest preopen without checking its name, and a mount there would take every absolute open, such as a `/dev/...` grant. |
| `fd_filestat_get`, `path_filestat_get`, `fd_fdstat_get` | partial | Basic type/size/flags; not every POSIX stat field is populated. |
| `fd_fdstat_set_flags` | partial | `fcntl(F_SETFL)` changes `O_NONBLOCK` and `O_APPEND` on an open fd; the sync flags stay as opened (`ENOTSUP`). The host console's stdio is shared by the engine, so its mode is fixed (`ENOTSUP`); wait on it with `poll()`. |
| `fd_tell` | full | The fd's offset; `ESPIPE` on an fd that cannot seek. |
| `fd_renumber` | partial | Moves one descriptor onto another, closing the target. A console slot or a preopen answers `ENOTSUP`. |
| `fd_filestat_set_size`, `fd_allocate` | partial | `ftruncate` and `posix_fallocate` on host files (`platform` and `volume` mounts). TarFS answers `EROFS`; any other node `EINVAL` (`fd_allocate`: `ENODEV`). `fd_allocate` grows the file and reserves no storage. |
| `fd_advise` | no-op | Checks the fd and the advice value, then succeeds. |
| `path_readlink` | partial | No VFS path is a symlink: `EINVAL` for a path that exists, the lookup error otherwise. |
| `sched_yield` | full | Hands the CPU to another ready thread. |
| `path_link`, `path_symlink` | refused | `EPERM`: the VFS has no links, as on a filesystem without them. |
| `fd_filestat_set_times`, `path_filestat_set_times` | refused | `EPERM`: no VFS node stores times that can be set. |
| `fd_fdstat_set_rights`, `proc_raise` | refused | `ENOTSUP`: rights are fixed by the preopen grant, and wapps have no signals. |
| `clock_time_get`, `clock_res_get` | full | Backed by the platform clock. |
| `random_get` | full | Backed by the platform RNG: the kernel random device on Linux and NuttX, and on ESP-IDF a ChaCha20 generator seeded from the hardware RNG at boot, with the ADC entropy source on. On ESP-IDF it returns `EIO` when the seed failed. |
| `args_get`, `args_sizes_get` | full | `argv[0]` is the wapp name; `argv[1..]` come from the launch config's `args[]`. |
| `environ_get`, `environ_sizes_get` | full | The environment is the launch config's `envs[]` (POSIX `KEY=VALUE` entries). |
| `poll_oneoff` | full | Any mix of clock, `fd_read` and `fd_write` subscriptions; relative and absolute clocks. A subscription on a bad fd fires with its error. A closed peer fires `fd_read` with the hangup flag. `nbytes` reports the bytes readable where the driver knows them, else 0. |
| `fd_sync`, `fd_datasync` | full | Flush to storage: host files are `fsync`ed; other nodes have nothing to flush and succeed. |
| `proc_exit` | full | Terminates the wapp with the given exit code. |
| `sock_accept`, `sock_recv`, `sock_send`, `sock_shutdown` | full | Sockets are reached through `/net/` and need a `sockets[]` grant; availability follows the platform (the NuttX sim is built without a network stack). See [VFS Reference → /net/](vfs-reference.md#net--network-namespace). |

Practical consequences for a wapp author:

- **Environment variables and argv come from the launch config.** A wapp's `argv` and `environ` are set from the `args[]` and `envs[]` arrays in its launch config (`getenv`/`argc` work normally). `argv[0]` is always the wapp name. The `hello` sample selects its behaviour from a `ROLE` env var passed this way. See [Control Plane Reference → Launch-config schema](control-plane-reference.md). Larger or writable configuration still belongs in a packaged file or a [preopen](#preopens).
- **`poll()` waits on several descriptors at once.** wasi-libc's `poll()` becomes `poll_oneoff`, so an event loop can wait on a socket, a pipe and a timeout in one call. Zig's `std.posix.poll` needs libc (`-lc`) on WASI; without it, call `std.os.wasi.poll_oneoff`. A `poll` whose descriptors are all pipes, console pipes or files sleeps until a pipe changes, its timeout passes or the wapp is stopped, and costs no CPU meanwhile. A `poll` that also waits on a socket, an input device, a UART or another driver's descriptor rechecks every 1 ms, which is one scheduler tick (10 ms) on ESP-IDF.
- **Every `snapshot_preview1` function is registered.** A function the engine cannot honour answers `EPERM` or `ENOTSUP` (rows marked *refused*); no import is left unlinked.
- **A sleep shorter than the platform's scheduler tick may not yield.** A poll loop that sleeps 2 ms between passes runs on a 10 ms-tick FreeRTOS target as a busy wait: the sleep returns without ever handing the CPU over, the idle task never runs, and the task watchdog fires. Sleep for at least one tick (10 ms on ESP-IDF) in any loop that polls a descriptor.
- **`stdout`/`stderr` are not files you open.** Writing to fd 1/2 reaches a console only if the launch config gives the wapp one; see [Filesystem access](#filesystem-access) and [Control Plane Reference](control-plane-reference.md).
- **Heavy primitives can be offloaded to the engine.** A wapp granted the `sha256`, `ed25519`, or `inflate` driver computes digests, verifies signatures, or gunzips through plain `open`/`write`/`read` on the device node — the algorithm's code, tables, and buffers live in engine memory, not in the wapp's linear memory. See [VFS Reference → Config-mounted drivers](vfs-reference.md#config-mounted-drivers).

## Filesystem access

What a wapp sees under `/` is assembled by the VFS router from three sources:

1. **TarFS root (`/`)** — the read-only contents of the image (above). Your `app.wasm` and any packaged data files.
2. **Preopens** — host directories bound into the namespace as read-write storage. See below.
3. **Device, network, and process namespaces** — `/dev/`, `/net/`, `/proc/`, overlaid by the router. The full path list is the [VFS Reference](vfs-reference.md).

Five `/dev/` entries are always present (`/dev/null`, `/dev/pipe/<name>`, and the `stdin`/`stdout`/`stderr` stubs); the names `/dev/pipe` reaches depend on the launch config's `pipe` grant. Everything else — a console, a `platform` mount, a socket at `/net/...`, the `/dev/wanted` control plane — is granted only when the launch config asks for it.

## Inter-wapp IPC

`/dev/pipe/<name>` is a process-wide named pipe: a pipe one wapp opens is visible to another, making it a wapp-to-wapp channel. A wapp reaches the names its launch config's `pipe` grant lists, for example `{"name": "pipe", "options": "read=smoke"}`; a wapp with no grant reaches no name. A name is 1 to 31 characters of `[A-Za-z0-9._-]`.

```c
/* writer */
int fd = open("/dev/pipe/smoke", O_WRONLY);
write(fd, "inter-wapp-pipe-ok", 18);
close(fd);                              /* close signals EOF to the reader */
```

```c
/* reader */
int fd = open("/dev/pipe/smoke", O_RDONLY);
char buf[64];
int n = read(fd, buf, sizeof buf);      /* blocks until the writer produces data */
close(fd);
```

Semantics to design around:

- **Ring buffer of 4096 bytes**; up to 8 named pipes exist concurrently.
- **Reads block by default.** With no data buffered and a writer attached (or none seen yet), a read sleeps and retries up to a bounded safety cap. Open with `O_NONBLOCK` to get `EAGAIN` instead.
- **A name outside the grant** returns `ENOENT`; a granted name opened in the other direction returns `EACCES`.
- **EOF** is delivered only after a writer has attached and all writers have closed — so a reader that starts first waits for the writer rather than seeing a premature EOF.

### Calling another wapp

A wapp that needs a reply, or wants to serve one, uses `wbus` instead of a pipe pair. The launch config grants the reach, for example `{"name": "wbus", "options": "call=svc.*,listen=svc.changed"}`, and the wapp opens `/dev/wbus/msg` with `O_RDWR`. One `write` sends one message and one `read` returns one; the 64-byte header is `wbus.h` in the engine's `include/`, which C wapps include and Zig wapps import with `@cImport`.

```c
#include "wbus.h"

int fd = open(WBUS_MSG_PATH, O_RDWR);
uint8_t buf[WBUS_HEADER_SIZE + 256] = {0};    /* 64 + wbus_payload of /proc/wanted */
wbus_header_t *h = (wbus_header_t *)buf;
h->version = WBUS_VERSION;  h->type = WBUS_CALL;  h->len = 4;  h->id = 1;
strcpy(h->object, "svc");  strcpy(h->member, "ping");
memcpy(buf + WBUS_HEADER_SIZE, "ping", 4);
write(fd, buf, WBUS_HEADER_SIZE + 4);        /* EACCES, ENOENT or EAGAIN fail here */
struct pollfd p = {.fd = fd, .events = POLLIN};
if (poll(&p, 1, 5000) == 1)                  /* the engine never times a call out */
    read(fd, buf, sizeof buf);               /* the REPLY: id 1, peer the server's name */
```

- **A call has no deadline.** A server that never answers holds the call, so wait with `poll()` and give up on your own timer.
- **The server's name is the engine's.** `peer` on every message you read is the sender's instance name; decide what a caller may do from it and from the payload.
- **An event that finds your queue full is lost, not delayed.** The next message you read carries `dropped`.
- **A stopped server answers with `status` 64 (`EPIPE`).** Retry the call once the object is served again.
- **The status node** `/dev/wbus/status` shows your own endpoints, queue and pool use as `key=value` lines.

## Preopens

A preopen is a host directory the engine binds into the wapp's namespace as **read-write** storage that survives restarts — the wapp's only writable filesystem. Declare it as a `mounts[]` entry with the `platform` backend, giving the path it should appear at:

```json
{ "mounts": [ { "name": "platform", "path": "/tmp/wanted-smoke-pipe" } ] }
```

The engine creates the host directory if it is absent and binds it as a WASI preopen at that **same path** inside the wapp. The wapp then uses ordinary POSIX calls against it:

```c
int fd = open("/tmp/wanted-smoke-pipe/result", O_WRONLY | O_CREAT | O_TRUNC, 0644);
write(fd, buf, len);
close(fd);
```

`path_open`, `path_create_directory`, `path_rename`, and `path_unlink_file` operate here; the same calls against the read-only TarFS root return `EROFS`. The launch config and its `params` block are documented in [Control Plane Reference](control-plane-reference.md) and [Configuration Reference](configuration-reference.md).

A `platform` mount pins the wapp to a host path the operator must know. When a wapp just needs *somewhere persistent to write* and should stay portable across hosts (no host-layout assumption), use a `volume` mount instead: the wapp names only a volume and the engine owns the backing location.

```json
{ "mounts": [ { "name": "volume", "path": "/data", "options": "name=cache" } ] }
```

The store is created on first use, namespaced to this wapp, and survives restarts and reboots the same way a preopen does. Use ordinary POSIX calls against `/data`.

Adding `shared` to the options puts the volume in a **cross-wapp** namespace — every wapp that mounts the same `name=<volname>,shared` reaches one store. That makes a shared volume an inter-wapp channel for a producer→processor→publisher pipeline: each stage processes files a downstream stage reads, and a read-only stage mounts it with `shared,ro`. The engine provides no locking — stages coordinate themselves (e.g. atomic rename, or a [named pipe](#preopens) for signalling). A plain `volume` (no `shared`) stays private to the wapp.

## Capability requirements

A wapp's effective capabilities are exactly what its launch config grants: the consoles, drivers, mounts, sockets, and the `/dev/wanted` control plane the supervisor wires up at start. The image itself declares nothing. A declarative capability-requirement vocabulary (its home — OCI image-config labels vs. implicit wasm imports — is an open design question) is deferred to a future revision.

## Building a wapp

Compile and package in one place with a multi-stage `Containerfile`. The builder stage is the published wapp SDK image `registry.gitlab.com/mekops/wanted/wanted-engine/wapp-sdk:latest`, which carries the wasm toolchains (C/C++ via wasi-sdk, plus Zig, TinyGo, and Rust); the final stage is the wapp's read-only rootfs.

```dockerfile
# Containerfile
FROM registry.gitlab.com/mekops/wanted/wanted-engine/wapp-sdk:latest AS build
WORKDIR /src
COPY hello.c Makefile ./
RUN make NAME=hello                         # -> hello.wasm

FROM scratch
COPY --from=build /src/hello.wasm  app.wasm
# COPY assets/  assets/                    # optional packaged data files
```

The C reference for the compile flags is `wapps/hello/Makefile` — `--target=wasm32-wasi`, an initial/maximum linear memory of one 64 KiB page, a 4 KiB stack, `-Os`, and `--strip-all`. Read `/proc/wanted` at runtime for the engine's resource ceilings.

Build the image, then export its filesystem as the `.wapp` TAR — the exported rootfs *is* the wapp's TarFS root, with `app.wasm` at its top level:

```bash
podman build -t hello-wapp .
cid=$(podman create hello-wapp)
podman export "$cid" > registry/hello@0.0.1-1.wapp   # OCI-style ustar; the filename is the image identity
podman rm "$cid"
```

Install means placing that TAR in the registry directory under `<name>@<version>-<package>.wapp` — the filename **is** the image's identity (name and version). Launch it through the control plane — `create`, then `set_config`, then `start` from `wsh`; the full run is in the [Quick Start](quickstart.md), and the install/launch verbs are in the [Control Plane Reference](control-plane-reference.md).

The low-level fallback — no container build — is to tar the single file directly, exactly as the test harness does (run the compile step inside the wapp SDK image, or via `make wapps` from the repo root):

```bash
make -C wapps/hello                        # produces hello.wasm
mkdir pkg && cp wapps/hello/hello.wasm pkg/app.wasm
tar --format=ustar --owner=0 --group=0 --mtime='1970-01-01 00:00:00 UTC' \
    -C pkg -cf registry/hello@0.0.1-1.wapp app.wasm
```

## Running time

A wapp must wait between steps. The engine ends a wapp that runs longer than
`CONFIG_WANTED_WAPP_BURST_MS` (3 s by default) without a blocking wait, so it
cannot take the CPU from the other wapps or from the board's services. The
wapp's state becomes `failure`, and the supervisor's restart policy applies.

A wait counts when it blocks for at least a millisecond: a sleep; a read, poll
or accept that finds nothing ready; a socket connect, receive or send; 9P I/O;
a framebuffer flush; a LoRa transmit or CAD; or a Wi-Fi scan. A call that
returns at once does not count, and neither does a loop of them. Where the
platform has a thread CPU clock (Linux, and ESP-IDF with
`CONFIG_WANTED_ESP_CPU_STATS`), time the wapp spends preempted is not counted.
Split a long computation into steps shorter than the budget and sleep between
them.

A wapp that cannot split a step asks its supervisor for a larger budget: the
launch config's `burstMs` raises it up to the engine's ceiling, and a launch
config above the ceiling is refused. The supervisor decides; a wapp cannot
raise its own budget.

## Common pitfalls

- **An ungranted path does not exist.** A path outside every mount and grant returns `ENOENT`. The engine does not return `EACCES` for it. If an `open` of a `/dev/`, `/net/`, or mounted path fails with `ENOENT`, examine the launch config for the grant first. See [Error Reference](error-reference.md).
- **The wapp cannot make its own network connection.** The WASI bridge has no call that creates a socket. Open `/net/<name>` for each `sockets[]` entry in the launch config. The entry's `address` sets the peer, so the wapp code names no host or port.
- **Grants apply at `start`.** The engine reads the launch config when the wapp starts. A config written while the wapp runs has no effect until the next `start`. To change a grant, write the new config, then stop and start the wapp.
- **Link with `-Wl,--compress-relocations`.** The engine's WAMR build disables reference types. Without this flag, `lld` pads the `call_indirect` table index to 5 bytes, and the engine refuses the module. The `wapps/hello/Makefile` flags include it.
- **The initial linear memory must fit the engine's cap.** The engine refuses at load an image whose initial pages exceed `wasm_max_pages` in `/proc/wanted`. Before you start an image, read its `reg/images/<name>:<version>` descriptor. `over_cap` is `true` for an image the engine refuses.
- **The fd table has 32 entries per wapp.** Descriptors 0 to 2 and the root preopen use the first four. When the table is full, `open` returns `EMFILE`. Close each descriptor when the wapp no longer uses it.

## See also

- [Quick Start](quickstart.md) — build, package, and launch `hello` end to end.
- [VFS Reference](vfs-reference.md) — every `/dev/`, `/net/`, `/proc/`, and TarFS path.
- [Control Plane Reference](control-plane-reference.md) — the launch config schema and the start/stop verbs.
- [Configuration Reference](configuration-reference.md) — the engine config and the supervisor's own `params`.
