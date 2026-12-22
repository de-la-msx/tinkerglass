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
cp "$root/device/runtime/tgd/usb.c" "$tmp/usb.c"
cp "$testdir/tgd.h" "$tmp/tgd.h"
"$cc" "${flags[@]}" -I"$tmp" "$testdir/usb_test.c" -o "$tmp/usb_test"
"$tmp/mod_test"
"$tmp/cleanup_test" "$testdir/synthetic-log-list.json"
"$tmp/usb_test"
