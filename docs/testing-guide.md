---
title: "Testing Guide"
date: 2026-06-08T17:30:00+01:00
weight: 80
toc: true
description: "The three test tiers — unit, in-WASM selftest, and smoke — how to run them, and how to add a new test wapp."
---

The engine has three test tiers, each catching a different class of failure. All run inside the build container.

| Suite | Command | Scope |
|-------|---------|-------|
| Unit (ctest) | `just test` | C unit tests: VFS, TarFS, WASI, registry, API parsing |
| In-WASM selftest | `just selftest` / `just nuttx-selftest` | The functional + robustness scenario suite, run from inside WASM; TAP |
| Selftest, fast interpreter | `just selftest-fast` | The same suite on Linux, against an engine in `build-fast` built with `CONFIG_WANTED_WAMR_INTERP_FAST`; emits a JUnit report |
| Cross-arch selftest | `just selftest-openwrt-qemu aarch64` / `mipsel` | The same suite against an OpenWRT cross-built engine under qemu, plus a packaging/init-script check (below) |
| Smoke | `just smoke-engine` | The production sheriff supervisor instantiates cleanly |
| Live update | `just live-update` | The supervisor image is swapped under a running engine |
| Image verification | `just image-verify` | Every state the registry load check reports, refusing and reporting |
| Image verification (keyed) | `just image-verify-keyed` | An accepted image, and one signed under another identity, against a compiled-in test key |
| Crypto | `just cryptocheck` | Every `/dev/crypto` node against its RFC vectors, run from inside WASM; needs a build with `CONFIG_WANTED_VFS_CRYPTO` |
| Integration (all of the above) | `just integration` | Runs smoke + selftest + syscontrol + image-verify + live-update as one suite, and cryptocheck on a build with the driver; emits a JUnit report |

## Unit suite (ctest)

```bash
just test                    # full suite
```

Each `test/test-*.c` file is one group exercising a subsystem directly in C: `test-vfs*` (router, mount table, ops, and the per-namespace drivers — including the `sha256`/`ed25519`/`inflate` offload devices and the `log` mount), `test-tarfs` (layer merge, whiteouts), `test-pipe`, `test-procfs` / `test-procfs-wapps`, `test-platform-clock` / `test-platform-registry`, `test-vfs-wanted-*` (control-plane drivers), `test-wasm-meta` (the wasm `(memory)`-section parser), `test-vendor-ed25519` (the vendored verifier against RFC 8032 vectors), `test-api`. Tests are built into one `tests` binary and registered with CTest per group, so you can run one:

```bash
cd build && ctest -R test-tarfs --output-on-failure
```

To add a group: drop a `test/test-<thing>.c` using the Unity assertions (see `test/test-utils.h`); the CMake glob picks it up and registers it as `test-<thing>`.

`test-vfs-9p-local` is the one group that talks to a live peer: it forks a minimal 9P2000 server onto a filesystem socket and drives the `9p` driver against it over a `unix://` mount, so the protocol round trips are exercised rather than stubbed.

### Out-of-tree drivers

The driver-table search order is asserted in its own lane, which builds against the fixture tree in `test/extra-drivers/`:

```bash
just test-extra-drivers
```

It checks that a driver from the extra tree resolves and that one claiming a core name (`null`) still loses to core. The same `driver_tables` group runs in the default suite, where it asserts the no-extra-tree behaviour instead.

## Selftest suite

`just selftest` (Linux) and `just nuttx-selftest` (NuttX sim) run an identical suite from **inside WASM**, driven by the `selftest` supervisor variant (`wapps/selftest/`). Because it uses only the WASI and WANTED control-plane ABI, it runs unchanged on both targets — no platform-specific scripting. Results are reported as TAP (_Test Anything Protocol_); the runner asserts a plan line and the absence of `not ok`.

The suite covers four categories:

| Category | What it exercises |
|----------|-------------------|
| VFS / namespace | Path normalisation, read-only TarFS, parent-traversal denial, `/proc` access, control-plane enumeration |
| Inter-wapp IPC | A two-wapp `/dev/pipe` round-trip: `preader` blocks while `pwriter` writes from a separate namespace |
| WASI I/O | `pread`/`pwrite` at an offset and on a pipe; `poll()` on pipes (timeout, data, hangup), on a clock alone, and, with the listen role, on a listener, an accepted connection and a closed peer; `fcntl(O_NONBLOCK)` at runtime, tell, `fsync`, `ftruncate`/`posix_fallocate` (with a writable `/host` mount), `posix_fadvise`, `readlink`, `sched_yield`, `fd_renumber`, and the refused link, times, rights and signal calls; the unit suite checks every preview1 function is registered |
| Concurrency and stop | `looper` running alongside the supervisor, stopped via the control plane; stop of a dead or unknown wapp |
| Framebuffer | The `fbcheck` wapp in two roles, on a build with `CONFIG_WANTED_VFS_FB` and `CONFIG_WANTED_VFS_FB_OBSERVE` (the runner adds a `system.screens` entry to the config): a writer draws and flushes part of a screen, and an observer waiting in `poll()` on `damage` and a socket wakes on the flush, reads the flushed rectangle and pixels, and never sees the unflushed ones. Skipped on a build without the driver |
| Graph | The `graphcheck` wapp in two roles, on a build with `CONFIG_WANTED_VFS_GRAPH` (and the `fb` driver with observers; the runner adds the `system.screens` entry): a drawer submits two layers, one with a transform, refuses a malformed and an oversized list, and commits; an observer of the same screen waits on `damage`, reads the rendered pixels and checks them. Skipped on a build without the driver |
| Input | The `inputcheck` wapp in three roles, on a build with `CONFIG_WANTED_VFS_INPUT` and `CONFIG_WANTED_VFS_INPUT_INJECT` (the runner adds `system.inputs` entries to the config): an owner waiting in `poll()` on `events` and a socket wakes on the batch an injector writes and reads it back byte for byte, an owner has no `inject` node and an injector no `events` node, and a stop ends a wapp blocked on `events`. Skipped on a build without the driver |
| Observability | The `observer` reference wapp: granted a `log` mount and `/proc/wapps` but **not** the control plane — it enumerates the fleet and tails logs while every control-plane access is denied (observe-without-control) |
| Local message bus | The `wbuscheck` wapp in three roles, on a build with `CONFIG_WANTED_VFS_WBUS`: the supervisor serves its object, a granted caller sends a call, waiting in `poll()` for the reply, and gets its own `id` back with the supervisor as `peer`; a wapp holding a narrower grant is refused a call, a subscription and a serve; a wapp with no grant has no `/dev/wbus`. Skipped on a build without the driver |
| Crypto refusal | On NuttX, on a build with `CONFIG_WANTED_VFS_CRYPTO` (`configs/nuttx_sim_defconfig`): a `crypto` grant ends the launch with `ENOSYS`, since the platform has no backing. Skipped elsewhere; `just cryptocheck` covers the platforms that have one |
| Args / env / volumes / memory | `argv`/`environ` delivery (`argenv`), instance-vs-image resolution (`duplex`), private/shared volume semantics (`volcheck`), the per-wapp linear-memory cap (`bigmem`, `biginit`, `bigstatic`) |
| Negative / robustness | Trap containment (`trapper`), CPU runaway (`cpuhog`), the execution watchdog ending `cpuhog`, a zero-timeout `pollspin` loop, and `slowloop` under a short `burstMs` launch config while leaving default-budget `slowloop` alone, memory exhaustion (`membomb`), stack overflow (`stackbomb`), blocking-syscall stop (`blocker`, `pblock`), sandbox-escape denial (`escaper`), fd-table bounds (`fdhog`), crash-loop stability (`crasher`), and a malformed-image battery (no `app.wasm` entrypoint, invalid WASM, truncated TAR) |

Each scenario is a small purpose-built wapp under `wapps/` that the supervisor launches and then checks via the control plane — a misbehaving wapp must be contained without taking down the engine or its neighbours.

A companion recipe, `just syscontrol` (Linux) / `just nuttx-syscontrol` (sim), runs `test/syscontrol.sh`, which drives the `wsh` supervisor through poweroff / reboot / exit and asserts the engine-process lifecycle the in-WASM suite cannot observe — including that a respawned supervisor keeps a working console.

The `loracheck` wapp checks a board's radio by hand, from the `wsh` debug shell, with a launch config that grants `lora` with `devices=main,tx` and the arguments `["status"]`, `["rx","secs=30"]` or `["tx","count=3","len=32"]`. Other arguments are `freq`, `sf`, `bw`, `sync`, `power`, `cad`, `gap` and `text`. Seed it into a build with `CONFIG_WANTED_SEED_WAPPS="loracheck"`. It prints each `ctl` result, each received frame and each `tx` result, then the `status` file. It is not part of the automated suite.

The `fbpattern` wapp checks a board's `mono1` panel by hand, with a launch config that grants `fb` with `screens=<name>` and the arguments `["<name>"]`, `["<name>","pattern=checker"]` or `["<name>","blank=3"]`. It draws a border, a ruler, an F and a checkerboard (`image`, the default), a full white screen (`fill`), a black one (`clear`) or alternating pixels (`checker`), flushes, and with `blank=<seconds>` holds the panel blank for that long.

A standalone script, `test/devcheck.sh`, boots the `devcheck` wapp as the supervisor and round-trips the `sha256` / `ed25519` / `inflate` offload devices end to end (WASI → VFS → driver), powering the engine off after one pass.

`just cryptocheck` does the same with the `cryptocheck` wapp and `/dev/crypto`. It runs the vectors of RFC 7748, RFC 8032 and RFC 8439 with every input split into 7-byte writes, checks that an all-zero shared secret is refused, and seals and opens one `chacha20-poly1305@openssh.com` packet whose expected bytes come from an independent implementation. It also checks that `/dev/ed25519` refuses forged signatures under every public key of small order.

## Cross-architecture selftest (OpenWRT qemu)

```bash
just selftest-openwrt-qemu aarch64    # generic 64-bit ARM (armsr/armv8)
just selftest-openwrt-qemu mipsel     # generic 32-bit MIPS (malta/le)
just selftest-openwrt-qemu <sdk-url-or-dir>   # any OpenWRT target
```

`test/selftest-qemu.sh` cross-builds the engine from an OpenWRT SDK — the same toolchain the `.apk` uses — and runs the selftest suite against it under qemu user-mode emulation. A board SDK stages a target rootfs to use as the loader root; a generic one ships none, so its toolchain sysroot serves instead — it carries the musl loader and libc, which is all the engine needs. The suite itself is unchanged: wapps and the supervisor are WASM loaded by path at runtime, so only the engine binary differs.

This is the lane for faults that are invisible on x86. Engine code that is undefined-behaviour-clean on x86_64 can fault on another architecture's calling convention, alignment rules, or signal handling, and emulation reproduces that faithfully enough to catch it — without a router on the bench. The SDK is downloaded and cached under `.openwrt-sdk/` on first use, unless `OPENWRT_SDK_AARCH64` or `OPENWRT_SDK_MIPSEL` names an extracted SDK for that keyword, as the CI image does; TLS is off in this lane, so it skips the SDK's one-time OpenSSL stage.

After the in-WASM suite, `test/selftest-openwrt-init.sh` packages a real `.apk` and checks it: the package, unpacked with the SDK's `apk extract`, lays out the files packaging promises, and `/etc/init.d/wanted`'s own `render_config()` — sourced unmodified, not reimplemented — merges UCI into the packaged base config correctly, both with and without an operator-pinned `manager`/`registry`. This exercises `uci` and `jshn` for real: `sdk-env.sh`'s `STAGE_UCI=1` cross-builds them (and `libubox`) from the SDK's feed once per SDK, run here under qemu-user the same way the engine binary is. What it does not reach is `start_service` itself — that needs a real `procd`/`ubus` init system running as PID 1, which a qemu-user rootfs skeleton cannot provide; this lane runs one binary under emulation; it does not boot one.

A faulting guest leaves a `qemu_*.core` dump in the repo root (git-ignored).

## Smoke test

```bash
just smoke-engine
```

`test/image-verify.sh` writes registry entries and their metadata records directly, then loads each as the supervisor through a `registry:<ref>` image path — which puts the load check on the path with no control plane involved. It asserts that a tampered image, an unsigned one, one signed under a key the firmware does not hold, and an entry with no record are each **refused** with enforcement on, each naming its own state, and that the same states are **reported without refusing** when enforcement is off. It needs no keys: those four states are decided before any signature is verified.

`just image-verify-keyed` builds a second engine from `configs/imageverify_defconfig`, which compiles in the public half of the signer's published test vector, and adds the three states that need a key the firmware holds: a correctly signed image **loads**, and the same bytes signed as another wapp or another version are **refused** as `bad_signature`. Those two are the interposition case — validly signed bytes presented under an identity they do not belong to — which is the defect the signed message binds identity to prevent. The private half is a fixed seed published in the signer's vectors and secures nothing.

`test/smoke-engine.sh` boots the real production sheriff supervisor and asserts it instantiates cleanly — the regression guard for the out-of-repo supervisor blob. It can fail on a corrupt or missing supervisor image, or a WAMR opcode mismatch between the blob and the bundled runtime.

## Supervisor live update

```bash
just live-update
```

`test/live-update.sh` swaps the supervisor image under a running engine: a child wapp started beforehand is still running afterwards, an image staged while the engine runs is adopted only once `reload-supervisor` is armed, and an image that cannot launch is rolled back to the compiled-in one with the engine still serving.

The armed and unarmed cases are both checked on purpose — a respawn with no reload armed must keep the image in use, which is what proves adoption is caused by the reload rather than by the respawn.

It builds its own engine (`build-wsh`) because the supervisor image path is compiled in, and uses a config whose staged image path differs from the compiled-in one, which is what makes the rollback observable.

## Writing a test wapp

To add a scenario:

1. Create `wapps/<name>/` with the wapp source and a `Makefile` (copy `wapps/hello/Makefile`) - just an `app.wasm`.
2. Make the wapp exercise one behaviour — reach a VFS path, misbehave in one specific way, or talk over a pipe.
3. Stage it: add `<name>:<version>` to `TEST_WAPPS` in `test/selftest.sh` (and `stage_test_wapp` in `test/nuttx-sim.sh` for the sim). The runner packages each into the registry as `<name>@<version>.wapp`.
4. Add the supervisor-side check in `wapps/selftest/main.c`: launch the wapp via the control plane and assert the expected `state` / `log` outcome, emitting a TAP line.
5. Re-run `just selftest`.

The suite is the reference for how to drive the control plane from a wapp; new platform work must keep it green on both Linux and the sim.

## Continuous integration

GitLab CI (`.gitlab-ci.yml`) runs the same `just` recipes you run locally:

- **`build-gcc` / `build-clang`** — the engine under both compilers; **`build-wsh`** the debug-supervisor build; **`build-wasm`** every wasm artifact (supervisor TARs, sheriff, and the test wapps) in the wapp SDK image; **`build-nuttx`** the sim build.
- **`unit-test-gcc` / `unit-test-clang`** — the ctest suite under each; **`coverage`** the instrumented build + report.
- **`integration-tests`** — `just integration` runs `smoke-engine` + `selftest` + `syscontrol` + `live-update` on Linux as one suite and emits a JUnit report (`$BUILD_DIR/integration-junit.xml`), so pass/fail per check shows in the merge-request widget and pipeline Tests tab, not just the raw job log.
- **`selftest-fast`** — `just selftest-fast` builds the engine with the fast WAMR interpreter in `build-fast` and runs the selftest suite against it. It emits a single-case JUnit report (`build-fast/selftest-fast-junit.xml`). The other jobs build the classic interpreter.
- **`nuttx-selftest` / `nuttx-syscontrol`** — the same selftest and system-control suites on the NuttX sim, built in-job from a clean tree; each also emits its own single-case JUnit report (`build-nuttx/{selftest,syscontrol}-junit.xml`).
- **`selftest-openwrt-qemu`** — `just selftest-openwrt-qemu aarch64` runs the selftest suite and the packaging check against the aarch64 OpenWRT build under qemu, in the `openwrt-sdk-aarch64` image, whose SDK has libubox and uci already staged; the mipsel lane runs locally only.
- **Static analysis** — `format-check`, `shell-check`, `clang-tidy`, `cppcheck`, `semgrep`, `trivy`.

## See also

- [Quick Start](quickstart.md) — packaging and launching a wapp by hand.
- [Platform Guide](platform-guide.md) — the same suites across Linux and the NuttX sim.
