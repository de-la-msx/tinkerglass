#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
set -euo pipefail
testdir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "$testdir/../../.." && pwd)"
tmp="$(mktemp -d)"
trap 'rm -rf -- "$tmp"' EXIT
cc="${CC:-cc}"
flags=(-std=gnu11 -Wall -Wextra -Werror -pthread)
for test in mod_test cleanup_test emmc_health_test; do
    "$cc" "${flags[@]}" -I"$root/device/sdk" -I"$testdir/../gen" -I"$testdir/include" "$testdir/$test.c" -o "$tmp/$test"
done
"$tmp/mod_test"
"$tmp/emmc_health_test" "$tmp"
"$tmp/cleanup_test" "$testdir/synthetic-log-list.json"

# GCC's truncation diagnostic is not supported by every Clang version.
config_flags=("${flags[@]}" -DTG_HOST)
if printf 'int main(void) { return 0; }\n' | "$cc" -x c -Werror -Wformat-truncation -fsyntax-only - >/dev/null 2>&1; then
    config_flags+=(-Wno-format-truncation)
fi
"$cc" "${config_flags[@]}" -I"$root/device/sdk" -I"$root/device/runtime/common" \
    "$testdir/config_revision_test.c" "$root/device/runtime/common/tgc.c" -o "$tmp/config_revision_test"
"$tmp/config_revision_test" "$tmp/config-root"
