#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
set -euo pipefail
testdir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "$testdir/../../.." && pwd)"
tmp="$(mktemp -d)"
trap 'rm -rf -- "$tmp"' EXIT
cc="${CC:-cc}"
flags=(-std=gnu11 -Wall -Wextra -Werror -pthread)
for test in mod_test cleanup_test; do
    "$cc" "${flags[@]}" -I"$root/device/sdk" -I"$testdir/include" "$testdir/$test.c" -o "$tmp/$test"
done
"$tmp/mod_test"
"$tmp/cleanup_test" "$testdir/synthetic-log-list.json"

"$cc" "${flags[@]}" -DTG_HOST -Wno-format-truncation -I"$root/device/sdk" -I"$root/device/runtime/common" \
    "$testdir/config_revision_test.c" "$root/device/runtime/common/tgc.c" -o "$tmp/config_revision_test"
"$tmp/config_revision_test" "$tmp/config-root"
