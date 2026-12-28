# Rules for the wasm built from the Sheriff submodule. `zig build` runs on
# every make, since its own cache knows what changed; an output is replaced
# only when its content differs, so its time moves only with its content.
# Needs SHERIFF_SRC set by the including Makefile.

SHERIFF_MK_DIR := $(dir $(lastword $(MAKEFILE_LIST)))

.PHONY: FORCE
FORCE:

# $(call sheriff-build,<wasm name>,<destination>,<version file>)
# Sheriff starts the seeded installer by the version compiled into it, so one
# lookup gives both that version and the version file.
sheriff-build = set -e; \
	version=$$($(SHERIFF_MK_DIR)registry-version.sh $(SHERIFF_SRC)); \
	(cd $(SHERIFF_SRC) && $(ZIG) build -Dflasher-version="$$version"); \
	built=$(SHERIFF_SRC)/zig-out/bin/$(1); \
	cmp -s "$$built" $(2) || cp "$$built" $(2); \
	[ "$$(cat $(3) 2>/dev/null)" = "$$version" ] || echo "$$version" > $(3)
