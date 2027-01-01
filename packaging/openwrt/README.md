# OpenWRT packaging

Builds an OpenWRT `.apk` for the WANTED engine, one per target architecture. The
engine runs as a `procd` service on the router, provisioned from a config file
on the writable overlay. The package needs OpenWrt 25.12 or later, whose package
manager is `apk`; build it from a 25.12 SDK.

## What the package installs

| Path | Purpose |
|------|---------|
| `/usr/bin/wanted-cli` | the cross-built engine |
| `/usr/share/wanted/supervisor.tar` | packaged built-in supervisor — the configured variant (read-only default) |
| `/etc/wanted/config.json` | engine + supervisor structure (conffile; the configured JSON) |
| `/etc/config/wanted` | UCI deployment settings — endpoints and identity (conffile) |
| `/etc/init.d/wanted` | `procd` service |

The service runs the engine from `/srv/wanted` (persistent overlay), so its
registry (`./registry`) and data (`./data`) live there.

## Deployment settings: UCI

`/etc/wanted/config.json` carries the structure — drivers, console, mounts. What
differs per deployment comes from UCI and is merged into `/var/run/wanted/config.json`
at every start, so a stale render cannot outlive a config change or a reboot.

```sh
uci set wanted.main.manager='tcps://marshal.example:8443'     # optional; pins the control plane
uci set wanted.main.registry='tcps://registry.example:5000'   # optional; pins the registry
uci set wanted.main.sync_interval='60'                        # optional; reconcile seconds
uci commit wanted && /etc/init.d/wanted restart
```

**Every option is optional.** With none set the service starts, renders a config
carrying no sockets, and the supervisor waits in maintenance mode until a
provisioning blob is placed at `/srv/wanted/sheriff/provision` — which is where
the control-plane and registry addresses come from, along with the device's
identity.

Setting `manager` or `registry` here pins that address by hand and **overrides
whatever the blob carries**: the engine merges the blob's addresses only into
sockets the launch config leaves unset, and this file is rendered into that
config before the engine starts. Pin one only when a device must reach a
specific endpoint regardless of what it is enrolled against.

Identity (device id, trusted key) has **no** UCI path, in either direction.
It comes only from Sheriff's provisioning blob — `device_id`, `state_key`,
`join_token` — dropped at `/srv/wanted/sheriff/provision` after
`deputy device enrol`, the same placed file every other Linux-family target
reads. A device id selects which twin and per-device secret a report is
checked against, so a UCI value disagreeing with the blob's would target the
wrong device silently, where a wrong address merely fails to connect.

## Supervisor resolution: built-in, upgradable

The config's `supervisor.imagePath` points at `/srv/wanted/supervisor.tar` — a
writable, overlay-staged image. The engine prefers it if present and otherwise
falls back to the packaged built-in at `/usr/share/wanted/supervisor.tar`, so a
fresh install always boots. Staging a new image at the overlay path is how the
supervisor is updated without replacing the package.

## Building

`make build` builds a production `.apk` for any router — pass the target's SDK
URL from [downloads.openwrt.org](https://downloads.openwrt.org/) (find your
router's target/subtarget there):

```sh
make sheriff                               # the supervisor image the package carries
make build DEFCONFIG=openwrt SDK=aarch64   # generic 64-bit ARM (armsr/armv8)
make build DEFCONFIG=openwrt SDK=mipsel    # generic 32-bit MIPS (malta/le)

# or point it at the SDK for whichever target the deployment runs:
make build DEFCONFIG=openwrt SDK=<sdk-url-or-dir>
# inside the devcontainer/CI:
DEFCONFIG=openwrt just openwrt-sdk <sdk> && just build
```

The recipe downloads + caches the SDK (under `.openwrt-sdk/`), stages OpenSSL
into it, auto-detects the arch, cross-builds the engine **with TLS**, and writes
the `.apk` to `dist/openwrt/`. The SDK argument can also be a path to an already-extracted
SDK directory. Runs inside the standard build container.

**Configuration.** The build uses the build dir's `.config` — what `make
menuconfig` last wrote — and nothing else. No defconfig is applied implicitly;
load the router envelope explicitly when you want it:

```sh
make build DEFCONFIG=openwrt SDK=aarch64  # seeds a build dir that has no .config yet
make menuconfig                           # adjust, including the supervisor variant
make defconfig openwrt                    # reload the envelope, discarding local edits
```

The supervisor variant selected there decides which image the `.apk` carries, so
a package configured for `sheriff` needs `make sheriff` to have built
`wasm/supervisor/sheriff/supervisor.tar` — the packaging step fails loudly if it
is missing rather than substituting another. Pass an image path as the second
argument to `openwrt-package.sh` to override the choice. The one value the
package pins itself is `CONFIG_WANTED_SUPERVISOR_IMAGE_PATH`: the `.apk` installs
the image at a fixed path, so the binary is compiled to read it from there.

**Production / OpenSSL.** The engine links OpenSSL for real TLS sockets and
Ed25519 signature verification. OpenSSL is not shipped in the SDK, so the recipe
stages it once per SDK (`scripts/feeds` + `make package/openssl/compile`); the
result is cached in the SDK. Runtime dependencies are derived from the binary's
linked libraries (`libopenssl3`, plus `libatomic` on 32-bit MIPS).

**Version.** A clean checkout of a tag packages as the tag, e.g. `0.32.0`. Any
other tree packages as `<tag>_git<UTC timestamp>~<short hash>`, which `apk` sorts
after the tag and before the next release.

Under the hood the recipe calls `openwrt-package.sh`, which drives
`cmake/toolchain-openwrt.cmake` and `make-apk.sh` — use those directly for a
custom build (e.g. `-DSECURE_SOCKETS=OFF` for a no-TLS bring-up build).

## Installing on the router

```sh
apk add --allow-untrusted ./wanted-engine-<version>.apk
```

The package is not signed, so `apk` needs `--allow-untrusted`. It places the
files, registers both config files as conffiles (edits survive upgrades and
sysupgrade), and enables the `procd` service, which starts with no configuration
at all. Drop the provisioning blob at `/srv/wanted/sheriff/provision`,
`/etc/init.d/wanted restart`, and the device enrols and takes its control-plane
and registry addresses from that blob. Check `logread -e wanted` if it does not
come up.

Setting `manager` (or `registry`) in UCI pins that address by hand and overrides
whatever the blob carries — the engine merges the blob's addresses only into
sockets the launch config leaves unset. Leave them empty unless a device must
reach a specific endpoint regardless of what it is enrolled against.

## Notes

- `wsh`, the self-contained debug shell, boots standalone; it ignores the UCI
  endpoints and identity, which only the control-plane supervisor consumes.
  Either variant can be the packaged built-in or staged at the overlay path.
- `make-apk.sh` builds the package with the SDK's own `apk mkpkg`, under the
  SDK's `fakeroot`, and writes the `lib/apk/packages/wanted-engine.*` metadata
  an OpenWrt package build writes.
