#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
kbuild=${TLFS_KBUILD:-$root/../logs/kbuild-tlfs}
jobs=${TLFS_JOBS:-8}
mkdir -p "$root/logs"
tools_log="$root/logs/build-tools.log"
make -C "$root/tools" OUT="$root/logs/build/tools" >"$tools_log" 2>&1 || { cat "$tools_log"; exit 1; }
"$root/logs/build/tools/test-core"
mkdir -p "$root/logs/test-fsck"
tools="$root/logs/build/tools"
"$tools/test-fsck" "$tools/mkfs.tlfs" "$tools/fsck.tlfs" "$root/logs/test-fsck"
nice -n 10 make -C "$kbuild" M="$root/fs/tlfs" -j"$jobs" modules >"$root/logs/build-module.log" 2>&1 || {
  grep -E "error|warning|ERROR" "$root/logs/build-module.log"; exit 1; }
nice -n 10 make -C "$kbuild" M="$root/tests/tl-stub" modules >>"$root/logs/build-module.log" 2>&1 || {
  grep -E "error|warning|ERROR" "$root/logs/build-module.log"; exit 1; }
if grep -qE "warning:|WARNING:" "$root/logs/build-module.log"; then
  grep -E "warning:|WARNING:" "$root/logs/build-module.log"; exit 1
fi
echo "built: tools in logs/build/tools, module fs/tlfs/tlfs.ko"
