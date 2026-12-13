# Development docker image for Wanted Engine

For building and CI use.

## Usage for local dev

There is a helper script in the root directory of this project (`run-docker.sh`).
Just run it without parameters. Your `$PWD` needs to be set in the root directory of the project.

## Building the image for multiple platforms

The toolchain images (this one, `wapp-sdk` and `esp-idf`, below) are built and pushed with
`docker/publish-images.sh`, which builds a real **manifest list**, verifies each
platform leg actually runs, and pushes only if given an authfile:

```sh
docker/publish-images.sh                        # build + verify all three, no push
docker/publish-images.sh -a ~/auth.json          # ... and push all three
docker/publish-images.sh -a ~/auth.json build    # just this image
```

The version tag comes from the image's own `LABEL version=`, so it can never
drift from the Containerfile. Needs `qemu-user-static` + `binfmt-qemu-static`
installed for the foreign arch.

`-t` instead of `--manifest` is the trap this script exists to avoid: `podman
build --platform a,b -t NAME` does **not** produce a manifest list — it
overwrites one leg's tag with the other, silently leaving a single-arch image
behind. `podman manifest push` without `--all` is the other one: it pushes the
index but can leave a foreign-arch leg's blobs behind in the registry.

Platforms are limited to `amd64` and `arm64` — the same two Linux arches the
other MekOps toolchain images publish host binaries for.

Note the base image is referenced fully qualified (`docker.io/library/...`). An
unqualified short name is resolved against **local storage first**, so an
explicit `--platform` build can silently pick up a same-named image of the wrong
architecture.

`semgrep` does not work on the `arm64` leg: the package installs but its CLI
wrapper falls through to `semgrep-core`'s argument parser. CI runs on amd64 and
the job is `allow_failure`, so this only affects local scans on arm64 hosts.

## Wapp SDK image (`Containerfile.wapp-sdk`)

The wasm toolchain image — the **only** image that can build a wapp. The main
build image above carries no wasm toolchain at all, so wapps, the supervisor
TARs, and sheriff are all built here.

It ships wasi-sdk (C/C++), Zig, TinyGo (+ host Go), Rust, and Wasmtime, each
pinned by version and per-arch SHA-256. It has `make` but **no `just`**, so its
builds are driven by the plain Makefiles (`wasm/supervisor/Makefile`,
`wapps/Makefile`) — that is what CI's `build-wasm` job and the root Makefile's
`wasm` / `supervisor` / `wapps` / `sheriff` targets invoke.

It is also the published `FROM` base for wapp authors' multi-stage builds (see
`docs/wapp-authoring.md`) and for `sheriff/Containerfile`.

Built and pushed the same way as the main image, via `docker/publish-images.sh
-a <authfile> wapp-sdk` (see above). Bump the `LABEL version=` when changing the
image — `.gitlab-ci.yml` and `sheriff/Containerfile` both reference an explicit
tag, so a rebuilt tag must never change content.

### Changelog

#### 0.1.1

- publish as a multi-arch manifest (`amd64` + `arm64`); 0.1.0 was amd64-only

#### 0.1.0

- initial image: wasi-sdk 33, Zig 0.14.1, TinyGo 0.41.1 (Go 1.26.4), Rust 1.96.0, Wasmtime v44.0.1, wabt

## OpenWrt SDK image (`Containerfile.openwrt-sdk-aarch64`)

The build image plus the generic aarch64 OpenWrt SDK (25.12.6, `armsr/armv8`)
at `/opt/openwrt-sdk`, with libubox and uci already cross-built into it. CI's
`selftest-openwrt-qemu` job runs in it, so the job downloads no SDK and
compiles no SDK package. `OPENWRT_SDK_AARCH64` points
`packaging/openwrt/sdk-env.sh` at the SDK.

The SDK is copied from OpenWrt's `openwrt/sdk:armsr-armv8-25.12.6` image, which
fetched it and checked it against the release signing keys. The feeds that
libubox and uci build from are pinned in the SDK's `feeds.conf.default`. The
toolchain runs on x86_64 only, so the image is built for `linux/amd64` alone.

Its `LABEL version=` is the SDK release it carries. Build it after the
`build` tag it starts from is published:

```sh
docker/publish-images.sh -a ~/auth.json openwrt-sdk-aarch64
```

### Changelog

#### 25.12.6

- initial image: build 0.7.1 with the OpenWrt 25.12.6 armsr/armv8 SDK, libubox
  and uci staged

## Firmware images (`Containerfile.firmware.in`)

The same script publishes a built board binary as an OCI image:

```sh
docker/publish-images.sh -b <board> -i <path/to/wanted.bin> firmware
docker/publish-images.sh -a ~/auth.json -b <board> -i <path/to/wanted.bin> firmware
docker/publish-images.sh -b <board> -i <path/to/wanted.bin> -c nowifi firmware
docker/publish-images.sh -b <board> -i <path/to/wanted.bin> -C <build-dir>/.config firmware
```

Single-arch and one layer, at `<registry>/wanted-engine:<release>-<board>[-<variant>]`
— one repository for every board, told apart by tag. The Containerfile is a template rendered per build, since
a firmware version changes every build while the two toolchain images' versions
are hand-edited. `LABEL version=` still carries the tag, read back by the same
`version_of` the other images use; `firmware.digest` and `firmware.size` are
computed from the `.bin` and re-checked against it by `verify`.

A clean checkout of a release tag publishes under that release. Any other
build publishes under the dev version stamped into the `.bin`, with its `+`
written as `.`: `X.Y.Z.g<hash>.<timestamp>`.

`podman` writes the layer as a gzipped tar whatever it holds, so the layer
digest measures the archive. That is what the two labels are for — they name the
image inside, which is the thing a device flashes and gates on.

`-c VARIANT` tags a build `<release>-<board>-<variant>`, for a board whose
`.config` changed while the engine's `git describe` version did not. A board
built from its own repository uses that repository's version as the variant. The variant must
match `[A-Za-z0-9._]+`: a `-` or `+` would move the release core the device
converges on, which `verify` re-checks against the release tag. A fourth label,
`firmware.config`, records the SHA-256 of the `.config` the binary came from:
the file `-C` names, else a `.config` beside the `.bin`, else `build/.config`.

## ESP-IDF cross-build image (`Containerfile.esp-idf`)

A dedicated ESP-IDF image for building the engine as a native ESP-IDF firmware
for the whole **ESP32 family** — the **ESP32-S3** (octal PSRAM) and the
**classic ESP32** (Waveshare ESP32 One, quad PSRAM). Distinct from a NuttX
cross-toolchain: it carries the Espressif SPI-flash driver, PSRAM startup,
lwIP, mbedTLS, and the Kconfig options the S3's coexistence mitigations depend
on — none of which exist in a NuttX toolchain image.

Base: the official pinned Espressif IDF image (`espressif/idf:release-v5.3`),
which already installs a tested ESP-IDF release plus the xtensa/riscv
toolchains and sources `export.sh` from its own entrypoint; this image only
adds `just`, so it builds through the same `just build` entry point as every
other target.

Built and pushed the same way as the main image, as
`registry.gitlab.com/mekops/wanted/wanted-engine/esp-idf`, via
`docker/publish-images.sh -a <authfile> esp-idf` (see above). `make build`
pulls it for an ESP-IDF board; `ESP_IDF_IMAGE=...` overrides it. Bump the
`LABEL version=` when changing the image.

`make build` runs `just` as the container *command*, not via `--entrypoint`, so
the base entrypoint sources `export.sh` and `idf.py` lands on `PATH`.

Which chip is built is the engine's configuration: `make esp32` builds the
classic part, `make` with `target esp-idf` + `WANTED_TARGET_ESP_IDF_CHIP=esp32s3`
the S3. Flashing/monitoring runs on the **host** (host `esptool` talks to the
serial device directly), so no `--device` or serial-group plumbing is needed
inside the container.

### Changelog

#### 0.3.0

- publish as a multi-arch manifest (`amd64` + `arm64`), with `just` pinned by
  version and per-arch SHA-256

#### 0.2.0

- add `just`

## RP2350 cross-build + debug image (`Containerfile.rp2350`)

A dedicated image for building the engine as a NuttX built-in app for the
**RP2350 (ARM Cortex-M33, Adafruit Feather RP2350, Pimoroni Pico 2 W Plus)** target, and for driving
the board on the bench over SWD with a **Raspberry Pi Debug Probe** (any
CMSIS-DAP adapter works). It carries `gcc-arm-none-eabi` + `picotool` for the
cross-build/flash half, and `openocd` (built from the **Raspberry Pi fork**,
not Debian's package — Debian's 0.12.0 has no RP2350 target support) +
`gdb-multiarch` + `probe-rs` + `picocom` for the debug half.

Build:

```sh
podman build -f docker/Containerfile.rp2350 -t wanted-rp2350 docker/
```

Cross-build (no hardware needed) — mount the NuttX tree and its `apps/`
sibling so `tools/configure.sh` finds `../nuttx-apps` by its usual relative
lookup; the container entrypoint expects the source at `/src`:

```sh
podman run --rm \
  -v /path/to/nuttx:/src/nuttx:Z \
  -v /path/to/nuttx-apps:/src/nuttx-apps:Z \
  --entrypoint=/bin/sh wanted-rp2350 -c \
  'cd /src/nuttx && ./tools/configure.sh adafruit-feather-rp2350:nsh && make -j"$(nproc)"'
```

Flash over the board's main USB (BOOTSEL mode: hold BOOTSEL, tap RESET) —
`picotool` works directly on the host, no container needed:

```sh
picotool load -x /path/to/nuttx/nuttx.uf2
```

### Debug Probe: SWD (openocd/gdb) + UART console

The Debug Probe exposes **two USB interfaces**: a CMSIS-DAP interface (SWD,
`2e8a:000c`) for `openocd`, and a UART bridge that shows up on the host as a
plain `/dev/ttyACM*` — wire its UART lines to the target's console UART pins.
This UART is independent of the board's native USB port, so it's the
reliable console path on boards/configs where native USB-CDC (`usbnsh`)
doesn't come up.

Console — no container needed, `picocom` also runs fine on the host:

```sh
picocom -b 115200 /dev/ttyACM0
```

SWD, from inside the container — pass the raw USB bus through. Under
rootless podman this needs **three** things together, not just `:Z` on the
bind mounts: `--userns=keep-id` (so the container's UID matches yours),
`--group-add keep-groups` (so it inherits your `plugdev`-equivalent group
membership), and on an SELinux host, `--security-opt label=disable` — `:Z`
relabels bind-mounted *files*, but a raw `--device /dev/bus/usb` passthrough
is denied by SELinux without it, and the failure mode is a generic
"Permission denied" with no AVC hint in the container's own output:

```sh
podman run --rm --userns=keep-id --device /dev/bus/usb \
  --group-add keep-groups --security-opt label=disable \
  --entrypoint=/bin/sh wanted-rp2350 -c \
  'openocd -f interface/cmsis-dap.cfg -c "adapter speed 5000" -f target/rp2350.cfg'
```

This starts a gdb server on `:3333` (also telnet on `:4444`). From a second
shell in the same container (or `gdb-multiarch` on the host if it has RP2350
gdb scripts available):

```sh
gdb-multiarch -q -ex "target extended-remote localhost:3333" nuttx.elf
```

RP2350 has **two Cortex-M33 cores** (`rp2350.cm0`/`rp2350.cm1`); openocd
targets `cm0` by default. A `halt` on one core does not imply the other is
halted too — `resume`/`reset run` both cores explicitly before ending the
session, or the board is left stuck and stops responding on the UART console
until a clean `reset run` is issued.

### Triggering BOOTSEL over SWD (no physical button needed)

`picotool load`/`rp2350-flash` need the board in BOOTSEL, normally a physical
hold-BOOTSEL-tap-RESET. If the Debug Probe is already attached and the current
firmware is healthy (not hung), SWD alone can trigger BOOTSEL by calling the
RP2350 bootrom's `reboot()` ROM function directly on the halted core — the
same mechanism `picotool reboot -c riscv`/`-u` uses over USB, just invoked
through the debugger instead. Two ROM lookups are needed: `rom_table_lookup`
(its address is a fixed 16-bit value at ROM offset `0x16`) resolves the actual
`reboot` function by 2-character code, matching the addresses in
`arch/arm/src/rp23xx/rp23xx_rom.h` (`ROM_TABLE_CODE('R','B')` = `0x4252`,
`RT_FLAG_FUNC_ARM_SEC` = `4`), then `reboot(flags, delay_ms, p0, p1)` with
`flags = REBOOT2_FLAG_REBOOT_TYPE_BOOTSEL | REBOOT2_FLAG_REBOOT_TO_ARM`
(`0x2 | 0x10 = 0x12`) does the actual switch:

```sh
gdb-multiarch -q -batch \
  -ex "set architecture arm" \
  -ex "file nuttx"  `# any valid ELF - only used for gdb's call-frame setup, need not match current flash` \
  -ex "target extended-remote localhost:3333" \
  -ex "monitor halt" \
  -ex "print/x *(unsigned short*)0x16" \
  -ex 'print/x ((void*(*)(unsigned int,unsigned int))$1)(0x4252, 4)' \
  -ex 'print/x ((int(*)(unsigned int,unsigned int,unsigned int,unsigned int))$2)(0x12, 10, 0, 0)'
```

The final call resets the chip into BOOTSEL and never returns cleanly (the
gdb session reports a disconnect/timeout — expected, not an error). Confirm
with `picotool info -a` from the host; it should now report the family/image
type instead of "No accessible RP-series devices in BOOTSEL mode". `file`
needs *some* ELF loaded (any board's `nuttx` binary works) purely so gdb has
entry-point context to set up its inferior-call return breakpoint — it does
not have to match what's actually flashed.

**This only works if the target actually halts.** If the running firmware is
stuck in a low-power/blocking-syscall state, `monitor halt` (and even a plain
`openocd ... -c halt` with no gdb involved) can time out indefinitely
("target was in unknown state when halt was requested"). Use `rescue_reset`
first to force both cores to a known-halted state in the bootrom regardless
of what the firmware was doing:

```sh
openocd -f interface/cmsis-dap.cfg -c "adapter speed 1000" -f target/rp2350.cfg \
  -c "init" -c "rescue_reset" -c "halt"
```

`rescue_reset` is a recovery mechanism, not a safe place to resume execution
from — attempting the `reboot()` call sequence *from* a rescue-reset halt (as
opposed to a halt on genuinely running application code) reliably faults
("clearing lockup after double fault"), even after pointing `$sp` at real
SRAM. If `rescue_reset` was needed to regain control, skip the ROM-call dance
entirely and just reflash directly over SWD instead — raw SWD flash+reset
works for ARM→ARM (no picotool/BOOTSEL involved at all); it's only an
ARM↔RISC-V *architecture* switch that raw SWD can't do (see the RISC-V
section below):

```sh
openocd -f interface/cmsis-dap.cfg -c "adapter speed 1000" -f target/rp2350.cfg \
  -c "init" -c "rescue_reset" -c "program nuttx verify reset exit"
```

## RP2350 RISC-V cross-build + debug image (`Containerfile.rp2350-riscv`)

Sibling of `Containerfile.rp2350`, targeting the RP2350's *other* on-die
core: the RISC-V Hazard3. Same physical chip, same board — which core
architecture boots is a runtime/flash selection, not a hardware
difference. Only the cross-compiler differs from `Containerfile.rp2350`;
the debug half (openocd, gdb-multiarch, probe-rs, picocom) is identical
and already supports both cores (the Raspberry Pi openocd fork ships
`target/rp2350-riscv.cfg` alongside `target/rp2350.cfg`).

```sh
podman build -f docker/Containerfile.rp2350-riscv -t wanted-rp2350-riscv docker/
```

Cross-build (no hardware needed) — same mount layout as the ARM image:

```sh
podman run --rm \
  -v /path/to/nuttx:/src/nuttx:Z \
  -v /path/to/nuttx-apps:/src/nuttx-apps:Z \
  --entrypoint=/bin/sh wanted-rp2350-riscv -c \
  'cd /src/nuttx && ./tools/configure.sh raspberrypi-pico-2-rv:nsh && make -j"$(nproc)"'
```

### Two gotchas specific to this toolchain

Debian's `gcc-riscv64-unknown-elf` package (14.2.0, has the Zba/Zbb/Zbs/
Zbkb/Zcb/Zcmp extension support NuttX's rp23xx-rv Kconfig needs — those
are recent extensions requiring GCC 13+) has two gaps the ARM package
doesn't:

1. **No `riscv32-unknown-elf-*` binary names.** It only ships
   `riscv64-unknown-elf-*`, even though it's a multilib toolchain that
   targets rv32 fine via `-march=`. NuttX's rp23xx-rv `Toolchain.defs`
   resolves `CROSSDEV` to `riscv32-unknown-elf-`, so the image aliases the
   whole toolchain (and `gdb-multiarch`) under that prefix.
2. **No libc wired in by default.** Unlike `libnewlib-arm-none-eabi`,
   `picolibc-riscv64-unknown-elf` installs its headers/libs under
   `/usr/lib/picolibc/riscv64-unknown-elf/`, not gcc's actual default
   sysroot search path (`/usr/lib/riscv64-unknown-elf/`, confirmed via
   `gcc -E -Wp,-v -`) — so `<math.h>` and friends 404 without a symlink
   bridging the two.

### Flashing a RISC-V image needs `picotool`, not raw SWD

A RISC-V-tagged UF2 (`file nuttx.uf2` reports `RISC-V image`) does **not**
switch the RP2350's boot architecture just by being written to flash over
SWD (`openocd ... program nuttx.uf2 reset`) — the chip comes back up on
whichever core was already selected (ARM, by default). The architecture
switch is a `picotool` operation: with the board in BOOTSEL mode,

```sh
picotool load -x nuttx.uf2
```

recognizes the `rp2350-riscv` family ID and performs the switch as part
of loading — confirmed by `openocd -f target/rp2350-riscv.cfg` then
showing `rp2350.rv0`/`rp2350.rv1` as `running` (XLEN=32, Hazard3) instead
of `unavailable`. This matches the RPi openocd fork's own comment in
`target/rp2350-riscv.cfg`: *"each CPU must already be selected (e.g. from
`picotool reboot -u -c riscv`)"* — `picotool reboot -c riscv` on an
already-running board does the same switch without a full reflash, but
needs either BOOTSEL or a currently-running image that exposes a USB
PICOBOOT reset endpoint.

## Changelog

### 0.7.0

- remove the bundled wasi-sdk: wapps (and the supervisor TARs) are built in the wapp SDK image (`Containerfile.wapp-sdk`), leaving this a pure host-engine build image (~400 MB smaller)
- fully qualify the base as `docker.io/library/debian:trixie-slim`, so an explicit `--platform` build resolves the base from the registry instead of a same-name local image of another arch

### 0.6.5

- add `libssl-dev`: `platform/linux`'s `find_package(OpenSSL)` needs it to enable `SECURE_SOCKETS` (TLS sockets + the real `/dev/ed25519` `PlatformEd25519Verify` body) — without it both silently fall back to stubs

### 0.6.4

- drop `osv-scanner`: it only flagged dependency manifests in upstream WAMR/NuttX language bindings, tests, and docs tooling the engine never builds, and had no visibility into the vendored C submodules it ships; `trivy` is retained

### 0.6.3

- mark `/src` as a git `safe.directory` so builds work under `RUNNER=docker`

### 0.6.2

- add static-analysis tooling: `cppcheck`, `shellcheck`, and `semgrep` (in a dedicated venv, its deps collide with distro packages); `python3-venv`
- add `trivy` (image/fs CVE + secret scan) and `osv-scanner` (dependency CVEs) from upstream release artifacts, per build arch

### 0.6.1

- add `just` for easier command handling and ci/dev unification

### 0.6.0

- add `ccache` for compiler caching, wired as a PATH masquerade (`/usr/lib/ccache`, with `cc`/`c++` added) so both the cmake engine builds and the NuttX kbuild compile route through one shared cache

### 0.5.0

- add nuttx tooling

### 0.4.0

- rebase on `debian:trixie-slim` (was `ubuntu:22.04`); smaller base, current toolchain (clang/lld 19, gcc 14)
- unversioned LLVM packages track the distro default; install with `--no-install-recommends`
- select the wasi-sdk bundle per build arch (`TARGETARCH`); drop the `arm/v7` image (no wasi-sdk host build)
- switch the wapp toolchain to the full bundled wasi-sdk v24 at `/opt/wasi-sdk` (its own clang + lld), replacing the system-clang-14 + supplemental `libclang_rt`/`wasi-sysroot` approach — the bundled lld defines `__heap_end`, which wasi-libc's allocator requires, so wapps that use `malloc` now link

### 0.3.0

- update WASI SDK v16 → v24 (last version compatible with the libclang_rt supplement approach; v26+ require switching to the full bundled SDK)
- add `cmake-curses-gui` (`ccmake` interactive CMake configurator)
- add `gdb` and `lldb-14` for native and LLVM debugging
- add `valgrind` for heap profiling and memory leak detection
- add `strace` for syscall tracing
- add `clang-format-14` and `clang-tidy-14` for formatting and static analysis
- add `wabt` (WebAssembly Binary Toolkit: `wasm-objdump`, `wasm2wat`, `wat2wasm`)
- add `jq` for JSON manipulation
- group `apt-get` package list with inline comments by category

### 0.2.0

- add `gcovr` for generating code coverage report in CI

### 0.1.1

- multiplatform image (amd64, aarch64, armv7)

### 0.1.0

- first release
- WASI Sdk v16
- clang 14
