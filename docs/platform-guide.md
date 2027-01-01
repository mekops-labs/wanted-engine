---
title: "Platform Guide"
date: 2026-06-08T17:30:00+01:00
weight: 70
toc: true
description: "Building for and porting to each target: how the build target is configured, the Platform seam, Linux, the NuttX simulator, the RP2350 and ESP32 hardware targets, OpenWrt, and what a new port must implement."
---

The engine core is platform-agnostic; everything OS-specific lives behind the `Platform*` seam. This guide covers the seam, the shared POSIX core the production targets build on, each target, how the build is configured, and the checklist for a new port.

**Which target gets built is configuration, not a choice of recipe.** `just build` reads the target from this build directory's `.config` and dispatches — see [Target selection](#target-selection). The per-target build recipes it replaced are gone.

## The platform seam

Every platform implements the contract in `platform/include/platform.h`. A conforming port must provide a working body for all of it — there are no optional symbols:

| Area | Symbols |
|------|---------|
| Wapp lifecycle | `PlatformWappLoad` / `Unload` / `Start` / `Stop` / `Release` / `Loop` / `GetState`, `PlatformWorkerStackSize` |
| Registry store | `PlatformRegistryStores` — the blob and record stores the registry core in `src/registry.c` runs on |
| Filesystem | `PlatformOpenStateDir`, `PlatformFsRename`, `PlatformFsMkdir`, `PlatformFsRmdir`, `PlatformVolumeRoot` |
| Network | `PlatformNetOpen` / `Connect` / `Recv` / `Send` / `Accept` / `Shutdown` / `Close` / `Free`; `PlatformNetWaitReadable` and `PlatformNetPoll`, the blocking and non-blocking readiness checks behind blocking reads and `poll_oneoff` |
| Readiness | `PlatformFdReady` — non-blocking readiness of a host descriptor (the platform console, host files); the shared body is `posix/ready.c`, over `select` |
| Clock | `PlatformClockGetRes` / `GetTime` / `SetTime` / `NanoSleep`, and `PlatformClockIsHosted` (true on Linux, where the operating system keeps the wall clock); `PlatformYield` behind `sched_yield` (the shared body in `posix/clock.c` calls `sched_yield`) |
| Random | `PlatfromGetRandom` |
| Storage | `PlatformStorageStats` — free/total bytes of the store backing the registry and volumes, reported at `/proc/memory`; zeroes where the platform cannot answer |
| Identity | `PlatformName`, `PlatformFirmwareDigest` — the build-time image digest reported at `/proc/wanted`; `-ENOSYS` where the platform stamps none |
| Memory | `PlatformMemoryStats` — all RAM, external included; `PlatformRamStats` — the same split into internal and external; `PlatformExtram*` (`Malloc` / `Realloc` / `Free` / `Size` / `EarlyInit`) — the external-RAM (PSRAM) heap backing the engine's large allocations (image cache, WAMR runtime) where one exists; `PlatformImageInRam` — whether a loaded wapp image is a RAM copy, which `/proc/wapps/<name>/memory` then counts |
| CPU | `PlatformCpuStats` — the scheduler's per-task run times reported at `/proc/cpu`; `-ENOTSUP` where the platform keeps none, and the entry is then absent |
| Concurrency | `PlatformMutexNew` / `Lock` / `Unlock` / `Free` |
| Drivers | `PlatformDriverTable` — the platform's additions to the launch-config driver names (`wifi` on NuttX and ESP-IDF, none on Linux). `gpio`, `uart` and `ota` are core drivers instead: their tree and grant grammar are identical everywhere, and only the line, port or slot behind them is per-platform, behind `PlatformGpio*`/`PlatformUart*`/`PlatformOta*`. A build may add a third table from a tree outside this repo; see [Out-of-tree drivers](#out-of-tree-drivers) |
| Crypto | `PlatformSha256New` / `Update` / `Final` / `Free` — streaming digest behind `/dev/sha256` (software body in `posix/sha256.c`; ESP32-S3 uses the SHA peripheral; no `-ENOSYS` path). `PlatformEd25519Verify` — the one seam symbol allowed to report an absent backend (`-ENOSYS`); the `/dev/ed25519` verdict read surfaces it to the wapp. Real on Linux (OpenSSL), and on NuttX and ESP-IDF through the vendored verify-only `orlp/ed25519`. `PlatformCryptoOps`, `PlatformX25519`, `PlatformEd25519Public` / `Sign`, `PlatformChaCha20` and `PlatformPoly1305` back `/dev/crypto` on Linux (OpenSSL) and ESP-IDF (`platform/curve25519` and mbedTLS); `PlatformCryptoOps` names the operations a build has, and `posix/crypto-none.c` serves a build with none. The others must run in time that does not depend on a secret |
| Firmware update | `PlatformOtaInit` / `Confirm` / `GetBootState` / `BeginWrite` / `Write` / `Commit` / `Abort` / `Rollback` — the A/B OTA seam behind `/dev/ota`; real on ESP-IDF (`esp_ota_ops`) and Linux (slot directories, see below), `-ENOSYS` on NuttX |
| Power / process | `PlatformSetProcessArgs`, `PlatformRequestShutdown`, `PlatformRequestReboot` |

The invariants every platform must honour: a wapp runs on its own thread; `PlatformWappStop` must interrupt a wapp that is blocked in a host syscall (not merely set a flag and wait); `PlatformWappLoop` blocks until an explicit shutdown/reboot request and respawns a supervisor that exits on its own; memory stats report heap usage; the registry resolves a wapp image by name.

### Seam contracts worth knowing

A few symbols carry a contract the signature does not show. A port that gets these wrong compiles and then misbehaves at runtime, so they are written out here.

**`PlatformLed*` backs the pin LEDs of the core `led` driver.** `PlatformLedOpen` takes the grant's address and mode; `Set`, `Fade` and `Get` move and read the level, and `HwFade` says whether a fade runs without further calls. ESP-IDF uses an LEDC channel (8 bits at 1 kHz) with hardware fades for `pwm` and a GPIO for `onoff`. `platform/posix/led-state.c` keeps state only, with fades that follow the monotonic clock. A board that has its own LED chip registers it with `LedDeviceRegister`.

**`PlatformClockSetTime` backs the `rtc` driver's system clock.** It sets `CLOCK_REALTIME` only, through `clock_settime` in `posix/clock.c`, and returns `-errno` when the host refuses; `-EPERM` reaches the writer as `-EPERM`. `PlatformClockIsHosted` makes the software `main` follow the host clock. The dummy platform keeps a settable realtime offset and `DummyClockFailSet` injects a failure and `DummyClockHostedSet` stands in for a hosted platform. A board with a clock chip registers it as the device `main` from `BoardInit()`; without one the engine serves a software `main`. `RtcChipRegister` takes a name, a chip and a bus. The bus is two functions, `read` and `write`, each one transaction over consecutive registers (`src/include/rtc-chip.h`). The PCF85063A is the chip `RtcChipPcf85063` and the PCF8563 is `RtcChipPcf8563`; `RtcChipPcfDetect` picks between them at address 0x51. A chip with no chip support registers its own `get` and `set` with `RtcDeviceRegister`.

**`PlatformGpio*` and `PlatformUart*` back a core driver.** The driver owns the wapp-facing tree, the grant grammar, the blocking policy and the line-setting text format; the platform owns only the line or the port. `plat_gpio_cfg_t.address` is the grant's middle field (`pins=boot0:4:out` → `4`) and is interpreted in the backing and nowhere else — a decimal pin number on ESP-IDF, a character-device path such as `/dev/gpio0` on NuttX. A wapp never sees it, which is what lets one wapp image run on boards with different wiring. `plat_uart_cfg_t.options` carries every grant key the driver did not consume, comma-separated in the order written: `tx=1,rx=2` on ESP-IDF, `dev=/dev/ttyUSB0` on Linux. **Reject an unknown key** rather than ignoring it, so a grant that is meaningless on this target fails the launch instead of half-applying.

**A UART port must be exclusive, and not every OS gives that for free.** ESP-IDF does — `uart_driver_install` refuses a port that is already installed. Linux does not: two opens of one tty both succeed, so the Linux backing takes `TIOCEXCL` itself. `PlatformUartConfigure` drains the transmit buffer before applying new line settings, so a reconfiguration cannot truncate a byte already on the wire, then discards the receive buffer, because bytes received under the old settings cannot be decoded under the new ones. It must never substitute the nearest achievable baud rate: that produces a link that looks configured and corrupts data.

**A supervisor that manages firmware needs the `ota` driver in its own launch
config.** It opens `/dev/ota` to read the boot state an update is judged
against — which slot is active, whether the boot is still provisional, and the
digest of a staged image. Without the grant that read fails and the supervisor
falls back to comparing version strings, which cannot separate two builds of
one release. The driver is reserved: a Desired State may not grant it to an
arbitrary wapp, and it reaches the installer only through the launch config the
supervisor mints for it.

**`PlatformOta*` slots are always named `a` and `b`** — the first and second physical app slots (ESP-IDF's `ota_0`/`ota_1`, a boot-root subdirectory on Linux) — so the `/dev/ota` wire text reads the same whatever bootloader backs it. `PlatformOtaRollback` may reboot the board during the call rather than scheduling the revert, so a caller must not assume control returns.

**`PlatformExtramEarlyInit` exists because of allocation order, not laziness.** On a target where PSRAM shares one merged heap with internal RAM, the pool needs a large contiguous block, and any earlier allocation can fragment the region it would come from. Call it as early as boot allows; it is idempotent and harmless where PSRAM is a separate heap, since `PlatformExtramMalloc` lazy-initialises anyway.

**`PlatformSha256*` has no `-ENOSYS` path**, unlike `PlatformEd25519Verify`. `/dev/sha256` has no other digest source, so a target with no crypto peripheral compiles the portable body in `posix/sha256.c` rather than declining the request.

**`PlatformFirmwareDigest` identifies bytes, not source.** Two builds of one source tree share a `version` string; the digest is stamped into the image at build time, so a control plane confirming a firmware update compares this instead.

**A read-only preopen will not create its directory.** `PlatformOpenStateDir` creates a missing directory for a read-write mount, but answers `-ENOENT` for a read-only one — creating a directory only to deny writes to it is incoherent. The returned fd is owned by the VFS layer and closed at `VfsDestroy`.

All recipes build inside the standardized container — the host only needs a container runtime. `just --list` lists them; on a bare host `make <recipe>` runs the same recipe in the container (append `RUNNER=docker` to use Docker).

## Shared POSIX core

Linux and the NuttX simulator are both POSIX environments, so most of the seam has **one** implementation they both compile in: `platform/posix/`. It carries the generic, syscall-backed bodies:

| Source | Provides |
|--------|----------|
| `posix/socket.c` | `PlatformNet*` — the BSD socket calls (open, connect, recv, send, accept, shutdown, close) |
| `posix/mutex.c` | `PlatformMutex*` |
| `posix/thread.c` | `PlatformThreadCaptureBase` / `Start` / `Join`, the helper threads of drivers such as `graph`, round-robin at the priority steps asked above the wapp base; `PlatformThreadCpuClock` / `CpuNs`, a thread's CPU clock |
| `posix/thread-data.c` | `PlatformThreadSetData` / `GetData`, one pointer for each thread, in a pthread key; `PlatformThreadSelf`, the thread's identity (the task handle on ESP-IDF, where `pthread_self()` aborts outside a pthread) |
| `posix/clock.c` | `PlatformClockGetRes` / `GetTime` / `SetTime` |
| `posix/fs.c` | `PlatformOpenStateDir`, `PlatformFsRename`, `PlatformFsMkdir` |
| `posix/registry-fs.c` | the filesystem registry store: one file for each blob, named by its digest, and one for each entry record |
| `posix/registry-stores.c` | `PlatformRegistryStores`, naming the filesystem store |
| `posix/file-map.c` | `PlatformFileMap` / `Unmap` — mapping a file, or copying it where mapping is not available |
| `posix/wapps-image.c` | image load/unload behind `PlatformWappLoad` / `Unload` |
| `posix/sha256.c` | the software SHA-256 body behind `PlatformSha256*` |

The ESP-IDF port also reuses `posix/socket.c` (over lwIP). A target layer (`platform/linux/`, `platform/nuttx/`) links those sources and implements only what genuinely differs between the two:

| Concern | Linux | NuttX |
|---------|-------|-------|
| Threads + stop | pthreads; cooperative `SIGUSR2` + WAMR terminate flag | tasks; cooperative `SIGUSR2` + WAMR terminate flag |
| Sleep (`PlatformNanoSleep`) | `api/clock-sleep.c` | `api/clock-sleep.c` (signal-EINTR quirk) |
| Secure sockets | OpenSSL (`api/ssocket.c`) | mbedTLS — the shared `posix/ssocket-mbedtls.c`, gated by `CONFIG_SYSTEM_WANTED_TLS` |
| Memory stats | `mallinfo2` | NuttX heap walk |
| Entry point | `wanted-cli` `main` | `wanted_sim_main` (NuttX init task) |

`platform/dummy/` is the exception: a unit-test stub that implements the whole seam **in memory** and shares none of the POSIX sources — the model for a target that is not POSIX at all.

## Linux

The primary target.

```bash
just build                                  # build the configured target
just supervisor-variant wsh && just build   # ...with the wsh debug supervisor
```

- **Threads** — pthreads.
- **Stop mechanism** — cooperative: `PlatformWappStop` sets the WAMR terminate flag, raises the wapp's wake descriptor (an `eventfd`) and sends `SIGUSR2` to the worker, so a wapp spinning in the interpreter and one blocked in a host call are both reaped promptly.
- **Registry** — a host-filesystem directory (`./registry/`) scanned for `<name>@<version>.wapp` images.
- **TLS** — OpenSSL-backed secure sockets (`T`/`U` socket options).
- **Memory stats** — `mallinfo2`.
- **Firmware update** — A/B slot directories on a filesystem, see below.

### Firmware slots on a host

`/dev/ota` stages into a directory tree the bootloader reads, rooted at
`CONFIG_WANTED_OTA_SLOT_ROOT` (default `/boot`):

```
<root>/
  active_slot.txt      # os_prefix=slot_a/  — the committed slot
  tryboot.txt          # os_prefix=slot_b/  — present only while a trial boot is armed
  slot_a/<image>
  slot_b/<image>       # <image> is CONFIG_WANTED_OTA_IMAGE_NAME, default zImage
```

`begin` opens the inactive slot's image under a `.staging` name and `commit`
renames it into place, so a crash mid-write cannot leave a short image where
the bootloader looks. `commit` then writes `tryboot.txt`; the staged slot does
not become active until `confirm` flips `active_slot.txt`. `rollback` removes
`tryboot.txt`, cancelling a trial that has not been confirmed.

Two limits are worth stating plainly:

- **Nothing here reboots into the staged slot.** Arming the trial boot is the
  engine's part; performing it belongs to the board's bootloader integration.
- **`last_failed_slot` and `boot_attempts` are always empty.** No host
  bootloader reports a failed trial back to the engine, so a caller cannot use
  them to detect a reverted boot on this platform.
- **`pending_digest` is always empty**, matching `PlatformFirmwareDigest`:
  nothing stamps a build-time digest into a host image, so a staged image is
  identified by its version string here.


CMake options of note: `WANTED_PLATFORM` (the platform layer) and `WANTED_DEFCONFIG` (seed the configuration from `configs/<name>_defconfig`). Everything else is Kconfig — see [Build configuration](#build-configuration). TLS is `CONFIG_WANTED_VFS_SOCKET_TLS`: the engine states the intent and the host supplies the backend (OpenSSL here, mbedTLS on NuttX and ESP-IDF), so a host that cannot provide one fails the build rather than silently handing back a binary whose secure sockets are rejected at launch.

## NuttX simulator

A first-class, CI-gated target: the full engine running as a NuttX application on the host-stack simulator. The `platform/nuttx/` layer is complete — every `Platform*` symbol has a working body, with no remaining stubs.

```bash
just nuttx-deps      # init the nuttx + nuttx-apps submodules, link the app package
just target nuttx && just build     # configure + build the sim
just nuttx-selftest  # run the in-WASM selftest suite on the sim
make nuttx-shell     # boot the sim to an interactive wsh prompt (host wrapper)
```

- **Board config** — `sim:wanted`, a native defconfig in the NuttX fork. The engine runs as the NuttX init task via `wanted_sim_main`, which `chdir`s to `/data` (so `./registry` resolves against the sim's hostfs) and powers the board off cleanly when `wanted_main` returns.
- **Console** — raw `write(1/2)` for output.
- **Stop mechanism** — cooperative: `PlatformWappStop` sets the WAMR terminate flag and sends `SIGUSR2` to the worker so a wapp blocked in a host call is interrupted and checks the flag on return. A per-worker `interrupted` flag bridges `clock_nanosleep`'s success-on-signal quirk (Linux reports `EINTR` directly and needs no such bridge).
- **Submodules** — `third_party/nuttx` and `third_party/nuttx-apps` are shallow submodules pinned to the `wanted` branch of the mekops forks; `just nuttx-deps` initialises them (idempotent); `just build` runs it for you on the nuttx target.

**Differences from Linux.** The `sim:wanted` board routes sockets to the host through usrsock (`CONFIG_SIM_NETUSRSOCK`), so `/net` sockets reach the host network; TLS comes from the shared raw-mbedTLS layer (`CONFIG_SYSTEM_WANTED_TLS` selects `apps/crypto/mbedtls` — same no-CA-bundle caveat as ESP-IDF: encrypted but unauthenticated). Neither target's cooperative stop can pre-empt a bare native call that never checks `EINTR`.

## Hardware targets

Two hardware target families live in the tree. The **RP2350** is a **NuttX** target that shares `platform/nuttx/` with the simulator — only the board config, the registry backend, and the entry point differ. The **ESP32 family** (classic ESP32 + ESP32-S3) is a native **ESP-IDF** port under `platform/esp-idf/`.


### RP2350 (NuttX) — reference embedded target

The reference constrained target, and the one the control-plane story is proven on.

- **Core / boards** — ARM Cortex-M33 (RP2350). Two boards carry WANTED configs in the pinned NuttX fork: `adafruit-feather-rp2350:wanted` (the `wsh` debug supervisor) and `pimoroni-pico-2-plus-w:sheriff` (the Sheriff control-plane agent, with the onboard CYW43439 radio). A RISC-V/Hazard3 build of the silicon runs (PSRAM + `ostest` clean) but a WANTED board config for it is a deprioritized stretch.

  ```bash
  make build DEFCONFIG=pimoroni_pico2_plus_w
  make rp2350-flash-swd    # flash over SWD via a Raspberry Pi Debug Probe (no BOOTSEL)
  ```

  `make build` also runs `utils/rp2350-package-ota.sh` and drops `dist/nuttx/<board>-ota.bin` — the bare app image an OTA slot takes (see [Publishing a firmware image](#publishing-a-firmware-image)); the SWD/BOOTSEL targets above flash the ELF/UF2 instead, which are offset-aware and not interchangeable with it.

- **First A/B flash** — over the air updates need the A/B partition table. A board without one refuses every update. With the board in BOOTSEL:

  ```bash
  make rp2350-partition-table RP2350_CONFIG=pimoroni-pico-2-plus-w:sheriff
  make rp2350-seal RP2350_MINOR=1
  make rp2350-flash-partition-table   # restarts into BOOTSEL
  make rp2350-flash-slot
  ```

  The storage volumes start after slot B and are not written. The table must give the `bootloader` permission: without it BOOTSEL refuses every read and write of flash, the table included, and only SWD or a program in RAM can clear it.

- **OTA internals** — the ROM hash APIs only check the SHA-256 BOOTLOCK, so `ota.c` holds it around each ROM hash call; nothing else drives the SHA-256 block today, but a hardware digest backend would share it. The enable lock is never taken: it makes the ROM reject every unlocked call across all its APIs, so it needs an audit of every ROM call site. BOOTLOCKs are hardware spinlocks in BOOTRAM: a read returns nonzero to one claimant, and writing zero releases. A slot that booted and never confirmed is recorded as one letter on the state volume, which bring-up mounts before the engine starts, because the loader reports only the boot it just did; an image the loader refuses never runs engine code, so it is never recorded. The record is cleared when the next image is staged, not when one confirms. `BoardOtaBootPending` boots a committed image by a reset that names its slot, because the loader treats a boot as provisional only then: an ordinary reset would run the new image with no revert armed.
- **Board watchdog** — complements the per-slot OTA revert path: that catches an unconfirmed image that never boots, this catches one that runs but wedges, with nothing else left to notice. Armed at 8 s when the wapp loop starts, and kicked every second by a thread one priority step above the supervisor. That priority is the point: a wapp runs at the loop's own priority and the supervisor one step above it, so a reconcile that computes for seconds preempts the loop entirely — measured at 4 s per tick and about 8 s on the first tick after boot on a Pico 2 Plus W. Kicking from the loop alone resets a working board. The kicker is not a free pass: it kicks only while the loop keeps calling `BoardWdtHeartbeat`, and stops 30 s after those stop, so a wedged engine still resets — verified on hardware, 37.6 s from the last heartbeat to the reset. The watchdog alone cannot catch a provisional boot whose supervisor comes up but never gets healthy, since it keeps kicking; a separate 45 s revert deadline (`OTA_REVERT_DEADLINE_S`, sized from a measured ~13 s boot-to-supervisor with headroom, matching the ESP-IDF backing's own deadline) reverts that case.
- **Registry** — a LittleFS volume on a reserved region of the internal QSPI flash (the flash-MTD backend), written through the RP2350 ROM flash routines. Full wapp lifecycle (`create → start → running → stop → exited`) is hardware-verified.
- **PSRAM** — 8 MB external PSRAM on QMI CS1, in a heap of its own (`RP23XX_PSRAM_HEAP_SEPARATE`) beside the one in internal SRAM. `/proc/memory` reports both. The large engine buffers (WAMR linear memory, the wapp image cache) live in PSRAM while worker stacks stay in scarce internal SRAM. Measured ceiling: ~38 concurrent wapps. Because flash program/erase and PSRAM share the QMI hardware, the internal-flash MTD driver cleans the XIP cache and saves/restores the CS1 registers around every flash op — without which a flash write silently corrupts PSRAM.
- **Crypto** — a **real Ed25519 verify**: NuttX's vendored mbedTLS has no Ed25519, so the port vendors `orlp/ed25519` (verify-only) behind `PlatformEd25519Verify`. The ESP-IDF port uses the same vendored backend. `/dev/crypto` has no backing here: `posix/crypto-none.c` offers no operation, so the driver refuses every grant with `-ENOSYS`.
- **Wi-Fi (CYW43439)** — on the Pico Plus 2 W the pinned fork drives the onboard CYW43439 radio: the `wifi` driver is available to wapps, and the `:sheriff` boot path joins Wi-Fi before Sheriff's manager loop starts — SSID and passphrase are read interactively from the console (never baked into firmware), association goes through the NuttX WAPI library with DHCP retry. On a CYW43439 board Sheriff's manager socket is `tcp://`; a board without the radio uses the `serial://` USB-CDC link below. The RP2350 board configs do not enable `CONFIG_SYSTEM_WANTED_TLS` (the mbedTLS layer is proven on the sim; its flash/RAM cost on this board is unmeasured), so the control-plane transport is plain TCP or the wired serial link.
- **Console + flashing** — with the `:sheriff` config the console moves to UART0 (read it over the Debug Probe's UART bridge), which frees the native USB-CDC for the control plane. Flash over SWD with `make rp2350-flash-swd` (no button dance) or over USB in BOOTSEL with `make rp2350-flash`; `make rp2350-reset` resets a running board over SWD.
- **Control plane over USB-CDC** — on a board with no radio, Sheriff reaches a host Deputy over the native USB-CDC using the engine's `serial://` socket scheme (a device path in place of `host:port`). The full reconcile loop runs on real hardware (verified on the Feather RP2350): State Report uplink → Ed25519-verified signed Desired State → wapp `RUNNING`, and a wrongly-signed Desired State is rejected. This is the ecosystem's first genuine (not demo-stubbed) signed-workload verification on embedded hardware.
- **Serial number** — `PlatformSerialNumber` reads the factory-programmed 64-bit chip id from OTP rows 0–3 through the ECC-corrected read window at `0x40130000` (16-bit rows, 2 bytes apart). The guarded aliases bus-fault on an uncorrectable row, and the raw window at `0x40134000` spaces the rows 4 bytes apart with their ECC bits uncorrected. The address is defined in the engine because the chip header is off the app include path. The id is not a MAC address: a board with no radio carries one.
- **Secure boot** — validated entirely offline via `picotool seal --sign` (`make rp2350-sign`); the one-way OTP `SECURE_BOOT_ENABLE` fuse is deliberately never burned.

  **Two artifacts must be signed, not one.** Under secure boot the loader verifies the partition table as well as the image, so a signed image behind an unsigned table leaves a board that will not boot at all once the fuse is set. Both recipes take the same opt-in key, off by default so an ordinary build needs no key to exist:

  ```sh
  make rp2350-partition-table RP2350_SIGN_KEY=keys/rp2350-dev/signing_key.pem
  make rp2350-seal RP2350_TBYB=1 RP2350_SIGN_KEY=keys/rp2350-dev/signing_key.pem
  ```

  The try-before-you-buy mark is patched into the `IMAGE_DEF` *before* the seal, so the signature covers it and one artifact carries version, mark, hash and signature together. `test/rp2350-sign-verify.sh` asserts that pairing on one image and checks both negatives — a tampered signed image and a tampered signed-and-marked image must each report `signature: incorrect`.

  **The picobin version and the firmware version are independent.** The OCI tag and the engine version travel together; the `--major`/`--minor` given to `seal` is what the loader orders slots by on an ordinary reset. Rolling a device back to an older build therefore means sealing that older build at a *higher* picobin version, or it boots once and then reverts to the newer slot at the next power cycle with nothing reporting a fault.

  **`--rollback` is deliberately unused.** It writes a monotonic rollback version to OTP on a secure chip, and raising it permanently refuses every image below it — including the *other* A/B slot, which after an update holds the older build. That is the slot the revert path boots, so bumping a rollback version would disarm the rollback this design depends on. Keeping it constant would be harmless and pointless, since raising it is the only thing it is for. Revisit only with a threat model that actually requires downgrade prevention, and only in a flow that accepts a one-way fuse.

  Signing changes what is on flash, so it was checked on hardware with the fuse unburned: a signed table plus a signed image boots, mounts both volumes, resolves its OTA slots, and reports a firmware digest that matches `picotool`'s own hash for the artifact — the block walk copes with the extra signature block. With the fuse unburned the ROM does not enforce signatures, so this shows the artifacts are correct and does not show the ROM accepting them.

### ESP32 family (ESP-IDF)

The whole ESP32 family runs a native ESP-IDF port (`platform/esp-idf/`, `app_main`) — not NuttX — across two chips: the **ESP32-S3** (e.g. S3R8, octal PSRAM, 8 MB flash) and the **classic ESP32** (Waveshare ESP32 One, quad PSRAM, 4 MB flash). The project is multi-chip: `sdkconfig.defaults` holds the chip-independent settings, `sdkconfig.defaults.<chip>` (`esp32`, `esp32s3`) the per-chip PSRAM/console/flash-size differences, applied automatically by chip.

```bash
make build DEFCONFIG=xiao_esp32s3-sheriff       # a specific S3 board
make build DEFCONFIG=esp32-esp-idf              # classic ESP32
make esp32-flash                                # esptool over ESP32_PORT (default /dev/ttyUSB0)
```

Inside the devcontainer or CI (already in a build environment, no host container to pick), the equivalent is `just target esp-idf && just build` for the default S3 board, or `DEFCONFIG=<board> just build` for any other.

`just build` for esp-idf produces `dist/esp-idf/wanted-<chip>-merged.bin` (flashable at offset 0). Runs in the ESP-IDF toolchain image (`docker/Containerfile.esp-idf`), built locally rather than published. `just` must be the container *command*, not an `--entrypoint` override — the base image's entrypoint sources `export.sh`.

- **Threads / stop** — FreeRTOS via the ESP-IDF pthread wrapper; cooperative stop (the WAMR terminate flag aborts the in-flight call).
- **Registry / PSRAM** — the page store over the raw `wapps` partition, with LittleFS records (`registry_flash.c`); the images linked into the app binary are listed in place and hold no registry space; PSRAM via `extram.c` (8-byte-aligned allocations — WAMR's GC heap requires it).
- **Flash layout** — derived from chip by `platform/esp-idf/board-defconfig.cmake`: S3 gets A/B (`ota_0`/`ota_1`) on 8 MB, classic ESP32 a single `factory` app slot on 4 MB, no A/B. An out-of-tree board may set its own flash and app-slot sizes (see below). The board defconfig (`DEFCONFIG=<name>`, e.g. `xiao_esp32s3-sheriff`) fixes `CONFIG_WANTED_MAX_WAPPS` and `CONFIG_WANTED_MAX_WAPP_IMAGE_KB`, whose product sizes the `wapps` partition; `persist` takes the rest of the pool.
- **Registry layout is an on-flash format.** Image bytes sit in whole MMU pages (64 KiB) of the raw `wapps` partition, while the records that name their byte ranges live in LittleFS on `persist` — a different partition, which a firmware update does not touch. A blob takes as many pages as it needs, and is mapped from flash as one range even when its pages are not adjacent, so an image is not bound to a slot size. The allocation is rebuilt from the records at every boot, and a record that names bytes outside the partition, or pages another blob holds, is discarded. A blob's bytes are written before its record, so a reset leaves a whole blob or pages no record names. The first boot of this layout adopts every image the fixed-slot layout placed, where it lies, and drops the seeds it held. `CONFIG_WANTED_MAX_WAPPS` and `CONFIG_WANTED_MAX_WAPP_IMAGE_KB` only size the partition, as their product. `wapps` ends at the end of flash, so the product must be a multiple of 64 KiB for the partition to start on a page; the build fails otherwise. Another product therefore moves the start of `wapps`, and flashing such a build over a cable leaves records for the old place. Each record names the flash address of the partition it was written for. At boot, an image with a blob recorded for another address is dropped and must be installed again. A record with no address, from an earlier firmware, is checked once against the digest of its bytes, and is then given the address or dropped. An update over the air keeps the partition table. The supervisor is not among the firmware's factory seeds, so a board loading it with `registry:supervisor` falls back to the built-in image after the launch failures instead.
- **Worker stacks** — S3: PSRAM. Classic ESP32: internal DRAM only — a flash op fully disables the classic part's cache, so a PSRAM stack is unreachable during it.
- **Wi-Fi buffers** — S3: six transmit buffers of about 1.6 KB are reserved in internal DRAM when Wi-Fi starts, and lwIP and the other Wi-Fi buffers go to PSRAM. A buffer allocated for each packet fails once internal DRAM has no free block of that size, and full-size packets are then dropped while small ones pass (`sdkconfig.defaults.esp32s3`).
- **OTA** — A/B firmware update through `esp_ota_ops` (`ota.c`) on the S3, with a pending-verify / rollback seam. The classic part's single-factory layout has no A/B slot to roll back to.
- **Task watchdog** — both idle tasks are watched for 5 s, and a reset follows (`CONFIG_ESP_TASK_WDT_PANIC`). The next boot's log opens with `boot after task_wdt` and a line with the task that ran on each core, kept in RTC memory (`wdt-note.c`). `CONFIG_WANTED_ESP_WDT_NOTE=n` leaves the hook `esp_task_wdt_isr_user_handler` to the board.
- **Flash erases** — with flash auto-suspend (the S3 default), every flash read suspends an erase in progress, and the S3 guarantees the erase no run time between reads. A task on the other core reading flash continuously kept one 4 KiB sector erase from finishing for over 60 s, while the erasing task busy-waited and the task watchdog fired. `flash-erase.c` therefore wraps the flash chip driver's sector erase: for the length of each, the other core waits in a loop and this core's scheduler is suspended. A 4 KiB sector then pauses both cores for about 15 to 60 ms. Block erases are turned off, so a range erases sector by sector and the driver yields between sectors. An interrupt whose handler is in flash still reads it during a hold. When the other core is not parked within 10 ms, the erase runs unheld. Reads and page writes are not held: under the same load they did not stall. The wrapper sits in IRAM, since the driver may run with the cache off, and holds nothing then. The OTA slot is erased one sector at a time, each followed by a pause at least as long as the erase.
- **Secure sockets** — raw mbedTLS with ESP32-S3 hardware AES/SHA/ECC acceleration. No CA bundle is provisioned (`MBEDTLS_SSL_VERIFY_NONE`), so `tcps://` here is encrypted but **unauthenticated** — a demo transport, not production TLS.
- **Crypto** — SHA-256 is hardware-backed; Ed25519 verify uses a vendored portable `orlp/ed25519` backend (`crypto.c`) on both chips. With `CONFIG_WANTED_VFS_CRYPTO`, X25519 and Ed25519 signing (`platform/curve25519`) run on the same arithmetic, and ChaCha20 and Poly1305 on mbedTLS; `just build` writes `sdkconfig.crypto` to turn the Poly1305 module on.

### Out-of-tree ESP-IDF boards

A board kept in another repository plugs into the ESP-IDF build through a board directory. Set `BOARD_DIR` to that directory:

```bash
make build BOARD_DIR=../my-board DEFCONFIG=my_board
```

The host `Makefile` mounts the directory at `/board` in every build container. Inside a build environment, `BOARD_DIR=<path> DEFCONFIG=<name> just build` does the same. The directory holds:

| Path | Purpose | Required |
|---|---|---|
| `configs/<name>_defconfig` | Engine defconfig. Searched before this repo's `configs/`. | yes |
| `sdkconfig.defaults` | ESP-IDF settings, applied after `sdkconfig.defaults.<chip>`. | no |
| `board.cmake` | CMake variables for the build, listed below. | no |

`board.cmake` may set:

- `WANTED_FLASH_KB` — flash size in KiB. Match `CONFIG_ESPTOOLPY_FLASHSIZE_*` in `sdkconfig.defaults`.
- `WANTED_APP_SLOT_KB` — size of each app slot in KiB. Must be a multiple of 64.
- `WANTED_COREDUMP_KB` — size in KiB of a `coredump` partition placed after `otadata`. Must be a multiple of 4. Unset or 0 adds no partition. The A/B layout only; the factory layout refuses it. The partition comes out of `persist`, so setting or changing it moves `persist` and `wapps`: a serial flash of the new table reformats `persist` and loses the installed wapps. An app OTA does not rewrite the partition table, so a device updated over the air gets no `coredump` partition.
- `WANTED_BOARD_SRCS` — C sources compiled into the engine component. When set, they must define `BoardInit()`, `BoardHeartbeat()` and `BoardPowerOff()` (`platform/esp-idf/include/board.h`), and `ExtraDriverTable()` (`vfs-drivers.h`). When unset, the engine compiles defaults that do nothing.
- `WANTED_BOARD_INCLUDE_DIRS` — include directories for those sources.
- `WANTED_BOARD_REQUIRES` — extra ESP-IDF components, for example `esp_driver_i2c`.
- `WANTED_EXTRA_SEEDS` — factory seeds, as described in the next section.
- `WANTED_BOARD_SUPERVISOR_TAR` — path of a supervisor image, a tar holding `app.wasm`, absolute or relative to the board directory, that replaces the one `CONFIG_WANTED_SUPERVISOR_IMAGE` selects. The launch configuration's `supervisor` entry then grants and configures that wapp.
- `WANTED_FIRMWARE_BOARD` and `WANTED_FIRMWARE_VARIANT_FILE` — the firmware's name, and a file whose first line is its variant, absolute or relative to the board directory. `/proc/wanted` reports them as `firmware_board` and `firmware_variant`. Each value matches `[A-Za-z0-9._]+`, the image tag's alphabet. A changed variant file reconfigures the build, so write it before each build.

`app_main` calls `BoardInit()` before it mounts storage or starts the engine. Use it for power rails and shared buses that drivers probe later. A non-zero return is logged, and the engine starts anyway.

Board sources also define two hooks from `board.h`:

- `BoardHeartbeat()` — called about once a second from the engine loop. It runs only while the loop runs, so an indicator driven from it stops when the engine wedges.
- `BoardPowerOff()` — called on `poweroff` before deep sleep. It may cut board power. If it returns, the engine enters deep sleep with whatever wake sources the hook armed.

ESP-IDF resolves component requirements in a script pass that does not read the CMake cache, so the build passes the directory to CMake as the `WANTED_BOARD_DIR` environment variable. The generated `sdkconfig` is regenerated whenever the set of defaults files or their content changes.

### Factory-seeded registry images

A board that has never been online still needs wapps in its registry, so an image can be **seeded from the firmware**. The mechanism differs by host but the contract does not: a seed image is written into the writable registry only when its ref is absent there, so an image installed over a seeded ref survives the next boot rather than being overwritten on every start.

The seed list is configuration, not code: `CONFIG_WANTED_SEED_WAPPS` carries the space-separated `wapps/<name>` stems a board factory-seeds, and only an ESP-IDF build factory-seeds today — every other platform ignores it. Empty means a board seeds nothing beyond what its own `WANTED_EXTRA_SEEDS` names.

On ESP-IDF the seed images are embedded into the app binary at configure time; `platform/esp-idf/registry-seed.sh` packages each `wapps/<name>/<name>.wasm` as `<out>/<name>.wapp`, and `make wapps` builds the inputs. A wapp that ships `<name>.version` beside its wasm is seeded as `<name>@<version>.wapp` instead: the filename is the image's identity, so a wapp resolved by version — the supervisor's firmware installer is one — cannot be found under a name that carries none. The version comes from the file the build writes, not from an argument, so the seeded ref cannot name a version the image is not. A board whose wapps live in another repository names them as `WANTED_EXTRA_SEEDS` entries of the form `<ref>=<path to .wasm>`, in the `board.cmake` of its board directory or in an optional `platform/esp-idf/board-extras/<defconfig>.cmake` keyed to an in-tree defconfig; the extern declarations and the seed calls are generated from that list, so `app_main.c` names no board's wapp. The build mounts only the board directory, so the `.wasm` files sit inside it. On the NuttX boards the firmware carries them in the read-only ROMFS at `/rom/registry/*.wapp` and the boot shim copies them across on first boot.

The firmware flasher wapp ships this way. It is seeded as `flasher:<supervisor version>` — the version of the supervisor tree it was built from, a bare semver at a tag (`flasher:0.3.3`) or the tag plus a short commit past one (`flasher:0.3.3-abc123`). It installs an engine firmware image and exits, which is why it must be present before any network is: the thing that would otherwise fetch it is what it exists to update. A version too long for a registry version field fails the build rather than being truncated.

### Publishing a firmware image

A built board binary is published to the OCI registry the same way the toolchain images are — `docker/publish-images.sh`, driven by a Containerfile. The image it wants is the bare app image the OTA slot takes, not a flashable-at-offset-0 image: on ESP-IDF that's `dist/esp-idf/wanted-$chip-ota.bin` (`idf.py merge-bin`'s `wanted-$chip-merged.bin` sibling); on RP2350 it's `dist/nuttx/<board>-ota.bin`, produced by `utils/rp2350-package-ota.sh` as part of `make build DEFCONFIG=<rp2350 board>` (an `objcopy -O binary` of the ELF — `picotool` has no raw-bin output mode, only `uf2`/`elf`/on-device formats, so it cannot produce this artifact):

```bash
docker/publish-images.sh -b pimoroni_pico2_plus_w -i dist/nuttx/pimoroni-pico-2-plus-w-ota.bin firmware          # build + verify
docker/publish-images.sh -a ~/auth.json -b pimoroni_pico2_plus_w -i dist/nuttx/pimoroni-pico-2-plus-w-ota.bin firmware
docker/publish-images.sh -b pimoroni_pico2_plus_w -i dist/nuttx/pimoroni-pico-2-plus-w-ota.bin -c nowifi firmware
```

The reference is `$REGISTRY/wanted-engine:<version>` — `$REGISTRY` defaults to `registry.gitlab.com/mekops/wanted/wanted-engine`, so every board's firmware images share the one `wanted-engine` repository, distinguished by tag. Runners grant no privileged mode, so this runs on a developer machine, not in CI.

`docker/Containerfile.firmware.in` is a template rendered per build, since the version changes every build. It stamps six labels:

| Label | Value |
|---|---|
| `version` | The tag the image publishes under: the version below, then `-<board>`, then `-<variant>` when `-c` names one. The engine reports the version alone. |
| `firmware.board` | The board that `-b` names. |
| `firmware.variant` | The variant that `-c` names, or empty. |
| `firmware.digest` | `sha256:` plus the hash of the `.bin`. |
| `firmware.size` | The `.bin`'s length in bytes. |
| `firmware.config` | SHA-256 of the `.config` the binary was built from. |

A clean checkout of a release tag publishes under that release. Any other build publishes under the dev version stamped into the `.bin` at build time, with the `+` that an OCI tag forbids written as `.`: `X.Y.Z.g<hash>.<timestamp>`.

`firmware.config` hashes the file that `-C` names. Without `-C`, it hashes a `.config` beside the `.bin`, else `build/.config`. A build in another `BUILD_DIR` passes `-C <BUILD_DIR>/.config`, or the label names another build's configuration.

### Two builds of one release

A board whose `.config` changed is a different image, but the engine's version comes from `git describe` and so is unchanged. `-c VARIANT` names the configuration and tags the image `<release>-<board>-<variant>` — `0.15.0-rp2350-nowifi` against `0.15.0-rp2350`. The device compares tags, so two builds of one release must not share one.

The variant must match `[A-Za-z0-9._]+`. A `-` or `+` inside it would move the **release core** — everything before the first `-` — which is what the device converges on and what `verify` re-checks against the release tag. `firmware.config` records which configuration the variant name stands for, so two images tagged `cfg1` can be told apart if they were never the same build.

Publishing a variant is not a substitute for a release. A code change gets a new version; a variant says the engine code is the same and the configuration is not.

An out-of-tree board (`BOARD_DIR`) holds code that the engine's version does not cover. Its repository uses its own version as the variant, such as `0.24.0-t_lorapager-0.5.0`, so a change of board code on one engine release gets a new tag.

The two firmware labels exist because `podman` always writes the layer as a **gzipped tar**, whose digest measures the archive rather than the image inside it. A control plane reads the labels off the image config to learn the image's own digest and size, and the device unwraps the layer as it flashes. The `verify` step re-hashes the source `.bin` and fails if the label disagrees.

## OpenWrt

Routers, built as an `.apk` package from an OpenWrt 25.12 SDK, for OpenWrt 25.12 and later. Unlike NuttX and ESP-IDF, OpenWrt builds the engine as an **external package** — it compiles no engine sources into its own tree and shares no symbol namespace.

```bash
just target openwrt && just build    # -> dist/openwrt/wanted-engine-<ver>.apk
```

The **OpenWrt SDK** choice picks which SDK cross-builds the package:

| Choice | OpenWrt target | Architecture |
|---|---|---|
| `WANTED_OPENWRT_SDK_AARCH64` | `armsr/armv8` | 64-bit ARM |
| `WANTED_OPENWRT_SDK_MIPSEL` | `malta/le` | 32-bit little-endian MIPS |
| `WANTED_OPENWRT_SDK_CUSTOM` | any — you name it | auto-detected |

**The first two are generic, board-independent SDKs on purpose** — the engine is built for an architecture, not for a particular router.

For any other target, choose **custom** and give `CONFIG_WANTED_TARGET_OPENWRT_SDK_URL` either a URL to an SDK archive (`.tar.zst` / `.tar.xz`, downloaded and cached) or a path to one already extracted:

```bash
just target openwrt
just setconfig WANTED_OPENWRT_SDK_CUSTOM=y
just setconfig 'WANTED_TARGET_OPENWRT_SDK_URL="https://downloads.openwrt.org/releases/25.12.6/targets/ath79/generic/openwrt-sdk-25.12.6-ath79-generic_gcc-14.3.0_musl.Linux-x86_64.tar.zst"'
just build
```

The target, architecture, and toolchain prefix are auto-detected from the SDK's own `staging_dir` layout, so a custom SDK needs nothing else stated — which is why the engine carries no table of OpenWrt targets to fall out of date.

The SDK is downloaded and cached under `.openwrt-sdk/` on first use, and OpenSSL is staged into it once (skipped when TLS is off, which is why the qemu lane below is faster). The cache is extracted with `--no-same-owner`: the tarballs carry the build farm's uid, and preserving it leaves the SDK owned by a user that does not exist locally.

The same SDK toolchain backs the cross-architecture test lane — see [Testing Guide](testing-guide.md#cross-architecture-selftest-openwrt-qemu). Running the suite under qemu is the cheap way to catch faults that are invisible on x86: alignment, calling convention, signal handling.

## Build configuration

The engine is configured through a **Kconfig** tree at the repository root, read by the vendored kconfiglib in `tools/kconfiglib`. Configuring produces `.config` and a generated `wanted-autoconf.h` that every engine source compiles against; there is no second place a value can come from.

Each build directory owns its own `.config`, so a debug build, a cross build, and the extra-drivers lane can differ without fighting each other:

```bash
just menuconfig                  # edit this build dir's configuration
just defconfig small             # seed it from a named envelope
DEFCONFIG=openwrt just build     # seed when new or changed, then build
just savedefconfig my_board      # write the minimal diff back
```

`DEFCONFIG` and the `defconfig` / `savedefconfig` recipes name the envelope **without** the `_defconfig` suffix; the file is `configs/<name>_defconfig`.

A `DEFCONFIG` build seeds `.config` again when it names another envelope or when the envelope's contents changed since the last seed. The seed drops any `setconfig` change made in that build dir.

Editing `.config` re-runs the configure step and regenerates the header, so a changed configuration cannot leave stale values compiled in.

### Target selection

**Which target gets built is configuration, not a choice of recipe.** The `Target` menu selects linux, nuttx, esp-idf or openwrt and carries that target's build inputs; `just build` reads it and dispatches, echoing the target before anything runs.

```bash
just target nuttx                                          # linux | nuttx | esp-idf | openwrt
just setconfig 'WANTED_TARGET_NUTTX_BOARD="sim:wanted"'    # that target's input
just build
```

| Target | Input | Default | Reaches |
|---|---|---|---|
| `linux` | — | — | cmake + ninja |
| `nuttx` | `CONFIG_WANTED_TARGET_NUTTX_BOARD` | `sim:wanted` | NuttX `tools/configure.sh` |
| `esp-idf` | `CONFIG_WANTED_TARGET_ESP_IDF_CHIP` | `esp32s3` | `idf.py set-target` |
| `openwrt` | the **OpenWrt SDK** choice — see below | `aarch64` | the OpenWrt SDK packaging script |

**Boards and SDKs are pass-through strings, never enumerated here.** `sim:wanted` reaches `configure.sh` verbatim and the engine holds no opinion about which boards exist — modelling them would be a second source of truth that drifts from the vendor tree. The same string selects the simulator or real hardware; what differs for hardware is the toolchain container, which the host `Makefile`'s `build` target picks on its own by reading the seeded `.config` (`CONFIG_WANTED_TARGET_ESP_IDF_CHIP` / `CONFIG_WANTED_TARGET_NUTTX_BOARD`) — no per-board `make` target.

Because `.config` is per build directory, two targets can be configured side by side:

```bash
BUILD_DIR=build-mips just target openwrt
BUILD_DIR=build-mips just setconfig WANTED_OPENWRT_SDK_MIPSEL=y
BUILD_DIR=build-mips just build      # .apk, while build/ stays on linux
```

The cost of configuring rather than naming the target is that a stale `.config` builds something other than what you expected. That is why the target is echoed at the top of every build.

### Selecting the compiled-in launch config

`WANTED_DEFAULT_CONFIG` names the launch config the build embeds — see [Configuration Reference → the compiled-in default](configuration-reference.md). A board defconfig may point this at a **bring-up config**, which carries a board's structure — its console, drivers, mounts and storage root — and nothing about where the device is deployed. A board directory's defconfig does this with `/board/config.json`.

**No config in this repository carries a device identity or a control-plane address**, and none should. A device receives its device id, trusted key, manager address and registry address from a provisioning blob placed under the supervisor's storage root. The supervisor writes the addresses to an overlay beside that blob, and the engine merges the overlay into the supervisor's grants on the next `reload-supervisor` — so an image carries no site configuration and one image enrols against any site.

That is why the same image is publishable for every deployment: there is no per-device build, and no override step before publishing one.

Two exceptions exist and are deliberate. `configs/bringup-rp2350-serial.json` names a `serial://` manager, because a UART port is a hardware binding rather than an address a blob can supply. `configs/bringup-esp32s3.json` names sockets `s` and `st`, which are socket-driver test fixtures rather than a control plane.

An address *may* still be pinned by hand, and a pinned one wins: the engine merges the blob's overlay only into sockets the launch config leaves unset. On OpenWRT that is what a UCI `manager`/`registry` does — see [the packaging README](../packaging/openwrt/README.md). Pin one only when a device must reach a specific endpoint regardless of what it is enrolled against.

**Historical note.** Bring-up configs once carried a placeholder device id and trusted key, and a rebuild that picked up the stock config could silently ship a placeholder identity to a deployed device — which happened, and took a board's control-plane uplink dark until it was recovered over SWD. Two changes closed it: the identity fields are gone from every config, and a low-order or all-zero trusted key is now refused at both the supervisor's provisioning layer and the engine's verifier, so such a key can no longer be silently trusted. See [Security Model → device identity and key custody](security-model.md#2-device-identity-and-key-custody).

### How the tree is split

One menu, three files:

```
Kconfig            top level — sources both; what `just menuconfig` opens
├─ Kconfig.target  how to build it: target, board, SDK
└─ Kconfig.engine  what the binary IS — host-agnostic, sourced by hosts
```

`wanted-autoconf.h` is generated from `Kconfig.engine` alone while `.config` spans the whole tree. So an SDK URL or a board string never reaches a translation unit, and no engine source can test a build-orchestration symbol; the build system reads those off `.config`, which it already parses.

The split exists for the hosts. NuttX and ESP-IDF compile engine sources into their own trees and source `Kconfig.engine`, not the top level — they have answered the target question by existing, and asking again would give the build two answers. A `Target` menu in the shared file would have contradicted that.

### General and host-build options

Two menus hold the compilation knobs, split by the same rule as the files:

**General** (`Kconfig.engine`) is for options that change the binary, so every host gets them:

| Symbol | Default | Effect |
|---|---|---|
| `CONFIG_WANTED_DEBUG_TRACES` | `n` | Compiles in the `DEBUG_TRACE()` call sites — VFS routing, wapp lifecycle, driver open/close. Off, they expand to nothing. A development aid, not an operational log: the traces bypass the per-wapp log capture and are verbose enough to change timing on a constrained target. |
| `CONFIG_WANTED_WAMR_INTERP_CLASSIC` / `CONFIG_WANTED_WAMR_INTERP_FAST` | classic | The WAMR interpreter, one per firmware image. Fast translates each function at load and runs wapp code about 1 to 3 times faster. Each loaded module then keeps the translated code in RAM, several times its code section. |

Each target applies the interpreter choice in its own build:

- **Linux and OpenWrt:** CMake reads the symbol from the build directory's `.config`.
- **ESP-IDF:** the symbol comes from the board defconfig. `just build` writes `sdkconfig.wamr-interp` from it, and the component stops the configure step when sdkconfig selects the other interpreter.
- **NuttX:** the app Makefile reads the engine configuration that `DEFCONFIG` seeds. Without `DEFCONFIG`, the app keeps the previous engine configuration. To change the interpreter, remove the engine objects and `autoconf/.config` in `apps/system/wanted`, then build again.

**Host build options** (`Kconfig.target`, shown for the linux and openwrt targets) drive CMake and never reach a translation unit — NuttX and ESP-IDF run no CMake of ours and could not honour them:

| Symbol | Default | Effect |
|---|---|---|
| `CONFIG_WANTED_BUILD_COVERAGE` | `n` | `--coverage -O0` across every target, so `just coverage` can report. Applied before any target is defined, so the engine library is instrumented too — not just the test binary. |
| `CONFIG_WANTED_BUILD_STATIC_CLI` | `n` | Links `wanted-cli` with `-static`. Needs a static OpenSSL if secure sockets are on, and glibc still wants its shared NSS modules to resolve hostnames — see the symbol's help. |
| `CONFIG_WANTED_EXTRA_DRIVERS_DIR` | `""` | An out-of-tree driver tree; see [Out-of-tree drivers](#out-of-tree-drivers). |

### Resource limits

The static memory envelope is set here. Every symbol is prefixed `CONFIG_WANTED_` without exception — engine and host symbols reach the same translation unit on NuttX and ESP-IDF, and an unprefixed name is a collision waiting to happen.

| Symbol | Default | Sizes |
|---|---|---|
| `CONFIG_WANTED_MAX_WAPPS` | 3 | concurrent wapp instances (and, via the log slots, the per-wapp log rings) |
| `CONFIG_WANTED_WASM_STACK_SIZE` | 8192 | per-instance operand (interpreter) stack |
| `CONFIG_WANTED_WASM_HEAP_SIZE` | 0 | per-instance app heap |
| `CONFIG_WANTED_WASM_MAX_MEMORY_PAGES` | 1 | per-instance linear-memory ceiling, in 64 KiB pages (`0` = uncapped) |
| `CONFIG_WANTED_MAX_PATH_LEN` | 256 | VFS path buffers |

Driver allocation sizes that size a static structure are configurable too, under their own submenu: the pipe ring and pipe count, the per-wapp log capacity, and the log mount's open-handle table. Driver *behavioural* knobs (poll intervals and the like) stay local to their driver — the criterion for appearing in the configuration is whether the value sizes an allocation.

### Selectable drivers

Drivers a launch config reaches by name can be deselected, which drops their source, their factory-table row, and their declaration together. `9p` and `inflate` also drag the vendored c9 and uzlib libraries out of the build, so they are the two largest wins. The VFS core — `tarfs`, `devfs`, `netfs`, `procfs`, plus `null`/`log`/`pipe`/`stdio`/`virtual` — is mandatory and carries no symbols.

The hardware and update drivers are core code behind their own symbols, so a target compiles in only what it can serve:

| Symbol | Default | Deselect when |
|---|---|---|
| `CONFIG_WANTED_VFS_GPIO` | off | the target drives no pins, or nothing granted needs them |
| `CONFIG_WANTED_VFS_UART` | off | no wapp is granted a serial port |
| `CONFIG_WANTED_VFS_FB` | off | no wapp is granted a screen |
| `CONFIG_WANTED_VFS_FB_OBSERVE` | off | nothing needs to watch a screen it does not write; each observer costs one more copy of the screen |
| `CONFIG_WANTED_VFS_GRAPH` | off | no wapp draws through display lists; costs two copies of every granted list and the render strips |
| `CONFIG_WANTED_VFS_INPUT` | off | no wapp is granted a keyboard or encoder |
| `CONFIG_WANTED_VFS_INPUT_INJECT` | off | nothing needs to write events into a device; an `inject` grant lets its holder type on the device, so leave it off outside test and simulator builds |
| `CONFIG_WANTED_VFS_BLE` | off | no wapp uses BLE; on ESP-IDF enables the NimBLE host stack and its `gatt` (`CONFIG_WANTED_BLE_GATT`), `scan` (`CONFIG_WANTED_BLE_SCAN`), `central` (`CONFIG_WANTED_BLE_CENTRAL`), and `l2cap` (`CONFIG_WANTED_BLE_L2CAP`, needs `gatt`; sizes NimBLE's channel count and large message pool from `CONFIG_WANTED_BLE_L2CAP_MAX_CHANNELS` and `CONFIG_WANTED_BLE_L2CAP_MSYS_BLOCKS`) roles, plus `CONFIG_WANTED_BLE_MAX_CONNECTIONS` (1 or 2) |
| `CONFIG_WANTED_VFS_OTA` | on | the host has no A/B mechanism to update into — the OpenWrt defconfig deselects it, since that host updates through its package manager |
| `CONFIG_WANTED_VFS_SOCKET_LISTEN` | off (on for OpenWrt) | no wapp serves a socket |

A launch config that names a driver the build did not compile in fails the launch rather than resolving to a stub, which is the point of the gate.

### A wapp's memory

Three engine-controlled regions are passed to WAMR per instance:

- **Operand stack** (`WASM_STACK_SIZE`) — the interpreter's evaluation stack, in host memory, **outside** linear memory. Distinct from the wapp's C aux stack, which lives inside linear memory and is fixed by the wapp's own linker (`wasm-ld -z stack-size`).
- **App heap** (`WASM_HEAP_SIZE`) — memory WAMR adds to the **linear memory** of each instance, for a module that imports `malloc` from the host. Off by default: a WASI wapp allocates from its own libc heap. When on, every wapp that does not export `malloc` and `free` takes the whole size, and `/proc/wapps/<name>/memory` counts it.
- **Linear memory** (`WASM_MAX_MEMORY_PAGES`) — the memory the wapp actually addresses: its data, C aux stack, and libc heap. Enforced two ways: WAMR bounds `memory.grow` to the cap at runtime, and the engine refuses at load any image whose declared *initial* memory exceeds it (otherwise WAMR clamps the cap up to the module's initial, letting a large initial bypass the runtime bound). `0` disables both. The engine reads the initial pages from the image's memory section before the load: WAMR collapses a module containing no `memory.grow` to a single page of the size it uses (`WAMR_BUILD_SHRUNK_MEMORY` is on by default), and a count read after the load would let such a module past any cap.

### Defconfigs

`configs/` holds two kinds of defconfig. **Envelopes** describe a capacity class; **boards** describe a specific target and additionally pick its supervisor and install paths.

| Envelope | Target class | wapps | stack / heap | linear cap |
|---|---|---|---|---|
| `tiny` | no-PSRAM (ESP32-WROOM, ~180 KB internal RAM) | 2 | 4 KiB / 4 KiB | 1 page |
| `constrained` | ~512 KB RAM, PSRAM (ESP32-WROVER/NuttX) — the defaults | 3 | 8 KiB / 8 KiB | 1 page |
| `small` | routers (128 MB–1 GB) | 16 | 64 KiB / 256 KiB | 16 pages |
| `big` | Linux / cloud | 64 | 128 KiB / 1 MiB | uncapped |

| Board | Host | Notes |
|---|---|---|
| `xiao_esp32s3` | ESP-IDF | ESP32-S3, octal PSRAM, app heap off, linear memory capped at 2 pages so a full house fits the 8 MB part; `-storage` variant trades wapp slots for persist space |
| `esp32-esp-idf` | ESP-IDF | classic ESP32, quad PSRAM, 4 MB flash, single-factory-app layout, internal-RAM worker stacks |
| `openwrt` | OpenWrt | packaged `.apk`; supervisor read from its install path |

A board defconfig exists only where the board needs something an envelope does not give it — a launch config, an install path, a supervisor choice, or a limit the envelope gets wrong.

| Board | Host | Notes |
|---|---|---|
| `rp2350_feather` | NuttX | Adafruit Feather RP2350, 8 MB PSRAM; PSRAM backs the large allocations, but worker stacks and slot tables still come out of internal SRAM, which is what bounds the wapp count |
| `pimoroni_pico2_plus_w` | NuttX | RP2350 + PSRAM; the same limits as `small`, carried for its launch config |

A defconfig seeds a build directory that has no `.config` yet; it never overwrites an existing one, so a configuration you edited is not silently replaced by a rebuild.

**Keep the target out of a defconfig.** `just savedefconfig` records whatever the build directory holds, including `CONFIG_WANTED_TARGET_*` if you changed it — but an envelope describes a capacity class, not a target, and the two are independent axes. A stray target line is harmless in practice (a host reading `Kconfig.engine` drops it silently, which is the right answer there) but it makes the file claim something it does not mean. Save envelopes from a directory left at the default target, or delete the line.

### Supervisor variant

Which supervisor the engine boots is part of the configuration rather than a build flag:

```bash
just supervisor-variant wsh      # sheriff | wsh | selftest
```

The choice sets the image path. A package that installs the image elsewhere sets `CONFIG_WANTED_SUPERVISOR_IMAGE_PATH` to an absolute path, which wins — that is for where the image *lives*, not which one it is.

### Hosts that build the engine themselves

NuttX and ESP-IDF compile engine sources into their own trees. They read **`Kconfig.engine`**, not the top-level `Kconfig`, and generate the engine's header from an engine `.config`; their own Kconfig files carry only the **edges** that cross into host symbols (`depends on NET`, `select CRYPTO_MBEDTLS`). The engine's own tree must never reference a host symbol: it is also read standalone, and kconfiglib resolves an unknown symbol to `n` with at most a warning — a feature would disappear with nothing to show why.

The host also decides what only it can know. NuttX's `CONFIG_SYSTEM_WANTED_TLS` sets the engine's `WANTED_VFS_SOCKET_TLS` for it, so a board built without mbedTLS cannot meet an engine that assumed TLS was there — rather than each board defconfig restating the answer.

OpenWrt instead builds the engine as an external package and shares no symbol namespace at all. `src/include/wanted-host-guard.h` catches what a preprocessor can there — a self-contradictory configuration, or a build that never ran the Kconfig step. A missing host library still surfaces at link time.

### Measuring the footprint

- `just sizes` reports each defconfig's per-wapp and worst-case memory — plus the build dir's own `.config`, as a final row, so a configuration you have edited is measured alongside the envelopes it derives from. `just sizes current` reports that row alone, and is what `menuconfig`, `defconfig` and `olddefconfig` run once they have written a `.config`, so a limit change is priced as it is made. It also narrows to the ABI the configured target actually builds for, derived from the target half of the tree — an extracted OpenWrt SDK is asked directly for its toolchain triple, and when neither that nor the SDK/board name settles it, both ABIs are shown with the reason. The full survey always shows both, since a defconfig carries no target. Both cover the host (LP64) and 32-bit embedded (ILP32) ABIs, measured from the real engine structs, but it's just approximate value (e.g. wamr overhead is arbitrary worst case value), it doesn't actually measure the whole runtime overhead on specific hardware, using specifc compiler, just the struct sizes.
- `just memcap` is a negative test that verifies the `WASM_MAX_MEMORY_PAGES` cap actually bounds a wapp's `memory.grow`. It builds the engine at a one-page and a four-page cap and drives three wapps over the console: `bigmem` grows past one page and reports whether the runtime growth cap refused it, `biginit` declares four *initial* pages, which the engine must refuse at load time rather than at growth, and `bigstatic` declares four initial pages of static data and never grows, so WAMR shrinks it, and the engine must still refuse it.

What the report's three figures mean:

| Figure | Definition |
|---|---|
| per-wapp footprint | the per-wapp structs (`wapp_t`, its slot, the VFS/WASI/WAMR contexts, the log ring) plus the WASM stack, the WASM app heap, the worker thread's native stack, one linear-memory page, and an approximate WAMR overhead |
| engine overhead | the fixed boot and config structures (`wantedConfig_t`) |
| worst case | engine overhead + `MAX_WAPPS` × per-wapp footprint |

The struct and limit sizes are exact, measured from the real headers. Two addends are deliberately estimates, so the total is a usable ballpark rather than a floor that ignores the runtime: the linear-memory floor is one 64 KiB page, the minimum an instance reserves, so scale it up for a module declaring N initial pages; and the WAMR overhead is an order-of-magnitude figure for per-instance bookkeeping (module instance, function/global/table instances, exec-env struct) that grows with module complexity. Still excluded: the per-image writable module copy, which is the size of the `.wasm` itself.

## Out-of-tree drivers

A driver written for one deployment — a router's config store, a site-specific sensor bus — does not have to live in this repo to be linked into a target. Point the build at a source tree that supplies `ExtraDriverTable()` and its entries join the launch-config driver names:

```bash
just setconfig 'WANTED_EXTRA_DRIVERS_DIR="/path/to/tree"'
just build
```

The tree's `CMakeLists.txt` defines a library target named `wanted_extra_drivers`; the engine adds its headers to that target. The coupling is source-level — the tree is compiled as part of this build against `vfs-drivers.h`, so there is no binary ABI to keep stable, and no runtime loader. `test/extra-drivers/` is a minimal working example. With the option unset, a default `ExtraDriverTable()` returning `NULL` is compiled in.

A driver named `battery` also feeds `/proc/power`. The engine opens it with a NULL `wapp` and the options `devices=main`, reads `main/online`, `main/status` and `main/capacity`, and destroys it, on each read of the node. Its init must accept that, beside the instances that wapps hold. A board without such a driver, or one that runs on external power only, sets its own source with `PowerSourceSet` (`src/include/power-source.h`) in `BoardInit()`.

Two properties are worth stating plainly:

- **The extra table is searched last** — core names first, then the platform's, then the extra tree's. A tree claiming `wanted`, `socket`, or any other core name cannot shadow it.
- **An extra driver runs at full engine privilege.** Living outside this repo keeps it out of core review; it does not put it outside the trust boundary. A fault in it faults the engine. For a driver that should be isolated instead, run it as a 9P server process and grant the wapp a `9p` mount — `unix://<socket-path>` reaches one on the same box.

## Target quirks worth knowing

Constraints found on real hardware, each of which a port can otherwise rediscover the slow way.

### Stopping a wapp is cooperative everywhere

No target uses `pthread_cancel` — it is unreliable on NuttX and leaves WAMR state half-torn-down elsewhere. `PlatformWappStop` sets the per-instruction terminate flag (`WantedWappTerminate`) and then signals the worker so any host call it is parked in returns early; the interpreter sees the flag at the next instruction boundary, aborts the in-flight WASM call, and the thread unwinds through `WA_threadEnd` on its own stack. That terminates a wapp spinning in pure compute and one blocked indefinitely in I/O alike.

Two details are not obvious. The signal is **`SIGUSR2`**: WAMR reserves `SIGUSR1` for its own blocking-op wakeup and keeps it masked on every wasm thread, so a `SIGUSR1` sent to a worker is never delivered. And on **NuttX the signal wakes a sleep but the sleep still reports success**, so the timer return alone cannot distinguish an interrupt from an elapsed wait — the handler records the interrupt on the worker's own slot and `PlatformClockNanoSleep` consumes it to report `EINTR`. On **Linux** a signal that lands while the worker is between two sleeps of a polling wait ends no sleep, so the stop also raises the wake descriptor, which those waits check after every sleep. ESP-IDF wires no signal wakeup at all, so a worker blocked in a host call unwinds once that call returns.

### The ready event

Each wapp owns a ready event, `plat_ready_t`, which a driver raises when a call the wapp is blocked in may now proceed. `PlatformReadyWait` sleeps until a raise (answers `0` and consumes it), a stop (`-EINTR`, and every later wait answers the same) or the timeout (`-ETIMEDOUT`). A raise that comes before the wait ends it at once, so a change between a driver's check and its wait is not lost. The event is separate from the wake descriptor and does not replace it: the drivers that watch a socket, a UART or an input device still use the descriptor.

`PlatformWappStop` calls `PlatformReadyStop` on every target, because a pthread condition wait is not ended by a signal. `platform/posix/ready-event.c` implements the event over a mutex and a condition variable with a monotonic clock, and every target links it; a platform whose condition variable has no monotonic clock waits on the wall clock.

### Worker stacks and scheduling

Every platform sets the worker's native C stack **explicitly** from `CONFIG_WANTED_WASM_WORKER_STACK_SIZE`, floored at `PTHREAD_STACK_MIN`, rather than taking the host default: the classic WAMR interpreter is recursive and the WASI/VFS host calls add frames, so an RTOS default (NuttX's `CONFIG_PTHREAD_STACK_DEFAULT` is ~2 KB) overflows the moment real wasm runs, while glibc's 8 MB is wasteful.

The supervisor runs **one scheduling step above** the wapps it manages, so it can always preempt and terminate a runaway. Priorities are set explicitly rather than inherited — a wapp is launched from the supervisor's own elevated thread, and inheriting would lift it to the supervisor's priority and defeat exactly that. A host that forbids real-time scheduling (Linux without `CAP_SYS_NICE`) returns `EPERM`; every thread then falls back to default scheduling, where the host scheduler time-slices anyway.

### The execution watchdog

A wapp must not keep the CPU from the other wapps or from the board's own services. A watchdog thread runs one scheduling step above the wapps and ends a wapp whose run between two waits exceeds `CONFIG_WANTED_WAPP_BURST_MS` (3 s by default). It ends the wapp through `PlatformWappAbort`, interrupting a blocked host call the same way `PlatformWappStop` does; the wapp reports `failure` and its neighbours keep running. The supervisor is not watched.

The supervisor runs above the wapps, so a long run of it keeps the idle task of its core from running, and a board whose watchdog watches the idle task resets. After `CONFIG_WANTED_SUPERVISOR_RUN_MS` (500 ms by default) without a wait, its next system call therefore waits for one scheduler tick (`WappBurstPause`). The pause needs a system call: a single call that keeps the CPU for seconds, or a computation without calls, is not interrupted.

A run is the thread's CPU time where the platform has a thread CPU clock (`PlatformThreadCpuClock`). Linux reads a running thread's clock live. ESP-IDF samples the FreeRTOS run-time counter and the task state at each wait and each scan. An interval with a still counter counts in full when the task was on a core at both of its samples, so a thread that never yields is still charged. A slice counts in full when it ends, less what those intervals already charged for it, so a preempted thread is not charged. This needs `CONFIG_FREERTOS_USE_TRACE_FACILITY` and `CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS`, which `CONFIG_WANTED_ESP_CPU_STATS` (off by default) turns on, and the ESP timer as the run-time stats clock (`CONFIG_FREERTOS_RUN_TIME_STATS_USING_ESP_TIMER`, the default; the build stops on any other); without them a run is wall time. NuttX adds to a thread's run time only when it is switched out, so a thread that never yields would read a frozen clock; there a run is wall time, and time the wapp spends preempted counts against it.

A wait resets the run only when it blocks for at least a millisecond, so a loop of calls that return at once, such as `poll()` with a zero timeout, is still ended. `PlatformReadyWait`, `PlatformNetWaitReadable` and `PlatformClockNanoSleep` are waits on every platform; so are a socket's connect, receive, send and accept, 9P I/O and reconnect waits, a framebuffer flush or refresh, a LoRa CAD or transmit, a Wi-Fi scan, and on ESP-IDF a wait for the flash or OTA helper. Any other call that can block a wapp thread must be wrapped in `WappBurstWaitBegin` and `WappBurstWaitEnd`. The wrappers find the wapp through `PlatformThreadSetData`.

The watchdog scans every quarter of the shortest budget in force, so it ends a run at most a quarter of the default budget plus 50 ms after its budget (`WAPP_BURST_END_LATENCY_MS`). A launch config may set one wapp's budget with `burstMs`, up to `CONFIG_WANTED_WAPP_BURST_MAX_MS`. Keep that ceiling plus the end latency below the platform's task watchdog timeout, or the board resets before the engine ends the wapp; the ESP-IDF build checks it with a 100 ms margin. `CONFIG_WANTED_EXEC_WATCHDOG=n` removes the watchdog.

### ESP-IDF pins a wapp that uses the FPU

ESP-IDF saves FPU registers lazily on its dual-core Xtensa targets, so it pins a task to its current core the first time the task uses the FPU. The engine starts wapp threads unpinned, and a wapp that does floating-point arithmetic, including in interpreted wasm, stays on whichever core it was on at that moment for the rest of its run. A board that pins a busy task of its own to one core at a higher priority than the wapps, such as a display renderer, then gives a wapp that lands there only the time that task leaves. `CONFIG_WANTED_ESP_WAPP_CORE` pins every wapp thread except the supervisor's to one core at creation; -1, the default, leaves them unpinned.

### The classic ESP32 cannot read flash while a wapp holds PSRAM

On the classic ESP32 an SPI-flash read disables the flash/PSRAM cache globally, and a read issued while another task holds live PSRAM returns corrupt data — LittleFS reports `LFS_ERR_CORRUPT`. This single hardware behaviour shapes three decisions:

- **An in-RAM image cache** (`platform/nuttx/api/registry.c`) reads every registry image into RAM at boot, while only the supervisor is live and flash reads are still safe, and serves every later launch RAM-to-RAM. Masters live for the device lifetime; each launch gets its own copy. An image installed *after* the first launch and started while another wapp runs still falls back to a flash read.
- **A bounce buffer** in `platform/posix/wapps-image.c`, static so it lives in `.bss` and therefore internal RAM: the SPI-flash MTD read target cannot itself be PSRAM, so bytes are read into internal RAM and copied into the (possibly PSRAM) image buffer by the CPU.
- **The registry moves off internal flash** on that board — onto an SD card over a separate SPI peripheral, whose reads never disable the cache. The supervisor image stays in a read-only ROMFS, which is a cache-window read and coherent with PSRAM.

ESP-IDF's `esp_ota_*` calls hit the same class of problem from the other side: the cache-freeze safety check aborts if it observes a PSRAM-stacked caller. Both the OTA path and the flash registry proxy their calls through a dedicated helper thread with an ordinary internal-DRAM stack, so it does not matter which thread invoked the entry point.

### PSRAM alignment and heap fragmentation

Allocations from the classic ESP32's PSRAM heap are made **explicitly 8-byte aligned** (`heap_caps_aligned_alloc`): plain `heap_caps_malloc` guarantees only that heap's block granularity, which is not a multiple of 8, and WAMR's GC allocator requires 8-byte alignment on its heap-struct buffer.

On RP2350 the SRAM and PSRAM share one merged segregated-fit heap, which starts fragmenting the instant any other subsystem allocates — chipping the one giant PSRAM free node into pieces well under 1 MiB before a multi-megabyte probe ever runs. `PlatformExtramEarlyInit` exists to grab the pool before that happens. The ESP32 needs no such call, since its PSRAM is a separate `heap_caps` pool from boot.

### A preopen confines every path, by the kernel on Linux and by text elsewhere

On Linux, opens, and the parent directory of every rename, mkdir, rmdir and unlink, resolve beneath a preopen with `openat2(RESOLVE_BENEATH)`, which rejects absolute paths, escaping `..`, and — the case a read-only flag cannot close — a symlink inside the host directory pointing outside it. There is deliberately **no plain-`openat` fallback**: on a kernel without `openat2` (< 5.6) the syscall returns `ENOSYS` and the open fails loudly. A sandbox that cannot be enforced must deny, not degrade.

NuttX and ESP-IDF have no counterpart, so `pathStaysBeneath` checks the path text: an absolute path, or one whose `..` components climb above the directory descriptor, returns `-EXDEV`. The text check does not see symlinks. LittleFS and FAT have none; on the NuttX simulator a symlink in the host directory is followed.

### ESP-IDF filesystem and radio quirks

The `joltwallet/littlefs` port **hard-asserts and aborts the device** when `lfs_file_read_`/`lfs_file_write_` is called on a handle opened without the matching access bit, where a POSIX filesystem would return `EBADF` — so the driver tracks the access mode itself and rejects a mismatch before it reaches the filesystem. Its `fstat` also reads the on-disk directory entry rather than the open handle's live size, so a size check against a handle with unflushed writes sees the last-synced size until something flushes littlefs's write cache.

LittleFS refuses to rename or unlink a file that any wapp has open, with `EBUSY`. Replacing a file by rename therefore needs its readers to close it first.

NimBLE sends an L2CAP credit from the same small message pool as outgoing frames, ignores a failed allocation, and never sends that credit again, which stops the channel for good. `platform/esp-idf/ble.c` keeps one block per channel and one spare out of the pool and releases one just before each credit. When none is left it closes the channel, or drops the link when the close request finds no memory either, so the peer sees the fault.

On the radio, a WPA2/WPA3-transition AP commonly expects a **PMF-capable** client even when it does not require one; leaving `pmf_cfg` zeroed made a real AP reject the very first 802.11 open-auth frame with `AUTH_EXPIRE`, before the WPA2 handshake started. The `/dev/wifi` status read is also a latch **per connection state, not per fd**: a poll loop that writes `connect` once and then only reads must still observe the disconnected→connected transition, which a plain one-shot-per-write latch misses (that shape works on NuttX only because its connect blocks synchronously).

The firmware digest is read straight out of the image descriptor rather than through `esp_app_get_elf_sha256()`, whose RAM copy is sized by `CONFIG_APP_RETRIEVE_LEN_ELF_SHA` — 9 of the 64 hex digits by default — and truncates silently. A truncated prefix compares cleanly and would confirm the wrong image.

`/dev/ota`'s `pending_digest` comes from the same field of the *staged* slot's descriptor, so it is the exact value `/proc/wanted`'s `digest` reports after that image boots. **It is not the digest of the downloaded bytes**: that hashes the `.bin` an updater fetched, this hashes the ELF the image was built from, and comparing one against the other can only ever fail. Reported only while a swap is scheduled — the inactive slot otherwise holds whatever an older or abandoned write left behind.

**Probation is the bootloader's to grant, and OTA never replaces the bootloader.** `esp_ota_set_boot_partition()` writes the staged slot as `ESP_OTA_IMG_NEW`, and it is the bootloader that turns that into `ESP_OTA_IMG_PENDING_VERIFY` on the first boot — but only when it was itself built with `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`. A board first flashed from a build without it keeps that bootloader for life: the option in a later app's `sdkconfig` changes nothing, the staged image comes up `ESP_OTA_IMG_VALID`, and an image that hangs is committed permanently with no way back but USB. Because the state cannot be told apart from a normally confirmed image, the engine does not rely on it: `PlatformOtaCommit` records the slot awaiting its first boot under an NVS key, and the revert timer arms on that record as well as on `PENDING_VERIFY`. Where there is no probation to cancel, the revert sets the boot partition to the displaced slot by hand. The record names the slot, so booting the displaced image never arms a revert against a working slot. **NVS, not RTC memory:** one image writes the record and the next reads it, and a `RTC_NOINIT_ATTR` address is assigned per link — the two builds an update spans need not agree on it, whereas a key does. It also survives power loss, so an image left unconfirmed when power is pulled still gets its revert on the way back up. The seam initialises NVS itself, since `PlatformOtaInit` runs before whoever else would.

Finally, the console VFS is routed through the interrupt-driven driver so `read(stdin)` blocks. With the default non-blocking console, a supervisor shell's `getline()` spins returning nothing and never assembles a command line. The peripheral differs by board — USB-Serial/JTAG on the S3, UART on the classic part — but both need their blocking driver installed.

### TLS is client-side only

Neither the OpenSSL nor the mbedTLS body branches on direction: both unconditionally run a client-mode handshake, so a secure transport cannot serve. `PlatformNetListen` rejects one for want of a server certificate and key. mbedTLS is used raw rather than through ESP-IDF's `esp-tls`, because `esp_tls_conn_new_sync` unconditionally opens and connects its own socket and cannot wrap an fd it did not open. No CA bundle is provisioned — verification is `MBEDTLS_SSL_VERIFY_NONE`, which proves the handshake and record layer and nothing about peer identity.

## Porting to a new platform

1. Create `platform/<name>/`. If the target is POSIX-like, link `platform/posix/` and implement only the deltas (thread/stop model, memory stats, secure sockets if any, registry-backend glue, entry point); otherwise implement every `Platform*` symbol from `platform.h` yourself, with `platform/dummy/` as the model for a from-scratch port. Either way, no stubs.
2. Provide a stop mechanism that **interrupts a blocked host syscall**, not just a cooperative flag.
3. Implement a registry store (filesystem, flash, or in-memory) behind `registry_store_t` in `platform/include/registry-store.h`, and return it from `PlatformRegistryStores`. Every rule above the store lives in `src/registry.c`.
4. Wire the build (`WANTED_PLATFORM=<name>`) and a board/app entry point.

The NuttX port is the reference for a constrained target. Its findings carry over: keep `wamrData_t` opaque and reach it through the `WantedWappTerminate` accessor; avoid VLAs; avoid `scandir` and GNU extensions (use `opendir`/`readdir`/`qsort`); confirm `CONFIG_INTERPRETERS_WAMR_THREAD_MGR` so `wasm_runtime_terminate` takes effect, and that thread cleanup does not rely on `pthread_cleanup_push`.

## See also

- [Architecture](architecture.md) — where the platform seam sits in the system.
- [Testing Guide](testing-guide.md) — the same suites run on Linux and the NuttX sim.
