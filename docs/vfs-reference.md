---
title: "VFS Reference"
date: 2026-06-08T17:30:00+01:00
weight: 40
toc: true
description: "The fixed VFS a wapp always sees: the always-present /dev builtins, /proc, and the TarFS root. Config-mounted drivers are summarized separately."
---

A wapp's entire view of the world is the VFS, and it has two distinct parts. The **fixed namespace** is identical for every wapp regardless of configuration: the always-present `/dev/` builtins, the `/proc/` system namespace, and the TarFS root (`/`). On top of it, a wapp's launch config mounts **config-mounted drivers** at paths it chooses — these are not fixed locations.

This page is the exhaustive reference for the **fixed** part. The config-mounted drivers are summarized in [Config-mounted drivers](#config-mounted-drivers) and fully specified by the [Control Plane Reference](control-plane-reference.md) and [Configuration Reference](configuration-reference.md). See [Architecture](architecture.md) for how the router dispatches between namespaces.

## `/dev/` — device builtins

These five `/dev/` entries are **always present** in every wapp, independent of its launch config. (Other drivers can also appear under `/dev/` when the config mounts them — see [Config-mounted drivers](#config-mounted-drivers) — but those are not fixed paths and are not documented here.)

| Path | Driver | Access | Semantics |
|------|--------|--------|-----------|
| `/dev/null` | null | rw | Reads return 0 bytes (EOF); writes are accepted and discarded. |
| `/dev/pipe/<name>` | pipe | rw | Process-wide named-pipe IPC, limited to the names the wapp's `pipe` grant lists. See below. |
| `/dev/stdin` | stdio | r | Alias of WASI fd 0 — reads from the same console backing. |
| `/dev/stdout` | stdio | w | Alias of WASI fd 1 — writes to the same console backing. |
| `/dev/stderr` | stdio | w | Alias of WASI fd 2 — writes to the same console backing. |

The stdio entries alias the wapp's standard descriptors: opening `/dev/stdout` and writing reaches exactly the same place WASI fd 1 does — the `platform` console, the `log` ring, or `/dev/null` — whichever the launch config wired the slot to (see [Control Plane Reference](control-plane-reference.md)).

### `/dev/pipe/<name>` — inter-wapp IPC

A named pipe over a single process-wide store: a pipe opened by one wapp is visible to another, so it is a wapp-to-wapp channel. Open `/dev/pipe/<name>` for reading or writing; the name is created on first use.

- **Names** hold 1 to 31 characters of `[A-Za-z0-9._-]`. A longer name returns `ENAMETOOLONG` and any other name returns `EINVAL`; the engine never shortens a name.
- **A `pipe` grant lists the names a wapp reaches** and in which direction. A grant is a `drivers[]` entry whose `options` is a comma-separated list of `read=<name>` and `write=<name>` clauses; a name may appear in both. A name the grant does not list returns `ENOENT`, whether or not the pipe exists. A listed name opened in the other direction returns `EACCES`. Reading `/dev/pipe` lists only the existing pipes the grant names.
- **A grant may span several entries.** The entries of one wapp merge, so a wapp whose clauses exceed one `options` string (128 bytes by default) repeats the entry. A wapp lists at most `CONFIG_WANTED_PIPE_GRANTS` distinct names (8 by default).
- **The supervisor can grant and revoke names while a wapp runs** through [`wapps/<name>/pipes`](control-plane-reference.md#runtime-pipe-grants). A wapp holds at most `CONFIG_WANTED_PIPE_RUNTIME_GRANTS` such clauses (4 by default), and they end with the wapp.
- **A wapp with no `pipe` grant reaches no pipe.** `/dev/pipe` is present and empty.
- **A wapp reaches its own console pipes** through its console slots without a grant (see [Control Plane Reference](control-plane-reference.md)).

- **Ring buffer** of 4096 bytes; up to 8 concurrent named pipes.
- **Reads block by default.** With no data and a writer attached (or none yet seen), a pipe read sleeps until a pipe changes or the wapp is stopped; `O_NONBLOCK` opts out. Nothing else ends the wait.
- **Writes block by default.** A write short-writes into the space the ring has. On a full ring it sleeps and retries until the reader drains, under the same safety cap, then returns `EAGAIN`. `O_NONBLOCK` returns `EAGAIN` at once.
- **EOF** is returned only once a writer has attached and all writers have closed.
- **`poll()`** reports a reader readable when data is buffered, and readable with a hangup at EOF. A writer is writable while the ring has space.
- **`fcntl(F_SETFL, O_NONBLOCK)`** switches an open end between blocking and non-blocking.

```c
int fd = open("/dev/pipe/work", O_WRONLY);   /* writer */
write(fd, payload, len);
close(fd);                                    /* signals EOF to the reader */
```

## `/proc/` — process namespace

A read-only namespace exposing system state. Privileged entries are visible only to a wapp whose launch config sets `"privileged": true`; otherwise they are hidden from both reads and directory enumeration.

| Path | Access | Privileged | Content |
|------|--------|:----------:|---------|
| `/proc/wapps` | r (dir) | yes | A directory: one subdirectory per running wapp (`readdir` enumerates them). Each `/proc/wapps/<name>/` exposes the read-only status leaves below. |
| `/proc/wapps/<name>/state` | r | yes | Lifecycle token (`running`, `exited`, `failure`, …) for a running/terminal instance. |
| `/proc/wapps/<name>/image` | r | yes | The registry image the instance runs. |
| `/proc/wapps/<name>/version` | r | yes | The image's version tag (opaque string). |
| `/proc/wapps/<name>/id` | r | yes | Engine-assigned wapp id (decimal). |
| `/proc/wapps/<name>/exit_code` | r | yes | WASI exit code (authoritative when `state == exited`; `-1` after a requested `stop`, a trap, or while running). |
| `/proc/wapps/<name>/launch_error` | r | yes | Decimal errno of the step that ended the launch before the wapp ran: `12` (`ENOMEM`) when an allocation failed, `8` (`ENOEXEC`) for an image with no or empty layers, a module that does not load or one that exports neither `entry` nor `_start`, `27` (`EFBIG`) for an initial memory over the cap, `5` (`EIO`) when the runtime did not start, or the errno of a grant that could not be installed (`22`, `EINVAL`, when the grant gave none). `0` after a launch that began, however it ended. The state reads `failure` and `exit_code` the sentinel. |
| `/proc/wapps/<name>/memory` | r | yes | Per-wapp memory. `linear_cur` / `linear_max` (bytes) and `pages_cur` / `pages_max` are the WASM linear memory. `ram_used` is the RAM the wapp takes in bytes: its linear memory, the runtime's data for it with the copy of its module, the stack of its thread, and, where the platform copies an image to RAM (NuttX), that copy. A stopped wapp has no linear memory and keeps only the image copy, until its slot is reused. Wapps of one image share the copy and each count it. The engine's own data for a wapp, such as open files and driver buffers, is not counted. |
| `/proc/wapps/<name>/cpu` | r | yes | `cpu_us:\t<n>` — microseconds the wapp's thread has run on a core since its start; `-1` where the platform keeps no thread CPU clock. A read samples the clock; a gap of more than 71 minutes between reads loses whole multiples of 2³² µs on ESP-IDF. |
| `/proc/cpu` | r | yes | ESP-IDF only (with `CONFIG_WANTED_ESP_CPU_STATS`): `uptime_us:\t<n>`, then one line per scheduler task, `<name>\t<core>\t<run_us>\t<id>`, with `-1` for a task on either core. `id` is the scheduler's task number: several tasks can share a name, and the scheduler lists tasks in no fixed order, so a reader matches tasks between reads by `id`. `run_us` is the task's total run time and wraps at 2³² µs, so a reader takes differences between two reads; the idle tasks (`IDLE0`, `IDLE1`) give each core's free time. One read returns the whole table, up to 32 tasks; a larger task count, or a read buffer the table does not fit, fails with `EOVERFLOW`. A 2048-byte buffer holds any table. Absent on other platforms. |
| `/proc/memory` | r | yes | `heap_used` / `heap_total`, via `PlatformMemoryStats`; `store_free` / `store_total`; `wasm_pages_free` — WASM linear-memory pages the engine can still commit: every loaded wapp's headroom to its own ceiling, plus the full per-wapp ceiling for each free wapp slot. An image that declares its max equal to its initial memory reaches its ceiling as it instantiates and contributes no headroom, so the free slots are usually the whole figure. An uncapped build (`wasm_max_pages: 0`) counts no slot capacity — there is no page count to count. `heap_used` / `heap_total` cover all RAM the engine allocates from. `internal_free` / `internal_total` and `external_free` / `external_total` split it into the chip's own RAM and external RAM (PSRAM). On ESP-IDF the internal figures also count the RAM kept for drivers (`CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL`), which `heap_total` leaves out. A kind the board does not have, or the platform cannot tell apart, has no lines; a host has neither. These lines come last, so a reader with a buffer shorter than the node (up to 330 bytes) loses them first. |
| `/proc/power` | r | no | `source:\t<grid\|battery\|n/a>`, `level_pct:\t<0-100\|n/a>`, `charging:\t<yes\|no\|n/a>` and `wake_alarm_s:\t<n\|n/a>` — what the device runs on, its battery level, whether the battery charges, and the alarm that ends the next sleep. Every line is always present; `n/a` means the board cannot tell. See [below](#procpower--power-source-battery-and-wake-alarm). |
| `/proc/clock_quality` | r | no | `clock_quality:\t<0-3>` — the system clock's calibration: 0 hardware RTC, 1 SNTP, 2 simple (server or manual), 3 uncalibrated. |
| `/proc/uptime` | r | no | `uptime_ms` — milliseconds since the engine started, the origin captured log lines are stamped from. |
| `/proc/net` | r (dir) | no | A directory: one flat file per `sockets[]` entry *this wapp* holds, named after the entry (`readdir` enumerates them). Reads the wapp's own per-wapp socket table, so a wapp can never see another wapp's sockets. |
| `/proc/net/<name>` | r | no | `connected` (`0`/`1`), `type` (the socket's scheme — known from config alone, always present), and `local` (the connected local endpoint, `<scheme>://<host>:<port>` or a bare path for `serial://`/`unix://` — present only once connected). |
| `/proc/wanted` | r | no | Engine identity and compile-time ceilings — `platform`, `version`, `supervisor_abi`, `max_wapps`, `max_wapp_name`, `max_path`, `wasm_stack`, `wasm_heap`, `wasm_worker_stack`, `wasm_max_pages`, `max_drivers`, `max_options`, `log_slots`, `max_layers`, `max_args`, `max_envs`, `wbus_payload` (the largest [`wbus`](#wbus--local-message-bus) payload in bytes, present on a build with that driver), `reg_slots` (the most images the registry holds, `50`; the room in its stores is the other bound), `image_verify` and `image_verify_floor` (`enforcing` or `reporting` — the effective posture and the compiled-in floor a configuration cannot lower), `drivers` (the drivers available on this build), `digest` (present where the platform stamps a build-time image digest), `serial` (present where the platform has a hardware serial to report), and `firmware_board` and `firmware_variant` (present where the build names its firmware: `WANTED_FIRMWARE_BOARD` and the first line of `WANTED_FIRMWARE_VARIANT_FILE`, set in an ESP-IDF board's `board.cmake` or as CMake cache variables, each matching `[A-Za-z0-9._]+`). |

Each entry reads its value in one shot; a second read on the same fd returns EOF, regenerating on a fresh open.

### `/proc/power` — power source, battery and wake alarm

The engine takes the values afresh on each read, from the first of these the board has:

1. The source the board set with `PowerSourceSet` (`src/include/power-source.h`). A source that returns an error reads `n/a`; the engine does not go on to the next.
2. The board's driver named `battery`, whatever chip it reads. The engine opens its device `main` itself, so no wapp needs the grant. `online` gives the source; where the driver has no `online`, a `status` of `discharging` means `battery`, and `charging` or `idle` means `grid`. `capacity` gives the level. A `status` of `charging` reads `yes`, and `discharging` or `idle` reads `no`, so a full battery on external power reads `grid` and `no`.

A board with neither reads `n/a` on these three lines. A node that fails to read makes only its own value `n/a`.

`wake_alarm_s` comes from the power policy in force. It is the longest alarm, in seconds, of `suspend` and `sleep`, or the one set through `ctl`. A mode counts when a timer can enter it under the present supply, or when the device is in it or on its way there. Otherwise the line reads `n/a`, as on a build without the power driver. A wapp that reports on a schedule can use it to tell its peer how long the device may stay silent.

Any wapp may read it, for example to show a battery icon. The driver's other nodes, such as the voltage and the current, still need a `battery` grant.

`/proc/wanted` reports the engine itself as `key:\tvalue` lines, one per field — human-readable, split on the tab. Every field on it is **static for the life of the process**, so a reader may render it once and cache the result; a value that moves while the engine runs gets its own node (`/proc/uptime`, `/proc/memory`, `/proc/power`, `/proc/clock_quality`) rather than a line here.

```text
platform:	linux
version:	0.8.0+gf0d012c.20260713121818
supervisor_abi:	2
max_wapps:	3
max_wapp_name:	15 B
max_path:	256 B
wasm_stack:	8192 B
wasm_heap:	8192 B
wasm_worker_stack:	65536 B
wasm_max_pages:	1
max_drivers:	6
max_options:	128 B
max_layers:	4
max_args:	8
max_envs:	8
log_slots:	3
reg_slots:	50
drivers:	null log 9p config platform socket sha256 ed25519 inflate wanted
serial:	0123456789abcdef
reg_store:	files file unit=0 total=0 free=0 largest_free=0
```

`reg_store` has one line for each registry store, after the `drivers` line. It carries the same figures as `/dev/wanted/reg/capacity`, for a wapp that holds no registry grant.

`serial` is the unit's own hardware identity, stable across reflashes: the SPI
flash chip's factory id on ESP-IDF, the OTP device id on RP2350, and a
device-tree or DMI serial on Linux. It is never the Wi-Fi MAC — a caller may
derive a secret from this value, and the MAC is broadcast in every beacon
frame. The line is absent, rather than empty, on a platform with no source for
one: a container, a virtual machine with no DMI data, or a board whose
firmware reports nothing.

**ESP-IDF logs `serial` at every boot** on the console, as `serial: <hex>`,
before the engine starts. Only the console shows it: it is not written to a
wapp's log. Read the log of a board that is in hand, and give the value to
`utils/ap-credentials.py` to get the SSID and passphrase of its setup access
point.

**Reading `serial` without writing a wapp**: boot the `wsh` debug supervisor
(`just supervisor-variant wsh && just build`, see [Platform
Guide](platform-guide.md#supervisor-variant)) and run `cat /proc/wanted` at
its prompt — see [`wapps/wsh/README.md`](../wapps/wsh/README.md) for the full
command set. Where that prompt reaches you differs by target:

- **AP-capable embedded targets (ESP-IDF, NuttX/RP2350), before a device is
  provisioned** — the console is UART (the `platform` console backing), so
  connect a serial terminal to it at the board's configured baud rate. This
  is the same console the production `:sheriff` supervisor uses for its
  provisioning prompt; reading `serial` this way means flashing `:wsh`
  instead, which is a factory-line or bench step, not something a device does
  once deployed.
- **Linux and OpenWRT** — the `platform` console backing is the engine
  process's own stdio, so an ordinary shell reaches it directly: run
  `wanted-cli` with the `:wsh` supervisor configured and the prompt appears
  on that same terminal, no serial cable needed.

This is how an operator learns the value the access-point passphrase derives
from, before a board ever leaves the bench: read `serial` once at
provisioning time, alongside the SSID a Wi-Fi-managing wapp prints when it
hosts an access point (`wifi-mgr: hosting "<ssid>"`, in its own wapp log —
see the `/proc/wapps/<name>` entries above), and record both on the unit's
label. A field operator never needs `serial` directly; the passphrase
derivation is a one-time, bench-side computation, not a runtime lookup.

`wasm_worker_stack` is the effective per-wapp worker thread native C stack (the
configured `WASM_WORKER_STACK_SIZE` after the platform's `PTHREAD_STACK_MIN`
floor); `max_drivers` / `max_options` size each launch-config drivers/mounts/sockets
section and the per-entry options blob. `max_layers` / `max_args` / `max_envs` bound
one wapp's filesystem layers, arguments and environment entries — a supervisor reads
them to refuse a deployment the engine would not accept. `drivers` lists the driver names a launch
config can request on this build — the platform-agnostic core plus the drivers
the running platform implements (e.g. `wifi ota` on ESP-IDF) and any linked in
from an out-of-tree tree (see the [Platform Guide](platform-guide.md)); naming
any other driver fails the launch with `-ENODEV`.

`digest` is the running image's build-time digest, 64 lowercase hex characters
(ESP-IDF stamps the ELF SHA-256 into the image descriptor). It identifies the
exact bytes that booted, thus a control plane confirming a firmware update
compares it rather than `version`, which two builds of one source tree can
share. The line is absent on a platform that stamps no digest.

`supervisor_abi` is the version of the contract between the engine and a supervisor wapp: the shape of the `/dev/wanted` control plane, its verbs, and the wapp states it reports. It is bumped only when a supervisor built against an earlier value would misread this engine — never for an ordinary release, and never for an addition an older supervisor can ignore. A supervisor reads it before acting on anything else and writes `rollback-supervisor` when it cannot support the value; an engine reporting no ABI line at all is assumed compatible. Version 2 moved the registry into one tree, `reg/images`, `reg/blobs` and `reg/capacity`.

`platform` is the build target (`linux`, `nuttx`, `esp-idf`, `dummy`); `version` is the git-derived SemVer baked in at compile time. The remaining fields are the fixed resource ceilings — any wapp can read them unprivileged to size itself to the host.

## `/` — TarFS application space

The wapp's root filesystem is **TarFS**: a read-only merge of the image's OCI layers (up to 4), newest-shadows-oldest. Any file packaged into the image appears here at its archived path.

- **Layer merge** — a path resolved in the newest layer that defines it; an O(log N) sorted index avoids linear scans.
- **Whiteouts** — a `.wh.<name>` entry in a newer layer deletes `<name>` from older layers, and when `<name>` is a directory, everything under it. A whiteout hides nothing of its own layer, and a file of that layer wins over a whiteout of the same name.
- **Opaque directories** — a `.wh..wh..opq` entry in a directory hides every older entry under that directory, at any depth. The entries of its own layer stay.
- **Skipped entries** — hard links, symbolic links, device nodes and fifos are not served. The engine counts them when it loads the image and logs the count once. A directory holding only whiteouts or opaque markers does not exist.
- **Format** — POSIX ustar, including PAX and GNU long-name entries.
- **Read-only** — writes are rejected with `EROFS`. A wapp's writable storage is a **preopen** (a host directory bound into the namespace), not TarFS.

```bash
$ cat /assets/config.txt   # a file baked into the wapp image
...
```

## Config-mounted drivers

Beyond the fixed namespace above, a wapp sees whatever its launch config grants through three sections — device `drivers[]` (mounted at `/dev/<name>`), file/backend `mounts[]` (bound at an arbitrary `path`), and `sockets[]` (created at `/net/<name>`). The paths below follow from each section's addressing rule. The schema that grants them is the [Control Plane Reference](control-plane-reference.md) launch config.

| Driver | Section | Path | Purpose |
|--------|---------|------|---------|
| `wanted` | `drivers[]` | `/dev/wanted` | The control-plane namespace; privileged supervisors only. Fully specified in the [Control Plane Reference](control-plane-reference.md). |
| `null` | `drivers[]` | `/dev/null` | Bit bucket. |
| `sha256` | `drivers[]` | `/dev/sha256` | Streaming SHA-256 digest device; see below. |
| `crypto` | `drivers[]` | `/dev/crypto/` | X25519, Ed25519 keys and signatures, ChaCha20 and Poly1305, one node per operation; see below. Backed by Linux and ESP-IDF. Built with `CONFIG_WANTED_VFS_CRYPTO`. |
| `ed25519` | `drivers[]` | `/dev/ed25519` | Ed25519 signature-verification device; see below. |
| `inflate` | `drivers[]` | `/dev/inflate` | Streaming gzip decompression device; see below. |
| `gpio` | `drivers[]` | `/dev/gpio/<name>/` | Digital I/O, one subtree per granted pin; see below. Backed by ESP-IDF and NuttX. On Linux the grant fails the launch with `-ENOSYS` until the libgpiod backing lands. |
| `uart` | `drivers[]` | `/dev/uart/<port>/` | A serial port: a `data` byte stream plus writable `baud` and `format`; see below. Backed by ESP-IDF and Linux. On NuttX the grant fails the launch with `-ENOSYS`. |
| `fb` | `drivers[]` | `/dev/fb/<screen>/` | A screen as a framebuffer: pixels written to `data`, made visible by `ctl` `flush`; see below. Screens are the headless in-memory buffers declared in `system.screens`. Built with `CONFIG_WANTED_VFS_FB`. |
| `graph` | `drivers[]` | `/dev/graph/<screen>/` | Display lists the engine rasterizes and moves: a list, transform, opacity and clip per layer, images and text grids, committed together; see below. Built with `CONFIG_WANTED_VFS_GRAPH`, which needs `fb`. |
| `input` | `drivers[]` | `/dev/input/<device>/` | Keyboard, encoder and text events as 8-byte records, one subtree per granted device; see below. Devices are the virtual ones declared in `system.inputs`, fed only through `inject`. Built with `CONFIG_WANTED_VFS_INPUT`. |
| `led` | `drivers[]` | `/dev/led/<name>/` | LEDs and backlights: brightness, fades and the `heartbeat` and `activity` triggers, one subtree per granted LED; see below. Pin LEDs are backed by ESP-IDF (LEDC PWM, GPIO) and by a state-only backing on Linux. Built with `CONFIG_WANTED_VFS_LED`. |
| `power` | `drivers[]` | `/dev/power/<name>/` | The power-mode ladder: a wapp declares which of five modes it uses and when to enter them, the engine runs the timers and the two-phase transitions, and the board supplies the hooks and the safety limits; see below. Built with `CONFIG_WANTED_VFS_POWER`. |
| `haptic` | `drivers[]` | `/dev/haptic/<name>/` | Vibration motors: named effects and timed pulses, one subtree per granted motor; see below. Pin motors are backed by ESP-IDF (GPIO) and by a state-only backing on Linux. Built with `CONFIG_WANTED_VFS_HAPTIC`. |
| `rtc` | `drivers[]` | `/dev/rtc/<name>/` | A wall-clock device: `time`, `status` and `source`; see below. The device named `main` is the engine's system clock. Built with `CONFIG_WANTED_VFS_RTC`. |
| `ble` | `drivers[]` | `/dev/ble/` | Bluetooth Low Energy radio: `state`, `ctl`/`adv` (`scan`), `peer/` and `gatt/<name>` (`gatt`), and `central/` (`central`); see below. Built with `CONFIG_WANTED_VFS_BLE`. |
| `wbus` | `drivers[]` | `/dev/wbus/` | The local message bus: named objects, method calls with one reply, and events, between wapps; see below. Built with `CONFIG_WANTED_VFS_WBUS`. |
| `wifi` | `drivers[]` | `/dev/wifi/` | Wi-Fi station and access-point control; see below. Backed by ESP-IDF and NuttX; `-ENODEV` elsewhere. |
| `ota` | `drivers[]` | `/dev/ota` | A/B firmware update. `/dev/ota` is the control/status node — `write` one command per call (`begin` / `commit` / `abort` / `confirm` / `rollback`), `read` drains a status snapshot (`active_slot`, `status`, `pending_slot`, `last_failed_slot`, `boot_attempts`, and `pending_digest` — the staged image's own build-time digest, the value `/proc/wanted`'s `digest` reports once it boots, so confirming an update compares like with like; the line is absent when nothing is staged or the platform stamps none); `/dev/ota/slot` is the write-only streaming image sink for the inactive slot. End every `begin`: `commit` makes the staged image bootable, `abort` discards it. A session left open holds the slot, and every later `begin` answers `-EBUSY` until the board reboots. `rollback` reverts a booted image and reboots the board; it does not end a streaming write. Backed by ESP-IDF (`esp_ota_ops`) and Linux (slot directories under a boot root); `-ENOSYS` on NuttX. |
| `platform` | `mounts[]` | chosen `path` | A bind mount of a host directory as a native WASI preopen. `options` set the host source (`src=`) and access mode (`ro`/`rw`); a `ro` mount rejects every write with `-EROFS`. As a *console* backing instead, `platform` redirects the engine's native stdio (fds 0/1/2). |
| `volume` | `mounts[]` | chosen `path` | An engine-managed persistent store bound as a native WASI preopen. The wapp names only a volume (`name=`, default `default`); the engine owns the host location and creates it on first use. Private per wapp by default; `shared` makes it a cross-wapp store (one store every wapp naming it sees). `ro`/`rw` set access mode. Persists across restarts and reboots. |
| `config` | `mounts[]` | chosen `path` (e.g. `/etc/config`) | Read-only config-file injection, reachable outside `/dev`. |
| `9p` | `mounts[]` | chosen `path` | 9P2000 client for an external FS plugin. The `options` URL is `tcp://<host>:<port>`, `udp://<host>:<port>`, or `unix://<socket-path>` for a server on the same box. Open with `O_CREAT` creates a missing file, `O_EXCL` fails on an existing one with `-EEXIST`, and `O_TRUNC` empties a writable file. A request with no reply in 10 s, or a closed connection, fails with `-EIO` and drops the session: open files then fail, and the next open dials again; an open while no server listens returns `-EAGAIN`. Reads and writes move at most one message (8168 bytes); a write returns the count the server took. |
| `log` | `mounts[]` | chosen `path` | Read-only directory view of per-wapp captured logs. `<path>/<name>` reads wapp `<name>`'s ring-buffered output; the mount enumerates wapps with a live log slot. A `name=<wapp>` option scopes it to one wapp (default: all). The engine's own error channel appears as `.engine`, a name no image reference can carry; `name=.engine` scopes a grant to it alone. Grantable independently of `/dev/wanted`. Each line is prefixed `[+<ms>] ` — see [Log line stamps](#log-line-stamps). |
| `socket` | `sockets[]` | `/net/<name>` | TCP / UDP / TLS streams; see below. |
| `log` | console slot | — | Console capture: routes a wapp's stdout/stderr into its per-wapp log slot (read back via a `log` mount). |
| `pipe` | console slot | `/dev/pipe/<wapp>.<slot>` | Live console: backs a stdio slot with a named pipe a peer wapp with a `read=` grant for the name can read at `/dev/pipe/<wapp>.<slot>` (or the `options` `name=`). `out`/`err` short-write, then wait on a full ring until the reader drains or the wapp is stopped, never dropping bytes; `in` reads a peer's writes. Distinct from `log` (buffered pull) — `pipe` is a live push to a peer. |

### Log line stamps

Every captured log line opens with `[+<ms>] `, the milliseconds elapsed since
the engine fixed its uptime origin at start:

```
[+12345] wanted: image install failed
[+12362] wanted: NoSpaceLeft
```

The stamp is boot-relative because a device need not have a trustworthy wall
clock — `/proc/clock_quality` reads `clock_quality:\t3` (uncalibrated) until
something sets the time, and an absolute stamp written before then would be
wrong rather than merely coarse. `/proc/uptime` reports the same counter as `uptime_ms`, so a
reader that pairs one read of it with its own clock resolves every stamp in a
ring to absolute time.

A line is closed by a newline, not by the `write()` that carried it: a producer
that flushes `"abc"` and then `"def\n"` yields one stamped line, and a line
still open when the ring is read carries the stamp it opened with. Output that
never emits a newline is stamped once, at its first byte.

The prefix is stored in the ring, so it counts against
`CONFIG_WANTED_LOG_CAP` (and `CONFIG_WANTED_LOG_PERSIST_CAP` for `.engine`)
like any other output.

### Preopen capability rights

Every preopen — the TarFS root, a `platform` bind mount, a `volume`, stdio — advertises WASI capability rights the wapp can read through `fd_fdstat_get`. A read-only grant (`ro`) advertises no write-class rights; libc caps a write request to fit before issuing the `path_open`, and a request that still exceeds a preopen's rights is refused with `ENOTCAPABLE`. This is defence in depth over the backing driver, which independently rejects any write that reaches it with `-EROFS`.

The TarFS root advertises the full right set: its read-only nature is enforced by the driver, so a write-open under `/` fails with `-EROFS`.

### `sha256` — streaming digest device

Each open of `/dev/sha256` starts a fresh digest stream: `write` feeds message
bytes (any chunking), and the first `read` finalizes the digest and returns it
as 64 lowercase hex characters (partial reads resume where they left off; a
drained stream reads 0). Once read, the stream is sealed — further writes fail
with `-EINVAL`; `close` releases it, and a new `open` starts the next digest.
Two streams may be open concurrently per wapp; a third open fails with
`-EBUSY`. This lets a wapp verify content digests without carrying SHA-256
code, its constant table, or block buffers in its own linear memory.

```c
int fd = open("/dev/sha256", O_RDWR);
write(fd, data, len);              /* repeat while streaming */
char hex[64];
read(fd, hex, sizeof(hex));        /* "ba7816bf..." */
close(fd);
```

### `ed25519` — signature-verification device

Each open of `/dev/ed25519` performs one verification. The write stream is
framed: the first 32 bytes are the raw Ed25519 public key, the next 64 bytes
the signature, and everything after is the message (streamed in any chunking,
up to 64 KiB). `read` returns the verdict as a text token — `ok` when the
signature verifies, `fail` when it does not — and seals the stream. Reading
before the 96-byte key+signature header is complete fails with `-EINVAL`; one
verification is in flight at a time per wapp (second open: `-EBUSY`). The
engine buffers the message in memory sized to it, from 1 KiB, doubling as it
grows; a write it cannot buffer fails with `-ENOMEM`, and one past 64 KiB with
`-EFBIG`.

The engine holds no keys: the wapp supplies the public key it trusts, so key
custody stays with the caller and the engine only runs the curve arithmetic —
through `PlatformEd25519Verify`, which a platform backs with its crypto
library or hardware: OpenSSL on Linux, the vendored `orlp/ed25519` on NuttX and
ESP-IDF. On a build without a backend the verdict read fails with `-ENOSYS`: on
Linux that means secure sockets deselected (`CONFIG_WANTED_VFS_SOCKET_TLS=n`,
which is what pulls OpenSSL in).

### `crypto` — native primitives

A `crypto` grant hands a wapp the operations it names. The engine holds no
keys: the wapp writes every key, and the engine clears it when the stream
closes.

```
/dev/crypto/
  x25519/
    public    in: scalar[32]              out: public key[32]
    shared    in: scalar[32] peer[32]     out: shared secret[32]
  ed25519/
    public    in: seed[32]                out: public key[32]
    sign      in: seed[32] message        out: signature[64]
  chacha20    in: key[32], then records   out: each record's data
  poly1305    in: key[32] message         out: tag[16]
```

```json
{ "name": "crypto", "options": "ops=x25519,ed25519,chacha20,poly1305" }
```

`ops=` lists one or more operations. A missing or empty list, an unknown name
and a repeated name fail the launch with `-EINVAL`, and an operation the build
has no backend for fails it with `-ENOSYS`. A node that was not granted answers
`-ENOENT` and is not listed. All values are raw bytes.

Every node except `chacha20` performs one operation per open:

- The input may be split over any number of writes. The first `read` computes
  the result and seals the stream, and later reads return the rest of it, then
  0.
- A `read` before the fixed-size input is complete returns `-EINVAL`, and the
  stream continues. A message may be empty.
- A write past a fixed-size input, a `sign` message above 64 KiB and a
  `poly1305` message above 32 KiB return `-EFBIG`; none of the write is
  accepted. A write to a sealed stream returns `-EINVAL`.
- `x25519/shared` returns `-EBADMSG` in place of an all-zero secret. The driver
  clamps the scalar.
- `poly1305` returns the tag. The wapp compares it, in constant time.

`chacha20` keeps its key for the life of the stream and takes one record after
another:

```
counter[4] nonce[12] length[4] data[length]      (integers little-endian)
```

The output is `data` combined with the RFC 8439 key stream from block
`counter`, so encryption and decryption are the same operation.

- A write past the end of the key or of the record returns `-EFBIG`, and none
  of it is accepted.
- A `length` of 0 and a record that runs past block 2^32 - 1 return `-EINVAL`,
  and a `length` above 32 KiB returns `-EFBIG`. The stream then answers
  `-EINVAL` until it is closed.
- A `read` before the record is complete returns `-EINVAL`. A write while output
  is unread returns `-EBUSY`.

A wapp may hold four open `chacha20` streams and one of each other node; one
more returns `-EBUSY`. A write the engine cannot buffer returns `-ENOMEM`.

To verify a signature, use `ed25519`. For key material, read `random_get`.

On Linux the backend is OpenSSL, so a build with
`CONFIG_WANTED_VFS_SOCKET_TLS=n` has none. NuttX has none either. On ESP-IDF, X25519 and Ed25519 run on
the vendored `orlp/ed25519` arithmetic, and ChaCha20 and Poly1305 on mbedTLS.
Times on an ESP32-S3 at 240 MHz, from a wapp: X25519 23 ms, an Ed25519 public
key 11 ms, a signature of a short message 28 ms and of 64 KiB 176 ms, 32 KiB
through ChaCha20 29 ms and through Poly1305 15 ms.

### `inflate` — streaming gzip decompression device

Each open of `/dev/inflate` decompresses one gzip member. The write stream is
length-prefixed: the first 4 bytes declare the compressed member size (LE u32,
gzip header and trailer included), then the member bytes follow in any
chunking. Reads drain the decompressed output as it becomes available; a
**short write** means the internal output buffer is full — read before writing
more. Reading mid-member with nothing decoded yet returns `-EAGAIN`; when the
member is fully decoded and drained, reads return 0. The gzip trailer's CRC32
and length are validated — malformed or truncated input fails the stream with
`-EIO` until close. Writing past the declared size fails with `-EFBIG`; one
member decode is in flight at a time per wapp (second open: `-EBUSY`).

```c
int fd = open("/dev/inflate", O_RDWR);
uint8_t pfx[4] = { len & 0xff, (len >> 8) & 0xff,
                   (len >> 16) & 0xff, (len >> 24) & 0xff };
write(fd, pfx, 4);
while (fed < len) {
    int w = write(fd, gz + fed, len - fed);   /* short write: drain first */
    if (w > 0) fed += w;
    while ((r = read(fd, out, sizeof(out))) > 0)
        consume(out, r);                       /* -EAGAIN: keep feeding */
}
while ((r = read(fd, out, sizeof(out))) > 0)
    consume(out, r);                           /* r == 0: member complete */
close(fd);
```

The size prefix is part of the contract because the decoder cannot resume
after exhausting its *input* mid-symbol (output pauses are fine): declaring
where the member ends lets the engine decode eagerly with a safe input margin
and finish deterministically. Callers always know the compressed size (a
fetched blob's length, a file's size). The 32 KiB DEFLATE history window lives
in engine memory for the lifetime of the open — the wapp carries neither the
window nor the inflate code.

### `gpio` — digital I/O

A `gpio` grant maps wapp-visible pin names onto the board's lines. Each granted
pin gets a subtree:

```
/dev/gpio/
  <name>/
    value      (rw on an output, r on an input)  "0" | "1"
    direction  (r)                               "in" | "out"
```

The grant names every pin, and nothing else is reachable:

```json
{ "name": "gpio", "options": "pins=boot0:4:out,nrst:5:out,btn:2:in" }
```

Each `pins=` entry is three colon-separated fields, `<name>:<address>:<direction>`,
optionally followed by `pull=up|down|none`, `drive=pp|od` and `init=0|1`. The address is the
backing's business — a GPIO number on ESP-IDF, a character-device path such as
`/dev/gpio0` on NuttX — and a wapp never sees it. It is one field, and `:` and
`,` are reserved: they separate fields and entries, so a backing addressing a
line as a chip plus an offset spells it `/dev/gpiochip0/17`, not `0:17`. A wapp built against
`/dev/gpio/boot0/value` therefore runs unchanged on every target: repinning a
board changes the launch config, not the image.

- `readdir /dev/gpio` lists exactly the granted pins. An ungranted name returns
  `-ENOENT` from every path beneath it. There is no default pin, and a missing,
  malformed, or empty `pins=` clause fails the launch.
- A `value` read returns `"0\n"` or `"1\n"`, then EOF on that descriptor. The
  value regenerates on a fresh open.
- A `value` write takes `"0"` or `"1"`, with or without a trailing newline. On a
  pin the grant made an input it returns `-EPERM`; any other payload is
  `-EINVAL`.
- `init=` is the level an output takes as the grant opens it, defaulting to
  `0`, and the backing writes it before the pad becomes an output. A line whose
  idle level is high — a reset line, a chip select — needs it: without it the
  pin drives low from the moment the wapp launches and holds the device it is
  wired to. On a pin the grant made an input it fails the launch.
- Direction, pull, and drive are fixed by the grant. `direction` is read-only,
  so a wapp cannot turn an input into an output and drive a line an external
  device is already driving. A backing that cannot honour a requested pull or
  drive mode fails the launch rather than serving `-ENOTSUP` in the field.
- Pin exclusivity across wapps is not enforced by the engine. Two wapps granted
  one line both configure it. Issue non-overlapping grants.

### `uart` — serial port

A `uart` grant hands one port to one wapp:

```
/dev/uart/
  <port>/
    data    (rw)  raw byte stream
    baud    (rw)  decimal rate, e.g. "921600"
    format  (rw)  <databits><parity><stopbits>, e.g. "8N1", "8E1", "7E2"
```

```json
{ "name": "uart", "options": "port=1,tx=1,rx=2,baud=57600,format=8E1" }
```

`port=` is required and names both the backing's port and the wapp-visible
directory. `baud=` and `format=` set the initial line configuration, defaulting
to `115200` and `8N1`. Every other key is platform addressing: `tx=`/`rx=` GPIO
numbers on ESP-IDF, `dev=/dev/ttyUSB0` on Linux. A key meaningless on the
running platform is rejected at launch, not ignored.

- A `data` read blocks until at least one byte arrives and returns **short** —
  it never waits to fill the caller's buffer. Open with `O_NONBLOCK` to get
  `-EAGAIN` on an empty receive buffer instead.
- **A blocking read has no wall-clock cap.** It returns on a byte or on
  `-EINTR`. An idle line is a UART's normal state and carries no information
  about a fault, so there is no elapsed time a timeout could be inferred from. A
  wapp that wants a deadline uses `poll()` with a timeout.
- `poll()` reports `data` readable once a byte has arrived. To learn that, it
  moves up to 32 received bytes into the driver, and the next read returns them
  first. `data` always reports writable. A line reconfiguration discards the
  moved bytes along with the receive buffer.
- `fcntl(F_SETFL, O_NONBLOCK)` switches an open `data` fd between blocking and
  non-blocking.
- A `data` write queues bytes and returns the count accepted, which may be
  short.
- `baud` and `format` are writable at runtime, because one link can carry two
  settings — a bootloader sync at 57600 8E1 and the framed channel that follows
  at 921600 8N1. A write drains the transmit buffer first, so a reconfiguration
  cannot truncate a byte already on the wire.
- **A write to `baud` or `format` discards the receive buffer.** Bytes received
  under the previous settings cannot be decoded under the new ones. A wapp that
  reconfigures mid-stream loses whatever was queued.
- A rate or format the backing cannot produce returns `-EINVAL`. The backing
  never selects the nearest achievable rate: that yields a link that looks
  configured and corrupts data.
- One wapp holds a port, exclusively; a second grant on a held port fails the
  launch. Routing several logical users onto one physical link is a broker
  wapp's job — it holds the grant and its peers reach it over `/dev/pipe`.

### `fb` — framebuffer

An `fb` grant hands one or more screens to one wapp as its writer:

```
/dev/fb/
  <screen>/
    info    (r)   "<width> <height> <format> <stride>\n"
    data    (rw)  pixels; the file offset is the byte offset
    ctl     (w)   "flush" | "flush <x> <y> <w> <h>" | "flush full" |
                  "blank on" | "blank off"
    refresh (rw)  "full" | "partial" | "fast"; only on a screen with refresh modes
```

```json
{ "name": "fb", "options": "screens=main" }
```

`screens=` lists the screens the wapp may touch, comma separated. A name the
engine does not know, a repeated name, and an empty entry fail the launch.
`observe` is reserved and never a screen name.

- `format` is `rgb565`, `rgb888`, `mono1` or `gray4`. `stride` is the byte
  length of one row. A row of `mono1` holds 8 pixels per byte, the leftmost in
  the high bit, and a row of `gray4` holds 2 per byte, the even pixel in the
  high nibble; `stride` is the row rounded up to whole bytes. A higher value is
  lighter.
- A flush of a `mono1` or `gray4` screen is widened to whole bytes, and a
  backing may widen it further to the unit its panel writes. The backing and
  `damage` get the widened rectangle.
- `data` takes positional I/O (`pread`/`pwrite`); plain `read` and `write` use
  and advance the descriptor's offset. An access is truncated at the end of the
  screen, and one starting past the end transfers 0 bytes.
- **A write changes the framebuffer, not the panel.** `flush` makes it visible
  and returns once the backing has handed the frame to the panel. A backing
  whose writes already reach the panel accepts `flush` and returns at once.
- A `ctl` line that is not one of the five forms, or a rectangle that is empty
  or leaves the screen, returns `-EINVAL`.
- One writer holds a screen; a second grant naming it fails the launch. A grant
  naming several screens takes all of them or fails.
- The engine converts, scales and draws nothing. Drawing is a library compiled
  into the wapp.

A bistable panel such as e-paper has refresh modes, and its screen has a
`refresh` node:

- A read returns the current mode and a newline. A write sets it, with or
  without a trailing newline, and returns `-EINVAL` for a name the backing does
  not offer. Each writer grant starts in `partial`, or the first mode the
  backing offers when it has no `partial`.
- `full` refreshes the flushed rectangle with a clearing flash, and `flush`
  with no rectangle the whole screen. A backing may refresh the whole screen
  for any `full` flush.
  `partial` refreshes the flushed rectangle, or with no rectangle the pixels
  that changed. `fast` uses the fastest waveform with no clearing flash.
- `flush full` refreshes the whole screen in the `full` mode for that flush
  and leaves the mode alone. It returns `-EINVAL` on a screen whose backing
  does not offer `full`.
- `blank on` and `blank off` are accepted and change nothing.
- The grant option `refresh=<mode>` sets the initial mode, as in
  `screens=ink,refresh=fast`. A mode the screen does not offer, a screen
  without refresh modes, and an `observe` grant fail the launch.
- `flush` returns once the backing has finished the refresh. A backing may
  widen the rectangle to its own unit, as for `Widen`.

With `CONFIG_WANTED_VFS_FB_OBSERVE` an `observe` grant gets a read-only view:

```json
{ "name": "fb", "options": "screens=main,observe" }
```

```
/dev/fb/<screen>/
  info    (r)   as above
  data    (r)   the last flushed image
  damage  (r)   flushed rectangles, four little-endian u16 each: x y w h
```

- An observer has no `ctl`. After it attaches, its `data` never shows a pixel
  the writer has not flushed. The engine keeps a second copy of the screen while
  an observer exists and updates it on each `flush`, before reporting the
  rectangle.
- That copy starts as the screen's pixels when the first observer attaches, so
  an observer that starts late sees the screen. That first snapshot can include
  pixels the writer has written and not yet flushed.
- A `damage` read blocks until a flush is queued, returns whole records, and
  needs a buffer of at least 8 bytes (`-EINVAL` otherwise). `O_NONBLOCK` returns
  `-EAGAIN` when nothing is queued, and a stop ends a blocked read with
  `-EINTR`. `poll()` reports it readable while a record is queued.
- Each observer has its own queue of `CONFIG_WANTED_FB_DAMAGE_QUEUE` records.
  An observer that falls behind gets one full-screen record in place of its
  queue, so no flush goes unreported.
- Observers do not count against the writer, and may launch before it. At most
  `CONFIG_WANTED_FB_MAX_OBSERVERS` observe one screen; the next fails its launch.
- A build without observers fails an `observe` grant at launch. It is never
  read as a writer grant.

### `graph` — retained display lists

A `graph` grant gives one wapp a screen it draws on like a GPU. The wapp
submits a display list per layer; the engine rasterizes the layers at the frame
rate and moves them between updates. `fb` stays the pixel path; `graph` is the
one driver in which the engine draws. Needs `CONFIG_WANTED_VFS_GRAPH` and the
screen's `fb` registration.

```json
{ "name": "graph", "options": "screens=main,layers=4,list=4096,images=2,image_bytes=65536,grids=1,grid_cells=1040" }
```

```
/dev/graph/<screen>/
  info      (r)   "<width> <height> <format> <frame-hz> <layers> <images> <grids>\n"
  ctl       (w)   "commit" | "blank on" | "blank off"
  stats     (r)   "frames <n> skipped <n> render_p95_us <n> frame_max_us <n>\n"
  prof      (r)   "apply_us <n> prepare_us <n> bin_us <n> clear_us <n>
                   send_us <n> rows <n> layer_us <n>,<n>,...\n" on one line,
                   with CONFIG_WANTED_GRAPH_PROF only
  layers/<n>/
    list    (w)   the layer's display list
    xform   (rw)  "<ax> <ay> <px> <py> <rot> <zoom> <vx> <vy> <vrot> <ease-ms>\n"
    opacity (rw)  "0" to "100"
    clip    (rw)  "<x> <y> <width> <height>\n" in screen pixels
  images/<id>/
    size    (rw)  "<width> <height>\n"
    data    (rw)  RGB565 pixels by byte offset
  grids/<id>/
    size    (rw)  "<cols> <rows> <font>\n"
    cells   (rw)  4-byte cells by byte offset
    palette (rw)  16 lines of four hex digits, one RGB565 colour each
    ctl     (w)   "scroll <lines>"
```

**Grant.** `screens=`, `layers=` and `list=` are required. Each option may
appear once; an unknown option, a repeated one, an empty entry, or a value out
of range fails the launch.

| Option | Meaning | Range |
|---|---|---|
| `screens=<name>` | exactly one registered `rgb565` screen | |
| `layers=<n>` | layers, drawn in order, 0 first | 1 to `CONFIG_WANTED_GRAPH_MAX_LAYERS` |
| `list=<bytes>[/<bytes>...]` | one list size for every layer, or one per layer in order | 64 to 65,536 each |
| `images=<n>` | images; needs `image_bytes=` | 0 to `CONFIG_WANTED_GRAPH_MAX_IMAGES` |
| `image_bytes=<bytes>` | pixel pool shared by the images | up to 16 MiB |
| `grids=<n>` | text grids; needs `grid_cells=` | 0 to `CONFIG_WANTED_GRAPH_MAX_GRIDS` |
| `grid_cells=<n>` | cell pool shared by the grids | up to 1,048,576 |

`list=` with more than one size needs exactly `layers=` sizes:
`layers=3,list=16384/2048/2048` gives layer 0 a 16,384-byte list. A layer's
lists and row bins take about 2.4 times its size.

The engine allocates everything at launch, including a second copy of each
list, transform, opacity, clip and the grid cells; a launch that cannot
allocate fails. A name or number that was not granted is `-ENOENT`. A screen
has one owner: a `graph` grant, an `fb` writer grant, or a native client. A
second grant fails its launch, and a grant takes a screen from a native client.

**Staging.** Writes to `list`, `xform`, `opacity`, `clip`, a grid's `size`,
`cells` and `palette`, and `scroll` change a staged copy. `ctl` `commit` makes
every staged change visible together at the start of the next frame and returns
once that frame has started; a stop ends the wait with `-EINTR`. Image `size`
and `data` take effect at once. A wapp that never commits leaves the last
commit on screen, or an empty screen.

**Display list.** One write replaces a layer's whole staged list. The engine
checks it during the write: `-EINVAL` for a malformed list, `-ENOSPC` for one
longer than that layer's `list=` size, and in both cases the staged list is
unchanged. A list is an 8-byte header (`G`, `L`, version 1, flags with bit 0
for anti-aliasing, a u16 record count, two zero bytes) and records, all
little-endian. A record starts with opcode, a zero byte, and its length in
bytes, a multiple of 4. Coordinates are signed 32-bit values in 1/16 pixel;
colours are RGB565.

| Opcode | Primitive |
|---|---|
| 1 | polyline: width 1 to 8, closed or not, 2 to 1,024 points |
| 2 | filled convex polygon, 3 to 64 points |
| 3 | filled triangles, 1 to 1,024 |
| 4 | filled rectangle with a corner radius |
| 5 | text run: font, alignment, UTF-8 bytes |
| 6 | image at a point |
| 7 | text grid at a point |

Every pad and reserved field is zero. A record naming an image or grid outside
the grant is `-EINVAL`; one naming an image or grid without a size draws
nothing. `sdk/graph/graph.h` builds lists that always validate.

**Transform.** `xform` places a layer point `p` at `a + zoom * R(rot) * (p - q)`,
with `a` a screen point, `q` the layer point drawn at `a`, and `rot` in degrees
clockwise. `vx` and `vy` (layer pixels per second) move `q` and `vrot` turns
`rot`, from the frame that made the transform visible, for at most
`CONFIG_WANTED_GRAPH_EXTRAPOLATE_MS`. A committed `ease-ms` above 0 moves the
layer from its displayed pose to the extrapolated one on an ease-in-out curve,
rotating the short way. The write takes exactly ten fields separated by single
spaces; `rot` is taken modulo 360, `zoom` is 0.01 to 64, and a bad value is
`-EINVAL` with the staged value unchanged. A read returns the staged value with
four fractional digits.

**Drawing.** Geometry is transformed point by point. Text, images and grids are
placed by their anchor point and never rotated or scaled. `opacity` blends each
primitive as it is drawn, so overlapping primitives of one layer compound.
`clip` limits everything a layer draws; a rectangle that leaves the screen is
`-EINVAL`, and a width or height of 0 hides the layer.

**Fonts.** IDs 0 to 3: 0 is 6 x 12 monospace, 1 is 8 x 16 monospace, 2 is a
proportional face of about 16 pixels, 3 is 16 x 32 digits and `.,:-+/ %`. IDs 0
to 2 cover ASCII, Latin-1, Latin Extended-A and box drawing (U+2500 to U+257F).
Anything else, and invalid UTF-8, draws the font's placeholder glyph.

**Images.** `size` takes `width * height * 2` bytes from the pool; `0 0`
releases them. A size the pool cannot hold is `-ENOSPC`, any other bad value is
`-EINVAL`, and a new size clears the image. `data` follows `fb` `data` for
offsets and access past the end. A write damages the rows where visible layers
draw the image, with no commit.

**Text grids.** `size` sets columns, rows and a monospace font from the cell
pool and clears the grid. A cell is a u16 code point and a u16 attribute: bits
0 to 3 foreground index, 4 to 7 background index, bit 8 inverse, bit 9
underline. `scroll <lines>` moves the content up, or down for a negative count.

**Rendering.** The engine renders in strips of `CONFIG_WANTED_GRAPH_STRIP_ROWS`
rows into two buffers, one drawn while the other is sent, and redraws only the
rows a commit, a moving layer, an image write or a `blank off` touched. A frame
with no damage sends nothing. A frame that cannot start on time is counted in
`stats` as skipped. `stats` reports the p95 render time over the last 256
rendered frames and the slowest frame since the grant started. With
`CONFIG_WANTED_GRAPH_PROF`, `prof` reports the microseconds spent, summed since
the grant started, in applying commits (`apply_us`), the rest of preparing a
frame (`prepare_us`), sorting layers' records into row bins (`bin_us`), clearing
strips (`clear_us`), the sink, waits included (`send_us`), and rasterizing each
layer (`layer_us`, layers 0 to 7, a higher layer counted in the last), with the
rows rendered (`rows`). The first read of an open takes the snapshot that every
later read of that open serves. A reader takes differences between two opens.
While the screen is blanked no frame renders; `commit` applies the staged
changes and returns.

**Backings.** A screen without a board sink renders into its `fb` pixels, so
`fb` observers see every frame: one `damage` record per rendered frame covers
its damaged rows. A board attaches a strip sink with `GraphSinkAttach`
(`vfs-graph.h`); an `fb` observer of such a screen fails its launch, and a
sink cannot attach to a screen an observer already watches. A board
may register that screen with `noPixels`, which holds no copy of the pixels: an
`fb` writer or observer grant on it fails its launch, and a `graph` grant needs
the sink. Version 1 renders `rgb565` screens only.

**Native clients.** Engine or board code can own a free screen through
`GraphClaim` and draw with the same lists, transforms and limits through the
`GraphClient*` calls. A claim sizes the lists as `list=` does: `listBytes` for
every layer, or `layerBytes`, one size per layer. A `graph` or `fb` writer
grant on that screen takes it over: the client's release callback runs, its
later calls return `-ENODEV`, and the grant starts from an empty screen.
`FbScreenOwner` reports a screen's owner, `FB_OWNER_NONE` when it is free; a
claim that follows can still lose to a grant that starts in between.

### `input` — keyboard, encoder and text events

An `input` grant hands one or more devices to one wapp as their owner:

```
/dev/input/
  <device>/
    events  (r)   event records, whole records per read
    info    (r)   "<types> keymap=<keymap>[ axis=...]\n", e.g.
                  "key text rel keymap=us"
```

```json
{ "name": "input", "options": "devices=kbd,keymap=us" }
```

`devices=` lists the devices, comma separated, and `keymap=` follows it. A name
the engine does not know, a repeated or empty name, a missing `keymap=`, and a
keymap other than the one each device declares fail the launch.

Each record is 8 bytes, little-endian:

| Offset | Field | Meaning |
|---|---|---|
| 0 | `sync` | `1` on the last record of a batch |
| 1 | `type` | `EV_SYN` `0x00`, `EV_KEY` `0x01`, `EV_REL` `0x02`, `EV_ABS` `0x03`, `EV_TEXT` `0xF0` |
| 2 | `code` (u16) | `SYN_DROPPED` `3`; a Linux key code; a Linux relative axis; `ABS_X` `0` or `ABS_Y` `1`; `0` |
| 4 | `value` (i32) | key state `1` down, `0` up, `2` repeat; a signed delta; a position in screen pixels; a Unicode scalar |

- `events` returns whole records and needs a buffer of at least 8 bytes
  (`-EINVAL` otherwise). It blocks until a record is queued. `O_NONBLOCK`
  returns `-EAGAIN` when the queue is empty, and a stop ends a blocked read with
  `-EINTR`. `poll()` reports it readable while a record is queued.
- A device queues 64 records. On overflow the engine clears the queue and queues
  one `EV_SYN` record with code `SYN_DROPPED`. A reader treats every held key as
  released on it.
- `EV_TEXT` carries the Unicode character the backing composed, with layers and
  Shift applied. A wapp reads `EV_TEXT` for what types and `EV_KEY` for keys
  that produce no character, and skips any `type` it does not know.
- A device with absolute axes lists `abs` after its other types and one
  `axis=<x|y>:<min>:<max>` word per axis in `info`, for example
  `key abs keymap=touch axis=x:0:539 axis=y:0:959`. A device without them has
  neither. A device with `abs` also has `key`. A touch is a batch of
  `BTN_TOUCH` (`0x14a`) and the axes, and the device reports one finger at a
  time.
- One wapp owns a device. A second grant naming it fails the launch, and a grant
  naming several devices takes all of them or fails. Records queued before the
  owner launched are dropped.
- A device is declared in `system.inputs` and has no hardware behind it. The
  engine merges no devices and reads no keyboard itself.

With `CONFIG_WANTED_VFS_INPUT_INJECT` a trailing `inject` token grants the
write side of the devices instead:

```json
{ "name": "input", "options": "devices=kbd,keymap=us,inject" }
```

```
/dev/input/<device>/
  info    (r)   as above
  inject  (w)   event records, queued for the owner
```

- An `inject` grant has no `events` node and does not count as the owner, so it
  may launch before or after the owner and several may coexist.
- A write takes whole records and queues each one as if the device produced it.
  A length that is not a multiple of 8 returns `-EINVAL` and queues nothing.
- Injection is as sensitive as typing on the device. Enable it only in test and
  simulator builds.
- A build without injection fails an `inject` grant at launch. It is never read
  as an owner grant.

### `led` — LEDs and backlights

A `led` grant hands one or more LEDs to one wapp:

```
/dev/led/
  <name>/
    brightness      (rw)  the level the LED shows now, 0..max_brightness
    max_brightness  (r)   1 for an on/off LED, 255 for a PWM pin LED
    trigger         (rw)  none | heartbeat | activity
    idle_ms         (rw)  activity trigger: milliseconds of inactivity, 10000 by default
    idle_level      (rw)  activity trigger: the level it fades to, 0 by default
    ctl             (w)   fade <level> <ms>
```

```json
{ "name": "led", "options": "leds=kbd:46:pwm,display,activity=kbd:kbd,activity=display:kbd" }
```

`leds=` lists the entries, comma separated. An entry with colons,
`<name>:<address>:<mode>`, opens a pin LED: `mode` is `pwm` or `onoff`, and the
backing interprets `address` (on ESP-IDF a decimal GPIO number). A bare `<name>`
selects a device the board registered with `LedDeviceRegister`
(`src/include/vfs-led.h`). `activity=<led>:<input>` ties a granted LED to an
input device. Names are `[A-Za-z0-9_-]`, at most 15 characters. A repeated
name, a malformed entry, an unknown board device, an address the backing
refuses and an unknown input device fail the launch.

- `brightness` sets the level at once and reads the level the LED shows now,
  which moves during a fade. A value above `max_brightness`, or anything that
  is not decimal digits, returns `-EINVAL`.
- `ctl` takes one line, `fade <level> <ms>`. The LED ramps from its current
  level to `<level>` over `<ms>` milliseconds, in hardware where the backing
  has it. A duration of 0 sets the level at once. Any other line returns
  `-EINVAL`.
- An on/off LED has `max_brightness` 1, and a fade on it switches at the end.
- `trigger` starts at `none`, where `brightness` alone controls the LED.
  - `heartbeat` runs from the engine loop, so it stops when the loop stops. A
    beat is a fade up and down on a backing with hardware fades, and an on
    period of one loop pass otherwise. While it runs, a write to `brightness`
    or `ctl` returns `-EBUSY`. Writing another trigger leaves the LED dark.
  - `activity` holds the level last written to `brightness` or `ctl`. After
    `idle_ms` with no event on its input device it fades to `idle_level` over
    1 s, never brighter than the level held. The next event fades back over
    100 ms. A write to `brightness` or `ctl` counts as activity. An `idle_ms`
    of 0 turns the fade off. Without an `activity=` entry for the LED, writing
    `activity` returns `-EINVAL`.
- One wapp owns a LED. A second grant naming it fails the launch with
  `-EBUSY`, and a grant naming several LEDs takes all of them or fails.
- A pin LED exists while its grant does. A board device stays registered, and
  its trigger and idle settings return to their defaults when the grant ends.
- `observe` grants are not available: such a grant fails the launch.

The engine loop calls `LedTick()` about once a second, so idle and heartbeat
timing has that resolution. Input events reach the activity trigger at once.

### `power` — power-mode ladder

A `power` grant hands one power device to a wapp. Every board provides `main`.

```
/dev/power/
  <name>/
    mode    (r)   <mode> <seconds since it began>
    event   (r)   enter <mode> | exit <mode> <cause>, whole lines, blocking
    wake    (r)   the cause of the last boot or wake
    caps    (r)   the modes, wake sources and power-off capability of the board
    rails   (r)   one line per switchable rail the board reports
    policy  (rw)  the declared policy, one line per mode (control only)
    ctl     (w)   activity | ready | mode <name> | alarm <s> (control only)
```

```json
{ "name": "power", "options": "devices=main" }
{ "name": "power", "options": "devices=main,control" }
```

`devices=` names exactly one device the board registered with
`PowerDeviceRegister` (`src/include/vfs-power.h`). The clause `control` adds
`policy` and `ctl`; without it those nodes are absent. Any number of wapps may
read, and one wapp holds `control` at a time: a second `control` grant fails
the launch with `-EBUSY`. A device that was not granted answers `-ENOENT`.

**Modes.** `active`, `standby`, `suspend`, `sleep`, `off`, from most to least
awake. `active` and `off` always exist; `caps` lists the others. `standby`
stops nothing. `suspend` stops Wi-Fi, calls each client's suspend callback in
reverse registration order, then the board's hook, then halts the CPU in a
light sleep that keeps memory; the wapps continue where they stopped on wake.
`sleep` does the same and ends in a deep sleep that resets the CPU. `off` calls
the board's power-off hook. When the board cannot cut power with external power
present, or the hook returns, `off` enters `sleep` with no timer and only the
power key as a wake source. A platform that cannot sleep deeply sleeps lightly.

**Policy.** One line per mode in ladder order, `active` excluded:

```
standby idle=60
sleep after=1800 battery wake=key alarm=1800 resume=active
off idle=86400 battery
```

| Term | Meaning |
|---|---|
| `idle=<s>` | Enter the mode after `<s>` seconds without `activity`. |
| `after=<s>` | Enter the mode after `<s>` seconds in the previous mode on the ladder. An `alarm` cycle does not restart the count. |
| `battery` | A timer enters the mode only without external power, and `idle` and `after` count only the time since external power went. A `mode` request is not affected. |
| `wake=<list>` | Wake sources armed in the mode, comma separated, from `caps`. |
| `alarm=<s>` | In `suspend` or `sleep`, wake after `<s>` seconds, prepare the wapp, and return to the mode. |
| `resume=<mode>` | `active` or `standby`: where a key wake goes. The default is `active`. |
| `grace=<s>` | How long the engine waits for `ready`. The default is 10. |

A write replaces the whole policy at once. A mode out of order, repeated,
unknown or not in `caps`, an unknown or repeated term, a number of zero or more
than nine digits, `alarm` outside `suspend` and `sleep`, a wake source the
board cannot arm in that mode, and a write of 256 bytes or more return
`-EINVAL` and leave the previous policy. A write of a newline alone clears it.
A mode with neither `idle` nor `after` is entered only by `mode`. Writing the
policy in force keeps the running deadlines.

**Transitions.** When a timer expires or a wapp writes `mode <name>`, the
engine queues `enter <mode>` on `event`. The wapp prepares and writes `ready`;
the engine enters the mode then, or when the grace ends, within 100 ms. A hung
wapp delays a transition and cannot stop it. A request toward `active` takes
effect at once and queues `exit <mode> request`. A wake from a key enters the
`resume` mode and queues `exit <mode> <word>`. `activity` restarts the idle
count and returns from `standby` to `active`. While a transition runs its
hooks, a write to `policy` or `ctl` returns `-EBUSY`.

**Event.** `event` returns whole lines and blocks until one is queued. With
`O_NONBLOCK` it returns `-EAGAIN` when empty. It supports `poll`, a stop ends
the wait, and the read buffer holds at least 40 bytes. The queue holds 8 lines
and drops the oldest.

**Wake.** `wake` reads `cold`, `timer`, `alarm`, `key`, or a word the board
names. After a deep sleep it reads the cause of that wake.

A `timer` wake only moves the device to a deeper mode, so the board and the
drivers stay suspended through it, and the deeper mode does not suspend them
again. When no deeper mode is due 1 s after the wake, the device sleeps again
in the same mode with the next deadline armed. An `alarm` wake resumes them as
a key wake does.

A `timer` or `alarm` wake that finds external power ends a `sleep` whose policy
line has `battery`. The engine queues `exit sleep power`, then enters the first
mode of the policy without `battery` as any transition does. Without such a
mode, the device stays in `active`. `wake` still reads `timer` or `alarm`.

**Board safety.** The board reports `key held` and `battery low` with
`PowerNotify`. The engine then queues `enter off` and powers off after the
grace, at most 3 s, with or without a policy and a responsive wapp. No policy
and no `ctl` write can turn this off, and a notice that arrives during a sleep
is kept through the wake.

**Persistence.** The mode, the policy and the deadlines live in the engine, so
a restarted wapp reads them again. Across a `sleep` they are kept in RTC memory
on ESP-IDF with the `ctl` alarm, and a wake lands in the saved ladder. The
Linux backing records state only: its sleeps return at once.

### `haptic` — vibration motors

A `haptic` grant hands one or more motors to one wapp:

```
/dev/haptic/
  <name>/
    ctl      (w)  play <effect> | pulse <ms> | stop
    effects  (r)  the supported effect names, one per line
    busy     (r)  1 while an effect or pulse runs, otherwise 0
```

```json
{ "name": "haptic", "options": "motors=main" }
{ "name": "haptic", "options": "motors=buzzer:12:onoff" }
{ "name": "haptic", "options": "motors=main,observe" }
```

`motors=` lists the entries, comma separated. An entry with colons,
`<name>:<address>:onoff`, opens a motor on a pin; the backing interprets
`address` (on ESP-IDF a decimal GPIO number). A bare `<name>` selects a device
the board registered with `HapticDeviceRegister` (`src/include/vfs-haptic.h`).
A trailing `observe` makes the whole grant read-only: it names board devices
only, has no `ctl`, and does not count against the writer. Names are
`[A-Za-z0-9_-]`, at most 15 characters. A repeated name, a malformed entry, an
unknown board device, an address the backing refuses, and an `observe` grant
that names a pin motor fail the launch.

- `ctl` takes one line. `play <effect>` starts an effect, `pulse <ms>` runs the
  motor for `<ms>` milliseconds, and `stop` ends whatever runs. A write returns
  once the command has started, not when it ends. Any other line returns
  `-EINVAL`.
- The effects are `click`, `double`, `buzz` and `alert`. `effects` lists the
  ones the device plays, and `play` of any other name returns `-EINVAL`. A pin
  motor plays all four as on-times: 25 ms, 25 ms on and 25 ms on with 60 ms
  between, 150 ms, and 500 ms.
- `pulse` takes 1 to 2000 milliseconds. A larger value, 0, or anything that is
  not decimal digits returns `-EINVAL`.
- A `play` or `pulse` while another runs replaces it. Commands do not queue,
  and `stop` is never an error.
- One wapp owns a motor. A second writer grant naming it fails the launch with
  `-EBUSY`, and a grant naming several motors takes all of them or fails.
- A motor stops when its writer's grant ends. A pin motor exists while its
  grant does; a board device stays registered.
- The driver does not limit how often a wapp plays. A board may take the motor
  for its own pulses regardless of the grant.

### `rtc` — wall clock

An `rtc` grant hands one clock device to a wapp:

```
/dev/rtc/
  <name>/
    time    (rw)  seconds since 1970-01-01 00:00:00 UTC, decimal
    status  (r)   valid | invalid
    source  (r)   none | rtc | sntp | server | manual
```

```json
{ "name": "rtc", "options": "devices=main" }
{ "name": "rtc", "options": "devices=main,set" }
```

`devices=` names exactly one device the engine or the board provides. The clause
`set` allows writes to `time`. Names are `[A-Za-z0-9_-]`, at most 15 characters.
A missing clause, a list of devices, an unknown clause and an unregistered
device fail the launch. A device that was not granted answers `-ENOENT` for
every node beneath it. Any number of wapps may hold a grant for the same
device, and any number may hold `set`; the last write wins.

- `time` reads the device's time, taken from the device at the time of the read,
  followed by `\n`. It returns `-EIO` while `status` is `invalid` and when the
  device does not answer.
- `status` reads `valid` or `invalid`, and returns `-EIO` when the device does
  not answer. A chip device is `invalid` after a power loss or a stopped
  oscillator. The software device is `invalid` until its first write since
  boot. On Linux and OpenWrt, where the operating system keeps the clock, it
  follows the host clock and is `valid` while that clock reads 2000-01-01 to
  2099-12-31.
- `source` reads `none` until a write, and then the source that the write
  named. After a boot in which `main` was `valid` it reads `rtc`.
- `status` and `source` are read-only, and so is `time` without `set`: a write
  or an open for writing returns `-EACCES`.
- A read returns the whole line in one call, and a read after it returns 0. A
  buffer shorter than the line gets the part that fits.
- A write to `time` is one call holding `<seconds>` or `<seconds> <source>`,
  with an optional final newline. `<source>` is `rtc`, `sntp`, `server` or
  `manual`, and defaults to `manual`. `<seconds>` is an integer from 946684800
  to 4102444799; a value outside the range, a sign, a fraction, a non-digit, an
  unknown source or any other line returns `-EINVAL`.

The device named `main` drives the engine's system clock. After the board has
registered its devices and before the supervisor starts, a valid `main` sets
`CLOCK_REALTIME` and `/proc/clock_quality` to `HARDWARE_RTC`. A write to `main`
sets the device, then the system clock, then the source and the quality:
`rtc` gives `HARDWARE_RTC` (0), `sntp` gives `SNTP_CALIBRATED` (1), and `server`
and `manual` give `SIMPLE_CALIBRATION` (2). If the device write fails, the
write returns `-EIO` and nothing changes. If setting the system clock fails,
the write returns `-EIO`, or `-EPERM` when the operating system refuses to let
the engine set it, the device keeps the new time, and the source and the
quality keep their values. Any other device is a plain clock and leaves
the system clock alone.

Every engine provides `main`. Without a board device, `main` is a software
device whose time is the system clock. A hosted engine never writes the
hardware clock: the operating system does that. A write to `main` there needs
permission to set the host clock, which an engine in a container usually lacks. A board registers chip devices with
`RtcChipRegister` or `RtcDeviceRegister` (`src/include/rtc-chip.h`,
`src/include/vfs-rtc.h`) before the engine starts. The library drives the
PCF85063A (`RtcChipPcf85063`) and the PCF8563 (`RtcChipPcf8563`).
`RtcChipPcfDetect` tells the two apart at address 0x51: it writes bit 7 of
register 03h, which only the PCF85063A stores, and restores the byte. The
PCF8563 reads its time as invalid when the century bit is set. A chip whose
`set` leaves the oscillator-stop flag set returns `-EIO` from the write. The
device holds UTC: there are no time zones, daylight saving rules or leap
seconds.

### `lora` — LoRa radios

A `lora` grant hands LoRa radios the board registered to a wapp:

```
/dev/lora/
  <name>/
    rx      (r)   frame records, one per received frame
    tx      (w)   one write is one frame
    ctl     (w)   set, start, stop
    status  (r)   key=value lines
```

```json
{ "name": "lora", "options": "devices=main" }
{ "name": "lora", "options": "devices=main,tx" }
```

`devices=` lists radios the board registered, and a final `tx` allows writes
to `tx`. Names are `[A-Za-z0-9_-]`, at most 15 characters. An unknown radio, a
radio named twice and an unknown clause fail the launch. A radio that was not
granted answers `-ENOENT` for every node beneath it. Without `tx`, an open of
`tx` for writing and any write to it return `-EACCES`.

One wapp owns a radio at a time. Its first open of `rx`, `tx` or `ctl` takes
the radio and wakes the chip into standby; an open of any of the three by
another wapp returns `-EBUSY`. When the owner has closed all three, the chip
sleeps and its settings are forgotten. `status` is readable by every holder of
the grant, whoever owns the radio.

`ctl` takes one command per write, with an optional final newline:

- `set freq=<Hz> sf=<5..12> bw=<kHz> [cr=<5..8>] [sync=0x<hh>] [power=<dBm>]
  [preamble=<n>] [cad=<0|1>]` configures the modem. `freq`, `sf` and `bw` are
  required; `bw` takes up to three decimals (`62.5`, `31.25`). The defaults are
  `cr=5`, `sync=0x12` and `preamble=8`. `sync` is the 1-byte LoRa sync word
  (`0x12` private, `0x34` LoRaWAN, `0x2B` Meshtastic); the backing converts it
  for its chip. A malformed command, a repeated or unknown key and a value the
  chip refuses return `-EINVAL`, and change nothing. Receive is never limited,
  so any channel the chip takes is accepted. `power` is clamped to the limit of
  the band holding the channel, `freq ± bw/2`, and defaults to it, or to 0 dBm
  outside every band. `cad=1` on a radio without channel
  activity detection returns `-ENOTSUP`. A `set` while receiving stops, applies
  and resumes receive.
- `start` begins continuous receive; before a successful `set` it returns
  `-EINVAL`. `stop` returns the radio to standby.

`rx` returns whole records, as many as fit; a buffer smaller than the next
record returns `-EINVAL` and consumes nothing. A read blocks until a record is
queued, a non-blocking read returns `-EAGAIN`, and `poll` reports readable when
a record is queued. A record is a 20-byte little-endian header, then the
payload:

| Offset | Field | Meaning |
|---|---|---|
| 0 | `flags` u8 | bit 0: CRC good |
| 1 | reserved u8 | 0 |
| 2 | `len` u16 | payload bytes, 0 to 255 |
| 4 | `rssi` i16 | tenths of a dBm |
| 6 | `snr` i16 | tenths of a dB |
| 8 | `dropped` u32 | frames discarded since the previous record was read |
| 12 | `t_ms` u64 | milliseconds since engine start, when the frame was queued |

Frames are queued only while the radio receives and only with a good CRC. The
queue holds `CONFIG_WANTED_LORA_QUEUE_LEN` frames; when it is full, the oldest
is discarded and counted.

A write to `tx` is one frame of 1 to 255 bytes: a longer one returns
`-EMSGSIZE`, an empty one `-EINVAL`, and one before a `set` `-EINVAL`. It blocks
until the frame is sent. A radio that was receiving resumes receive before the
write returns. With `cad=1`, the write detects channel activity first and
returns `-EBUSY` on a busy channel, sending nothing. A chip fault returns
`-EIO`. A radio without transmit returns `-ENOTSUP`.

The board declares bands, each with a frequency range, a power limit and a duty
cycle as a share of an hour. A write to `tx` on a channel outside every band
returns `-EPERM`, so a board without bands receives only. The core keeps a duty-cycle account for each
band from the time on air of each frame sent (explicit header and CRC, as the
SX126x and LR11xx data sheets give it), over the last hour. A frame that would
exceed it returns `-EAGAIN`; a busy channel charges nothing.

`status` reads `state` (`sleep`, `standby`, `rx`, `tx`), `owner` (`none`,
`held`), after a `set` the applied `freq`, `sf`, `bw`, `cr`, `sync`, `power`,
`preamble` and `cad`, then `rx_frames`, `rx_dropped`, `queue`, `tx_frames`,
`tx_busy`, `tx_ready_ms` and `chip`. `tx_ready_ms` is the wait until a frame of
the last size written fits the account, 255 bytes before the first. A wapp
ignores a key it does not know.

A board registers a radio with `LoraDeviceRegister` (`src/include/vfs-lora.h`):
a name, a chip name for `status`, the backing's operations (`configure`,
`start`, `stop`, `sleep`, and optional `transmit` and `channel_active`), and its
bands. The backing pushes each received frame with `LoraDevicePush` and never
touches the queue or the account.

### `/dev/ble/` — Bluetooth Low Energy

`ble` exposes the device's BLE radio under `/dev/ble`. The `drivers[]` `options`
string accepts comma-separated role clauses. An empty string exposes
`/dev/ble/state` only. Built with `CONFIG_WANTED_VFS_BLE`, the driver implements
`scan` (`CONFIG_WANTED_BLE_SCAN`), `gatt` (`CONFIG_WANTED_BLE_GATT`), and
`central` (`CONFIG_WANTED_BLE_CENTRAL`), and `l2cap`
(`CONFIG_WANTED_BLE_L2CAP`). `beacon`, and any role disabled at build time,
fail launch with `ENOTSUP`. An unknown or repeated clause fails launch with
`EINVAL`, and `gatt` without a board GATT table or `l2cap` without a board
channel table fails with `ENODEV`.

```text
/dev/ble/state                            (r)   always
/dev/ble/ctl                              (w)   scan
/dev/ble/adv                              (r)   scan
/dev/ble/peer/state                       (r)   gatt or l2cap
/dev/ble/peer/ctl                         (w)   gatt or l2cap
/dev/ble/peer/bonds                       (r)   gatt or l2cap
/dev/ble/gatt/<name>                      (rw)  gatt, one file per registered characteristic
/dev/ble/l2cap/<name>                     (rw)  l2cap, one file per registered channel
/dev/ble/central/ctl                      (w)   central
/dev/ble/central/state                    (r)   central
/dev/ble/central/gatt/<svc>/<chr>/props   (r)   central, while connected and ready
/dev/ble/central/gatt/<svc>/<chr>/value   (rw)  central, read/write properties
/dev/ble/central/gatt/<svc>/<chr>/cmd     (w)   central, write_nr property
/dev/ble/central/gatt/<svc>/<chr>/notify  (r)   central, notify/indicate properties
```

`/dev/ble/state` reports `controller` (`ready` or `absent`), `adv_sets`,
`ext_scan`, `adv_dropped`, and `roles`. `peer/state`, `peer/ctl`, `peer/bonds`,
and `/dev/ble/state` have no exclusive owner. At most one wapp owns each of
`scan`, `gatt`, and `central`, and each L2CAP channel, at a time. A second wapp that opens a held role
receives `EBUSY` until the owner closes every descriptor of that role. A wapp
holds at most three open snapshot text files at once; a fourth open returns
`EMFILE`. Each open snapshot file keeps the text rendered at open.

#### Observer (`scan`) role

Launching a wapp with the `scan` clause allocates a ring of
`CONFIG_WANTED_BLE_ADV_QUEUE` entries (default 16) of up to 1650 bytes each. The
ring is freed when no launched wapp holds the clause. Opening `/dev/ble/ctl` or
`/dev/ble/adv` claims the `scan` role. Closing the last `scan` descriptor stops
scanning and drops unread reports.

- `/dev/ble/ctl` accepts `scan start [active] [addr=<12 hex digits>]` and
  `scan stop`, with an optional trailing `\n`. Starting while scanning stops the
  active scan first and leaves queued reports in `/dev/ble/adv`. Starting while
  the controller is absent returns `EIO`. When the controller returns after a
  reset, a started scan resumes with the same mode and filter.
- Each read of `/dev/ble/adv` returns one queued report formatted as
  `t=<ms> addr=<12 hex> type=public|random rssi=<dbm> kind=<kind> data=<hex>\n`,
  where `kind` is `ind`, `nonconn`, `scan_ind`, `direct`, `rsp`, or `ext`.
  Extended advertising reassembles up to 1650 bytes on targets with extended
  scanning. Reading into a buffer smaller than the line returns `EINVAL` and
  drops nothing. Queue overflow, truncated extended packets, and extended
  packets whose reassembly was cut short increment `adv_dropped` in
  `/dev/ble/state`.

#### Peripheral (`gatt`) role

`peer/ctl` accepts one command per write (optional trailing `\n`):

- `pair open [<seconds>]`: opens the pairing window for 120 s (default) or 10 to
  600 s. While the bond store has room, a connected bonded central is
  disconnected, and while the window is open a central whose identity address
  is bonded is disconnected as it connects, or once it encrypts if its address
  resolves only then, so a new central can connect. A full store keeps bonded
  centrals connected. To pair a bonded central anew, `forget` it first.
- `pair close`: closes the window and disconnects an unbonded central.
- `pair confirm` / `pair reject`: answers a waiting numeric comparison shown in
  `peer/state` as `pairing=<code>`.
- `forget <12 hex digits>` / `forget all`: deletes stored bonds and disconnects a
  connected central whose bond is removed.

Pairing uses LE Secure Connections with numeric comparison only. A central
whose link is encrypted without a bond, without MITM protection, or without LE
Secure Connections is disconnected, and the keys it stored are deleted.

The board's GATT table is served only on the link a central opens to the peer
role. On the link the `central` role opens, a read of the table returns the ATT
error Read Not Permitted and a write returns Write Not Permitted.

Each characteristic file under `/dev/ble/gatt/<name>` maps directly to its
properties:

- Reads return whole values written by a central (`WRITE` or `WRITE_NR`),
  blocking when empty (`EAGAIN` when non-blocking, `EINVAL` without consuming if
  the buffer is smaller than the value). The queue holds
  `CONFIG_WANTED_BLE_GATT_RX_QUEUE` bytes and at most one value per 8 bytes of
  it; when either limit is reached, the oldest values are dropped.
- Writes send notifications or indications (choosing indications when both are
  supported and subscribed), or set (`VALUE` mode) or enqueue (`QUEUE` mode)
  values for `READ` characteristics. A `QUEUE` holds
  `CONFIG_WANTED_BLE_GATT_TX_QUEUE` bytes and at most one value per 8 bytes of
  it. Each central read removes one value; a long read (Read Blob) continues
  that value.

#### L2CAP channels (`l2cap`)

The board registers up to `CONFIG_WANTED_BLE_L2CAP_MAX_CHANNELS` channels
(default 3) before boot: a file name, an LE PSM from `0x0080` to `0x00FF`, a
security level, and a maximum SDU size from 23 to 65535 bytes (default 2048).
Each channel is the file `/dev/ble/l2cap/<name>`; the central opens the channel
on the PSM.

- Opening the file takes the channel's ownership; a second wapp receives `EBUSY`
  until the owner closes every descriptor on it. Closing the last descriptor
  disconnects the channel.
- The device refuses a channel the central opens while no wapp holds the file,
  and a second channel on a PSM that is already open.
- A read returns one whole SDU. A buffer smaller than the next SDU returns
  `EINVAL` and consumes nothing. Reads block, and non-blocking reads return
  `EAGAIN`.
- A write sends one whole SDU. A write over the channel's maximum SDU size, or
  over the size the central accepts, returns `EMSGSIZE`. Without an open channel
  or a link, a write returns `ENOTCONN`. Writes block while the central has
  granted no credit.
- Each channel queues received SDUs up to `CONFIG_WANTED_BLE_L2CAP_RX_SDUS`
  (default 2) maximum-size SDUs of data and `CONFIG_WANTED_BLE_L2CAP_RX_ITEMS`
  (default 16) SDUs of any size. When the queue is full, the next SDU waits
  for a read and the channel gets no new receive buffer. Credits count frames,
  and each accepted SDU tops the sender back up to a full window, so a sender
  still holding credits sends another frame and the stack ends the channel.
  The queue absorbs a burst between reads, not a reader that stops; read
  promptly.
- A link drop closes every channel. SDUs already queued stay readable.

#### Central (`central`) role

Opening any node under `/dev/ble/central/` claims the `central` role. Closing the
last descriptor disconnects any active central link. On builds with
`CONFIG_WANTED_BLE_MAX_CONNECTIONS=1` (default), `connect` returns `EBUSY` while
a peripheral connection is active, and peripheral advertising pauses while the
central link is active. Set `CONFIG_WANTED_BLE_MAX_CONNECTIONS=2` to run central
and peer roles concurrently.

- `/dev/ble/central/ctl` accepts `connect <12 hex> public|random [<seconds>]`
  (1 to 60 s, default 10 s), `disconnect`, `pair`, `pair confirm`, `pair reject`,
  and `passkey <6 digits>`. `connect` blocks until MTU exchange and primary
  service, characteristic, and CCCD discovery complete (`EAGAIN` on non-blocking
  descriptors, `ETIMEDOUT` with `conn_err=timeout` on connect timeout, `EIO` on
  discovery failure, `EISCONN` while already connected). A link that forms after
  `connect` gave up is ended.
- `/dev/ble/central/state` reports `state` (`idle`, `connecting`, `discovering`,
  or `ready`), `addr`, `addr_type`, `mtu` (when ready), `security` (`none`,
  `encrypted` without MITM protection, `authenticated` for passkey entry over
  LE Secure Connections or legacy pairing, or `lesc` for LE Secure Connections
  numeric comparison), active `pairing` prompt (`compare <code>`, `passkey`, or
  `display <code>`), `pair_result`, `att_err`, `conn_err`, and
  `notify_dropped`. `conn_err` is one of `timeout`, `connect_failed`,
  `discovery_failed`, `att_timeout`, `local`, `remote_terminated`,
  `supervision_timeout`, `auth_failed`, `controller_reset`, or `hci_0xNN` for
  another HCI reason.
- A pairing prompt can appear while `state=discovering`, when the peripheral
  requests security. Answer it with `pair confirm`, `pair reject`, or
  `passkey`. `display <code>` appears when the peripheral has only a keyboard:
  show the code for the user to type there; it takes no answer. An unanswered
  prompt fails the pairing after 30 s with `pair_result=failed timeout`. An
  unanswered `passkey` or `display` prompt also ends the connection.
- Central pairings do not write to `/dev/ble/peer/bonds`. When a pairing on the
  central link creates a new bond, the bond is deleted when encryption starts.
  A bond that the peer role already holds for that device is kept.
- Under `/dev/ble/central/gatt/`, services and characteristics use lowercase
  4-hex (16-bit) or 36-char RFC 4122 (128-bit) UUID directory names, adding `.2`,
  `.3`, ... in handle order on duplicates:
  - `props` lists space-separated capability tokens (`broadcast`, `read`,
    `write_nr`, `write`, `notify`, `indicate`, `auth_write`, `ext`).
  - `value` issues blocking ATT reads and writes (long transfers up to 512
    bytes). A read buffer smaller than the value returns `EINVAL` and discards
    that response.
  - `cmd` issues ATT Write Command payloads up to `mtu - 3` bytes (`EMSGSIZE`
    over limit; `EAGAIN` when non-blocking and stack buffers are full).
  - Opening `notify` enables CCCD indications if offered, else notifications, and
    blocks until confirmed (`EBUSY` on second open). At most
    `CONFIG_WANTED_BLE_CENTRAL_NOTIFY_FILES` (default 4) `notify` files are open
    at once. One more open returns `EMFILE`. Launching a wapp with the `central`
    clause allocates their queues. Closing disables the CCCD.
    Reads return one queued payload (`EAGAIN` when non-blocking and empty). The
    per-file ring holds `CONFIG_WANTED_BLE_CENTRAL_NOTIFY_QUEUE` values
    (default 16); overflow drops the oldest item and increments
    `notify_dropped`.
  - ATT permission errors map to `EACCES`, invalid length to `EMSGSIZE`, other
    ATT errors to `EIO` (saved in `att_err`), and a 30 s ATT timeout returns
    `ETIMEDOUT` and drops the connection.
  - One ATT request is outstanding at a time: a `value` read or write and a
    `notify` open or close wait for the request before them. A request whose
    caller stops waiting stays outstanding until the peripheral answers or
    the 30 s timeout passes. On disconnect, the discovered tree
    disappears and open handles under it return `ENOTCONN`.

A board registers its GATT table, name prefix, and advertising interval before
boot via `BleRegisterGatt()` (`src/include/vfs-ble.h`), and reads the current
peer state without blocking via `BlePeerState()`.

### `wbus` — local message bus

Wapps on one engine exchange typed messages through `/dev/wbus/msg`: a wapp
serves a named object, another calls a method of it and gets one reply, and the
server emits events to subscribers. The engine routes on a fixed header, stamps
the sender of every message, and never reads a payload. Payloads are the
wapps' own; CBOR by convention. Bulk or continuous data goes through a
[pipe](#devpipename--inter-wapp-ipc) named in a message.

```json
{"name": "wbus", "options": "serve=tg-display,call=supervisor.*,listen=supervisor.exited"}
```

- **The grant is one `drivers[]` entry** whose `options` are comma-separated
  clauses, each of which may repeat: `serve=<object>`, `call=<object>.<method>`
  and `listen=<object>.<event>`. `call=<object>.*` and `listen=<object>.*` allow
  every method or event of the object. Names hold 1 to 15 characters of
  `[A-Za-z0-9_-]`; `*` is valid only as a whole method or event name. A
  malformed clause, a bad name, an empty grant or more than
  `CONFIG_WANTED_WBUS_CLAUSES` clauses (8) fails the launch.
- **A wapp with no grant has no `/dev/wbus`:** every path under it returns
  `ENOENT`.
- **`supervisor` is reserved.** Only the supervisor instance may hold
  `serve=supervisor`; any other launch config that holds it fails.
- **`msg` opens only with `O_RDWR`** (`EINVAL` otherwise). Each open is one
  endpoint. A wapp holds `CONFIG_WANTED_WBUS_EP_PER_WAPP` endpoints (2) and the
  engine `CONFIG_WANTED_WBUS_ENDPOINTS` (0: `CONFIG_WANTED_MAX_WAPPS` plus 2);
  an open past either returns `ENOSPC`.
- **One write is one message and one read is one message.** `wbus.h` holds the
  header; integers are little-endian.

| Offset | Size | Field | Meaning |
|--------|------|-------|---------|
| 0 | 1 | `version` | `1` |
| 1 | 1 | `type` | `1` CALL, `2` REPLY, `3` EVENT, `4` SERVE, `5` UNSERVE, `6` SUBSCRIBE, `7` UNSUBSCRIBE |
| 2 | 2 | `len` | Payload bytes, at most `CONFIG_WANTED_WBUS_PAYLOAD_MAX` (256) |
| 4 | 4 | `id` | Call identifier |
| 8 | 4 | `status` | In a REPLY, 0 or a WASI errno value; ignored on any other write |
| 12 | 2 | `dropped` | On read: events this endpoint lost since its previous read |
| 14 | 2 | reserved | Zero |
| 16 | 16 | `object` | NUL-padded name |
| 32 | 16 | `member` | NUL-padded method or event name; empty for SERVE and UNSERVE |
| 48 | 16 | `peer` | On read: the sender's instance name, set by the engine. On an EVENT write: the wapp to address, or empty |

- **A write that is not one whole, well-formed message returns `EINVAL`:** a
  length other than `64 + len`, an unknown `version` or `type`, a non-zero
  reserved field, or a name that breaks the rules above. A `len` past the limit
  returns `EMSGSIZE`. A read into a buffer smaller than the next message
  returns `EINVAL` and consumes nothing, so size the buffer as 64 plus the
  `wbus_payload` that `/proc/wanted` reports.
- **SERVE** registers `object` on the endpoint: `EACCES` without a `serve`
  clause, `EBUSY` while another endpoint serves it, `ENOSPC` when
  `CONFIG_WANTED_WBUS_OBJECTS` (8) are served. UNSERVE removes it, and
  returns `EINVAL` for an object the endpoint does not serve.
- **CALL** sends `member` of `object` to its server. It returns `EACCES` with
  no matching `call` clause, `ENOENT` with no server, and `EAGAIN` while the
  endpoint has `CONFIG_WANTED_WBUS_PENDING` calls (4) whose reply it has not
  read. A call waits
  for room in the pool or the server's queue, or returns `EAGAIN` on an
  `O_NONBLOCK` endpoint. The engine never checks that the server implements the
  method; a server answers an unknown one with `status` `ENOSYS` (52).
- **The server reads the call with `peer` set to the caller** and an
  identifier the engine assigned. It answers with a REPLY that carries that
  identifier. The caller reads the REPLY with its own `id` back, `peer` set to
  the server, and the called `object` and `member`. A REPLY for an identifier
  the endpoint does not hold, or a second REPLY, returns `EINVAL`. A REPLY never
  waits: the call reserved its slot.
- **SUBSCRIBE** names `object` and `member` and needs a matching `listen`
  clause (`EACCES`); a server need not exist. An endpoint holds
  `CONFIG_WANTED_WBUS_SUBS` subscriptions (4), then `ENOSPC`. UNSUBSCRIBE
  removes one, and returns `EINVAL` when there is none.
- **EVENT** is written by the endpoint that serves `object` (`EACCES`
  otherwise) and never blocks. Every endpoint subscribed to it gets a copy with
  `peer` set to the server. A copy that finds the subscriber's queue
  (`CONFIG_WANTED_WBUS_QUEUE`, 8) or the pool full is discarded and counted in
  the subscriber's next `dropped`. An EVENT with `peer` naming a wapp reaches
  only that wapp's subscribed endpoints; a wapp that does not exist, or has no
  subscription, receives nothing and the write still succeeds. The addressed
  wapp still needs its `listen` clause.
- **Messages share one pool** of `CONFIG_WANTED_WBUS_POOL` slots (16), each
  `64 + CONFIG_WANTED_WBUS_PAYLOAD_MAX` bytes, allocated when the first
  wapp with a `wbus` grant launches. A call takes two slots, the request and its reply. Messages from
  one endpoint to another arrive in the order written.
- **A read blocks** until a message is queued, and `O_NONBLOCK` returns `EAGAIN`
  instead. Nothing else ends the wait but a stop, which returns `EINTR`.
  `poll()` reports an endpoint readable when a message is queued and writable
  when the pool holds a call. Writable does not mean the server's queue has
  room, so a non-blocking CALL can still return `EAGAIN`; retry it on a timer
  rather than on the next `POLLOUT`. A blocked wapp costs no CPU.
- **Closing an endpoint, or the wapp stopping or exiting, releases it.** It
  unregisters its objects and subscriptions and frees its queued messages. Each
  call pending at a released server gets a REPLY with `status` `EPIPE` (64)
  and an empty payload. A call pending from a released client is cancelled; the
  server's later REPLY succeeds and is discarded. After a supervisor respawn
  the `supervisor` object returns once the new instance serves it, and a call
  made before returns `ENOENT`.
- **`status`** is a read-only text node of `key=value` lines about the reading
  wapp's own endpoints: `endpoints`, `serving`, `subscribed` (as
  `object.event`), `pending`, `queued`, `dropped`, and the engine-wide
  `pool_free`. Ignore a key you do not know.

```c
#include "wbus.h"

int fd = open(WBUS_MSG_PATH, O_RDWR);
/* write a CALL header and payload, poll for the reply, read it */
```

### `wifi` — Wi-Fi station and access point

A `wifi` grant reaches the board's one radio:

```
/dev/wifi/
  status  (r)  link state, one line
  scan    (r)  results of the last scan, then EOF
  networks (r) the same scan with each network's security, then EOF
  rssi    (r)  signal of the current link in dBm, one line
  ctl     (w)  scan | connect <ssid> [pass] | disconnect | ap_start | ap_stop
```

There is no per-resource identity in the path — a device has one radio — so
`readdir /dev/wifi` lists the nodes the backing serves. ESP-IDF serves all
five; NuttX serves `status`, `scan` and `ctl`, and `open` of `networks` or
`rssi` answers `-ENOENT` there.
A wapp holds at most 8 descriptors across the nodes on ESP-IDF and 4 on
NuttX; one more answers `-EMFILE`.

- **`status`** reports one line, re-arming on a fresh `read` whenever the state
  changes (the same per-descriptor latch `gpio`'s `value` uses):
  - `disconnected` — no intent stored.
  - `connecting` — an association attempt is in flight, whether the first one
    or a driver-initiated retry; the two are not distinguished.
  - `connected <ssid> <ip>` — associated and addressed.
  - `ap <ssid>` — hosting an access point (ESP-IDF only; see below).
- **`scan`**, after `write "scan"` on `ctl`, streams the result as one
  `<ssid> <bssid> <rssi>` line per visible AP, then EOF. A `read` before any
  scan has run on that descriptor also returns EOF.
- **`networks`** streams the same networks as `scan`, in the same order, as
  `<ssid> <bssid> <rssi> <security>` lines, then EOF. `<security>` is `open`
  for an open network and `secured` for every other mode, Enhanced Open
  included. A scan replaces both results. A `read` before any scan returns EOF.
- **`rssi`** reads the signal level of the station link in dBm, such as `-61`,
  once per descriptor and then EOF; a new `open` reads the current level. The
  driver reads it from the association when the descriptor is read, and polls
  nothing. It reads EOF at once while the radio is not associated as a
  station.
- **`ctl`** takes one command per write, at most 159 bytes; a longer write
  answers `-EINVAL`:
  - `scan` — runs a blocking scan; the result appears on `scan` and
    `networks`. A failed scan answers `-EIO` and leaves no result: both read
    EOF until a scan succeeds.
  - `connect <ssid> [pass]` — stores the credentials as the live intent and
    associates. An empty `pass` configures an open network. An `<ssid>` that
    starts with `"` runs to the next unescaped `"`, may hold spaces, and uses
    `\"` and `\\` as escapes; `pass` is the rest of the line after one space.
    An empty or unterminated quoted SSID, an unknown escape, or text glued to
    the closing quote answers `-EINVAL`.
  - `disconnect` — clears the stored intent and drops the association.
  - `ap_start` — hosts an access point with driver-derived credentials (below).
    Replaces whatever intent — station or AP — was previously stored.
  - `ap_stop` — stops a running AP and returns to station mode. Idempotent.

**The driver owns reconnection, and never gives up.** A successful `connect`
persists; an unsolicited disconnect re-associates automatically, with a capped
backoff, for as long as that intent stands — no wapp involvement, no relaunch.
`disconnected` therefore means "no intent stored," never "gave up." There is
exactly one live intent at a time: `connect`, `ap_start` and `ap_stop` each
replace whatever was stored. A successful station association does not
implicitly stop a running AP; only `ap_stop` or a fresh `connect` does.

**AP credentials never cross the wapp boundary.** `ap_start` takes no
arguments — the driver derives both fields from the board's hardware serial
(`/proc/wanted`'s `serial:` line): the SSID is a compiled-in prefix plus the
low 24 bits of the serial in hex, carrying no secret; the passphrase is
HMAC-SHA256 of the serial, rendered as its first 8 hex digits. A board
reporting no serial cannot host an AP — `ap_start` answers `-ENODEV` rather
than falling back to a fixed passphrase.

**Only ESP-IDF hosts an access point.** NuttX's `bcm43xxx` driver has no AP
write path, so `ap_start` and `ap_stop` both answer `-ENODEV` there
unconditionally — never silently ad-hoc mode. A board with no `/dev/wifi`
grant at all gets the same `-ENODEV` shape from the missing driver.

Link state is module-level, not per-descriptor: it outlives the wapp that
raised it, which is what lets a fire-and-forget wapp bring up a link or an AP
and exit. Wi-Fi credentials themselves are not persisted by the driver across
a reboot — a caller that wants a connection to survive power-cycling writes
them somewhere durable and re-issues `connect` on the next boot.

### `socket` — the `/net/` network namespace

`/net/` routes to the socket driver. A `sockets[]` entry is created at `/net/<name>` (the name is the node label) and carries the transport described by its `address` — a URL, `<scheme>://<host>:<port>` for the network schemes, or a bare path for `serial://` / `unix://`. The entry's `role` decides the direction: `connect` (the default) reaches the address, `listen` binds it:

| Scheme | Transport |
|--------|-----------|
| `tcp://host:port` | Plain TCP |
| `udp://host:port` | Plain UDP |
| `tcps://host:port` | TLS TCP — Linux (OpenSSL); ESP-IDF and the NuttX sim (shared raw-mbedTLS layer; no CA bundle provisioned, so encrypted but unauthenticated) |
| `udps://host:port` | DTLS UDP (Linux only) |
| `serial:///dev/ttyACM0` | A local point-to-point byte-stream device — a UART or USB-CDC — in place of a network connection; a bare device path, no host or port |
| `ble://name` | One BLE L2CAP channel the board registered under `name`, as a byte stream; no host, port or path. Needs `CONFIG_WANTED_BLE_L2CAP`; see below |
| `unix:///run/some.sock` | AF_UNIX stream socket — a bare filesystem path, no host or port. `CONFIG_WANTED_VFS_SOCKET_UNIX`, hosted platforms only (Linux/OpenWRT); the option is a no-op on NuttX/ESP-IDF, which have no AF_UNIX family |

A wapp `open`s the `/net/<name>` node, then `read`/`write`s the stream and `close`s it; connection parameters come from the entry's `address`, not from the wapp. On NuttX, TLS is available where the board config enables `CONFIG_SYSTEM_WANTED_TLS` (the sim `wanted` config does); a build without it rejects the secure schemes at wapp launch.

A read blocks until data arrives, as the pipe and serial drivers do; `O_NONBLOCK` answers `-EAGAIN` on an empty receive buffer instead of waiting.

`poll()` reports a connection readable when data is buffered, including decrypted TLS data, and readable with a hangup when the peer has closed. A listener is readable when a connection waits to be accepted. An outbound socket that has not connected yet connects on its first `poll()`, as it would on its first read or write; a failed connect is that fd's poll error.

`fcntl(F_SETFL, O_NONBLOCK)` changes the blocking mode of the whole socket entry: a listener and every connection accepted from it share one mode.

#### Serving on a socket

An entry with `"role": "listen"` binds its `address` instead of connecting to it, and the wapp becomes the server. The role is a build option (`CONFIG_WANTED_VFS_SOCKET_LISTEN`); where it is absent, a config asking for it fails the launch.

```json
{ "name": "http", "address": "tcp://0.0.0.0:8080", "role": "listen", "backlog": 4, "max_conns": 2 }
```

On a stream transport, `/net/<name>` is the listener: opening it binds and listens, and `sock_accept` returns a **new fd** carrying one connection. That fd is a wapp fd like any other — `fd_read`, `fd_write`, `sock_recv`, `sock_send` and `close` all address the connection alone, so several connections are served at once without interfering, and closing one leaves the rest live. The listener fd itself carries no payload (a read returns `ENOTCONN`), and `max_conns` (up to the build's `VFS_SOCKET_MAX_CONNS`) caps how many connections are open at once; past it, accept returns `ENFILE`.

On a datagram transport there is no accept step: `/net/<name>` is the bound socket, a read takes the next datagram, and a write answers whoever that datagram came from. `backlog`/`max_conns` do not apply and are rejected.

A secure transport cannot listen — accept-side TLS needs a server certificate and key, and the launch config supplies neither, so `tcps`/`udps` with `role: listen` is rejected at launch rather than served unencrypted.

A `serial://` socket puts the device in raw mode and flushes its RX buffer on open, so a request/response exchange starts from a clean stream. It assumes the device delivers a reliable, ordered byte stream (true for a UART or USB-CDC); a lossy, unordered link needs its own framing/retry layer on top. It is how the Sheriff↔Deputy control-plane link runs on a board with no network stack — see the [Platform Guide](platform-guide.md).

#### BLE channel sockets

A `ble://<name>` entry is the grant: it needs no `ble` entry in `drivers[]`. It
fails the launch when the build has no `CONFIG_WANTED_BLE_L2CAP`, when no
channel carries that name (`ENOENT`), when the board registered none
(`ENODEV`), when another socket entry or a wapp's `/dev/ble/l2cap/<name>` file
holds the channel (`EBUSY`), or when the address carries a host, port or path.
`backlog` and `max_conns` must be 1 or absent, and apply to `listen` only.

- **Stream:** a read returns the bytes received so far across SDU boundaries,
  up to the buffer size. A write is cut into SDUs of at most the smaller of the
  channel's maximum SDU size and the size the central accepts. A write that
  stops partway returns the bytes sent.
- **`listen`:** opening `/net/<name>` makes the entry willing to take the
  channel. `sock_accept` returns the connection when the central opens it, and
  `poll()` reports the listener readable while one waits. One connection at a
  time: `sock_accept` returns `ENFILE` while a connection is held, and the
  device refuses a second channel, also after the central closed the first,
  until the wapp closes the connection descriptor.
- **`connect`:** the device cannot open a channel to a phone, so the entry
  claims one the central already opened. The first `read`, `write` or `poll`
  claims it, and with none waiting returns `ECONNREFUSED`; the next call tries
  again. The entry accepts the central's channel from the moment the wapp runs,
  and the engine disconnects a channel nobody claims within 30 s.
- **Refusal:** a channel the central opens while no `listen` socket is open and
  no `connect` entry runs is refused with "no resources available".
- **End:** when the central closes the channel or the link drops, a read
  returns the buffered bytes and then 0, `poll()` reports a hangup, and a write
  returns `ENOTCONN`. Closing the connection descriptor disconnects that
  channel only; the link and the other channels stay up. Closing the listener
  closes its connection. `sock_shutdown` also ends the channel, because L2CAP
  has no half-close.
- **`/proc/net/<name>`** reports `type: ble` and `connected: 1` while a
  connection holds the open channel.

The listen role needs `CONFIG_WANTED_VFS_SOCKET_LISTEN`; a `listen` entry in a
build without it fails the launch.

#### Testing a TLS socket

Stand up an OpenSSL test server, then point a wapp's socket `address` at it with `tcps://localhost:8889`:

```bash
# create a sample cert and key
openssl req -x509 -newkey rsa:2048 -keyout key.pem -out cert.pem -days 365 -nodes
# start a TLS server the wapp can connect to
openssl s_server -key key.pem -cert cert.pem -accept 8889
```

## See also

- [Control Plane Reference](control-plane-reference.md) — the `/dev/wanted` namespace in full, and the launch config that mounts drivers.
- [Wapp Authoring](wapp-authoring.md) — packaging files into the TarFS root and declaring preopens.
- [Error Reference](error-reference.md) — what each errno these operations return means in engine context.
