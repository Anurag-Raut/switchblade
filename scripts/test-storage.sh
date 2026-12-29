#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
bin=$(mktemp "${TMPDIR:-/tmp}/storage-test.XXXXXXXX")
trap 'rm -f "$bin"' EXIT
if [ "$(uname -s)" = Linux ]; then
  "${CC:-clang}" -std=c11 -g -Wall -Wextra -Werror ${STORAGE_TEST_CFLAGS:-} -Ilibs/gui2/linux -Ilibs/ui/mac \
    -Ilibs/switchblade_host/mac tests/storage_linux_test.c libs/gui2/linux/os_linux_storage.c -pthread -o "$bin"
  "$bin"
  exit
fi
xcrun clang -Wall -Wextra -Werror -fobjc-arc -Ilibs/switchblade_host/mac -Ilibs/ui/mac \
  tests/storage_scan.m libs/switchblade_host/mac/storage_mac.m -framework Cocoa -o "$bin"
"$bin"
