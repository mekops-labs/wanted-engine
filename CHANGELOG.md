Changelog
=========

0.45.1 (2027-01-01)
-------------------

### Fixed

- On Linux, a write to a socket whose peer has closed fails with `EPIPE`, or
  `EIO` over TLS. It ended the engine and every wapp.

0.45.0 (2027-01-01)
-------------------

### Changed

- The bundled Sheriff is v0.25.0. It reports its own RAM and linear memory.

### Fixed

- `make build SDK=` selects the OpenWrt SDK: `aarch64`, `mipsel`, or the URL or
  directory of another one. Every value but `aarch64` stopped the build.
- The WASM app heap is off by default and in every configuration. It added up to
  1 MiB to each wapp, 256 KiB on the RP2350 boards, and nothing used it.

0.44.0 (2026-12-31)
-------------------

### Added

- `/proc/memory` ends with `internal_free`, `internal_total`, `external_free`
  and `external_total`. A kind of RAM the platform does not report has no line.
- `/proc/wapps/<name>/memory` ends with `ram_used`: the linear memory, the
  runtime's data, the thread stack, and an image copied to RAM.

### Changed

- The bundled Sheriff is v0.24.0. It reports the new memory figures, and cuts a
  log that is too long for a report on a board with one page of memory.

### Fixed

- `heap_used` and `heap_total` in `/proc/memory` count the PSRAM of an RP2350
  that keeps it in a heap of its own. They counted the internal RAM only.
- Reading the state or the memory of a wapp while it stops no longer reads its
  freed runtime. The engine could crash.

0.43.1 (2026-12-30)
-------------------

### Added

- After a task-watchdog reset on ESP-IDF, the log names the task that ran on
  each core. A board that defines `esp_task_wdt_isr_user_handler` sets
  `CONFIG_WANTED_ESP_WDT_NOTE=n`.

### Changed

- The bundled Sheriff is v0.23.0. The provisioning prompt opens beside the
  join retries after three failed joins.
- A new version of a running wapp is installed before the old one stops. The
  wapp was down for the whole install. An update group still stops first.
- The install of a new version is tried 8 times with a growing wait, then again
  for the next generation.
- `reg_slots` in `/proc/wanted` is 50, the most images the registry holds. It
  was always 0.
- `make rp2350-flash-partition-table` restarts the board into BOOTSEL, so the
  next command uses the new table.

### Fixed

- A device that cannot enrol keeps its provisioning blob and tries again.
  Three failed joins erased the blob.
- A firmware update that fails for a lost connection or a lack of memory is
  tried again. Sheriff refused that version for good.
- A running wapp stays up when its new version cannot be fetched or installed.
  A new version that changes the grants still stops it at once.
- An update installs on a registry with no room for both images. The wapp
  stayed down.
- A decommission also deletes the wapps that run.
- The first State Report after a boot shows the wapps that came up.
- The supervisor waits for a tick after 500 ms without a wait
  (`CONFIG_WANTED_SUPERVISOR_RUN_MS`). A longer run kept a core from idling, and
  the task watchdog reset the board.
- Opening or removing one image by name and version reads one record. It read
  the record of every image, about 1 s on an ESP32-S3 with 50 images.
- Reading the descriptor of an image that no wapp runs also reads its record
  alone.
- A `.wapp` file copied into `./registry/` while the engine runs starts by name
  and version at once. It was unknown until something listed the images.
- An RP2350 build uses its configured launch config when the console
  provisioning prompt is off. Sheriff started without its drivers and mounts.
- An RP2350 with the A/B partition table can be flashed over USB. The table
  gave the USB loader no access, so `make rp2350-flash-slot` was refused.

0.43.0 (2026-12-29)
-------------------

### Added

- `/proc/power` has a fourth line, `wake_alarm_s`: the alarm that ends the next
  sleep, or `n/a`. A reader needs a buffer of 96 bytes for all four lines.

### Changed

- The bundled Sheriff is v0.22.0. Each State Report says how long it can be
  until the next one, the wake alarm included.
- A wapp of a deployment may hold three sockets. The bundled Sheriff took two.

### Fixed

- The `idle` and `after` timers of a `battery` line in a power policy count from
  the moment external power goes. A device long on a charger slept at once.
- A timer or alarm wake on external power ends a `sleep` marked `battery`, with
  the event `exit sleep power`. The device went back to sleep on a charger.
- A wapp that keeps failing no longer holds the engine's log out of the State
  Report. The logs take turns.

0.42.2 (2026-12-29)
-------------------

### Changed

- The bundled Sheriff is v0.21.0. A catalog entry's socket address may take its
  host and port from the arguments of the session request.

### Fixed

- On ESP-IDF, the registry drops an image stored under another address of the
  `wapps` partition. It read such an image at the wrong offset.
- On ESP-IDF, the first boot checks each stored image against its digest.
- A registry record that cannot be read is no longer reported as missing.
- On Linux, opening a path that contains `..` no longer fails with `EAGAIN` when
  a file is renamed on the host at that moment.

0.42.1 (2026-12-28)
-------------------

### Changed

- A launch config is held from `create` to the launch, one per reservation.
  The engine kept `CONFIG_WANTED_MAX_WAPPS` of them, about 17 KB each.
- A named pipe takes its buffer when it is created and gives it back when it
  goes. The engine kept a buffer for each of `CONFIG_WANTED_PIPE_MAX_PIPES`.
- `create`, a config write and the open of a new pipe return `ENOMEM` when
  memory is out.

### Fixed

- `launch_error` reads `12` (`ENOMEM`) when a `pipe` console gets no memory. It
  read `28` (`ENOSPC`).
- A reservation made while a wapp of the same name starts is kept. The end of
  the launch dropped it.
- A refused config write leaves no config behind. `start <image>` ran the wapp
  with the grants of the config before it, or with part of the refused one.

0.42.0 (2026-12-28)
-------------------

### Changed

- `delete <name>` drops the console pipes whose stream ended with that wapp,
  with their unread bytes. The next open of the name gets a new pipe. A pipe
  that another wapp's console slot holds, or that a peer has open for writing,
  goes when the last of them leaves. Another writer's bytes keep it.
- In a full pipe store, a new pipe takes the place of a deleted wapp's old one
  that a peer still has open. The peer then reads end of stream, or gets `EIO`
  if it lost unread bytes.
- On ESP32-S3, six Wi-Fi transmit buffers (about 10 KB) are reserved at boot,
  and lwIP and the other Wi-Fi buffers go to PSRAM.

### Fixed

- Unread output of an ended wapp no longer reaches the reader of its next run,
  and no longer takes a place in the pipe store after the wapp is deleted.
- A descriptor a peer left open on an ended wapp's `in` pipe no longer writes
  to the next run.
- When wapps with and without `eof` share a pipe, the stream ends only if the
  last wapp to leave has `eof` on one of its slots there.
- A build stops when git cannot read the Sheriff version. It went on with
  `0.0.0-<commit>`, and that firmware could not install the next one.
- An ESP32 build stops when the supervisor and the seeded `flasher` differ in
  version.
- `make build` for an ESP32 or RP2350 board stops when its wapps or supervisor
  fail to build. It packaged the files of an earlier build.
- On ESP32-S3, Wi-Fi keeps sending full-size packets when internal memory is
  fragmented. They were dropped, and a connection could hang for minutes.

0.41.0 (2026-12-27)
-------------------

### Security

- On ESP-IDF, `random_get` reads a ChaCha20 generator seeded from hardware
  entropy at boot, so its output no longer depends on an active radio.
- On ESP-IDF, `random_get` returns `EIO` when the generator could not be seeded.
- On Linux, Ed25519 verification refuses a public key of small order, for which
  a signature can be forged. ESP-IDF and NuttX already did.

### Added

- The `crypto` driver serves X25519, Ed25519 public keys and signatures,
  ChaCha20 and Poly1305 at `/dev/crypto`, on Linux and ESP-IDF.
- `CONFIG_WANTED_VFS_CRYPTO` builds the `crypto` driver and is off by default.
  On NuttX the grant fails the launch with `ENOSYS`.

### Changed

- The bundled Sheriff is v0.20.2. With no desired state it contacts the control
  plane at the sync interval, and its State Report names each live session.

### Fixed

- A driver's `EBADMSG` reaches a wapp as `EBADMSG`, where it was `EINVAL`.

0.40.3 (2026-12-26)
-------------------

### Security

- On ESP-IDF and NuttX, a path under a `platform` or `volume` mount whose `..`
  components leave the mount fails with `EXDEV`.
- On every platform, rename, mkdir, rmdir and unlink refuse such a path with
  `EXDEV`. On Linux they also refuse a parent directory that is a symlink out
  of the mount.

### Added

- `/proc/power` gives any wapp the power source, battery level and charging
  state from the board's `battery` driver or own source, or `n/a` without one.

### Changed

- The bundled Sheriff is v0.20.1. It reports power source and battery level from
  `/proc/power`, and no longer uses the `battery` grant.

### Fixed

- On ESP-IDF, a BLE L2CAP channel no longer stops receiving when the NimBLE
  message pool is empty as a credit is due.

0.40.2 (2026-12-26)
-------------------

### Changed

- The bundled Sheriff is v0.20.0. It reports power source and battery level,
  and keeps a running wapp up when an update is rejected.

0.40.1 (2026-12-22)
-------------------

### Changed

- The bundled Sheriff is v0.19.6. Launch failures log the engine's
  `launch_error` errno and report it as `last_status`.

### Fixed

- `/proc/wapps/<name>/launch_error` reports the errno of any launch failure
  that ended before the wapp ran (`ENOMEM`, `ENOEXEC`, `EFBIG`, `EIO`, or the
  failed grant's errno), and `0` once a launch begins.
- An image with no layers or an empty layer fails to launch with `ENOEXEC`
  instead of `ENOMEM`.
- BLE L2CAP channels queue up to `CONFIG_WANTED_BLE_L2CAP_RX_ITEMS` (default
  16) small SDUs per channel, within the `CONFIG_WANTED_BLE_L2CAP_RX_SDUS`
  byte budget.

0.40.0 (2026-12-20)
-------------------

### Added

- `/proc/wapps/<name>/cpu` reports the CPU time the wapp's thread has run.
- `/proc/cpu` lists every scheduler task's run time, core and task number on
  ESP-IDF.
- A `/proc/cpu` read into a buffer the table does not fit fails with
  `EOVERFLOW`.
- `CONFIG_WANTED_ESP_WAPP_CORE` pins wapp threads to one core on ESP-IDF.
- Every platform defines `PlatformCpuStats`, which returns the scheduler's
  per-task run times or `-ENOTSUP`.
- `WantedWappCpuStats` fills `wapp_state_t.cpu_us`, a wapp's CPU time.
- With `CONFIG_WANTED_GRAPH_PROF`, a graph screen's `prof` node reports the time
  spent in each part of rendering and the rows rendered.

### Changed

- `pair open` disconnects a bonded BLE central, and one that reconnects while
  the window is open, while the bond store has room.
- A bonded central cannot pair anew while the pairing window is open with room
  in the bond store; `forget` it first.
- `menuconfig` lists each driver's options under the driver's own entry.
- `CONFIG_WANTED_LOG_CAP` and `CONFIG_WANTED_LOG_PERSIST_CAP` are in the
  General menu.
- `CONFIG_WANTED_GPIO_MAX_PINS` exists only with `CONFIG_WANTED_VFS_GPIO`.

### Fixed

- Registering a VFS path whose first name does not fit an entry fails with
  `ENAMETOOLONG` instead of overwriting the entry.
- A driver mounted under two names in one VFS directory is destroyed once.
- VFS path lookup reads only within each name it compares.

0.39.4 (2026-12-14)
-------------------

### Fixed

- The `make` wrapper runs its containers as the calling user under every
  podman version.
- The `make` wrapper's wasm builds keep the Zig cache in the checkout, so
  they run as any user.

### Changed

- `make build` builds an ESP-IDF board in the published
  `registry.gitlab.com/mekops/wanted/wanted-engine/esp-idf` image.

0.39.3 (2026-12-13)
-------------------

### Added

- A `graph` grant's `list=` takes one size per layer, separated by `/`, and a
  native claim takes them as `layerBytes`.

### Fixed

- `/dev/ed25519` buffers the message to its size, from 1 KiB up to 64 KiB, so
  an open no longer needs a free 64 KiB block. A write it cannot buffer fails
  with `-ENOMEM`.
- `/dev/ed25519` checks the message length before it takes header bytes.
- The `wsh` `cp` command replaces the destination file, refuses to copy a file
  onto itself, and no longer traps the wapp on its stack.
- A `graph` grant that fails to install traces the reason.
- `WantedWappTerminate()` no longer races the teardown when `WantedWappRun()`
  runs without `WantedStart()`.

### Changed

- The bundled Sheriff is v0.19.5. A failed wapp is retried after 5, 10 and
  20 s, then once per sync interval.

0.39.2 (2026-12-08)
-------------------

### Fixed

- The `9p` client honours `O_CREAT`, `O_EXCL` and `O_TRUNC` in any existing
  directory. Opening a missing file no longer hangs.
- A `9p` timeout, closed connection or malformed reply fails with `-EIO` and
  drops the session; open files then fail instead of returning stale data.
- A `9p` error reply no longer fails the next request or detaches the mount.
- A `9p` file created read-only can be read.
- `9p` reads and writes move at most one message; a write returns the count
  the server accepted, and a read reply longer than the request is `-EIO`.
- `unlink` works on a `9p` mount.
- A `9p` open with no server listening returns `-EAGAIN` at once instead of
  retrying for 10 s, and a failed attach no longer leaks its socket.

0.39.1 (2026-12-08)
-------------------

### Fixed

- A requested `stop` ends the wapp in `exited` with `exit_code` at `-1`
  (`WAPP_EXIT_CODE_NONE`). Execution watchdog aborts and traps still end in
  `failure`.
- `wapp_data_t.stopRequested` is read and reset under `wappTeardownLock`.
- ESP-IDF configure rejects a `wapps` partition that is not a 64 KiB multiple or
  that leaves no room for the persist partition.
- The classic ESP32 defconfig sets `CONFIG_WANTED_MAX_WAPP_IMAGE_KB` to 192
  (a 960 KiB page-aligned `wapps` partition). The partition table moves, and
  existing boards require a serial reflash.

### Changed

- Added `WantedWappAbort()` and `PlatformWappAbort()`; the execution watchdog
  ends a wapp through `PlatformWappAbort()`.

0.39.0 (2026-12-05)
-------------------

### Added

- `/dev/ble/l2cap/<name>` channel files (`CONFIG_WANTED_BLE_L2CAP`, `l2cap`
  grant clause) and `BleRegisterL2cap()`. One owner holds a channel, and a full
  receive queue holds the sender back through credit flow control.
- `ble://<name>` sockets (`role=listen` or connect) reading an L2CAP channel as
  a byte stream, segmenting writes into SDUs, disconnecting unclaimed channels
  after 30 s, and reporting `type: ble` in `/proc/net/<name>`.
- `CONFIG_WANTED_BLE_L2CAP_MAX_CHANNELS`, `CONFIG_WANTED_BLE_L2CAP_RX_SDUS`,
  and `CONFIG_WANTED_BLE_L2CAP_MSYS_BLOCKS` (default 48).
- ESP-IDF NimBLE L2CAP credit-based channel server backing.
- Peer advertising, `/dev/ble/peer/*` access when only L2CAP channels are
  registered, and `l2cap` in `/dev/ble/state` `roles=`.
- Prebuilt `openwrt-sdk-aarch64:25.12.6` container image and preinstalled
  OpenWrt SDK lookup (`OPENWRT_SDK_AARCH64` and `OPENWRT_SDK_MIPSEL`).

0.38.0 (2026-12-04)
-------------------

### Added

- `/dev/ble` scan role (`CONFIG_WANTED_BLE_SCAN`, `scan` grant clause):
  `scan start [active] [addr=<addr>]` and `scan stop` on `/dev/ble/ctl`, and
  one advertising report per read of `/dev/ble/adv`, duplicates included.
- Extended advertising reports of up to 1650 bytes (`kind=ext`) on ESP32-S3.
  `/dev/ble/state` shows `ext_scan` and `adv_dropped`.
- `CONFIG_WANTED_BLE_ADV_QUEUE` sets the advertising report queue.
- `/dev/ble` central role (`CONFIG_WANTED_BLE_CENTRAL`, `central` grant
  clause): `connect`, `disconnect` and `central/state`, with discovered
  services under `central/gatt/<svc>/<chr>/` as `props`, `value`, `cmd` and
  `notify`.
- Central pairing by numeric comparison, passkey entry or a displayed passkey.
  Central pairings store no bonds.
- The board GATT table answers Read and Write Not Permitted on the central
  role's link.
- `CONFIG_WANTED_BLE_MAX_CONNECTIONS=2` runs the central and peer roles at the
  same time.
- `CONFIG_WANTED_BLE_CENTRAL_NOTIFY_QUEUE` and
  `CONFIG_WANTED_BLE_CENTRAL_NOTIFY_FILES` size the `notify` queues.
- ESP-IDF NimBLE observer, central and GATT client backing.

### Changed

- The peer role disconnects a central whose link is encrypted without a bond,
  MITM protection or LE Secure Connections, and deletes its keys.
- With `CONFIG_WANTED_BLE_CENTRAL`, ESP-IDF builds NimBLE with legacy pairing.
  The peer role still refuses it.

### Fixed

- WASI calls return `EISCONN`, `EMSGSIZE`, `ENOTCONN` and `ETIMEDOUT` instead
  of `EINVAL`.

0.37.0 (2026-12-02)
-------------------

### Added

- `/dev/ble` core VFS driver (`CONFIG_WANTED_VFS_BLE`) for peer pairing and
  bond management, with `peer` and `gatt` grant options.
- `CONFIG_WANTED_BLE_GATT` for board-registered 128-bit GATT services with
  stream-backed RX/TX characteristics and queued long reads.
- ESP-IDF NimBLE backing with LESC Numeric Comparison bonding, RPA allowlist
  advertising, MTU/DLE negotiation, and `CONFIG_WANTED_BLE_HOST_PSRAM`.

0.36.4 (2026-12-02)
-------------------

### Fixed

- With flash auto-suspend, an ESP-IDF flash erase holds the other core until
  it ends, so reads there no longer stall it until the task watchdog fires.
- ESP-IDF flash ranges are erased sector by sector, not in 64 KiB blocks.
- An ESP-IDF firmware update erases the slot a sector at a time, pausing at
  least as long as each erase, and logs the sector count and timings.

### Changed

- The bundled Sheriff is v0.19.4. Deployed wapps keep running while a
  firmware install downloads.

0.36.3 (2026-12-01)
-------------------

### Changed

- The bundled Sheriff is v0.19.3. Its firmware installer opens the update,
  which erases the slot, before it requests the image.

0.36.2 (2026-12-01)
-------------------

### Fixed

- An ESP-IDF firmware update erases the slot in 64 KiB pieces when it begins,
  yielding between them, and writes the image without erasing. The task
  watchdog no longer resets the board during the erase.

### Changed

- The bundled Sheriff is v0.19.2. It holds the deployed wapps down while a
  firmware install downloads.

0.36.1 (2026-12-01)
-------------------

### Fixed

- `WantedMalloc` and `WantedFree` keep no shared byte count, so concurrent
  calls no longer race. `WantedGetAllocatedMem()` is removed.
- Coverage builds use atomic profile counters: a multithreaded test no longer
  fails the report with a negative count.

0.36.0 (2026-12-01)
-------------------

### Added

- `CONFIG_WANTED_ESP_CPU_STATS` (off by default) charges an ESP-IDF wapp's run
  as time on the CPU, so time spent preempted no longer counts against the
  execution watchdog. It turns on the FreeRTOS trace facility and run-time
  statistics, clocked by the ESP timer. Without it a run is wall time.
- `WANTED_COREDUMP_KB` in `board.cmake` adds a `coredump` partition to the
  A/B flash layout.
- The factory layout refuses a non-zero `WANTED_COREDUMP_KB`.
- A negative `WANTED_COREDUMP_KB` fails the build.

### Changed

- `PlatformThreadCpuNs` takes a non-const clock, and `plat_cpu_clock_t` keeps
  the last sample. A platform that implements either must follow.
- `graph` maps an unrotated layer without trigonometry, and eases a layer whose
  ends share a rotation or a zoom without the turn or the power.
- `graph` skips a frame's layer work while no commit, damage, velocity or ease
  is pending.
- The bundled Sheriff is v0.19.1. It writes `observed.log` only when the
  launch config's `envs[]` has `SHERIFF_OBSERVED_LOG=1`, and it rewrites a
  layer's tier file only when the tier changes.

0.35.0 (2026-11-27)
-------------------

### Added

- `CONFIG_WANTED_EXEC_WATCHDOG` (on by default) ends a non-supervisor wapp
  whose run between blocking waits exceeds `CONFIG_WANTED_WAPP_BURST_MS`
  (3000 ms by default).
- The launch-config field `burstMs` sets one wapp's budget between 100 ms and
  `CONFIG_WANTED_WAPP_BURST_MAX_MS` (4000 ms by default); out-of-range values,
  or any non-zero value without the watchdog, refuse the config.
- `FbScreenOwner` reports the current owner of a screen (`FB_OWNER_NONE` when
  free or unknown).
- `PlatformThreadSetData`, `PlatformThreadGetData`, and
  `PlatformThreadCaptureBase` manage per-thread data and base priority.
- `PlatformThreadCpuClock` and `PlatformThreadCpuNs` read a thread's CPU
  clock where supported (live on Linux).
- `WantedIsSupervisor` reports whether a wapp descriptor is the supervisor.

0.34.0 (2026-11-24)
-------------------

### Added

- `CONFIG_WANTED_VFS_GRAPH` serves `/dev/graph/<screen>/`: retained display
  lists per layer, rasterized and moved by the engine at the frame rate.
- `/dev/graph` takes images, text grids and four bitmap fonts, and has the
  `commit`, `blank` and `stats` nodes.
- `sdk/graph/graph.h` builds display lists that the driver accepts.
- `GraphSinkAttach` attaches a board panel; `GraphClaim` lets engine code draw.
- A graph screen without a sink renders into its `fb` pixels.
- `fb_screen_desc_t.noPixels` registers a screen that holds no pixels.
- `PlatformThreadStart` and `PlatformThreadJoin` run helper threads.
- `CONFIG_WANTED_BUILD_SANITIZE` builds host targets with ASan and UBSan.

### Changed

- A screen has one owner: an `fb` writer, a `graph` grant, or a native client.
- A flush in the `full` refresh mode names the rectangle to refresh; a backing
  may still refresh the whole screen.

### Fixed

- The page cap counts a wapp's declared initial memory: one declaring more
  than `WASM_MAX_MEMORY_PAGES` is refused at load.

0.33.0 (2026-11-18)
-------------------

### Added

- `/dev/wifi/networks` lists the last scan with each network's security,
  `open` or `secured`. ESP-IDF only.
- `/dev/wifi/rssi` reads the signal level of the station link in dBm, at the
  moment of the read. ESP-IDF only.

### Fixed

- Any change in the Sheriff submodule, a bump or a new tag included, rebuilds
  the bundled Sheriff wasm and the wapps built from it.

0.32.1 (2026-11-11)
-------------------

### Changed

- The bundled Sheriff is v0.19.0. With `SHERIFF_NET_AT_BOOT=background` it
  starts the wapps before the Wi-Fi join, and it runs catalog applications.
- The seeded `wifi-mgr` takes `-s`, which keeps a stored station intent.

0.32.0 (2026-11-08)
-------------------

### Added

- The `wbus` driver at `/dev/wbus/{msg,status}`: named objects, calls with one
  reply, and events, between wapps. The grant is `serve=`, `call=`, `listen=`.
- The engine stamps the sender of each message and never reads a payload.
- `include/wbus.h` holds the message header for C and Zig wapps.
- `/proc/wanted` reports `wbus_payload`, the largest payload, with the driver.
- `CONFIG_WANTED_VFS_WBUS` and the `CONFIG_WANTED_WBUS_*` sizes; off in `tiny`.
- The selftest checks a call between two wapps and a wapp with no grant.
- The shipped Sheriff launch configs grant it `serve=supervisor`.

### Changed

- The bundled Sheriff is v0.18.0. It serves the `supervisor` object on the
  `wbus` bus, and every call gets `ENOSYS`.
- **Breaking:** the OpenWrt package is an `.apk` for OpenWrt 25.12 and later,
  built with the SDK's `apk`. `make-ipk.sh` and the `.ipk` are gone.
- A development build packages as `<tag>_git<timestamp>~<hash>`, a valid `apk`
  version.
- The OpenWrt selftest lanes build with the 25.12.6 SDKs and gcc 14.3.0.

0.31.0 (2026-11-07)
-------------------

### Removed

- **Breaking:** `CONFIG_WANTED_VFS_PIPE_AMBIENT` is gone: a wapp with no `pipe`
  grant sees an empty `/dev/pipe`, and opening a pipe gives `ENOENT`.

### Changed

- A `DEFCONFIG` build seeds the build dir's `.config` again when the
  defconfig's contents change, not only its name.

### Fixed

- A driver that fails to install reports its own error, such as `EBUSY` for a
  pin another `gpio` grant holds. A driver init that fails may set `errno`.
- The footprint report reads an RP2350 board as 32-bit; it printed both ABIs.

0.30.0 (2026-11-06)
-------------------

### Added

- The `pipe` grant lists the pipes a wapp reaches at `/dev/pipe`: `read=<name>`
  and `write=<name>` clauses in the `drivers[]` entry's `options`. Entries of
  one wapp merge.
- `CONFIG_WANTED_PIPE_GRANTS` sets how many distinct names one wapp's pipe
  grant lists (8).
- `CONFIG_WANTED_VFS_PIPE_AMBIENT` (on) lets a wapp with no pipe grant reach
  every pipe. Off, such a wapp sees an empty `/dev/pipe`.
- The `eof` option of a `pipe` console slot ends the stream when the wapp ends.
  Readers of `out` and `err` get end of stream after the buffered bytes. A
  peer's write to `in` returns `EPIPE`.
- The `eof=ok` option ends the stream only when the wapp exits with code 0.
  After a trap, a stop or a non-zero exit the stream stays open.
- The `pipes` node of `/dev/wanted/wapps/<name>/` grants and revokes pipe
  names of a running wapp. `CONFIG_WANTED_PIPE_RUNTIME_GRANTS` sets how many
  clauses a wapp holds (4).
- The `out` and `err` console slots of one wapp may name the same pipe.
- `PlatformReadyNew`, `PlatformReadyRaise`, `PlatformReadyStop` and
  `PlatformReadyWait` give each wapp a ready event that a stop also ends.
- `CONFIG_WANTED_WAMR_INTERP_FAST` builds the fast WAMR interpreter on every
  target. The classic interpreter stays the default.
- The `wbench` and `wlkload` wapps, `tools/wamr-mode-bench/`, and the
  `nuttx_poc` and `nuttx_poc_fast` defconfigs measure the two interpreters.

### Changed

- The bundled Sheriff is v0.17.0. It merges several `pipe` entries of one
  wapp, which v0.16.0 refused.
- A pipe read, a pipe write and a `poll_oneoff` over pipes sleep until a pipe
  changes or the wapp is stopped. The 5 s `EAGAIN` cap and the recheck are gone.
- A pipe name over 31 characters returns `ENAMETOOLONG` and a name with a
  character outside `[A-Za-z0-9._-]` returns `EINVAL`. The engine no longer
  truncates a name.
- A `pipe` console slot refuses an unknown option or a bad `name=` at launch.
- A wapp whose name holds a character outside `[A-Za-z0-9._-]` needs `name=`
  on a `pipe` console slot.
- A `pipe` console slot fails the launch with `ENOSPC` when the store is full.
- A `pipe` entry in `mounts[]` fails the launch.
- An ESP-IDF build sets the WAMR interpreter in sdkconfig from the board
  defconfig, and stops when sdkconfig names the other interpreter.

### Fixed

- The NuttX simulator builds the framebuffer driver when the engine
  configuration enables it.

0.29.2 (2026-10-28)
-------------------

### Removed

- The defconfigs `xiao_esp32s3-telegraph-sheriff` and
  `xiao_esp32s3-telegraph-sheriff-trace`, the bring-up config
  `configs/bringup-esp32s3-telegraph-sheriff.json`, and the board extras file
  `xiao_esp32s3-telegraph-sheriff_defconfig.cmake` in
  `platform/esp-idf/board-extras/`. A build with
  `DEFCONFIG=xiao_esp32s3-telegraph-sheriff` stops working.

### Documentation

- The platform guide places seeds from outside the repository in the
  `board.cmake` of a board directory.

0.29.1 (2026-10-27)
-------------------

### Added

- `/proc/wanted` reports `firmware_board` and `firmware_variant` where the
  build names its firmware, through `WANTED_FIRMWARE_BOARD` and
  `WANTED_FIRMWARE_VARIANT_FILE` in `board.cmake` or as CMake cache variables.

### Fixed

- An ESP-IDF build that embeds the engine's own supervisor image builds again;
  Ninja refused it with two rules for one file.
- `/proc/wapps` reports the version of a supervisor compiled into the firmware;
  it read empty.

0.29.0 (2026-10-27)
-------------------

### Added

- The launch-config field `privileged` lets one wapp read the privileged
  `/proc` entries (`wapps`, `memory`); they stay hidden from every other wapp.
- The compiled-in supervisor launch config and the shipped configs set
  `privileged` for the supervisor.
- An fb screen with refresh modes has a `refresh` node: `full`, `partial` or
  `fast`, read and written, with `refresh=<mode>` as a grant option.
- `flush full` refreshes the whole screen once in `full` mode; on a screen
  whose backing lacks `full` it returns `-EINVAL`.
- Each fb writer grant starts in `partial`, or the backing's first mode.
- The input driver reports absolute axes: `EV_ABS` with `ABS_X` and `ABS_Y`,
  and an `abs` type with `axis=<x|y>:<min>:<max>` words in `info`.
- `system.inputs` takes `abs` and an `axes` array; a device with `abs` needs
  `key`, and `axes` on a device without `abs` fails the config.
- On ESP-IDF, `WANTED_BOARD_SUPERVISOR_TAR` in a board's `board.cmake`
  embeds that board's supervisor image, by absolute or board-relative path.

### Removed

- **Breaking:** `system.privileged` is gone, and a config that sets it fails
  to parse. Set `privileged` in the supervisor's launch config instead.

### Changed

- A `privileged` value that is not a boolean refuses the launch config.
- A `supervisor.params` the engine refuses fails the engine config; the
  engine no longer boots the compiled-in supervisor launch config instead.
- An fb screen with refresh modes accepts `blank on` and `blank off` and
  changes nothing.

### Fixed

- A refused write to a wapp's `config` node leaves the wapp unconfigured.

### Build

- Bumped `wapps/sheriff` to v0.16.0, which maps `policy.privileged` to the
  launch config. `provisioning.version` and `wifi-mgr.version` read 0.16.0.

0.28.0 (2026-10-26)
-------------------

### Added

- `/dev/haptic` driver for vibration motors: `ctl` takes `play`, `pulse` and
  `stop`; `effects` and `busy` are readable, and alone under an observe grant.
- A haptic grant names a GPIO motor by pin; a board registers its own motors
  with `HapticDeviceRegister`. Built with `CONFIG_WANTED_VFS_HAPTIC`.
- `/dev/power` driver: the modes `active`, `standby`, `suspend`, `sleep` and
  `off`, entered by a `policy` ladder or by `ctl`, with `mode`, `event`, `wake`.
- A board safety notice powers the device off within 3 s, policy or not.
- `PowerClientRegister` adds a client suspended before the board's hook, in
  reverse registration order. Built with `CONFIG_WANTED_VFS_POWER`.
- On ESP-IDF, `suspend` is a light sleep and `sleep` a deep sleep; the ladder
  and the `ctl` alarm survive a deep sleep, and Wi-Fi returns on resume.
- On Linux, the power driver records the mode and the ladder; a sleep returns
  at once.

### Build

- Bumped `wapps/sheriff` to v0.15.1, which restarts a wapp from its desired
  image and config. `provisioning.version` and `wifi-mgr.version` read 0.15.1.

0.27.0 (2026-10-21)
-------------------

### Changed

- `largest_free` of a scattered store is the sum of its 32 longest free runs,
  the largest image one install can take there. On a contiguous store it stays
  the longest free run.

### Fixed

- On ESP-IDF, reading the descriptor of a running wapp's image no longer
  unmaps the flash the wapp runs from, and it reports the image available.
- On ESP-IDF, a wapp loads while another wapp maps one of its layers, and
  stopping either leaves the other's layer mapped.

### Build

- Bumped `wapps/sheriff` to v0.15.0, which reports the registry's free bytes
  and largest image. `provisioning.version` and `wifi-mgr.version` read 0.15.0.

0.26.0 (2026-10-21)
-------------------

### Added

- The ESP-IDF platform logs `serial: <hex>` on the console at every boot, when
  the platform has a serial.
- `/dev/wanted/reg/blobs` lists the blobs the registry holds, named by the
  SHA-256 of their bytes, and `blobs/<hex>` describes one.
- A write of a blob's digest in hex to `reg/images/<ref>#<n>.link` stages
  layer `n` as that blob without sending its bytes.
- An image may hold several layers. A write to `reg/images/<ref>#<n>` stages
  layer `n`, and the layer count written to `<ref>#layers` commits them.
- A staged layer is not listed or loaded before its commit.
- A commit may carry the image build time. The descriptor reports it as
  `created`, with `layers`, `installed`, `clock_set`, `mapped` and `available`.
- `/dev/wanted/reg/capacity` reports the size, free space and largest free
  extent of each registry store. `/proc/wanted` has a `reg_store` line for each.
- A registry store on raw flash keeps blobs in allocation units, and maps a
  blob as one range from units that are not adjacent.
- Images linked into the firmware are listed in place and take no registry
  space. An installed image of the same ref is used until it is removed.
- TarFS merges `.wh..wh..opq` opaque directories. A whiteout of a directory
  hides everything under it.
- TarFS counts the hard links, symbolic links, devices and fifos it does not
  serve, and logs the count once at load.
- The registry logs why it refuses a layer, a commit or a store start.

### Changed

- The registry is one tree: `reg/images` holds the image routes, `reg/blobs`
  the blobs and `reg/capacity` the stores. The flat paths `reg/<ref>` and
  `reg_capacity` are gone.
- `supervisor_abi` is 2. A supervisor built for 1 rolls back to the
  supervisor compiled into the firmware.
- A registry commit of a new ref fails with `-ENOSPC` once the registry holds
  50 entries.
- A registry install while another is open fails with `-EBUSY`.
- On ESP-IDF, the registry keeps images in whole 64 KiB pages of the `wapps`
  partition, as many as each needs. At first boot it adopts the slot images.
- The POSIX registry keeps one file for each blob, named by its digest, and one
  record for each entry. It converts the earlier layout at start.
- An old image whose `.meta` does not match its bytes is not converted. Both
  files are renamed with the suffix `.unverified`, and nothing is listed.
- A name with no version resolves to its newest install.
- `reg_slots` in `/proc/wanted` is always 0.

### Fixed

- An ESP-IDF build stages the default launch configuration at every build,
  not only when CMake configures. Every board directory mounts at `/board`,
  so a build after another board's kept the other board's configuration.
- On ESP-IDF, a flash write no longer corrupts a read of a mapped image when
  code runs from PSRAM.
- A stop ends a wapp blocked on a pipe or a pipe console at the next 1 ms
  poll. On ESP-IDF, and on Linux when the stop signal fell between two polls,
  the wait ran on to its 5 s cap.

### Build

- Bumped `wapps/sheriff` to v0.14.0, which takes `supervisor_abi` 2.
  `provisioning.version` and `wifi-mgr.version` read 0.14.0.

0.25.0 (2026-10-15)
-------------------

### Added

- The `fb` driver serves the formats `mono1` (1 bit per pixel) and `gray4`
  (4 bits), in `FbScreenRegister` and in `system.screens`. A row starts on a
  byte boundary, so `stride` is the row rounded up to whole bytes.
- A flush of a `mono1` or `gray4` screen is widened to whole bytes. A backing
  may also set `Widen` in `fb_backing_ops_t` to grow a flush to its panel's
  unit, such as a page of rows. `Flush` and `damage` get the widened rectangle.
- `docker/publish-images.sh -C <file>` names the `.config` that the
  `firmware.config` label hashes.
- `CONFIG_WANTED_VFS_LORA` adds `/dev/lora/<name>/{rx,tx,ctl,status}` for LoRa
  radios a board registers.
- A grant is `devices=<name>[,<name>...]`, with an optional `,tx` that allows
  transmit.
- The first open of `rx`, `tx` or `ctl` takes the radio; another wapp's open
  returns `-EBUSY` until the owner closes all three.
- `ctl` takes `set freq= sf= bw= [cr=] [sync=] [power=] [preamble=] [cad=]`,
  `start` and `stop`.
- `rx` reads 20-byte frame records followed by the payload.
- The frame queue holds `CONFIG_WANTED_LORA_QUEUE_LEN` frames and drops the
  oldest when full.
- A `tx` write sends one frame of 1 to 255 bytes and resumes receive after it.
- With `cad=1`, a `tx` write on a busy channel returns `-EBUSY`.
- A `tx` write on a channel outside the board's bands returns `-EPERM`;
  receive takes any channel the chip accepts.
- `power` is clamped to the band's limit.
- A duty-cycle account per band refuses a frame over its hourly share with
  `-EAGAIN`; `status` gives `tx_ready_ms`.
- `LoraDeviceRegister`, `LoraDevicePush` and `LoraTimeOnAirUs` serve board
  backings.
- `RtcChipPcf8563` drives the NXP PCF8563 for 2000 to 2099. A set century
  bit reads as an invalid time.
- `RtcChipPcfDetect` tells the PCF85063A from the PCF8563, which share I2C
  address 0x51.
- `loracheck` wapp: `status`, `rx` and `tx` commands drive `/dev/lora/main`
  from the launch arguments and print the results, to check a board's radio.
- `fbpattern` wapp: draws a test image of known bits on a `mono1` screen,
  flushes it, and can hold the panel blank for a time.
- `connect` on `/dev/wifi/ctl` accepts a quoted SSID: the text up to the next
  unescaped `"`, with `\"` and `\\` as escapes. An empty or unterminated SSID,
  or an unknown escape, returns `-EINVAL`.

### Fixed

- Without `-C`, `firmware.config` hashes a `.config` beside the `.bin` before
  `build/.config`.
- A write of more than 159 bytes to `/dev/wifi/ctl` returns `-EINVAL`. The
  driver cut it at 127 bytes.

### Build

- Bumped `wapps/sheriff` to v0.13.0. `provisioning.version` and
  `wifi-mgr.version` read 0.13.0.
- The unit-test and coverage CI builds enable `lora`.

0.24.0 (2026-10-07)
-------------------

### Added

- `CONFIG_WANTED_VFS_RTC` adds `/dev/rtc/<name>/{time,status,source}`, a wall
  clock as three text files.
- A grant is `devices=<name>`, with an optional `,set` that allows writes.
- `time` reads the Unix time in seconds. `status` reads `valid` or `invalid`.
- `source` reads `none` until a write, then the source that the write named.
- A write to `time` is `<seconds>` or `<seconds> <source>`. `<source>` is `rtc`,
  `sntp`, `server` or `manual`, and defaults to `manual`.
- A write sets `/proc/clock_quality`: 0 for `rtc`, 1 for `sntp`, 2 for `server`
  and `manual`.
- A valid `main` device sets the system clock at startup, with source `rtc`.
  Each write to its `time` sets the system clock.
- Without a board chip, `main` is a software device. On Linux and OpenWrt it
  follows the host clock.
- `RtcDeviceRegister` adds a board clock device to the engine-wide table.
- `RtcChipRegister` registers a clock chip on a register bus. `RtcChipPcf85063`
  drives the NXP PCF85063A.
- `PlatformClockSetTime` sets the wall clock. `PlatformClockIsHosted` tells
  whether an operating system keeps it.
- `CONFIG_WANTED_RTC_MAX_DEVICES` sets the clock device table size.
- The Telegraph Sheriff defconfigs enable `rtc`. The bring-up config grants it
  to Sheriff, with an `ntp` socket.

### Changed

- `/proc/clock_quality` reads `clock_quality:\t<n>\n`. A reader of the single
  byte it served must parse the line.

### Fixed

- The `/dev` table holds the five built-ins and `CONFIG_WANTED_MAX_DRIVERS_CNT`
  drivers. It held ten entries, and a `drivers[]` section failed at its sixth
  driver with `-ENOSPC`.

### Build

- Bumped `wapps/sheriff` to v0.12.0. `provisioning.version` and
  `wifi-mgr.version` read 0.12.0.
- The unit-test and coverage CI builds enable `rtc`.

0.23.0 (2026-10-06)
-------------------

### Added

- `CONFIG_WANTED_VFS_LED` adds `/dev/led/<name>/`, one subtree per granted LED.
- `brightness` sets the level at once and reads the level the LED shows.
- `ctl` takes `fade <level> <ms>`. A fade runs in hardware where the backing
  has one.
- A pin LED is `<name>:<address>:<mode>` in the grant, with `pwm` or `onoff`.
- A bare name in the grant selects a device the board registered.
- `activity=<led>:<input>` ties an LED to an input device.
- The `heartbeat` trigger beats an LED every 5 s from the engine loop.
- The `activity` trigger fades an LED to `idle_level` after `idle_ms` without
  an event on its input device, and back on the next event.
- An `idle_ms` of 0 turns the idle fade off.
- A grant with `observe` fails the launch.
- `LedDeviceRegister` adds a board LED to the engine-wide table.
- `InputDeviceFind` returns a registered input device by name.
- `PlatformLedOpen`, `Set`, `Fade`, `Get`, `HwFade`, `Max` and `Close` back a
  pin LED.
- ESP-IDF backs a `pwm` LED with an LEDC channel and hardware fades.
- ESP-IDF backs an `onoff` LED with a GPIO that a timer switches after a fade.
- Linux and the unit-test platform back an LED with state only.
- `CONFIG_WANTED_LED_MAX_DEVICES` sets the LED table size.

### Changed

- The Linux and ESP-IDF engine loops call `LedTick` about once a second.

### Build

- The unit-test and coverage CI builds enable `led`.

0.22.1 (2026-10-02)
-------------------

### Added

- `FbScreenPixels` returns a registered screen's pixels and row stride by
  name. A backing reads them in its `Flush`; they stay valid until
  `FbScreensReset`.

### Build

- `provisioning.version` and `wifi-mgr.version` read 0.11.2, the version of the
  `wapps/sheriff` pin.

0.22.0 (2026-09-30)
-------------------

### Added

- `CONFIG_WANTED_VFS_FB` adds `/dev/fb/<screen>/{info,data,ctl}`: a framebuffer
  in `rgb565` or `rgb888` with positional I/O, `flush` and `blank`.
- One wapp writes a screen. A grant naming several screens takes all or fails.
- `system.screens` declares the headless in-memory screens.
- `CONFIG_WANTED_VFS_FB_OBSERVE` adds the `observe` grant: a read-only `data`
  copy of the last flushed image and a `damage` node of flushed rectangles.
- `CONFIG_WANTED_VFS_INPUT` adds `/dev/input/<device>/{events,info}`: 8-byte
  little-endian records, one owner per device, 64 records queued.
- A full input queue is cleared and one `SYN_DROPPED` record is queued.
- `system.inputs` declares the virtual input devices: name, types and keymap.
- `CONFIG_WANTED_VFS_INPUT_INJECT` adds the `inject` grant, which writes event
  records into a device for its owner.
- `CONFIG_WANTED_FB_MAX_SCREENS`, `CONFIG_WANTED_FB_MAX_OBSERVERS`,
  `CONFIG_WANTED_FB_DAMAGE_QUEUE` and `CONFIG_WANTED_INPUT_MAX_DEVICES`.
- `random_check`, `fb_check` and `input_check` selftest phases. The last two
  are skipped on a build without the driver.

### Fixed

- `random_get` returns. It looped forever on every platform.
- `random_get` fails with an I/O error when the platform fill writes nothing.
- `PlatformGetRandom` returns the number of bytes written.
- Linux `random_get` reads `/dev/urandom`. It drew from a time-seeded generator.
- The ESP-IDF and NuttX random fills return the byte count.
- An `fb` observer that attaches after a flush reads the live screen. It read
  black until the next flush.

### Build

- Bumped `wapps/sheriff` to v0.11.2. The previous pin is not on the remote.
- The unit-test and coverage CI builds enable `fb`, its observers, `input` and
  `inject`.

0.21.0 (2026-09-29)
-------------------

### Added

- WASI `fd_pread` and `fd_pwrite`.
- `poll_oneoff` accepts `fd_read` and `fd_write` subscriptions with clocks, on
  pipes, sockets, the UART, the console and host files. A closed peer sets the
  hangup flag; a bad descriptor fires with its own error.
- WASI `fd_tell`, `fd_sync`, `fd_renumber`, `fd_filestat_set_size`,
  `fd_allocate`, `fd_advise`, `path_readlink` and `sched_yield`.
- `fcntl(F_SETFL)` changes `O_NONBLOCK` and `O_APPEND` on an open descriptor.
  The host console's stdio refuses the change with `ENOTSUP`.
- `path_link`, `path_symlink`, `fd_filestat_set_times` and
  `path_filestat_set_times` answer `EPERM`. `fd_fdstat_set_rights` and
  `proc_raise` answer `ENOTSUP`. Every WASI preview1 function is registered.
- Optional driver operations `Poll`, `Sync`, `Truncate` and `SetFlags`.
- `PlatformYield`, `PlatformNetPoll` and `PlatformFdReady` platform calls.
- ESP-IDF builds a board from an out-of-tree directory (`BOARD_DIR`): its
  defconfigs, sdkconfig fragment, flash and slot sizes, `BoardInit()` and
  `ExtraDriverTable()`.
- ESP-IDF board hooks `BoardHeartbeat()` and `BoardPowerOff()`.
- `rp2350_feather_sheriff_demo_defconfig` and `demo-rp2350-serial-wsh.json`.

### Changed

- `fd_datasync` flushes host files instead of returning success unchanged.
- `fd_fdstat_set_flags` applies its flags instead of ignoring them.
- `rp2350_feather_sheriff_defconfig` no longer sets
  `CONFIG_WANTED_IMAGE_SIGNING_KEYS`.

### Fixed

- `fd_fdstat_get` reports WASI fd flags; it reported the VFS's own bits.
- `ENOTSUP` reaches a wapp as `NOTSUP`; it arrived as `EINVAL`.

### Build

- Bumped `wapps/sheriff` to the commit after v0.11.1 that accepts the
  `platform` capability for a wapp.
- Bumped `nuttx-apps` to build `wasi-poll.c` and `ready.c`.
- Added `uv` to `.mise.toml`.

0.20.3 (2026-09-23)
-------------------

### Added

- `rp2350_feather_sheriff` defconfig: runs the supervisor on the Adafruit
  Feather RP2350 over the board's native USB-CDC serial link, with image
  signature verification enforced.
- RP2350 boot without a stored provisioning secret waits up to 30 s on the
  console for a base64 blob and stores it at `sheriff/provision`.

### Fixed

- `VFS_FD_PATH_LEN` increased from 64 to 128 bytes.

### Build

- Bumped the `nuttx` and `nuttx-apps` submodules.
- `check-commit-msg.py` now requires each commit body line to be a single
  `- ` bullet, 80 characters max.

0.20.2 (2026-09-22)
-------------------

### Fixed

- measure_sizes.sh script was broken
- CONFIG_RP23XX_OTA_MTD is set by default - fixes RP2350 ota

0.20.1 (2026-09-22)
-------------------

### Fixed

- The NuttX board's seed-wapps list no longer loses factory wapps when the
  Kconfig value has more than one entry.
- The RP2350 board no longer runs a native, pre-blob-format provisioning
  prompt; identity and Wi-Fi are entirely the seeded wapps' job.
- `bringup-rp2350-serial.json`'s platform mount source is relative, matching
  the wifi config's.
- The RP2350 and OpenWrt board configs grant a `log` mount, so EngineLog and
  WappLogs populate in State Reports.
- `wanted-config.h` regenerates on every build, not only when the NuttX
  submodule dependency step runs.
- A wapp's log read past one `read()` call now returns the rest of the
  buffered content instead of a permanent EOF.

### Build

- Bumped `wapps/sheriff` to v0.11.1.
- Added hk pre-commit and commit-msg checks.

0.20.0 (2026-09-19)
-------------------

### Added

- `WANTED_SEED_WAPPS` factory-seeds a Kconfig-listed set of wapps at boot.

### Changed

- ESP-IDF drops its pre-supervisor Wi-Fi join and blob prompt.
- The ESP-IDF AP passphrase meets WPA2-PSK's 8-character minimum.

### Fixed

- A supervisor reload merges the control-plane overlay on every launch.
- A platform mount's relative `src=` resolves against the volume root.
- A schemeless overlay socket address is prefixed with `tcp://`.
- `PlatformNetConnect` is bound by a 10s connect timeout.
- `/proc/net/<name>` now builds into the ESP-IDF engine component.
- RP2350 hardware uses its real flash mountpoint as the volume root.

### Build

- Added a script to derive AP credentials from a board's serial.
- Bumped `wapps/sheriff` and `third_party/nuttx-apps` submodules.


0.19.0 (2026-09-17)
-------------------

### Added

- `/proc/uptime` serves `uptime_ms`, milliseconds since the engine started.
- `/proc/wanted` reports `serial`, the unit's hardware serial number, on a
  platform with a source for one; the line is absent where none has.
- `PlatformSerialNumber()` sources it per platform: the SPI flash chip id on
  ESP-IDF, the OTP device id on RP2350, a device-tree or DMI serial on Linux.
- A supervisor reload merges a launch-config overlay — the socket addresses a
  provisioning blob carries — over the grants in effect, before any teardown.
- An address the launch config already names is kept, so a hand-pinned one
  outranks the overlay's; an overlay naming a field that is not an address is
  refused whole, leaving the running supervisor untouched.
- `PlatformReadSmallFile()` reads a whole small host file.
- `/dev/wifi/ctl` takes `ap_start`/`ap_stop`. ESP-IDF hosts an access point
  with credentials derived from the hardware serial; NuttX answers `-ENODEV`.
- The Wi-Fi driver retries a stored `connect` intent automatically, with a
  capped backoff, after an unsolicited disconnect.
- `/proc/net/<name>` reports one socket's own status: `connected`, `type`,
  and `local` once connected. A wapp can only ever see its own sockets.
- `WantedHmacSha256()`, an HMAC-SHA256 primitive.
- `pimoroni_pico2_plus_w_wsh`, a debug-shell board profile for the RP2350.
- Hardware stack checking is enabled on every RP2350 `wanted` profile.

### Changed

- `/dev/wifi` is now a directory: `status` (read) and `scan` (read) replace
  the single read/write node, and commands move to the write-only `ctl`.

- The OpenWRT service starts with no `manager` in UCI, rendering a config with
  no sockets, so an unenrolled router waits in maintenance mode for a blob
  instead of refusing to start. An address set in UCI still wins over the
  blob's.
- No shipped launch config names a `manager` or `registry` socket. A device
  receives both from its provisioning blob, through the overlay a supervisor
  writes and a reload merges. A config may still pin one by hand, and a pinned
  address outranks the blob's.
- `uptime_ms` is served by `/proc/uptime`. A reader of it on `/proc/wanted`
  finds no such line and must open the new node.

### Fixed

- A WASI wapp holding both a `mounts[]` and a `sockets[]` grant now sees the
  engine's own root preopen bound first, not shadowed by the mount.
- The Wi-Fi reconnect-monitor thread runs on a real stack, not the minimum;
  it overflowed on every board that reaches Wi-Fi bring-up.
- Oversized stack buffers and launch configs moved off the stack.

### Build

- Bumped `wapps/sheriff` to v0.10.0.

0.18.0 (2026-09-12)
-------------------

### Added

- Every registry backend stores a metadata record per image: stored size, the
  SHA-256 the install computed, layer count, signature, key id and seeded flag.
- `reg/<name>:<version>.sig` on the registry mount takes a 68-byte payload — a
  big-endian key id then the 64-byte signature — into that record.
- A registry image is verified on every load: its layers are hashed against the
  entry's record and the record's signature checked against a firmware keyring.
- `CONFIG_WANTED_IMAGE_SIGNING_KEYS` carries up to four `<id>:<64 hex>`
  Ed25519 public keys, selected by the key id a signature names.
- `CONFIG_WANTED_WAPP_IMAGE_VERIFY_ENFORCE` (default `n`) refuses an image that
  fails verification; `system.enforceImageVerify` raises it, none lowers it.
- `/proc/wanted` reports `image_verify` and `image_verify_floor`.
- A registry entry's descriptor carries `verify`: `signed`, `unsigned`, or
  `none` where the entry holds no metadata record.

### Changed

- `just image-verify` asserts every state the registry load check reports,
  refusing with enforcement on and reporting without it.
- `just image-verify-keyed` asserts that a correctly signed image loads and
  that bytes signed under another identity are refused.
- A metadata record is staged and renamed into place, and an install writes it
  before the image, so an interrupted install leaves no record rather than one.
- The NuttX board watchdog is kicked by a thread one priority step above the
  supervisor, so a reconcile that preempts the loop no longer resets the board.
- The ESP-IDF registry index record carries the shared metadata and a new
  magic; a record written by an earlier firmware does not list.

### Build

- Bumped `wapps/sheriff` to v0.9.0.

0.17.0 (2026-09-10)
-------------------

### Added

- `unix://<path>` (AF_UNIX) sockets on hosted platforms, behind
  `CONFIG_WANTED_VFS_SOCKET_UNIX`.

### Changed

- A console pipe short-writes and then holds a blocking writer on a full ring,
  returning `EAGAIN` at the poll cap. `O_NONBLOCK` returns `EAGAIN` at once.
- A console pipe reports no end-of-stream while its writer is detached; a
  reader gets `EAGAIN` until a writer attaches again.
- A versionless `supervisor.imagePath` runs whichever of the installed and
  firmware-carried supervisors is newer; `supervisor.keepInstalled` holds the
  installed one.
- OpenWRT takes device identity from `/srv/wanted/sheriff/provision`.
  `device_id` and `marshal_key` are gone from `/etc/config/wanted`.
- The OpenWRT runtime dependency is `libopenssl3`.
- An OpenWRT `.ipk` carries the version `git describe` reports.
- Firmware images publish under `<registry>/wanted-engine`, tagged
  `<release>-<board>[-<variant>]`.
- An untagged tree publishes a firmware image under the version embedded in
  the `.bin`.
- A launch-config grant that fails to install is named in the logged error.
- `distclean` removes `build-*` directories.
- `make selftest-openwrt-qemu <sdk> <report>` forwards both arguments.
- Bumped `wapps/sheriff` to v0.8.0.

### Fixed

- An Ed25519 public key at a small-order point is refused.
- `fd_read` and `fd_write` report the bytes already moved when a later iovec
  fails, so a retrying guest cannot duplicate or lose them.
- A named socket grant resolves through the socket driver again.
- `PlatformNetListen` removes an AF_UNIX bind path only when no process
  answers on it.
- The Linux registry backend wrote past the caller's array once the registry
  held more entries than the array.
- Every CMake platform stamps the supervisor version its build carries, which
  a versionless `supervisor.imagePath` needs to compare.
- An ESP-IDF build reconfigures when the supervisor image or its `app.version`
  changes.
- A pre-release tag such as `v0.17.0-rc1` publishes and verifies a firmware
  image.
- The OpenWRT service logs a leftover `device_id`/`marshal_key` and a missing
  provisioning blob.
- Cross builds link OpenSSL statically.
- `platform/linux/api/ota.c` compiles only with `CONFIG_WANTED_VFS_OTA` set.

0.16.0 (2026-09-04)
-------------------

### Added

- RP2350 boards report and act on an A/B slot pair from the BootROM's own
  partition table: stage an image, confirm it once the supervisor reaches
  `RUNNING`, or auto-revert on a boot that never confirms.
- A staged RP2350 image runs provisionally until confirmed; the board
  watchdog is armed and kicked each run-loop iteration, and disarmed before
  an orderly reboot or poweroff.
- `/proc/wanted` and `/dev/ota` report the running image's digest, boot
  attempt count, the staged image's pending digest, and the slot an image
  last failed to confirm from.
- A staging failure names the step and the code that refused it, instead of
  reporting only an outcome class.
- The RP2350 partition table is signed alongside the image; a signed image
  behind an unsigned table is refused once the secure-boot fuse is set.
- A bench RP2350 or ESP32-S3 board with no stored enrolment secret prompts
  for a provisioning blob over the console at bring-up and writes it where
  Sheriff looks.
- RP2350 Wi-Fi credentials persist on the state volume once associated; a
  board reconnects from them and prompts only when none are held.
- `utils/rp2350-package-ota.sh` produces a bare OTA app image
  (`dist/nuttx/<board>-ota.bin`) via `objcopy`, wired into
  `make build DEFCONFIG=<rp2350 board>`.
- The Pimoroni Pico 2 Plus W board config compiles in listening sockets.

### Changed

- Bumped `wapps/sheriff` to v0.7.0.
- The state-key env var is `SHERIFF_STATE_KEY_<id>`; the four launch
  configs still setting the old `SHERIFF_MARSHAL_KEY_<id>` name are updated.

### Fixed

- A registry image install landed relative to the working directory rather
  than the platform's registry mount, failing with `ENOENT` on a board.
- An ESP-IDF registry ref's filename was too short to hold a 71-character
  OCI digest; existing devices keep the old limit until reformatted.
- An RP2350 board no longer blocks boot waiting on the USB console.
- RP2350 Wi-Fi association is retried before giving up.
- A seeded wapp is named by the version it was actually built with.
- The RP2350 supervisor board config grants the `ota` driver Sheriff needs
  to judge a firmware update against the real boot state.

0.15.2 (2026-08-31)
-------------------

### Fixed

- `VfsMkdir`, `VfsRmdir`, and `VfsRename` now resolve the path and dispatch
  on the resolved mount, matching `VfsOpenAt` and `VfsUnlink`.

0.15.1 (2026-08-30)
-------------------

### Fixed

- VfsUnlink now resolves `path` and dispatches on the resolved mount. Fixed
  registry unlink issue.

### Changed

- Bumped sheriff version to v0.6.1

0.15.0 (2026-08-29)
-------------------

### Added

- `docker/publish-images.sh firmware -b BOARD -i BIN` publishes a built board
  binary, labelled with its version, digest, size and config hash.
- `-c VARIANT` tags that image `<release>-<variant>`, so two builds of one
  release that differ only in `.config` publish as two images.
- `wapps/sheriff` submodule bumped to v0.6.0: the flasher unwraps a gzipped or
  plain tar around a firmware image, and identifies it by tag, not release.
- Every captured log line opens with `[+<ms>] `, the milliseconds since the
  engine started. A newline closes a line, not the write that carried it.
- `/proc/wanted` reports `uptime_ms`, the counter those stamps count from.
- `/proc/wanted` reports `max_layers`, `max_args` and `max_envs`: the
  per-wapp ceilings a launch config is checked against.
- `CONFIG_WANTED_MAX_LAYERS` sets the filesystem layers a wapp image may
  stack, default 4, range 1-16.
- `configs/example_config_wsh.json` mounts the per-wapp logs at `/logs`, so
  the debug shell can read a wapp's captured output.

### Fixed

- `/proc/memory`'s `wasm_pages_free` counts each free wapp slot's per-wapp
  ceiling, not only loaded wapps' headroom, which read zero on every device.
- A `start` that fails to load or launch keeps the name's `create`
  reservation, so a retry no longer needs a fresh `create` first.

0.14.1 (2026-08-24)
-------------------

### Added

- An ESP-IDF build with A/B slots emits `dist/esp-idf/wanted-<chip>-ota.bin`,
  the app image an OTA slot takes, beside the merged flash image.

### Fixed

- A staged ESP-IDF image is reverted after 45 s without a confirm even where
  the bootloader grants it no probation.
- `/dev/ota`'s `rollback` reverts to the other slot on such a bootloader
  rather than returning with the boot partition unchanged.
- A registry record on ESP-IDF names the slot stride it was written under, and
  one naming another stride reads as absent.
- Changing `WANTED_MAX_WAPPS` or `WANTED_MAX_WAPP_IMAGE_KB` re-seeds the
  registry instead of reading an old image at the wrong offset.

0.14.0 (2026-08-24)
-------------------

### Changed

- A read of a socket opened with `O_NONBLOCK` answers `-EAGAIN` rather than
  waiting, as the pipe and serial drivers already do.
- `PlatformNetWaitReadable` takes a timeout: negative waits, 0 only tests.
- The Telegraph board holds sixteen named pipes, and its registry image slot
  is 192 KiB over sixteen refs rather than 256 KiB over twelve.

### Fixed

- A sleep shorter than one tick of the scheduler waits a whole tick on
  ESP-IDF, where `usleep` below a tick spins on the CPU instead of blocking.
- The blocking-read cap of a named pipe is a deadline of 5 s, not 5000 passes
  of a 1 ms sleep.

### Removed

- The boot selftests of the ESP-IDF entry point, and the concurrent-install
  thread that wrote the registry forty times after every boot.
- The platform name and the memory figures stay as a bring-up log line.

0.13.0 (2026-08-17)
-------------------

### Added

- `/dev/ota` reports `pending_digest`: the staged image's build-time digest,
  compared against `/proc/wanted`'s `digest` once it boots. Absent while
  nothing is staged.
- An ESP-IDF boot-time Wi-Fi join (`CONFIG_WANTED_ESP_IDF_WIFI_BOOT_JOIN`)
  brings the radio up before the supervisor starts, from `/data/wifi.conf`
  or a console prompt; credentials stay in RAM.
- An ESP32-S3 board configuration running Sheriff: `OTA_PROFILE=s3-sheriff`,
  the `s3-wapps` A/B layout with the production supervisor and the
  boot-time join.
- The supervisor image may come from the wapp registry: `imagePath` of the
  form `registry:<name>[:<version>]` resolves like a launch config's `image`.
- A `gpio` grant entry takes `init=0|1`, the level an output holds from the
  moment the grant opens it. Default `0`; invalid on an input.
- ESP32-S3 A/B app slots are 1792 KiB, up from 1600, taken from `persist`. A
  slot size must be a multiple of 64 KiB.
- `CONFIG_WANTED_MAX_WAPP_IMAGE_KB` bounds one registry image, default 160 KiB.
  The Telegraph profiles take 256 KiB over 12 slots.
- A board profile can seed wapps built outside this repository:
  `WANTED_EXTRA_SEEDS` takes `<ref>=<path to .wasm>` entries.
- An ESP32-S3 board configuration for the Telegraph display:
  `OTA_PROFILE=s3-telegraph-sheriff`, `uart` built in, Sheriff as
  supervisor, wapps from the registry, a boot-time network join.
- The registry refuses to remove an image the firmware seeded (`-EPERM`); a
  supervisor may sweep everything else without knowing which images the
  board provides.
- The engine's own error channel is readable: `LOG_ERROR` output is captured
  under `.engine`, served by the log mount. A `mounts[]` grant of
  `name=.engine` gives that log and nothing else.
- The log store gains a reserved slot for `.engine` so wapp churn cannot
  evict it.
- A wake descriptor a blocking wait can watch, raised by a stop to end a
  wait parked in a host call. Backed by eventfd on ESP-IDF, a pipe on the
  test platform.
- The `socket`, `uart` and pipe drivers watch it: a blocked accept,
  connect, read or write ends on a stop. UART's transmit drain before a
  rate change is capped at 1 s.
- The engine's log survives a reset: mirrored into RTC memory on ESP-IDF
  (nothing on a host), served as `.engine.prev`. Sized by
  `WANTED_LOG_PERSIST_CAP`; lost on power loss.
- `/proc/wanted` and the log carry the reset reason (power-on, watchdog,
  panic, commanded reboot), read from `PlatformResetReason`.

### Changed

- `CONFIG_ESP_TASK_WDT_PANIC` is on: a wedged task now resets the board
  instead of only printing.
- The ESP-IDF firmware seed list drops `looper`, `devcheck` and `blink`;
  only `wifi-connect` and the firmware installer stay seeded on every
  board.

### Fixed

- `ENOTEMPTY`, `ELOOP`, `EOVERFLOW` and `ENOLCK` reached a wapp as `EINVAL`,
  having no WASI mapping. A non-empty directory delete reported a bad
  argument instead.
- A wapp start took the first slot holding a finished wapp, erasing its
  record. A finished job was then indistinguishable from one that never
  ran. Only an empty slot is free now.
- A directory read past its buffer's capacity reported the whole buffer
  filled, skipping the entry that did not fit and spinning a walker past
  ~10 entries. Every VFS driver carried the same code.
- The registry driver kept one set of state for every open descriptor, so a
  second opener disturbed an install and one close answered for another's writes.
- An ESP-IDF registry install could take a slot a loaded wapp still runs from,
  erasing flash under it. A mapped slot is never allocated or overwritten.
- A registry install whose start failed answered `-EBADF` on every later write,
  hiding the error that stopped it. A full registry read as a bad descriptor.
- `/dev/wanted/reg/<ref>` and `unlink` answered `-ENOENT` for an image the
  registry holds unless the root had been opened first.
- A registry lookup matched a name by prefix, so `app` answered for `app-v2`.
  Both halves of a ref are compared in full.
- ESP-IDF firmware reported `version: unknown` at `/proc/wanted`: nothing
  defined it. A checkout with no reachable tag now fails the build.
- The ESP-IDF build compiled the `gpio`, `uart` and `ota` drivers
  unconditionally, so deselecting any of them broke the build.
- A build with `CONFIG_WANTED_VFS_UART=y` failed on ESP-IDF: `driver/uart.h`
  was off the include path. Component requirements are now listed
  unconditionally.
- A VFS driver's unassigned vtable slot held heap garbage rather than
  `NULL`; a caller's `NULL` check passed on it and called garbage as a
  function.

0.12.0 (2026-08-05)
-------------------

### Added

- Classic ESP32 (Waveshare ESP32 One, quad PSRAM, 4 MB flash) support under ESP-IDF, alongside the ESP32-S3. `make esp32` builds it. Single factory app slot, no A/B OTA.
- `/dev/ota` takes an `abort` command, which discards a streaming image write and releases the session. A write that begins and never commits holds the slot until the board reboots.
- The firmware flasher wapp is factory-seeded into the registry as `flasher:<supervisor version>`, so it is present before any network is up. It installs an engine firmware image and exits.
- `/proc/wanted` reports a `digest` line: the running image's build-time digest, 64 lowercase hex characters. It names the exact bytes that booted, which a `version` string alone does not. ESP-IDF stamps one.
- `/proc/wanted` reports a `supervisor_abi` line: the version of the contract between the engine and a supervisor wapp. A supervisor reads it first and writes `rollback-supervisor` when it cannot support the value.
- `/dev/wanted/ctl` takes `rollback-supervisor`, which pins the compiled-in supervisor image and reloads it. `-EALREADY` when that image is what already runs.
- A wapp can serve a socket: a `sockets[]` entry with `"role": "listen"` binds its address. `tcp` accepts each connection onto an fd of its own; `udp` reads a datagram and answers its sender.
- Socket listeners are built in with `CONFIG_WANTED_VFS_SOCKET_LISTEN` (on for OpenWRT), and `backlog`/`max_conns` bound them. A secure transport cannot listen: TLS server credentials have no source.
- The `gpio` driver addresses any pin the launch config grants it, at `/dev/gpio/<name>/{value,direction}`. A pin is addressed by name, so one wapp image runs on boards with different wiring.
- Direction, pull and drive are fixed by the `gpio` grant, and `direction` is read-only. `readdir` lists exactly the granted pins; an ungranted one is unreachable.
- A `uart` driver: a serial port at `/dev/uart/<port>/`, with a `data` byte stream plus writable `baud` and `format` nodes, because one link can carry both a bootloader sync and a framed channel.
- A blocking `uart` `data` read returns on a byte or on `-EINTR`, with no wall-clock cap; `O_NONBLOCK` is how a wapp bounds a wait. One wapp holds a port exclusively. Built in with `CONFIG_WANTED_VFS_UART`.
- Linux stages an A/B firmware update for real: `/dev/ota` writes the inactive slot under `CONFIG_WANTED_OTA_SLOT_ROOT` (default `/boot`) and arms a trial boot at commit.
- `/proc/memory` reports a `wasm_pages_free` line: the sum, across every loaded wapp, of the WASM linear-memory headroom left before its own page ceiling.

### Removed

- The NuttX build path for the classic ESP32: `docker/Containerfile.esp32` and `configs/esp32-nuttx_defconfig`.

### Changed

- `ota` is a core driver behind `CONFIG_WANTED_VFS_OTA`, so a launch config granting it off ESP-IDF no longer fails with `-ENODEV`. Deselect it on a target with no A/B mechanism, as the OpenWRT defconfig does.
- `gpio` is a core driver, and only the line behind it stays per-platform (`PlatformGpio*`). **Breaking change to the `gpio` ABI:** a wapp opens `/dev/gpio/<name>/value`, and the single `/dev/gpio` node is gone.
- A missing, malformed or empty `gpio` `pins=` clause fails the launch. Every launch config granting `gpio` must carry one; the `blink` sample is migrated.
- A factory-seed image is written only when its registry ref is absent, so an image installed over a seeded ref survives the next boot.
- A staged supervisor image that starts and exits at once counts toward the rollback ceiling. An image can load, find it cannot work with the engine, and leave cleanly, which no launch check sees.

### Fixed

- A supervisor image that fails to load no longer leaves the engine holding freed layer memory: a failed reload presented a freed pointer as a valid image and the next start crashed the engine.
- PSRAM allocations are 8-byte aligned (`heap_caps_aligned_alloc`).
- The classic ESP32's UART console installs a blocking driver.

0.11.0 (2026-07-22)
-------------------

### Changed

- Build configuration moved to a Kconfig tree at the repo root (vendored kconfiglib in `tools/`); `.config` is per-build-dir, every limit is a bounded `CONFIG_WANTED_*` symbol, and `src/include/wanted-config.h` is gone.
- `cmake/profiles/*.cmake` replaced by `configs/*_defconfig` covering boards and capacity envelopes; the CMake-syntax-to-`-D` scrapers are gone.
- VFS drivers are Kconfig-selectable; deselecting drops source, factory row, declaration, and vendored deps (c9 for `9p`, uzlib for `inflate`). A minimal selection removes ~31% of engine `.text`.
- Supervisor variant (sheriff / wsh / selftest) is a Kconfig choice.
- Build target (linux / nuttx / esp-idf / openwrt) is a Kconfig choice; `just build` builds it and the per-target recipes are gone.
- Default launch config is a Kconfig choice (`WANTED_DEFAULT_CONFIG`), shipped per target as a file, an OpenWrt conffile, or a compiled-in blob, and parsed at build time.
- Debug traces, coverage, static-CLI linking, secure sockets (TLS), and the OpenWrt SDK (generic arch or a custom URL) are Kconfig options too.

### Added

- Every target stages a ready artifact under `dist/<target>/`.
- OpenWrt: deployment settings (endpoints, device identity, cadence) in UCI (`/etc/config/wanted`); the service stays down until a control-plane endpoint and Marshal key are set.
- Supervisor live update: `reload-supervisor` on the root `ctl` swaps the image at the next supervisor exit; child wapps keep running (staging is atomic-rename). A repeatedly failing staged image rolls back to the compiled-in one.
- 9P `unix://<socket-path>`: reach an on-box server over a filesystem socket.
- Out-of-tree drivers via `ExtraDriverTable()` / `WANTED_EXTRA_DRIVERS_DIR`, searched after the core tables so they cannot shadow a core name.
- `make <recipe> <arg>` forwards the argument to the `just` recipe; `just sizes current` prices the configured build for its ABI.
- Sheriff v0.3.2: env-only identity, one env var per Marshal key, configurable reconcile cadence.

### Fixed

- OpenWrt packaging builds the build dir's `.config` (supervisor variant included) instead of re-seeding a defconfig and hardcoding wsh.
- ESP-IDF embeds the configured supervisor, not a hardcoded wsh, and packages the factory-seed images and launch-config blob at configure time.
- ESP-IDF target builds again (`cfmakeraw` → POSIX termios, generated header on the component include path) and reports storage from the mounted littlefs, not spiffs.
- wasi-sdk 33 compatibility: `call_indirect` table index padded.
- Linux wapp stop is cooperative (WAMR terminate flag + `SIGUSR2`); a never-yielding wapp no longer crashes the engine on aarch64.
- `PlatformClockNanoSleep` propagates `EINTR`; 9P `Stat` copies the parsed stat out of the dead response frame.

### Build

- WAMR thread manager enabled (the interpreter's terminate check compiles in only with it; ~14 KB text).

### Testing

- `selftest-qemu`: cross-built engine under qemu user-mode (aarch64, mipsel), catching architecture-specific faults without hardware.
- `live-update`: asserts child-wapp continuity, armed-only adoption, and rollback.
- 9P against a live 9P2000 server over a local socket (walk/open/stat/read/write).
- `test-extra-drivers`: an out-of-tree driver resolves and cannot shadow a core name.

0.10.0 (2026-07-20)
-------------------

### Added

- Persistent-store free space reported at `/proc/memory` (`store_free`/`store_total`).
- Config and launch faults surfaced in production builds (always-on error log; mount, socket, image-load, trap, dropped args/envs).
- WASI `path_remove_directory` implemented (`VfsRmdir` + driver `Rmdir` slot).
- Engine prefers an overlay-staged supervisor image, falling back to the built-in.
- Sheriff v0.3.1.

### Fixed

- Launch-config env buffer sized for full key+value material (provisioning values were silently dropped).
- Stored registry images named with `REGISTRY_VERSION_SEPARATOR` (writer used raw `<name>:<ver>`; registry-installed images could not be started).
- Per-wapp linear-memory cap clamped to the module's declared max.

### Build

- OpenWRT cross-build: musl toolchain, OpenSSL linking (TLS + Ed25519), `.ipk` packaging with procd service, `openwrt-package` recipe, SDK-prerequisite image.
- Linux platform builds against musl (`<limits.h>`, `mallinfo2` gated).
- `PROFILE` resolution and `CMAKE_EXTRA_ARGS` quoting fixed in the build container.
- Sheriff build moved to a host `make` target (needs the Zig `wapp-sdk` image).

0.9.0 (2026-07-17)
------------------

### Added

- ESP-IDF platform port (ESP32-S3): native `app_main`, flash-backed LittleFS registry, octal PSRAM, A/B OTA, mbedTLS sockets (unauthenticated), `wifi` driver.
- NuttX on RP2350: flash-MTD LittleFS registry, 8 MB PSRAM heap, `PlatformEd25519Verify` (vendored `orlp/ed25519`); `wsh` and `sheriff` board configs.
- RP2350 Wi-Fi (CYW43439): `wifi` driver; `:sheriff` joins Wi-Fi before the manager loop (SSID/passphrase read interactively, never baked in).
- `serial://` socket scheme: drive a UART/USB-CDC as a byte stream; Sheriff↔Deputy reconcile loop verified over USB-CDC on RP2350.
- TLS sockets on the NuttX sim: `tcps://` over raw-mbedTLS on a host-backed usrsock netstack (CI-testable, unauthenticated).
- Internal & API docs: header doc comments, `src/`/`platform/` READMEs, error-code reference, troubleshooting guide, architecture diagrams.
- `sha256` driver (`/dev/sha256`): streaming digest, 64-hex-char read; two streams per wapp; `PlatformSha256*` seam (ESP32-S3 uses SHA hardware).
- `ed25519` driver (`/dev/ed25519`): signature verification (pubkey + sig + message → `ok`/`fail`); `PlatformEd25519Verify` seam (`-ENOSYS` without a crypto backend).
- `inflate` driver (`/dev/inflate`): streaming gzip decompression (4-byte LE size prefix); 32 KiB DEFLATE window in engine memory; vendors uzlib 2.9.5.
- `ota` driver (`/dev/ota`): A/B firmware update — control/status node + write-only `/dev/ota/slot`; `PlatformOta*` seam (ESP-IDF only, `-ENODEV` elsewhere).
- `wifi` driver (ESP-IDF): `/dev/wifi` station control — `scan`/`connect`/`disconnect`; `esp_wifi` on ESP-IDF, NuttX WAPI on RP2350.
- `psram-s3` capacity profile: ESP32-S3 + octal PSRAM, `MAX_WAPPS=20`, 64 KiB stack, 16 memory pages.
- Sheriff built from source (`wapps/sheriff` submodule, Zig); `make -C wasm/supervisor sheriff`.
- `wifi-connect` boot-time helper supervisor; `make -C wasm/supervisor wifi-connect`.
- `devcheck` wapp + `test/devcheck.sh`: end-to-end round-trip of `sha256`/`ed2551919`/`inflate` offload devices.
- `configs/sheriff-deputy.json`: plain-TCP Sheriff config for the local Deputy demo.
- RP2350 RISC-V (Hazard3) NuttX cross-build image (`docker/Containerfile.rp2350-riscv`).
- RP2350 secure boot validation: `picotool seal --sign` (`make rp2350-sign`); `SECURE_BOOT_ENABLE` OTP fuse never burned.
- `make rp2350-flash-swd` / `rp2350-reset`: SWD flash/reset via a Raspberry Pi Debug Probe.
- New platform seams: `PlatformSha256*`, `PlatformEd25519Verify`, `PlatformOta*`, `PlatformExtramEarlyInit`.
- Per-preopen WASI rights: `fd_fdstat_get` advertises capabilities; over-grant `path_open` refused with `ENOTCAPABLE`.

### Fixed

- `convertVfsFlags`: explicit read-only host access mode (was relying on `O_RDONLY == 0`), fixing `EACCES` on NuttX reads through WASI preopens.
- `serial://` sockets: raw mode + RX flush on open, fixing a USB-CDC framing desync.
- Registry install-by-ref: namespace separator `:` (was `@`); image ref parses `<name>:<tag>` (was `@`); filenames still `@`.
- NuttX `PlatformWappStart`: `pthread_create` failure surfaced instead of proceeding on an invalid handle.
- ESP-IDF `psram-s3`: WAMR host-managed heap disabled (fragmented octal PSRAM).
- ESP-IDF `esp_partition_mmap`: proxied through an internal-stack helper thread.

0.8.0 (2026-06-29)
------------------

### Added

- `gpio` driver: `/dev/gpio`, a text level node — `write "1"/"0"` drives the pin, `read` returns the level. NuttX only (`-ENODEV` elsewhere).
- `blink` sample wapp: toggles `/dev/gpio` at 1 Hz.
- `/proc/wapps/<name>/` observability namespace: read-only `state`, `image`, `version`, `id`, `exit_code`, `memory`; reachable without the control mount. `memory` reports per-wapp WASM linear-memory accounting.
- `log` mount: read-only view of per-wapp captured logs, bound via `mounts[]`; `name=<wapp>` scopes it. Grantable independently of `/dev/wanted`.
- `observer` sample wapp: enumerates `/proc/wapps`, tails logs, confirms the control plane is unreachable without `wanted`.
- `pipe` console backing: a stdio slot backed by a named pipe a peer reads at `/dev/pipe/<wapp>.<slot>`; `out`/`err` lossy, `in` reads a peer's writes.
- Registry descriptors report each image's declared linear-memory profile (`init_pages`, `max_pages`, `can_grow`, `over_cap`), parsed from the wasm `(memory)` section without loading.

### Changed

- Per-wapp control namespace reduced to `ctl`, `state`, `config`; observability reads move to `/proc/wapps/<name>/` and logs to the `log` mount.
- NuttX built-in default config runs the supervisor privileged (`system.privileged: true`).
- Launch-config slot tables heap-allocated on first use (was static `.bss`).
- Driver resolution split into core + per-platform tables; an unimplemented driver fails with `-ENODEV` (was a no-op). Driver name matching is now exact (was prefix).
- `/proc/wanted` now reports `wasm_max_pages`, `log_slots`, `wasm_worker_stack`, `max_drivers`, `max_options`, `drivers`.
- Worker threads created with an explicit native C stack (`WASM_WORKER_STACK_SIZE`) on every platform.

### Build

- Centralized resource limits into `src/include/wanted-config.h` (cmake/`-D` overridable).
- Added resource-limit profiles (`tiny`, `constrained`, `small`, `big`) under `cmake/profiles/`.
- Made `MAX_DRIVERS_CNT`/`MAX_OPTIONS_SIZE` profile-tunable footprint knobs.
- Added `WASM_WORKER_STACK_SIZE` and `WASM_MAX_MEMORY_PAGES` knobs.
- Added `make sizes` (footprint/struct sizes) and `make memcap`.

### ESP32 (NuttX, Xtensa)

- Engine runs on the classic ESP32 (ESP32-WROVER) via the NuttX port — the first hardware bring-up of that port. Xtensa cross-build image (`docker/Containerfile.esp32`) and `esp32-build`/flash recipes.
- Supervisor boots from a firmware-bundled read-only ROMFS with a first-boot factory seed; installed wapps persist on a writable registry.
- In-RAM image cache preloaded at boot serves wapp launches RAM-to-RAM, so a flash read never corrupts live PSRAM (classic-ESP32 flash/PSRAM cache coexistence bug) — enables concurrent wapps.
- PSRAM external-RAM heap backs the image cache and WAMR runtime, freeing scarce internal RAM.
- Writable wapp registry on an SD card (FAT over SPI), whose reads don't disable the flash/PSRAM cache.
- `wifi` VFS driver + `wifi-connect` sample: `wlan0` scans, WPA2-associates, and reports its DHCP lease over a text node.

0.7.1 (2026-06-16)
------------------

### Fixes

- 9P driver: off-by-one fd bounds check allowed an out-of-bounds slot at `fd == MAX_OPENED_FILES`.
- VFS readdir: initialise the dirent so an empty listing returns a valid cookie, not garbage (9P, virtual, registry, Linux, NuttX).
- Linux registry: check `fstatat` (was reporting garbage entry size on failure); replace a stack VLA with a fixed-size scan buffer.
- Launch config: bound string copies of JSON values into fixed-size fields (was unbounded `strcpy`).
- CLI: guard config-file size (avoid `malloc(0)`) and free the config buffer.
- Linux RNG: `PlatformRandom` uses seed-consistent `random()` (was unseeded `rand()`).
- wapp start: reject launch when the slot table is full instead of indexing past it.

### Build

- Re-homed to `gitlab.com/mekops/wanted/wanted-engine` (clone URL, CI/devcontainer image, badges).
- Renamed the wapp SDK image `wasm-sdk` → `wapp-sdk`.
- Pinned the WAMR classic interpreter explicitly (`WAMR_BUILD_FAST_INTERP=0`).

0.7.0 (2026-06-15)
------------------

### Launch config — `volume` mounts

- Engine-managed persistent store: the wapp names a volume, the engine owns the host path. `options`: `name=` (default `default`), `ro`/`rw`, `shared`.
- Private volumes are namespaced per wapp; shared volumes share a global namespace; the two never alias. `ro` enforced with `-EROFS`.
- Created on first use; persists across restarts, reboots, and `delete`. No locking or quotas.
- Invalid name (`/`, `.`, `..`) or unknown option rejected at install.
- New `PlatformVolumeRoot` primitive.

### Launch config — `platform` bind mounts

- `options`: `src=<hostpath>` (default: the mount `path`), `ro`/`rw`.
- `ro` enforced in the engine (writes/mkdir/rename → `-EROFS`); a `ro` mount's host dir must already exist.
- Malformed options rejected at install.
- Path resolution confined to the host dir via `openat2(RESOLVE_BENEATH)` (Linux ≥ 5.6; fails closed otherwise).

### Launch config — drivers / mounts / sockets split

- Flat `drivers[]` split into `drivers[]` (`/dev/<name>`), `mounts[]` (absolute path), `sockets[]` (`/net/<name>`); per-section install validation.
- `/dev/stdin|stdout|stderr` alias the wapp's console streams (fd 0/1/2).
- `preopens[]` removed; a host directory is a `platform` `mounts[]` entry.
- VFS router supports a single-driver mount at any absolute path.
- Socket and 9P addresses use `<scheme>://<host>:<port>` (`tcp`/`udp`/`tcps`/`udps`); `bus` transport removed.
- Config-exposed `virt` driver removed (the primitive stays internal).

### Images — manifest removed

- `manifest.json` gone; image identity (name + version) comes from the registry filename. `requirements[]` dropped.
- Instance identity decoupled from image: `create <name>` reserves; the image is resolved at start (`start` arg → config `image` → instance name). One image runs as N instances; recorded at `wapps/<name>/image`.
- Install by ref: the stored file is named by the write path; reading a registry entry returns a `{name,version,size}` descriptor.
- Supervisor TARs and sample wapps ship `app.wasm` only.

### Control plane — env/argv, lifecycle, exit codes, slot release

- Wapps get env/argv via WASI (`args[]`, `envs[]`); `environ_sizes_get`/`environ_get` implemented.
- Explicit lifecycle: `create <name>` → write `config` → bare `start`. An unknown name returns `-ENOENT`; the root `ctl` no longer launches.
- `delete <name>` frees a reservation or terminal slot (new `PlatformWappRelease`); a `running`/`starting` wapp returns `-EBUSY`.
- `wapps/<name>/exit_code` exposes the WASI exit code (valid only when `exited`); a trap resolves to `failure`.
- `wsh`: added `create`, `delete`, `set_config`.

### Engine — `/proc/wanted`

- Read-only node exposing platform, version, and compile-time resource ceilings as `key:\tvalue` lines.
- New `PlatformName()` accessor; `version` is the git SemVer baked in via `WANTED_VERSION`.

### Engine — default console backing

- Unset `console.in`/`out`/`err` default to `null`/`log`/`log`, so a wapp starts without an explicit console.

### Engine — supervisor launch failure fails loudly

- After three consecutive launch failures the engine reports the error and stops instead of respawning forever; a clean exit still respawns.

### Engine — log console driver

- Per-wapp log ring buffer at `/dev/wanted/wapps/<name>/log`; a `console:log` wapp is captured there. LRU eviction.
- `debug_trace` emits via a raw `write()`.

### Engine — supervisor priority and interruptible stop

- Supervisor thread runs one priority step above workers.
- NuttX interruptible stop via `SIGUSR2` + a per-worker `interrupted` flag; Linux keeps `pthread_cancel`.

### Engine — system control

- `poweroff`/`reboot` verbs on `/dev/wanted/ctl`; the run loop exits only on an explicit request (a self-exiting supervisor respawns).
- `wsh`: added `poweroff`/`reboot`.
- Platform: process exit / re-exec (host), `boardctl` (NuttX).
- Fix: console fds (0/1/2) are no longer closed on wapp teardown (they are shared across respawns).

### Engine — config and registry cleanup

- Removed `system.defaultWapps`.
- Reading `/dev/wanted/reg` as a file returns `-EISDIR` (enumerate with `readdir`).
- Removed the duplicate `/dev/wanted/w/reg` mount and the `json-maker` dependency.

### NuttX port (Linux sim, CI-gated)

- `platform/nuttx/` fully implemented (no `-ENOSYS` stubs): pthreads lifecycle, registry, VFS, clock, random, BSD sockets (no TLS), app entry, mutex.
- NuttX sim is a first-class target (`make nuttx-{deps,build,smoke,selftest,shell}`); NuttX forks vendored at `third_party/`. CI runs smoke + selftest on the sim.
- Fixes: `CONFIG_INTERPRETERS_WAMR_THREAD_MGR` for `wasm_runtime_terminate`; direct `WA_threadEnd` (no `CONFIG_PTHREAD_CLEANUP`); clean sim poweroff.

### Selftest

- `selftest` supervisor variant runs the suite from inside WASM on Linux and the NuttX sim (TAP, 29 scenarios). Shell smoke scripts retired (kept `smoke-engine.sh`).

### Licensing

- Relicensed MIT → Apache-2.0; added `NOTICE`, `CONTRIBUTING.md`, and SPDX headers on all first-party files.

### Test baseline

- ctest 53/53; selftest 29/29 (Linux and NuttX sim).

0.6.0 (2026-06-04)
------------------

### Named pipes — inter-wapp IPC

- `/dev/pipe/<name>` promoted to a process-wide channel backed by one shared store; a pipe opened in one wapp is visible in another.
- Reads block by default (writer-aware); `O_NONBLOCK` restores non-blocking; EOF once all writers close.
- New `PlatformMutex*` primitive guards the shared store.
- Closing a wapp releases its open pipe handles so writer counts don't leak.
- `PipeDriverCreate()` takes a store; added `PipeStoreNew`/`PipeStoreFree`.
- Fix: `_OpenAt` dropped the path separator, so a wapp could not create files in a preopen subdirectory.

### Control plane — per-wapp namespace

- Replaced the multiplexed `/dev/wanted/ctrl` JSON-RPC node with a path-addressed `/dev/wanted/wapps/` namespace plus a root `ctl`.
- Per-wapp nodes: `state`/`version`/`id` (read), `ctl`/`config` (write); root `ctl` carries `create`/`delete`/`poweroff`/`reboot`.
- Removed `WantedControlDriver`, the `w/ctrl` alias, and the all-wapps JSON blob.
- Bounded JSON buffers (no VLAs); per-fd EOF; oversized writes rejected with `EMSGSIZE`.
- Dummy platform gains a wapp-state mock.

### Control plane — lifecycle fixes

- Fix use-after-free: `StartWapp()` freed the `wapp_t` while the worker thread still used it; ownership now transfers to the slot.
- Fix respawn segfault: workers never called `wasm_runtime_destroy_thread_env()`, leaving mprotected guard pages on reused stacks.

### Tooling

- Added the `wapps/hello/` sample, `test/smoke-multiwapp.sh`, and `make wapps`/`smoke-multiwapp`.

0.5.0 (2026-05-19)
------------------

### WAMR migration

- Replaced `wasm3` with WAMR 2.4.4 (classic interpreter), vendored at `vendor/wamr`.
- `platform/esp-idf` removed; `platform/nuttx/` stub added.
- Full wapp lifecycle ported; native functions via `NativeSymbol`; idempotent `EnsureWamrInit()`.
- Per-thread signal env per worker; engine keeps a writable copy of the wasm bytes; `proc_exit` modelled as an exception.

### WASI bridge

- `wasi-vfs.c` rewritten to WAMR conventions; all 24 preview1 handlers; `vaddr()` validates linear-memory addresses.
- Local `wasi_types.h` added (WAMR's WASI headers excluded); both `wasi_unstable` and `wasi_snapshot_preview1` registered.

### TarFS — OCI-layered filesystem

- `wapp_t` carries an OCI layer stack; O(log N) lookup, boot pre-fetch, `.wh.` whiteout shadowing.
- PAX and GNU long-name support; file/dir ops; boot wired through TarFS. Legacy romfs path retired.

### Supervisor — TAR image loading

- Supervisor loaded from a ustar TAR (`PlatformWappLoad`); default variant renamed **sheriff** (`wsh` remains).
- Added `supervisor.imagePath` config override.
- Fix: sheriff boot failure from stale startup state.

### VFS — router and fixes

- Stateless prefix router; `DevFs`/`NetFs` on direct registration; typed FD table; `cwk_path_normalize`.
- Added ProcFS (`/proc/wapps`, `/proc/memory`), named pipes, stdio stub devices, `system.privileged` + `VfsSetPrivileged()`.
- Fix: errno propagation from `route_open`/`DevFs_Open`/`NetFs_Open`; stale `devfs` readdir entries.

### Manifest

- `requirements` field added to `manifest.json`; sheriff validates capabilities before start.

### wsh

- Fix `ls` path resolution (a relative `lstat` broke listings outside the working directory).

### CLI and tooling

- `wanted_cmd` → `wanted-cli`; added devcontainer config, LLVM `clang-format`, and a smoke suite.

### Test baseline

- 20/20 ctest, 16/16 smoke.

0.4.0
-----

- Initial ESP32 support (sockets not yet supported).
- Reduced stack usage.

0.3.0
-----

- Added the 9P2000 client driver (external driver plugins; usable, error handling WIP).
- Prepared the Docker build/CI environment.

0.2.1
-----

- First working version; can run multiple wapps.

0.2.0
-----

- Most of the VFS, WASM, and WASI implementation done (not yet usable).
