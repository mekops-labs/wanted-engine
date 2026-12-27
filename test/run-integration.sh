#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Runs the Linux integration suite as one JUnit-reported unit. Every check
# runs regardless of earlier failures, so one bad check doesn't hide the rest.
set -u

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SCRIPT_DIR/.." && pwd)
cd "$ROOT" || exit
# shellcheck source=test/lib-junit.sh
. "$SCRIPT_DIR/lib-junit.sh"

BUILD_DIR=${BUILD_DIR:-build}
REPORT="$BUILD_DIR/integration-junit.xml"

junit_run smoke-engine -- just smoke-engine
junit_run selftest -- just selftest
junit_run syscontrol -- just syscontrol
junit_run image-verify -- just image-verify
junit_run image-verify-keyed -- just image-verify-keyed
junit_run live-update -- just live-update
if grep -q '^CONFIG_WANTED_VFS_CRYPTO=y' "$BUILD_DIR/.config"; then
    junit_run cryptocheck -- just cryptocheck
fi

junit_write "$REPORT" integration
echo "==> integration report: $REPORT"
junit_exit_code
