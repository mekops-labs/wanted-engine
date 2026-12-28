#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
#
# Registry version for the flasher image, derived from the tree it is built
# from. A registry version field follows a bounded image-tag grammar, which a
# `git describe` string does not, and a tag's leading `v` is dropped.
#
# Usage: registry-version.sh <repo>
#   0.3.3          built at a tag
#   0.3.3-abc123   built past a tag: the tag plus the 6-character commit
#   0.0.0-abc123   no tag in the history, such as a shallow clone
# Fails when git cannot read the repository.

set -euo pipefail
cd "${1:?usage: registry-version.sh <repo>}"

# The checkout may belong to another user, as in a CI job's container.
git() { command git -c safe.directory="$PWD" "$@"; }

# `git describe` fails the same way for a missing tag and an unreadable one,
# so read the history and every tag first and let an error stop the script.
git rev-list HEAD >/dev/null
git for-each-ref --format='%(objecttype) %(*objecttype)' refs/tags >/dev/null

if tag=$(git describe --tags --exact-match 2>/dev/null); then
    printf '%s\n' "${tag#v}"
    exit 0
fi

# No tag is not a failure: the commit alone identifies the source.
if tag=$(git describe --tags --abbrev=0 2>/dev/null); then
    printf '%s-%s\n' "${tag#v}" "$(git rev-parse --short=6 HEAD)"
else
    printf '0.0.0-%s\n' "$(git rev-parse --short=6 HEAD)"
fi
