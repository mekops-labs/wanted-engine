# Rules for the wasm built from the Sheriff submodule. `zig build` runs on
# every make, since its own cache knows what changed; an output is replaced
# only when its content differs, so its time moves only with its content.
# Needs SHERIFF_SRC set by the including Makefile.

SHERIFF_MK_DIR := $(dir $(lastword $(MAKEFILE_LIST)))

.PHONY: FORCE
FORCE:

# $(call sheriff-install,<built file>,<destination>)
sheriff-install = cmp -s $(1) $(2) || cp $(1) $(2)

# $(call sheriff-version,<destination>): the tree's registry version.
sheriff-version = $(SHERIFF_MK_DIR)registry-version.sh $(SHERIFF_SRC) \
	> $(1).tmp && { cmp -s $(1).tmp $(1) || mv $(1).tmp $(1); }; rm -f $(1).tmp
