# WANTED Engine — host wrapper.
#
# This Makefile is a thin wrapper: it runs the canonical `just` recipes inside
# the standardized build container. Every build/test/lint recipe lives in the
# Justfile (run `make help`, or `just --list`). Any goal not handled below is
# forwarded verbatim to `just` in the container, so `make build` == `just build`
# run in the image. Inside the devcontainer or CI — already in the build
# environment — call `just <recipe>` directly and skip this wrapper entirely.
#
# Override the runtime, image, build dir, or profile as needed:
#   make test RUNNER_CMD=docker run
#   make build IMAGE=localhost/wanted-build:dev
#   make build BUILD_DIR=build-dbg DEFCONFIG=tiny
#   make build BOARD_DIR=../my-board DEFCONFIG=my_board

# --user: podman 4 runs a keep-id container as the image's USER otherwise,
# and that user cannot write the mounts.
RUNNER_CMD ?= podman run --userns=keep-id --user $(shell id -u):$(shell id -g)
IMAGE     ?= registry.gitlab.com/mekops/wanted/wanted-engine/build
WAPP_SDK_IMG ?= registry.gitlab.com/mekops/wanted/wanted-engine/wapp-sdk
BUILD_DIR ?= build
DEFCONFIG ?=
BOARD_DIR ?=

# An out-of-tree board directory, mounted at /board in every container.
BOARD_MOUNT = $(if $(BOARD_DIR),-v "$(abspath $(BOARD_DIR)):/board:Z" -e BOARD_DIR=/board)

# Forward an override into the container only when the user actually set it (env
# or command line) — never make's built-in default (e.g. CC defaults to `cc`).
fwd = $(if $(filter-out undefined default,$(origin $(1))),-e $(1)="$($(1))")

# Env handed to the in-container `just` so recipes pick up overrides. BUILD_DIR
# and DEFCONFIG always flow; the rest only when explicitly set (mirrors the
# variables CI sets per job).
ENVS = -e BUILD_DIR=$(BUILD_DIR) -e DEFCONFIG=$(DEFCONFIG) \
       $(call fwd,CC) $(call fwd,CMAKE_EXTRA_ARGS) \
       $(call fwd,NUTTX_SKIP_BUILD) $(call fwd,NUTTX_CLEAN)

# Run a `just` recipe inside the build container with the repo mounted at /src.
# --entrypoint=just bypasses the image's user-remapping entrypoint, as the
# interactive targets below already do — fine under rootless podman.
JUST = $(RUNNER_CMD) --rm -v "$(CURDIR):/src:Z" $(BOARD_MOUNT) -w /src $(ENVS) --entrypoint=just $(IMAGE)

# Wasm targets run the wapp-sdk image's plain Makefiles (it has no `just`),
# with the Zig cache in the checkout: the image's own belongs to its USER.
WAPP_RUN = $(RUNNER_CMD) --rm -v "$(CURDIR):/src:Z" -w /src \
	-e ZIG_GLOBAL_CACHE_DIR=/src/.zig-cache --entrypoint=/bin/sh $(WAPP_SDK_IMG) -c

.DEFAULT_GOAL := help

.PHONY: image-verify help shell menuconfig setconfig build wsh-shell nuttx-shell wasm supervisor wapps wifi-connect sheriff wapp-shell esp32-flash rp2350-flash rp2350-flash-swd rp2350-reset rp2350-otp rp2350-sign rp2350-partition-table rp2350-seal rp2350-flash-partition-table rp2350-flash-slot docs-sync FORCE

# make reads every word as its own goal, so `make defconfig openwrt` reaches
# as two recipes. Forward trailing goals as arguments, neutralising them as
# targets. setconfig is absent: its `=` reads as a variable assignment first.
ARG_RECIPES := analyze defconfig savedefconfig selftest-openwrt-qemu \
               selftest-qemu sizes supervisor-variant target
ifneq ($(filter $(ARG_RECIPES),$(firstword $(MAKECMDGOALS))),)
JUST_ARGS := $(wordlist 2,$(words $(MAKECMDGOALS)),$(MAKECMDGOALS))
ifneq ($(JUST_ARGS),)
$(eval $(JUST_ARGS):;@:)
endif
$(firstword $(MAKECMDGOALS)):
	@$(JUST) $@ $(JUST_ARGS)
endif

# Catch-all: forward any goal without an explicit rule below to `just` in the
# container. FORCE defeats make's "up to date" check so a goal that matches an
# existing path (e.g. the build/ dir) still runs.
%: FORCE
	@$(JUST) $@

# The assignment is already swallowed by the time we get here; say why.
setconfig:
	@echo "make cannot forward NAME=value: it reads that word as a variable" >&2
	@echo "assignment, not as an argument. Run it in the container instead:" >&2
	@echo "  make shell" >&2
	@echo "  just setconfig 'WANTED_TARGET_OPENWRT_SDK=\"aarch64\"'" >&2
	@exit 1

FORCE:

# Stop the catch-all pattern from "remaking" this makefile (make checks whether
# its own makefile needs rebuilding before running any goal).
Makefile: ;

# --- host / interactive targets (cannot be a plain in-container `just`) ----

shell: ## open an interactive shell in the build container
	$(RUNNER_CMD) --rm -it -v "$(CURDIR):/src:Z" $(BOARD_MOUNT) -w /src --entrypoint="" $(IMAGE) bash

# Kconfig's TUI needs a terminal: -it for the tty and TERM so curses can find a
# terminfo entry. The catch-all below gives neither, so this cannot be left to
# it. The other configuration recipes are non-interactive and can.
menuconfig: ## edit the build configuration in the terminal UI [BUILD_DIR=...]
	$(RUNNER_CMD) --rm -it -v "$(CURDIR):/src:Z" $(BOARD_MOUNT) -w /src $(ENVS) \
	    -e TERM="$${TERM:-xterm}" --entrypoint=just $(IMAGE) menuconfig

# Board/target/image is configuration, not a choice of `make` target: DEFCONFIG
# picks a board (configs/<name>_defconfig), and that board's own
# CONFIG_WANTED_TARGET(...) picks which container image and invocation style
# build it — read straight out of $(BUILD_DIR)/.config once `_config` has
# seeded it. No board gets its own `make` target.
#
# A hardware board needs its wapp/supervisor prerequisites built first (the
# wapp-SDK container `make wapps`/`make supervisor`/`make sheriff` targets
# above) — inferred from .config so `make build` alone is genuinely enough,
# not just a cleaner error pointing at another command to run by hand.
build: ## build the configured target [DEFCONFIG=... seeds a fresh .config; SDK=... for openwrt]
	$(JUST) _config
	$(if $(SDK),$(JUST) setconfig 'WANTED_TARGET_OPENWRT_SDK="$(SDK)"',)
	@target=$$(sed -n 's/^CONFIG_WANTED_TARGET="\(.*\)"$$/\1/p' $(BUILD_DIR)/.config); \
	case "$$target" in \
	    esp-idf) \
	        chip=$$(sed -n 's/^CONFIG_WANTED_TARGET_ESP_IDF_CHIP="\(.*\)"$$/\1/p' $(BUILD_DIR)/.config); \
	        extra=""; \
	        grep -qx CONFIG_WANTED_SUPERVISOR_SHERIFF=y $(BUILD_DIR)/.config && extra=sheriff; \
	        echo "==> esp-idf, chip $${chip:-esp32s3}: building wapps + supervisor$${extra:+ + $$extra}, then routing through $(ESP_IDF_IMAGE)"; \
	        $(MAKE) wapps supervisor $$extra && \
	        $(ESP_IDF_RUN) just build ;; \
	    nuttx) \
	        board=$$(sed -n 's/^CONFIG_WANTED_TARGET_NUTTX_BOARD="\(.*\)"$$/\1/p' $(BUILD_DIR)/.config); \
	        case "$${board:-sim:wanted}" in \
	            sim:*) $(JUST) build ;; \
	            *) defcfg=$$(sed -n 's/^CONFIG_WANTED_TARGET_NUTTX_DEFCONFIG="\(.*\)"$$/\1/p' $(BUILD_DIR)/.config); \
	               if [ "$${board#*:}" = sheriff ]; then sup=sheriff; else sup=supervisor; fi; \
	               echo "==> nuttx board $$board: building wapps + $$sup, then routing through $(RP2350_IMAGE)"; \
	               $(MAKE) wapps $$sup && \
	               $(RP2350_RUN) "cd /src && NUTTX_BOARD='$$board' DEFCONFIG='$${DEFCONFIG:-$$defcfg}' ./test/nuttx-sim.sh deps build && ./utils/rp2350-package-ota.sh third_party/nuttx/nuttx '$${board%%:*}' dist/nuttx" ;; \
	        esac ;; \
	    *) $(JUST) build ;; \
	esac

wsh-shell: supervisor ## build wsh and open the interactive wsh prompt on Linux (wanted-cli)
	$(JUST) supervisor-variant wsh
	$(JUST) build
	$(RUNNER_CMD) --rm -it -v "$(CURDIR):/src:Z" -w /src --entrypoint=/bin/sh $(IMAGE) -c \
	    './$(BUILD_DIR)/cmd/wanted-cli ./configs/example_config_wsh.json'

nuttx-shell: BUILD_DIR = build-nuttx-cfg
nuttx-shell: ## build the wsh sim and drop into the interactive wsh prompt
	$(JUST) target nuttx
	$(JUST) build
	$(RUNNER_CMD) --rm -it -v "$(CURDIR):/src:Z" -w /src/build-nuttx/simroot \
	    --entrypoint=/bin/sh $(IMAGE) -c '/src/third_party/nuttx/nuttx'

# --- wasm targets (wapp-sdk image) ----------------------------------------
# Explicit rules so these override the catch-all above.

wasm: ## build every wasm artifact: supervisor TARs + the sample wapps
	$(WAPP_RUN) 'make -C wasm/supervisor && make -C wapps'

supervisor: ## build the wsh + selftest supervisor TARs
	$(WAPP_RUN) 'make -C wasm/supervisor'

wapps: ## build the sample wapp images under wapps/
	$(WAPP_RUN) 'make -C wapps'

wifi-connect: ## build the wifi-connect debugging helper TAR, for on-demand deployment
	$(WAPP_RUN) 'make -C wasm/supervisor wifi-connect'

sheriff: ## build the sheriff (production) supervisor TAR
	$(WAPP_RUN) 'make -C wasm/supervisor sheriff'

wapp-shell: ## open an interactive shell in the wapp-sdk container
	$(RUNNER_CMD) --rm -it -v "$(CURDIR):/src:Z" -w /src --entrypoint="" $(WAPP_SDK_IMG) bash

# ESP32 (classic, ESP-IDF) uses a distinct ESP-IDF toolchain image; ESP32_PORT/
# BAUD are shared with rp2350's sibling vars in spirit but named for esptool's
# -p/-b flags directly.
ESP_IDF_IMAGE ?= registry.gitlab.com/mekops/wanted/wanted-engine/esp-idf
ESP32_PORT    ?= /dev/ttyUSB0
ESP32_BAUD    ?= 460800
# Unlike $(JUST)'s xtensa-NuttX image, this base image's own entrypoint
# sources $IDF_PATH/export.sh before exec'ing its command — bypassing it via
# --entrypoint would leave idf.py off PATH. Run `just` as the container
# command instead, same as docker/Containerfile.esp-idf documents. Passes
# BUILD_DIR explicitly (this recipe's `just build` runs in a separate
# container invocation from the `just target`/`setconfig` steps above, so it
# does not otherwise inherit this target's BUILD_DIR).
ESP_IDF_RUN = $(RUNNER_CMD) --rm -v "$(CURDIR):/src:Z" $(BOARD_MOUNT) -w /src -e BUILD_DIR=$(BUILD_DIR) $(ESP_IDF_IMAGE)

esp32-flash: ## flash the classic ESP32 ESP-IDF merged image [ESP32_PORT=/dev/ttyUSB0]
	esptool.py -c esp32 -p $(ESP32_PORT) -b $(ESP32_BAUD) --before default_reset \
	    --after hard_reset write_flash 0x0 \
	    dist/esp-idf/wanted-esp32-merged.bin

# --- RP2350 firmware (real hardware) --------------------------------------
# `make build DEFCONFIG=rp2350_feather` (or pimoroni_pico2_plus_w) cross-builds
# through $(RP2350_IMAGE), the ARM Cortex-M33 toolchain container (from
# docker/Containerfile.rp2350; distinct from the sim's $(IMAGE)) — see `build`
# above. Flashing and on-hardware debug stay their own targets below: which one
# applies is a physical-setup choice (BOOTSEL vs a Debug Probe), not something
# a defconfig can express. The rp23xx board POSTBUILD runs `picotool uf2
# convert` -> third_party/nuttx/nuttx.uf2 as part of that build.
RP2350_IMAGE ?= localhost/wanted-rp2350
RP2350_BIN   ?= third_party/nuttx/nuttx.uf2
# The xtensa image bypasses its UID-remap entrypoint under rootless podman; do
# the same here and build as the container root (mapped back to the host user).
# $(BUILD_DIR) must reach the container: nuttx-sim.sh reads the launch config
# to compile in from $(BUILD_DIR)/.config, and silently falls back to the
# example config when it finds none — so without this a non-default BUILD_DIR
# ships firmware carrying the wrong config, with no error at build time.
RP2350_RUN = $(RUNNER_CMD) --rm -v "$(CURDIR):/src:Z" -e BUILD_DIR=$(BUILD_DIR) \
    $(call fwd,NUTTX_CLEAN) $(call fwd,NUTTX_SKIP_BUILD) \
    --entrypoint=/bin/sh $(RP2350_IMAGE) -c

# openocd (RPi fork, shipped in $(RP2350_IMAGE)) driving the board over SWD via a
# Raspberry Pi Debug Probe (CMSIS-DAP). Needs raw USB access, hence --privileged
# + /dev/bus/usb; the repo is mounted so `program` can read the ELF. Flashes or
# resets a *running* board over SWD, no BOOTSEL needed (the ELF, not the .uf2,
# is what openocd flashes).
RP2350_ELF     ?= third_party/nuttx/nuttx
RP2350_OPENOCD = $(RUNNER_CMD) --rm --privileged -v /dev/bus/usb:/dev/bus/usb \
    -v "$(CURDIR):/src:Z" --entrypoint=/usr/local/bin/openocd $(RP2350_IMAGE) \
    -f interface/cmsis-dap.cfg -c 'transport select swd' -f target/rp2350.cfg \
    -c 'adapter speed 5000'

rp2350-flash: ## flash $(RP2350_BIN) over USB; put board in BOOTSEL first (hold BOOTSEL, tap RESET) [RP2350_BIN=...]
	picotool load -x $(RP2350_BIN)

rp2350-flash-swd: ## flash $(RP2350_ELF) over SWD via a Raspberry Pi Debug Probe — no BOOTSEL needed [RP2350_ELF=...]
	$(RP2350_OPENOCD) -c 'program /src/$(RP2350_ELF) verify reset exit'

rp2350-reset: ## reset the running board over SWD via a Raspberry Pi Debug Probe
	$(RP2350_OPENOCD) -c 'init; reset run; exit'

# The OTP rows PlatformSerialNumber reads, through the ECC-corrected window:
# one row per word, the row's 16 bits in the low half. Reads the running board
# without resetting it, so it can be compared against what /proc/wanted reports.
RP2350_OTP_BASE ?= 0x40130000
RP2350_OTP_ROWS ?= 4

rp2350-otp: ## dump the CHIPID rows over SWD, to check against /proc/wanted's serial
	$(RP2350_OPENOCD) -c init -c 'reset halt' \
	    -c 'mdw $(RP2350_OTP_BASE) $(RP2350_OTP_ROWS)' -c 'reset run' -c exit

rp2350-sign: ## sign $(RP2350_BIN) and validate the signature offline (no OTP, no device) [RP2350_BIN=...]
	$(RP2350_RUN) './test/rp2350-sign-verify.sh $(RP2350_BIN)'

# A/B image slots. The bootrom picks between two image partitions by version
# and reverts an unconfirmed one, and it translates whichever slot it booted
# to the image's link address, so one build runs from either. The table is
# per board because the slot bounds follow the part's size; it is named from
# the board half of RP2350_CONFIG.
RP2350_BOARD   = $(firstword $(subst :, ,$(RP2350_CONFIG)))
RP2350_PT_JSON = configs/rp2350-partitions/$(RP2350_BOARD).json
RP2350_PT_BIN ?= dist/rp2350/partition-table.uf2
# Version-ordered slot selection reads these; bump RP2350_MINOR per build so a
# staged image outranks the one it replaces.
RP2350_MAJOR  ?= 1
RP2350_MINOR  ?= 0
RP2350_SEALED ?= dist/rp2350/nuttx-sealed.uf2
# Which slot a flash targets: 0 is A, 1 is B.
RP2350_SLOT   ?= 0

# Secure boot verifies the partition table as well as the image, so a board
# with the fuse set will not boot an unsigned one -- and the fuse is one-way.
# Opt-in like RP2350_TBYB: a factory flow signs, a bench flow need not, and the
# key never has to exist for an ordinary build.
RP2350_SIGN_KEY ?=
RP2350_PT_SIGN = $(if $(RP2350_SIGN_KEY),--sign $(RP2350_SIGN_KEY),)

rp2350-partition-table: ## build the A/B partition table -> $(RP2350_PT_BIN) [RP2350_CONFIG=... RP2350_SIGN_KEY=...]
	$(RP2350_RUN) 'cd /src && mkdir -p $(dir $(RP2350_PT_BIN)) && \
	    picotool partition create $(RP2350_PT_JSON) $(RP2350_PT_BIN) \
	        $(RP2350_PT_SIGN)'

# An image staged over the air is marked try-before-you-buy, so the loader
# boots it provisionally and reverts unless the firmware confirms it. The
# factory image must not carry the mark, or first boot waits for a confirm
# that nothing has yet been able to give -- hence opt-in, not the default.
# picotool cannot set the bit, so it is set before sealing and the hash then
# covers it; `picotool info` reports it either way.
RP2350_TBYB ?= 0
RP2350_TBYB_BIN    = $(dir $(RP2350_SEALED))tbyb.bin
RP2350_TBYB_SEALED = $(dir $(RP2350_SEALED))tbyb-sealed.bin
RP2350_LINK_ADDR   = 0x10000000

# The signature covers the try-before-you-buy bit because the bit is patched in
# before the seal, so one artifact carries both. The key argument is positional
# after the output, which is why it trails each invocation.
RP2350_SEAL_SIGN = $(if $(RP2350_SIGN_KEY),--sign,)

rp2350-seal: ## stamp $(RP2350_BIN) with a version and hash -> $(RP2350_SEALED) [RP2350_MAJOR/MINOR=... RP2350_TBYB=1 RP2350_SIGN_KEY=...]
	$(RP2350_RUN) 'cd /src && mkdir -p $(dir $(RP2350_SEALED)) && \
	    if [ "$(RP2350_TBYB)" = 1 ]; then \
	        python3 utils/picobin-tbyb.py $(RP2350_BIN) $(RP2350_TBYB_BIN) && \
	        picotool seal --hash $(RP2350_SEAL_SIGN) \
	            --major $(RP2350_MAJOR) --minor $(RP2350_MINOR) \
	            $(RP2350_TBYB_BIN) -t bin -o $(RP2350_LINK_ADDR) \
	            $(RP2350_TBYB_SEALED) -t bin $(RP2350_SIGN_KEY) && \
	        picotool uf2 convert $(RP2350_TBYB_SEALED) -t bin $(RP2350_SEALED) \
	            -o $(RP2350_LINK_ADDR) --family rp2350-arm-s; \
	    else \
	        picotool seal --hash $(RP2350_SEAL_SIGN) \
	            --major $(RP2350_MAJOR) --minor $(RP2350_MINOR) \
	            $(RP2350_BIN) $(RP2350_SEALED) $(RP2350_SIGN_KEY); \
	    fi'

# The loader reads the table when it starts, so BOOTSEL restarts to use it.
rp2350-flash-partition-table: ## write the partition table over USB; it replaces the start of an image at offset 0, so flash a slot after [RP2350_PT_BIN=...]
	picotool load $(RP2350_PT_BIN)
	picotool reboot -u

rp2350-flash-slot: ## flash $(RP2350_SEALED) into slot $(RP2350_SLOT) over USB (0=A, 1=B) [RP2350_SLOT=...]
	picotool load -p $(RP2350_SLOT) -x $(RP2350_SEALED)

# docs-sync runs on the host, not in the build container: it only copies
# Markdown (no toolchain needed) to the destination directory. Pass DOCS_DEST.
docs-sync: ## sync docs/*.md to the MekOps Hugo blog (pass DOCS_DEST=<blog content dir>)
	@test -n "$(DOCS_DEST)" || { echo "DOCS_DEST is required, e.g. make docs-sync DOCS_DEST=<blog content dir>"; exit 1; }
	rsync -av --include='*.md' --exclude='*' docs/ $(DOCS_DEST)/

help: ## list the available targets
	@echo "Host wrapper targets (run on the host):"
	@grep -hE '^[a-zA-Z0-9_-]+:.*## ' $(MAKEFILE_LIST) \
	    | awk 'BEGIN{FS=":.*## "}{printf "  make %-18s %s\n", $$1, $$2}'
	@echo
	@echo "Container recipes (forwarded to just; also: just <recipe> in the devcontainer):"
	@$(JUST) --list
