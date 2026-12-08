#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
kbuild=${TLFS_KBUILD:-$root/../logs/kbuild-tlfs}
jobs=${TLFS_JOBS:-8}
mkdir -p "$root/logs"
tools_log="$root/logs/build-tools.log"
make -C "$root/tools" OUT="$root/logs/build/tools" >"$tools_log" 2>&1 || { cat "$tools_log"; exit 1; }
"$root/logs/build/tools/test-core"
"$root/logs/build/tools/test-behave"
"$root/logs/build/tools/test-model"
"$root/logs/build/tools/test-gate"
mkdir -p "$root/logs/test-fsck"
tools="$root/logs/build/tools"
"$tools/test-fsck" "$tools/mkfs.tlfs" "$tools/fsck.tlfs" "$root/logs/test-fsck"
nice -n 10 make -C "$kbuild" M="$root/fs/tlfs" -j"$jobs" modules >"$root/logs/build-module.log" 2>&1 || {
  grep -E "error|warning|ERROR" "$root/logs/build-module.log"; exit 1; }
rm -f "$root/tests/tl-stub/tl_stub.ko"
if ! grep -q "^CONFIG_SECURITY_TL=y" "$kbuild/.config"; then
  nice -n 10 make -C "$kbuild" M="$root/tests/tl-stub" modules >>"$root/logs/build-module.log" 2>&1 || {
    grep -E "error|warning|ERROR" "$root/logs/build-module.log"; exit 1; }
fi
if grep -q "^CONFIG_MODULE_SIG=y" "$kbuild/.config" && [ -f "$kbuild/certs/signing_key.pem" ]; then
  hash=$(sed -n 's/^CONFIG_MODULE_SIG_HASH="\(.*\)"/\1/p' "$kbuild/.config")
  for ko in "$root/fs/tlfs/tlfs.ko" "$root/tests/tl-stub/tl_stub.ko"; do
    [ -f "$ko" ] || continue
    "$kbuild/scripts/sign-file" "$hash" "$kbuild/certs/signing_key.pem" "$kbuild/certs/signing_key.x509" "$ko" || exit 1
  done
fi
if grep -qE "warning:|WARNING:" "$root/logs/build-module.log"; then
  grep -E "warning:|WARNING:" "$root/logs/build-module.log"; exit 1
fi
echo "built: tools in logs/build/tools, module fs/tlfs/tlfs.ko"
