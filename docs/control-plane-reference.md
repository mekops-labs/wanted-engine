---
title: "Control Plane Reference"
date: 2026-06-08T17:30:00+01:00
weight: 50
toc: true
description: "The complete /dev/wanted contract: nodes, verbs, the wapp state machine, and the launch-config schema."
---

The control plane is the VFS namespace a supervisor uses to install, launch, observe, and stop wapps, and to drive the engine's own power state. It is mounted at `/dev/wanted` and is a privileged capability: a wapp reaches it only if its launch config grants the `wanted` driver. An ordinary wapp has no path to it.

Every interaction is an ordinary file operation. Identity travels in the path — never in a payload field — so reads compose as plain text and only the launch config is JSON.

This reference documents the **engine-provided contract** — the nodes, verbs, and semantics the engine guarantees. How a supervisor *drives* that contract (reconciliation cadence, capability policy, retry and back-off) is supervisor behaviour and is out of scope here.

## Mounting and access

A supervisor is granted the namespace by a `drivers[]` entry in its launch config:

```json
{ "name": "wanted" }
```

The `wanted` driver is a device singleton: it mounts at its canonical `/dev/wanted` derived from the name.

## Namespace map

```
/dev/wanted/
  ctl                       root verbs: "create <name>" | "delete <name>"
                            | "poweroff" | "reboot" | "reload-supervisor"
                            | "rollback-supervisor"
  wapps/                    enumerable directory — one entry per known instance
    <name>/                 <name> is the instance name (set by create)
      ctl       (w)         per-wapp verb: "start [<image>]" | "stop"
      state     (r)         lifecycle token
      config    (w)         JSON launch config, consumed by the next start
  reg/                      installed-wapp registry: images/, blobs/, capacity
  config                    supervisor bootstrap meta-config
```

## Root nodes

| Path | Access | Description |
|------|--------|-------------|
| `/dev/wanted/ctl` | w | Root verbs. `create <name>` registers a wapp's control namespace ahead of configuring it. `delete <name>` releases a slot — a `create` reservation or a terminal (`exited`/`failure`) wapp — so the name leaves `wapps/` and its nodes return `-ENOENT` again. `poweroff` stops the engine without respawning the supervisor. `reboot` restarts the engine (host re-exec / board reset). `reload-supervisor` arms a supervisor image reload, applied at the next respawn. `rollback-supervisor` pins the compiled-in supervisor image and reloads it, answering `-EALREADY` when that image is what already runs. |
| `/dev/wanted/reg` | r | The registry root. `readdir` lists exactly `blobs`, `capacity` and `images`; no image name is reserved. The flat paths of earlier engines, `reg/<ref>` and `reg_capacity`, do not exist. |
| `/dev/wanted/reg/images` | rw | Installed-wapp images. `readdir` enumerates `name:version` entries; reading an entry returns a small JSON descriptor (`name`/`version`/`size`/`verify`, the declared linear-memory profile, then the record fields — see below). `verify` is `signed` where the entry's record carries a signature or the image is firmware-seeded, `unsigned` where the record carries none, and `none` for a descriptor opened on an entry that was removed meanwhile. An entry exists only once its record is written, so an interrupted install lists nothing. **Install by ref**: open `reg/images/<name>:<version>` for *write* and stream the OCI TAR; the path names the stored image. The version is an opaque tag; each ref component must match `[A-Za-z0-9_][A-Za-z0-9._-]*` or the open is rejected. **Install an image of several layers**: open `reg/images/<name>:<version>#<n>` for *write*, with `n` counted from 0 at the base, and stream the layer's uncompressed TAR; the close ends that layer. Layers may arrive in any order and may be sent again, one install at a time (`-EBUSY` for a second). An index at or above `max_layers` is refused at the open with `-EINVAL` and an engine log line. Then open `reg/images/<name>:<version>#layers` for *write* and write the layer count as one byte, optionally followed by the image build time as a big-endian int64 in Unix seconds; the close publishes the entry. The entry is absent from `readdir` and the descriptor, and cannot load, until then. A commit with a layer missing fails with `-ENOENT`, a count of 0 with `-EINVAL`, a count above `max_layers` with `-E2BIG`, and a payload of any other length with `-EINVAL`. A commit of a new ref once the registry holds 50 entries fails with `-ENOSPC` and an engine log line; a commit over an existing ref is not counted. The plain `reg/images/<name>:<version>` route stores layer 0 and commits a one-layer image when it closes. **Reuse a stored layer**: open `reg/images/<name>:<version>#<n>.link` for *write* and write the 64 lowercase hex digits of a blob listed in `reg/blobs`, optionally followed by a newline; the close stages layer `n` as that blob, and no layer byte is sent. A blob that is not listed returns `-ENOENT`, any other payload `-EINVAL`, and a payload over 65 bytes `-EMSGSIZE` at the write. An index at or above `max_layers` is refused at the open. A linked layer counts for the commit like a written one, and the load still hashes the mapped bytes. **Remove by ref**: `unlink` on `reg/images/<name>[:<version>]` drops the image and frees its slot; a ref naming no version removes the first image under that name. Both halves of a ref are matched in full, and neither an open nor an unlink by ref depends on the directory having been opened first. A bare name in an unlink or a load takes the newest install, not the highest version string. A plain read of the directory itself returns `-EISDIR`. **Attach a signature**: open `reg/images/<name>:<version>.sig` for *write* and write the 68-byte payload — a big-endian 32-bit key id followed by the 64-byte Ed25519 signature — which the close applies to the image's metadata record. The ref must name a version, since the signed message binds one. A short payload is refused with `-EINVAL`, a longer one with `-EMSGSIZE`, and an unknown image with `-ENOENT`. |
| `/dev/wanted/reg/blobs` | r | The blobs the registry holds, each named by 64 lowercase hex digits (the SHA-256 of the stored bytes, which equals the image config's `diff_id`). `readdir` lists every blob that a committed or resident entry lists and a store holds. Reading `blobs/<hex>` returns `{"size":…,"entries":…,"mapped":…,"resident":…,"store":"…"}`: the length in bytes, the entries that list it, whether a running wapp maps it, whether it is firmware-resident, and the store that holds it, as they stood at the open. An absent digest returns `-ENOENT` and a malformed name `-EINVAL`. A blob that is only staged for an uncommitted ref is not listed. Read-only. |
| `/dev/wanted/reg/capacity` | r | The registry's stores as one JSON array, read whole from a single open. Each object holds `name`, `kind`, `unit` (allocation unit in bytes, 0 where there is none), `total`, `free` and `largest_free` (bytes), and `mappable`, `scattered`, `removable` and `present`. `largest_free` is the largest image the store can take now: its longest free run where an image takes one extent, and the sum of its 32 longest free runs where it can take units that are not adjacent. Read-only; a second open while one is held returns `-EBUSY`. |
| `/dev/wanted/config` | r | Supervisor bootstrap meta-config. |

The registry descriptor reports each image's **declared** linear-memory envelope, parsed from the wasm `(memory)` section without loading the module — a pre-flight check for whether an image fits this build's per-wapp cap (`WASM_MAX_MEMORY_PAGES`):

| Field | Meaning |
|-------|---------|
| `init_pages` | Declared initial linear-memory pages (64 KiB/page). This is what the load-time cap check compares against. |
| `max_pages` | Declared maximum pages, or `null` when the module declares no maximum (grows to the engine ceiling). |
| `can_grow` | `true` when the module can grow its memory (no declared max, or max > initial). |
| `over_cap` | Present when the build sets a cap: `true` when `init_pages` already exceeds it, so the image would be **refused at load**. |

The memory fields are the declared envelope, not a runtime prediction; they are read from `app.wasm` in the merged layers and omitted when the image cannot be mapped or declares no memory of its own (e.g. an imported memory).

The record fields follow the memory fields:

| Field | Meaning |
|-------|---------|
| `layers` | Layers the entry holds, base first. |
| `clock_set` | `false` when the clock was not valid at install, so `installed` is `null`. |
| `installed` | Unix seconds at install, from the engine clock, or `null`. |
| `created` | Image build time in Unix seconds as the supervisor sent it, or `null`. |
| `mapped` | `true` while a running wapp maps a layer of the entry. |
| `available` | `true` when every layer can be mapped. |

The root `ctl` accepts **only** `create <name>`, `delete <name>`, `poweroff`, `reboot`, `reload-supervisor`, and `rollback-supervisor`; any other token returns `-EINVAL`. The root ctl does **not** launch wapps — `start` and `stop` exist only per-wapp (`wapps/<name>/ctl`). `poweroff` and `reboot` take no argument and are the only writes that end the engine's run loop: a supervisor that exits on its own is respawned.

### Releasing a slot (`delete`)

`delete <name>` is the inverse of `create`: it removes the name from the control plane so `wapps/<name>/` stops enumerating and every node under it returns `-ENOENT` again.

```
write /dev/wanted/ctl delete app1
```

It frees a `create` reservation (`created`/`not_started`) and/or a terminal platform slot (`exited`/`failure`). Every `start` allocates a fresh wapp record, so a terminal slot is never implicitly reused by the next `start` — `delete` is the only way to release it, including to restart the same name.

`delete` also drops each console pipe whose stream ended with the wapp (`eof`, or `eof=ok` after exit code 0), unread bytes included. The next open of that name gets a new pipe. A peer that still has the old pipe open reads its remaining bytes, then end of stream. In a full store a new pipe takes the place of such an old one, and the peer then reads end of stream, or gets `EIO` if it lost unread bytes. While another wapp's console slot holds the pipe, or a peer has it open for writing (except an `in` pipe), it stays, and it goes when the last of them leaves. When several wapps wrote the ended stream, it goes with the last of them to be deleted. A pipe also stays while its unread bytes include those of a writer by path, or of a console whose stream did not end, unless a later run of that wapp ends it.

| Target state | Result |
|--------------|--------|
| `created` / `not_started` | Reservation freed; name → `-ENOENT`. |
| `exited` / `failure` | Terminal slot released; name → `-ENOENT`. |
| `running` / `starting` | Rejected with `-EBUSY` — stop the wapp first; there is no implicit stop-then-delete. |
| unknown name | `-ENOENT`. |

### First-start lifecycle

A wapp is launched in three deliberate steps — identity always in the path, configuration always JSON on its own node, and the launch verb on the wapp's own ctl:

```
write /dev/wanted/ctl              create app1             # register the namespace
write /dev/wanted/wapps/app1/config { ...JSON config... }  # buffer the launch config
write /dev/wanted/wapps/app1/ctl   start                   # launch with that config
```

`create` is the **only** way to bring a wapp's namespace into being: it reserves `wapps/app1/` (which then enumerates and reads `state == created`), and only then are that wapp's `config`, `ctl`, and read nodes openable. The subsequent `config` write targets the reservation (moving it to `not_started`), and the per-wapp `start` consumes it. A bare `created` wapp cannot `start` — its `config` must be written first. There is no config-without-create: opening any node of a name the engine doesn't know returns `-ENOENT`, so a name cannot be probed or configured by guessing its path.

Command-line arguments (`argv[1..]`) and environment variables travel in the `config` node's `args[]` and `envs[]` arrays (see the schema below) — there is no inline-argument shorthand on the control plane. `argv[0]` is always the instance name, set by the engine.

**Instance vs. image.** `create <name>` reserves an *instance* name; the *image* it runs is resolved at `start` in priority order: an explicit `start <image>` argument, else the config's `image` field, else the instance name. So one image can back several instances (different `<name>`s, same image), and a bare `create` can go straight to `start <image>` — the explicit image satisfies the start gate without a prior `config` write (the wapp launches on default console/args). A bare `start` on an unconfigured reservation is still rejected.

### What `stop` guarantees

`stop` sets the terminate flag, which the runtime reads at the next WebAssembly
instruction boundary. A wapp waiting in a host call reaches that boundary only
when the wait ends, thus the engine ends the wait as well.

Two mechanisms end it, by platform:

- **Linux** signals the worker (`SIGUSR2`, no `SA_RESTART`) and raises the
  wapp's wake descriptor, an `eventfd`. The blocked call answers `EINTR`. A
  polling wait the signal reaches between two sleeps ends at its next check of
  the descriptor.
- **NuttX** signals the worker (`SIGUSR2`, no `SA_RESTART`). The blocked call
  answers `EINTR`.
- **ESP-IDF** raises the wapp's wake descriptor, an `eventfd` the blocking
  drivers watch. This platform implements no `pthread_kill`.

The waits a wapp can enter:

| Wait | How it ends |
|------|-------------|
| socket accept, socket read | the wake descriptor, watched with `select()` beside the socket |
| `uart` read, `uart` write | the wake descriptor, checked between poll attempts |
| pipe read, pipe write, `poll_oneoff` on pipes alone | the wapp's ready event, which a pipe change raises and a stop ends with `-EINTR`; there is no timer and no cap |
| `poll_oneoff` that also subscribes a socket, an `input`, a `uart` or another descriptor | the signal, or the wake descriptor, checked between 1 ms sleeps |
| `uart` transmit drain before a line-rate change | a cap of 1 s |

A stopped wapp answers `-EINTR` from the call it was in, unwinds, and the
terminate flag is honoured. The slot then reads `exited` with `exit_code` at
the sentinel; a trap or an execution-watchdog abort reads `failure`. A supervisor
that sees a wapp still `RUNNING` after a stop is looking at a defect, not at a
slow teardown.

## Wapp namespace

`readdir` on `wapps/` enumerates every wapp the engine knows — live ones plus `create`d reservations. A wapp's directory and the nodes below it exist **only** for such a known name; opening `wapps/<unknown>/<anything>` returns `-ENOENT`. Each `wapps/<name>/` exposes:

| Node | Access | Content / Verb |
|------|--------|----------------|
| `state` | r | Lifecycle token: `created`, `not_started`, `starting`, `running`, `exited`, `failure`. A bare `create` reservation (no config yet) reads `created`; once its `config` is written it reads `not_started`. Kept on the control plane because it spans the pre-launch lifecycle the read-only `/proc` view cannot see. |
| `ctl` | w | `start [<image>]` launches the instance (optional explicit image overrides `config.image`); `stop` terminates it. The instance name comes from the path. |
| `config` | w | JSON launch config (see below). Buffered and consumed by the next `start` for this name, then cleared. A refused write leaves no config, and `state` reads `created`. |
| `pipes` | r/w | The pipe names a running wapp reaches beyond its launch config. `grant <clauses>` adds and `revoke <clauses>` removes `read=<name>` and `write=<name>` clauses (the form of a `pipe` grant's `options`), applied whole or not at all. A read lists the runtime clauses, one per line. See [Runtime pipe grants](#runtime-pipe-grants). |

### Runtime pipe grants

`wapps/<name>/pipes` changes which pipes a running wapp reaches without a restart:

```
write /dev/wanted/wapps/app1/pipes grant read=feed,write=ctl
write /dev/wanted/wapps/app1/pipes revoke read=feed
read  /dev/wanted/wapps/app1/pipes
```

- A grant takes effect at the wapp's next open of the name. A revoke refuses new opens with `ENOENT` and removes the name from the directory listing; descriptors the wapp already holds stay valid until it closes them.
- A wapp holds at most `CONFIG_WANTED_PIPE_RUNTIME_GRANTS` runtime clauses (4 by default); a grant past the cap returns `ENOSPC`. A malformed clause returns `EINVAL` and a name over 31 characters `ENAMETOOLONG`. Nothing is applied when any clause fails.
- A clause the launch config already grants is accepted and changes nothing, and revoking it returns `EPERM`. Revoking a clause the wapp does not hold returns `ENOENT`.
- A wapp that is not running returns `ENOENT` on a read or a write. Runtime grants end with the wapp: a restart starts from its launch config.

The control plane carries **only** lifecycle: the pure-observability reads (`image`, `version`, `id`, `exit_code`, `launch_error`, `memory`) live in the read-only [`/proc/wapps/<name>/`](vfs-reference.md) namespace, and a wapp's captured stdout/stderr is read through a mountable [`log`](vfs-reference.md) driver. Both are reachable **without** the `/dev/wanted` control mount, so an observability wapp can watch the fleet without the authority to command it. `state` is mirrored read-only at `/proc/wapps/<name>/state` for running instances.

A read node returns its value once; the next read on the same fd returns `0` (EOF), and the value regenerates on a fresh open. A control write that overflows the fixed line buffer is rejected with `-EMSGSIZE`.

### Verbs

A verb is one `write()` to the node. The engine has no shell or I/O redirection; the examples below use the `wsh` debug shell's `write` builtin, which opens the path and writes the joined tokens verbatim:

```
write /dev/wanted/wapps/app1/ctl start          # launch app1 (uses its buffered config, if any)
write /dev/wanted/wapps/app1/ctl start duplex    # launch app1 from the "duplex" image
write /dev/wanted/wapps/app1/ctl stop            # terminate app1
```

- `start [<image>]`: resolve the image (explicit argument → `config.image` → the instance name) in the registry → load the OCI layers → install the buffered config's console, drivers, mounts, sockets, args, and envs → start the wapp. Image identity (name + version) is read from the registry entry; the instance keeps its own name. Returns bytes written, or a negative errno if any step fails.
- `stop`: terminate the wapp named by the path. Returns bytes written / negative errno.

The engine declares no capability requirements in the image and enforces none; a wapp's effective capabilities are exactly the consoles, drivers, mounts, and sockets its launch config grants. Validating those against policy before issuing `start` is the supervisor's responsibility. The engine trusts the config it is handed.

## Wapp state machine

```mermaid
stateDiagram-v2
    [*] --> created: create
    created --> not_started: config written
    not_started --> starting: start
    starting --> running
    running --> exited: stop / clean exit (any code via proc_exit)
    running --> failure: trap / watchdog
    created --> [*]: delete
    not_started --> [*]: delete
    exited --> [*]: delete
    failure --> [*]: delete
```

`delete` is the only edge back to `[*]` from `created`/`not_started`; a terminal `exited`/`failure` slot leaves only via `delete` — a `start` never implicitly reuses one, even for the same name. A `running`/`starting` wapp has no `delete` edge — stop it first.

`state` is the authoritative observed status. A supervisor maps these tokens onto its own reconciliation state machine; `starting` and `stopping` are supervisor-side transient states, not engine tokens.

| Engine `state` | Meaning |
|----------------|---------|
| `created` | Namespace reserved via `create` but **no config written yet** — the bare reservation. A `created` wapp cannot `start`; its `config` must be written first. |
| `not_started` | A configured reservation, ready to start: `config` has been written but the wapp has not been launched. (A name the engine doesn't know has no namespace at all — its nodes return `-ENOENT` rather than a state token.) |
| `starting` | Launch issued, instantiation in progress. |
| `running` | Executing. |
| `exited` | Terminated cleanly — `stop`, or a `proc_exit`/return from the wapp. The exit code (zero **or** non-zero) is on the `exit_code` node; after a `stop` it reads the sentinel. |
| `failure` | Terminated by a trap (illegal instruction, OOB access, `unreachable`) or by the execution watchdog — no WASI exit code exists; `exit_code` reads the sentinel. A launch that ends before the wapp runs, for lack of memory for example, is also `failure`; its errno is on the `launch_error` node. |

## Launch-config schema

A wapp that needs a console, drivers, mounts, or sockets has its config written as one JSON object to `wapps/<name>/config` before `start`. The config carries no name — identity is the path.

```json
{
  "image": "app",
  "console": {
    "in":  { "name": "null" },
    "out": { "name": "log" },
    "err": { "name": "log" }
  },
  "drivers": [
    { "name": "gpio", "options": "pins=led:21:out" }
  ],
  "mounts": [
    { "name": "platform", "path": "/var/lib/app" },
    { "name": "config",   "path": "/etc/config", "options": "{\"config_file\":\"/config.json\"}" }
  ],
  "sockets": [
    { "name": "uplink", "address": "tcp://127.0.0.1:8888" }
  ],
  "args": ["--port", "8888"],
  "envs": ["TZ=UTC", "LOG_LEVEL=info"]
}
```

| Field | Type | Notes |
|-------|------|-------|
| `image` | string | **Optional** registry image this instance runs, as a reference `<name>[:<tag>]` — a bare name resolves to the first match, a pinned tag (`duplex:stable`) resolves exactly. When omitted it defaults to the instance name, so a single-instance wapp needs no `image`. Set it to run several instances off one image, or override it per launch with `start <image>`. |
| `console` | object | Slots `in` / `out` / `err`, each a driver spec backing the wapp's stdio. **Optional**: an unset slot defaults — `in` to `null`, `out`/`err` to `log` — so a wapp launches without an explicit console and its output is captured to the per-wapp log (read through a `log` mount). Override a slot with `log` (capture), `null` (discard), `pipe` (a live stream a peer with a `read=` grant for it reads at `/dev/pipe/<wapp>.<slot>`), or `platform` (redirect to the engine's native stdio, fds 0/1/2). The `platform` *name* backs stdio here; in `mounts[]` it is instead a host directory. |
| `drivers` | array | Up to `MAX_DRIVERS_CNT` (default 6, profile-tunable) device singletons. Each mounts at `/dev/<name>` derived from the name; a `path` is rejected. |
| `mounts` | array | Up to `MAX_DRIVERS_CNT` file/backend drivers, each bound at an arbitrary absolute `path` outside `/dev`, `/proc` and `/net`. The `platform` backend binds a host directory as a native WASI preopen (a bind mount); the `volume` backend binds an engine-managed persistent store (the wapp names only a volume, the engine owns the host path); other backends mount through the VFS router. `options` are backend-specific — see below. |
| `sockets` | array | Up to `MAX_DRIVERS_CNT` named sockets. Each is created at `/net/<name>`; the transport is the entry's `address` and the direction its `role`. A `path` is rejected. |
| `args` | array | Up to 8 strings (≤63 chars each), the wapp's `argv[1..]`. `argv[0]` is always the instance name, set by the engine. |
| `envs` | array | Up to 8 POSIX `KEY=VALUE` strings (≤63 chars each), the wapp's `environ`. |

Entry shapes per section:

| Section | Keys | Notes |
|---------|------|-------|
| `console.*` | `name`, `options` | `name` is one of `null`, `log`, `pipe`, `platform`. For `pipe`, `options` may pin the pipe name (`name=<pipe>`; otherwise it is `<wapp>.<slot>`) and may add `eof`, which ends the stream when the wapp ends, or `eof=ok`, which ends it only on exit code 0. |
| `drivers[]` | `name`, `options` | `name` is a device driver (e.g. `null`, `wanted`, `pipe`); mounted at `/dev/<name>`. Several `pipe` entries merge into one `/dev/pipe`. |
| `mounts[]` | `name`, `path`, `options` | `name` is a file/backend driver (`platform`, `volume`, `config`, `9p`, `log`); `path` is required, absolute, and outside `/dev`/`/net`. |
| `sockets[]` | `name`, `address`, `role`, `backlog`, `max_conns` | `name` is the `/net` node label; `address` is a URL — `<scheme>://<host>:<port>` with scheme `tcp`/`udp`/`tcps`/`udps`, or `serial://<device-path>`. `role` is `connect` (default, reaches the address) or `listen` (binds it, making the wapp a server); `backlog` and `max_conns` bound a stream listener and are rejected on any other entry. |

A `platform` mount is a bind mount; its `options` accept two comma-separated knobs: `src=<hostpath>` (the host directory backing the mount — an absolute path is used as given, a relative one resolves against `PlatformVolumeRoot()`, the engine's own per-platform data root; defaults to `path`) and `ro`/`rw` (access mode — defaults to `rw`). A `ro` mount denies every write (`-EROFS`) and requires the host directory to already exist; `path` stays the wapp-visible mount point. An empty `src` or an unrecognised token is rejected at install. Example: `{ "name": "platform", "path": "/cfg", "options": "src=/etc/app,ro" }`.

A `volume` mount is an engine-managed persistent store; its `options` accept `name=<volname>` (the volume name — a single path component, default `default`), `ro`/`rw` (access mode — default `rw`), and `shared` (namespace — default private). The engine backs it at a host location it owns and creates it on first use; the wapp never sees a host path, so the store is portable across hosts. A **private** volume (the default) is namespaced under the wapp instance — unreachable by any other wapp. A **shared** volume is global by name: every wapp mounting the same `name=<volname>,shared` sees one store (the substrate for a producer→processor→publisher pipeline). Private and shared namespaces are disjoint, so a private `name=X` and a shared `name=X` never alias. `ro` applies to either, so a downstream stage can be handed a shared feed read-only. The store persists across restarts and reboots and is not deleted on `delete`/uninstall. A `name` containing `/`, `.`, or `..`, or an unrecognised token, is rejected at install. Example: `{ "name": "volume", "path": "/feed", "options": "name=stream,shared,ro" }`.

The parser uses a bounded token pool and a 2048-byte stack buffer; an oversized config returns `-EMSGSIZE`.

## Supervisor live update

The supervisor can be replaced without stopping the engine or its child wapps. The engine reads the supervisor image once and keeps it mapped, so a newly staged image is adopted only when a reload is armed.

The handoff is a graceful one — nothing is killed:

1. **Stage the new image by atomic rename** beside `supervisor.imagePath`. Never write in place: the engine holds the current image mapped, so an overwrite changes what the running engine sees at the length it recorded at load.
2. **Arm the reload:** `write /dev/wanted/ctl reload-supervisor`. Stops nothing.
3. **The supervisor quiesces at its own pace** and returns from `main`. A clean exit is respawned.
4. **The respawn re-reads the configured path** and starts the new image.

Child wapps are untouched throughout; no state is handed over — the new supervisor recovers what it needs by reading `wapps/` and `/proc/wapps`.

**Rollback.** A staged image that cannot launch falls back to the compiled-in one and the engine keeps serving. The fallback pins the built-in image for the rest of the run, so a bad staged image cannot put the engine into a respawn loop. If the built-in image also fails, the configuration itself is broken and the engine stops loudly.

A staged image that **starts and exits at once** counts toward the same ceiling. An incompatible supervisor loads cleanly, decides it cannot work with this engine, and leaves — which no load-failure check can see, so only the lifetime distinguishes it. A supervisor must be observed running for a short healthy span before its exit is treated as an ordinary one (a reboot, a poweroff, a live update). This judgement applies only while a staged image is what runs: the compiled-in image has nothing to fall back to, and quitting an interactive supervisor must not end the engine.

**Deterministic rollback.** A supervisor that reads `supervisor_abi` from `/proc/wanted` and finds a value it cannot support does not have to wait for that ceiling. It writes `rollback-supervisor` and exits, which pins the compiled-in image and arms a reload immediately. Writing it when the compiled-in image is already what runs returns `-EALREADY`, since there is nothing to fall back to.

## Driving it from wsh

The `wsh` debug supervisor wraps the raw node operations as builtins:

| Command | Effect |
|---------|--------|
| `status` | List every wapp under `wapps/` with its state. |
| `status <name>` | Print one wapp's `state`, `version`, and `id`. |
| `create <name>` | Write `create <name>` to the root `ctl` to reserve the namespace. |
| `delete <name>` | Write `delete <name>` to the root `ctl` to release the slot (stop a running wapp first). |
| `set_config <name> <json>` | Write the JSON launch config to `wapps/<name>/config`. |
| `start <name>` | Write `start` to `wapps/<name>/ctl` (launches with the buffered config; the image comes from `config.image`, defaulting to `<name>`). |
| `stop <name>` | Write `stop` to `wapps/<name>/ctl`. |
| `poweroff` / `reboot` | Drain child wapps, then write the verb to the root `ctl`. |
| live update | Stage the new image, then `write /dev/wanted/ctl reload-supervisor` and exit. |
| rollback | `write /dev/wanted/ctl rollback-supervisor` and exit, to hand the node back to the compiled-in supervisor. |

The filesystem builtins (`ls`, `cat`, `write`) operate on any node directly — e.g. `cat /proc/wapps/app1/state` or `ls /dev/wanted/wapps`. A wapp's log is read through its `log` mount (e.g. `cat /log/app1`).

## See also

- [Quick Start](quickstart.md) — a worked launch from the `wsh` shell.
- [Configuration Reference](configuration-reference.md) — the engine-level config that boots the supervisor.
- [VFS Reference](vfs-reference.md) — every other namespace a wapp can see.
- [Error Reference](error-reference.md) — the errno a control-plane write returns and what it means.
