---
title: "Configuration Reference"
date: 2026-06-08T17:30:00+01:00
weight: 60
toc: true
description: "The engine's JSON config: every field, its type, default, and effect — system flags and the supervisor's image and launch params."
---

The engine takes a single JSON config that decides one thing: which supervisor to boot and how. Everything else — installing and launching wapps — happens at runtime through the [control plane](control-plane-reference.md).

The schema itself is platform-independent, but the concrete examples, defaults, and driver options in this reference assume the **Linux build** — TLS sockets, `localhost` socket addresses, and host-filesystem preopens. Other targets differ: the NuttX port has no TLS, and host paths resolve against the simulator's filesystem. See the [Platform Guide](platform-guide.md).

## Loading order

```bash
wanted-cli                       # the configured default launch config
wanted-cli configs/example_config.json   # explicit config file
```

1. **CLI path argument** — if given, the JSON file is read and used verbatim.
2. **Compiled-in default** — with no argument, the engine uses the launch config selected at build time (`WANTED_DEFAULT_CONFIG`, default `configs/example_config.json`), compiled into the binary. See [Platform Guide → selecting the compiled-in launch config](platform-guide.md#selecting-the-compiled-in-launch-config).
3. **Compiled-in supervisor params** — when the config omits `supervisor.params`, the engine applies the defaults baked into `src/default_supervisor_cfg.json.h`: a plain-TCP control socket at `localhost:8888`, the `wanted` control plane, and a `/var/lib/sheriff` preopen.

A minimal `{"system": {}}` is a valid config.

## Top-level schema

```json
{
  "system": {},
  "supervisor": {
    "imagePath": "./wasm/supervisor/sheriff/supervisor.tar",
    "params": {
      "privileged": true,
      "console": { "in": {...}, "out": {...}, "err": {...} },
      "drivers": [ { "name": "...", "options": "..." } ],
      "mounts":  [ { "name": "...", "path": "...", "options": "..." } ],
      "sockets": [ { "name": "...", "address": "...", "role": "connect|listen" } ]
    }
  }
}
```

| Field | Type | Default | Effect |
|-------|------|---------|--------|
| `system.screens` | array | none | Headless in-memory screens for the `fb` driver. Each entry needs `name`, `width`, `height` (1–65535) and `format` (`rgb565`, `rgb888`, `mono1` or `gray4`). A malformed entry, a name already declared with other properties, or a build without `CONFIG_WANTED_VFS_FB` fails the config. |
| `system.inputs` | array | none | Virtual input devices for the `input` driver, fed only through `inject`. Each entry needs `name`, `types` (a non-empty array of `key`, `text`, `rel`, `abs`) and `keymap`; `name` and `keymap` are `[A-Za-z0-9_-]`, at most 15 characters. A device with `abs` needs `key` and `axes`, one or two `{name, min, max}` entries with `name` `x` or `y` and integer `min` below `max`; `axes` on a device without `abs` fails the config. A malformed entry, a name already declared with other properties, or a build without `CONFIG_WANTED_VFS_INPUT` fails the config. |
| `system.enforceImageVerify` | boolean | `false` | Refuses a registry image that fails verification. Monotonic: it raises enforcement and can never clear it, and the compiled-in `CONFIG_WANTED_WAPP_IMAGE_VERIFY_ENFORCE` is a floor this cannot go below. Verification runs and reports whatever this is set to. |
| `supervisor.imagePath` | string | (build option) | Where the supervisor TAR image comes from: a path, or `registry:<name>[:<version>]` for one the wapp registry holds. Overrides the compiled-in default. |
| `supervisor.keepInstalled` | boolean | `false` | Keeps the installed supervisor even when the firmware carries a newer one. See below. |
| `supervisor.params` | object | (compiled-in) | The supervisor's own launch config — same schema as a wapp `config` node. |

### `supervisor.imagePath` resolution

The supervisor image is resolved in priority order:

1. `supervisor.imagePath` in the config (runtime override, no rebuild).
2. The `CONFIG_WANTED_SUPERVISOR_*` Kconfig choice (compile-time default), or `CONFIG_WANTED_SUPERVISOR_IMAGE_PATH` when a package installs the image elsewhere.
3. `./wasm/supervisor/sheriff/supervisor.tar`.

A value of the form `registry:<name>[:<version>]` names an image in the wapp registry instead of a path, resolved the way a launch config's `image` is: a bare name takes the first match, a tag pins the version. This is the source a board uses when its image path is compiled into the firmware — the registry is the one place a control plane can install into — and `reload-supervisor` then adopts whatever the registry holds at that moment. A registry image that fails to load falls back to the compiled-in one, as a staged path does.

### `supervisor.keepInstalled` — which supervisor wins

A firmware update replaces the supervisor image the app partition carries. It
does not touch the wapp registry, so a supervisor installed through the control
plane stays where it is. With `imagePath` naming a versionless
`registry:<name>`, the installed one would keep running however old it became.

By default the engine compares the two and runs the newer: the version the
firmware was built with against the version the registry entry carries. The
comparison is `<major>.<minor>.<patch>`, and a `-<commit>` suffix means a build
made past that tag, so `0.7.0-abc123` is newer than `0.7.0`. Two builds past
the same tag carry no ordering between them, so neither displaces the other and
the device keeps what it runs.

Three cases leave the installed supervisor alone: an `imagePath` that pins a
version (`registry:supervisor:0.7.0`), which is read as a deliberate choice; a
firmware whose build stamps no supervisor version, which cannot be compared;
and a registry holding no entry under that name.

Set `keepInstalled` to `true` to hold the installed supervisor regardless. The
case for it is a supervisor build under test on a bench device: without it, the
next firmware flash carrying a newer release silently replaces the build being
tested. Leave it unset in the fleet, where a device flashed with newer firmware
should run the supervisor that firmware was built and tested against.

```json
"supervisor": {
    "imagePath": "registry:supervisor",
    "keepInstalled": true
}
```

### `supervisor.params` — launch config

The `params` object is the supervisor wapp's launch config, identical in shape to what a supervisor writes to a wapp `config` node:

The launch config addresses resources through three purpose-specific sections, each addressed the way the resource actually is:

| Field | Type | Notes |
|-------|------|-------|
| `burstMs` | integer | `0`, the engine default (`CONFIG_WANTED_WAPP_BURST_MS`). The longest this wapp may run between waits before the execution watchdog ends it, from 100 ms up to `CONFIG_WANTED_WAPP_BURST_MAX_MS` (4 s by default, never below the default budget). Ignored for the supervisor, which is not watched. Anything else, or a build without the watchdog, refuses the config. Keep the ceiling below the platform's task watchdog. |
| `privileged` | boolean | `false`. Lets the wapp read the privileged `/proc` entries (`wapps`, `memory`, `cpu`); they are hidden from its reads and directory listings otherwise. It is per wapp: granting one wapp does not grant any other. A value that is not a boolean refuses the config. |
| `console` | object | Slots `in` / `out` / `err`, each a driver spec backing the wapp's stdio. |
| `drivers` | array | Up to `MAX_DRIVERS_CNT` (default 6, profile-tunable) device singletons. Each mounts at `/dev/<name>` — the name determines the mount, so no `path`. |
| `mounts` | array | Up to `MAX_DRIVERS_CNT` file/backend drivers, each bound at an arbitrary absolute `path` outside `/dev` and `/net`. |
| `sockets` | array | Up to `MAX_DRIVERS_CNT` named sockets, each created at `/net/<name>`; the transport is the entry's `address` and the direction its `role`. |

Entry shapes per section:

| Section | Keys | Notes |
|---------|------|-------|
| `console.*` | `name`, `options` | Driver backing the stdio slot. |
| `drivers[]` | `name`, `options` | Device driver; mounted at `/dev/<name>`. A `path` is rejected. |
| `mounts[]` | `name`, `path`, `options` | `path` is required, absolute, and must not fall under `/dev` or `/net`. |
| `sockets[]` | `name`, `address`, `role`, `backlog`, `max_conns` | `name` is the `/net` node label; `address` is the transport URL. `role` is `connect` (default) or `listen`; `backlog` and `max_conns` bound a stream listener and are rejected elsewhere. A `path` is rejected. |

## Driver name registry

`name` selects one of the engine's built-in drivers. Some are platform-specific (`wifi` exists on NuttX and ESP-IDF); naming a driver the running platform does not implement fails the launch with `-ENODEV`. `gpio`, `uart` and `ota` resolve everywhere they are built in, but each needs a backing for the hardware behind it: a grant on a target with none fails the launch with `-ENOSYS`. Read `/proc/wanted` (`drivers` field) for the names available on a given build.

| `name` | Section | Purpose | `options` example |
|--------|---------|---------|-------------------|
| `null` | `drivers` | Bit bucket at `/dev/null`. | — |
| `sha256` | `drivers` | Streaming SHA-256 digest device at `/dev/sha256` — writes feed message bytes, the first read returns the digest as 64 hex characters. | — |
| `crypto` | `drivers` | Native primitives at `/dev/crypto/`: X25519, Ed25519 public keys and signatures, ChaCha20 and Poly1305. `ops=` is required and lists the operations to grant: `x25519`, `ed25519`, `chacha20`, `poly1305`. The launch fails with `-ENOSYS` when the build has no backend for one. Needs `CONFIG_WANTED_VFS_CRYPTO`. | `ops=x25519,chacha20` |
| `ed25519` | `drivers` | Ed25519 signature verification at `/dev/ed25519` — write public key + signature + message, read back `ok`/`fail`. `-ENOSYS` on a build without a crypto backend. | — |
| `inflate` | `drivers` | Streaming gzip decompression at `/dev/inflate` — a 4-byte LE size prefix, then the member; reads drain the decompressed output. | — |
| `gpio` | `drivers` | Digital I/O at `/dev/gpio/<name>/`, one subtree per granted pin, each with `value` and a read-only `direction`. `pins=` is required: a missing, malformed, or empty clause fails the launch. Backed by ESP-IDF and NuttX. | `pins=led:21:out,btn:2:in,nrst:5:out:init=1` |
| `uart` | `drivers` | A serial port at `/dev/uart/<port>/`: a `data` byte stream plus writable `baud` and `format`. `port=` is required and names exactly one port. Remaining keys are platform addressing — `tx=`/`rx=` on ESP-IDF, `dev=` on Linux. Backed by ESP-IDF and Linux. | `port=1,tx=1,rx=2,baud=57600,format=8E1` |
| `fb` | `drivers` | Framebuffer at `/dev/fb/<screen>/`: `info`, `data`, and a write-only `ctl` with `flush` and `blank`. `screens=` is required and lists the screens to hold; adding `observe` gives a read-only view with a `damage` node. Needs `CONFIG_WANTED_VFS_FB` (observers: `CONFIG_WANTED_VFS_FB_OBSERVE`). | `screens=main` |
| `graph` | `drivers` | Display lists at `/dev/graph/<screen>/`: per-layer `list`, `xform`, `opacity` and `clip`, `images/`, `grids/`, `info`, `ctl` (`commit`, `blank`) and `stats`. `screens=`, `layers=` and `list=` are required; `list=` is one size for every layer or one per layer, separated by `/`; `images=` with `image_bytes=` and `grids=` with `grid_cells=` are optional. Needs `CONFIG_WANTED_VFS_GRAPH`. | `screens=main,layers=4,list=4096` |
| `input` | `drivers` | Keyboard, encoder and text events at `/dev/input/<device>/`: `events` and `info`. `devices=` and `keymap=`, in that order, are required. A trailing `inject` token grants the write-only `inject` node instead of `events`. Needs `CONFIG_WANTED_VFS_INPUT` (injection: `CONFIG_WANTED_VFS_INPUT_INJECT`). | `devices=kbd,keymap=us` |
| `led` | `drivers` | LEDs and backlights at `/dev/led/<name>/`: `brightness`, `max_brightness`, `trigger`, `idle_ms`, `idle_level` and a write-only `ctl`. `leds=` is required and lists entries: `<name>:<address>:<mode>` opens a pin LED (`mode` is `pwm` or `onoff`), and a bare `<name>` selects a device the board registered. An `activity=<led>:<input>` entry ties a granted LED to an input device. Needs `CONFIG_WANTED_VFS_LED`. | `leds=kbd:46:pwm,activity=kbd:kbd` |
| `power` | `drivers` | The power-mode ladder at `/dev/power/<name>/`: `mode`, `event`, `wake`, `caps`, `rails`, and with `control` also `policy` and `ctl`. `devices=` is required and names exactly one device the board registered; a trailing `,control` adds the writable nodes, and one wapp holds it. Needs `CONFIG_WANTED_VFS_POWER`. | `devices=main,control` |
| `haptic` | `drivers` | Vibration motors at `/dev/haptic/<name>/`: a write-only `ctl` (`play <effect>`, `pulse <ms>`, `stop`), `effects` and `busy`. `motors=` is required and lists entries: `<name>:<address>:onoff` opens a motor on a pin, and a bare `<name>` selects a device the board registered. A trailing `observe` gives a read-only view of board devices. Needs `CONFIG_WANTED_VFS_HAPTIC`. | `motors=main` |
| `rtc` | `drivers` | A wall-clock device at `/dev/rtc/<name>/`: `time`, `status` and `source`. `devices=` is required and names exactly one device; a trailing `,set` allows writes to `time`. `main` is the system clock and exists on every engine. Needs `CONFIG_WANTED_VFS_RTC`. | `devices=main,set` |
| `lora` | `drivers` | LoRa radios at `/dev/lora/<name>/`: `rx`, `tx`, `ctl` and `status`. `devices=` is required and lists radios the board registered; a final `,tx` allows transmit. One wapp owns a radio at a time. Needs `CONFIG_WANTED_VFS_LORA`. | `devices=main,tx` |
| `ble` | `drivers` | Bluetooth Low Energy at `/dev/ble`: `state`, `ctl`/`adv` (`scan`), `peer/{state,ctl,bonds}` and `gatt/<name>` (`gatt`), `central/{ctl,state,gatt}` (`central`), and `l2cap/<name>` (`l2cap`). `options` lists comma-separated role clauses (`scan`, `gatt`, `central`, `l2cap`). Needs `CONFIG_WANTED_VFS_BLE`. | `scan,gatt,central` |
| `wifi` | `drivers` | Wi-Fi station control at `/dev/wifi` as a text node: `write "scan"` / `"connect <ssid> [pass]"` (a quoted SSID may hold spaces) / `"disconnect"`; reads stream scan results, a status line, the last scan with each network's security (`networks`) or the link's signal level (`rssi`). NuttX and ESP-IDF only; `networks` and `rssi` on ESP-IDF only. | — |
| `ota` | `drivers` | A/B firmware update: `/dev/ota` control/status node (`begin`/`commit`/`abort`/`confirm`/`rollback`), `/dev/ota/slot` streaming image sink. Backed by ESP-IDF and Linux; `-ENOSYS` on NuttX. | — |
| `pipe` | `drivers` | The named pipes the wapp reaches at `/dev/pipe/<name>`: `read=<name>` and `write=<name>` clauses, comma-separated, each name 1 to 31 characters of `[A-Za-z0-9._-]`. The options string is required and non-empty. Entries merge, so a long list repeats the entry. A name the grant omits returns `ENOENT`, and a listed name opened in the other direction returns `EACCES`. A wapp with no entry reaches no pipe. A `pipe` entry in `mounts` fails the launch. | `read=feed,write=ctl` |
| `wbus` | `drivers` | The local message bus at `/dev/wbus/{msg,status}`: `serve=<object>`, `call=<object>.<method>` and `listen=<object>.<event>` clauses, comma-separated, each name 1 to 15 characters of `[A-Za-z0-9_-]`; `.*` as the method or event allows all of them. The options string is required and non-empty, at most `CONFIG_WANTED_WBUS_CLAUSES` clauses. A malformed clause fails the launch, and `serve=supervisor` fails it for any instance but the supervisor. A wapp with no entry has no `/dev/wbus`. | `serve=svc,call=supervisor.*` |
| `log` | console slot | Ring-buffer console; output captured per-wapp and read back through a `log` mount. | — |
| `log` | `mounts` | Read-only directory view of per-wapp captured logs at `path`: `<path>/<name>` reads wapp `<name>`'s ring. Grantable independently of `/dev/wanted`. | `name=app1` |
| `pipe` | console slot | Live console: backs the slot with a named pipe in the shared store, so a peer wapp whose `pipe` grant lists the name reads the stream at `/dev/pipe/<name>`. The pipe is auto-named `<wapp>.<slot>` (e.g. `app.out`) unless `options` pins `name=`. Options are comma-separated; an unknown option, or a name that is empty, longer than 31 characters or outside `[A-Za-z0-9._-]`, fails the launch. The auto-name follows the same rule, so a wapp whose name holds another character must pin `name=`. A pipe that cannot be created because the store is full fails the launch with `ENOSPC`. A full ring short-writes, then holds the writer until the reader drains or the wapp is stopped, so a slow reader throttles the writer and no bytes are dropped; `in` reads a peer's writes and treats a writer's absence as "nothing yet", not end-of-stream. The option `eof` ends the stream when the wapp ends: a reader of `out` or `err` reads the buffered bytes and then gets end of stream, `in` drops the bytes it never read, and a peer's later write to it returns `EPIPE` until a reader opens the pipe again. The option `eof=ok` does the same only when the wapp exits with code 0; after a trap, a stop or a non-zero exit the stream stays open for a restart. An ended stream resumes when a writer attaches again, and a writer that attaches without the option clears the end. When wapps with different options share a pipe, the last wapp to leave decides; `eof` on either of its slots there ends the stream. Unread bytes of an ended stream wait for a later reader until the wapp is [deleted](control-plane-reference.md#releasing-a-slot-delete). | `name=feed,eof` |
| `platform` | console slot / `mounts` | As a console slot: the engine's native stdio (fds 0/1/2). In `mounts[]`: a bind mount of a host directory as a native WASI preopen at `path`; `options` set the host source and access mode. | `src=/etc/app,ro` |
| `volume` | `mounts` | An engine-managed persistent store mounted at `path`. The engine owns the host location, so the wapp names only a volume — no host path. Private per wapp by default; `shared` makes it a cross-wapp store. Portable across hosts. | `name=cache` |
| `socket` | `sockets` | TCP/UDP, plain or TLS, outbound or listening. Also `unix://<path>` (AF_UNIX, hosted platforms only). The transport is the entry's `address`. | `tcp://localhost:8888` |
| `9p` | `mounts` | 9P2000 client for an external FS plugin. The `options` URL picks the transport: `tcp`/`udp` to reach a server over the network, `unix` to reach one on the same box over a filesystem socket. | `unix:///run/uci-9p.sock` |
| `config` | `mounts` | Read-only config-file injection (e.g. mounted at `/etc/config`). | `{"config_file":"/config.json"}` |
| `wanted` | `drivers` | The control-plane namespace at `/dev/wanted` (privileged). | — |

A socket `address` is a URL, where the scheme picks the transport: `<scheme>://<host>:<port>` with `tcp`/`udp` (plain) or `tcps`/`udps` (TLS/DTLS); `serial://<device-path>` (a local UART / USB-CDC byte-stream device in place of a network connection); `ble://<channel>` (a BLE L2CAP channel the board registered, `CONFIG_WANTED_BLE_L2CAP`); or `unix://<path>` (an AF_UNIX stream socket reached over the filesystem, hosted platforms only, `CONFIG_WANTED_VFS_SOCKET_UNIX`). See the [VFS Reference](vfs-reference.md).

### Listening sockets

`"role": "listen"` makes the entry a server: `address` is then the **bind** endpoint the wapp serves on.

```json
"sockets": [
  { "name": "http",  "address": "tcp://0.0.0.0:8080", "role": "listen", "backlog": 4, "max_conns": 2 },
  { "name": "coap",  "address": "udp://0.0.0.0:5683", "role": "listen" }
]
```

| Field | Applies to | Effect |
|-------|-----------|--------|
| `role` | every entry | `connect` (default) opens an outbound connection; `listen` binds the address. Any other value fails the launch. |
| `backlog` | `listen` + `tcp` | Connection queue depth, default 4. |
| `max_conns` | `listen` + `tcp` | Cap on connections held open at once, up to the build's `VFS_SOCKET_MAX_CONNS` (default 4). Accepting past it returns `ENFILE`. |

- **`tcp` + `listen`** — the `/net/<name>` fd is the listener: it binds and listens when opened, `sock_accept` returns a connection fd of its own, and reading the listener itself fails with `ENOTCONN`. Each accepted fd reads, writes, and closes independently; closing one leaves the others serving.
- **`udp` + `listen`** — the `/net/<name>` fd is the bound socket itself: read a datagram from it, write the answer back. There is no accept step, and a write goes to the peer the last read came from.
- **`tcps`/`udps` + `listen`** — rejected. A TLS server needs a certificate and key, and the config supplies neither.
- **`serial` + `listen`** — rejected; a device has no bind step.

The role is a build option, `CONFIG_WANTED_VFS_SOCKET_LISTEN` (default off, on in the OpenWRT defconfig). A config naming `"role": "listen"` on a build without it fails the launch and says so — it never falls back to an outbound connection. See the [Platform Guide](platform-guide.md).

A `platform` mount is a **bind mount** — the Docker `-v /host/path:/wapp/path[:ro]` equivalent. Its `options` string carries two comma-separated knobs:

- `src=<hostpath>` — the host directory backing the mount. An absolute `hostpath` is used as given. A relative one resolves against `PlatformVolumeRoot()`, the engine's own per-platform data root (`/data` on ESP-IDF, a board's flash mountpoint on NuttX, `./data` elsewhere) — so a config naming a relative `src` never spells out a platform-specific absolute path. Omitted, `src` defaults to `path`, so the host and wapp paths are identical (the original behaviour).
- `ro` / `rw` — access mode. Omitted, it defaults to `rw`. A `ro` mount denies the wapp every write: the preopen advertises no write rights (a request beyond the grant fails with `ENOTCAPABLE`) and the backing store rejects any write that reaches it with `-EROFS`. The host directory must already exist (a read-only mount is never created).

Path resolution under the mount is confined to its host directory: an absolute symlink, a `..` escape, or a symlink inside the directory that points outside it cannot resolve through the mount — the wapp sees only what lives beneath `src`, and an attempt to leave it returns `-EXDEV`. On NuttX and ESP-IDF only the path text is checked, so symlinks in the directory are not confined. This holds for read-only and read-write mounts alike (it closes a read escape `ro` cannot). On Linux it requires kernel ≥ 5.6; on an older kernel an open through the mount fails rather than resolving unconfined.

```jsonc
{ "name": "platform", "path": "/cfg",         "options": "src=/etc/app,ro" }  // absolute src, read-only
{ "name": "platform", "path": "/host",        "options": "src=app-data" }     // relative to PlatformVolumeRoot(), writable
{ "name": "platform", "path": "/var/lib/app" }  // src defaults to path, writable
```

A `volume` mount is an engine-managed persistent store — the Docker named-volume (`--mount type=volume`) equivalent. Unlike a bind mount, the wapp names only a **volume**, never a host path: the engine owns the backing location, creates it on first use, and binds it as a WASI preopen at `path`. The store therefore is generic for the wapp across hosts and works on targets with no operator-visible filesystem. Its `options` string carries:

- `name=<volname>` — the volume's name, a single path component (no `/`, `.`, or `..`). Omitted, it defaults to `default`. Distinct names give several independent stores.
- `ro` / `rw` — access mode. Omitted, it defaults to `rw`. A `ro` grant denies the wapp every write: the preopen advertises no write rights (a request beyond the grant fails with `ENOTCAPABLE`) and the backing store rejects any write that reaches it with `-EROFS`. The engine still provisions the backing store.
- `shared` — place the volume in the **cross-wapp shared namespace**. Omitted, the volume is **private**: namespaced under the wapp instance, so one wapp can never reach another's. A shared volume is global by name — every wapp that mounts the same `name=<volname>,shared` sees one store. Private and shared namespaces are disjoint: a private `name=X` and a shared `name=X` are different stores.

A shared volume could be used as deliberate inter-wapp channel, where each stage processes files in a store the next stage reads. The engine provides no locking; stages coordinate themselves (e.g. atomic rename, or a [named pipe](vfs-reference.md) for signalling). Which wapps share a volume is decided upstream by the supervisor handing the same `shared` volume to each — the engine enforces no policy, only the namespace.

The store persists across wapp restarts and engine reboots. It is **not** deleted when a wapp is `delete`d or uninstalled — cleanup is an explicit operator action. There is no per-volume size quota yet.

```jsonc
{ "name": "volume", "path": "/data"                              }  // the default private store, writable
{ "name": "volume", "path": "/cache", "options": "name=cache"    }  // a named private store
{ "name": "volume", "path": "/ref",   "options": "name=ref,ro"   }  // a named private store, read-only
{ "name": "volume", "path": "/stream", "options": "name=feed,shared" }  // a cross-wapp shared store
```

A relative/empty `src` or an unrecognised token is rejected at install.

## Annotated example

`configs/example_config.json` — an engine booting the production sheriff supervisor with the control plane granted and the privileged `/proc` entries:

```json
{
    "system": {},
    "supervisor": {
        "imagePath": "./wasm/supervisor/sheriff/supervisor.tar",
        "params": {
            "privileged": true,           // expose /proc/wapps and /proc/memory
            "console": {                  // supervisor stdio → engine console
                "in":  {"name": "platform"},
                "out": {"name": "platform"},
                "err": {"name": "platform"}
            },
            "drivers": [
                {"name": "wanted"}                          // control plane → /dev/wanted
            ]
        }
    }
}
```

`configs/example_config_wsh.json` is the same with `imagePath` pointing at the `wsh` debug supervisor. `configs/sheriff.json` is the production Sheriff config: it adds the `sha256`/`ed25519`/`inflate` offload devices and a `/var/lib/sheriff` platform mount for Sheriff's state. `configs/sheriff-deputy.json` is the same wiring for the local Deputy demo.

**Neither names a `manager` or `registry` socket, and no shipped config does.** A supervisor receives those addresses from its provisioning blob: it writes them to an overlay beside the blob, in the storage root the `platform` mount already binds, and the engine merges that overlay into the supervisor's grants on the next `reload-supervisor`. An address the launch config *does* name is kept, so pinning one by hand still works and outranks the blob's — which is how an OpenWrt install lets UCI win. A config that carries no socket at all boots straight into the supervisor's maintenance mode with nothing to fail on, which is the intended state for a device that has not been provisioned yet.

## See also

- [Control Plane Reference](control-plane-reference.md) — the launch-config schema in full (`console` / `drivers` / `mounts` / `sockets`).
- [Platform Guide](platform-guide.md) — the supervisor choice and other build configuration.
