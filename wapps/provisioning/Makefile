# Provisioning-blob wapp builder.
#
# provisioning is a Zig wapp built from the wapps/sheriff submodule, which
# produces provisioning.wasm beside its supervisor image. Copied here so the
# registry-seed packaging finds it at the wapps/<name>/<name>.wasm path.
#
# ZIG is overridable — the wapp-sdk image's zig (default), or the submodule's
# own toolchain container:
#
#   make -C wapps/provisioning ZIG='./scripts/dev zig'

DIR         := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
SHERIFF_SRC := $(DIR)../sheriff
ZIG         ?= zig
WASM        := $(DIR)provisioning.wasm
# The version the wasm was built with, for the ref it is seeded under. Written
# by the build rule, so the ref cannot name a version the image is not.
# registry-version.sh reduces the tree to what a registry version field accepts.
VERSION     := $(DIR)provisioning.version

.PHONY: all clean

all: $(WASM) $(VERSION)

include $(DIR)../sheriff-wasm.mk

$(WASM) $(VERSION) &: FORCE
	cd $(SHERIFF_SRC) && $(ZIG) build
	$(call sheriff-install,$(SHERIFF_SRC)/zig-out/bin/provisioning.wasm,$(WASM))
	$(call sheriff-version,$(VERSION))

clean:
	rm -f $(WASM) $(VERSION)
