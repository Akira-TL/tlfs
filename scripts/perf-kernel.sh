#!/usr/bin/env bash
set -euo pipefail
src=${1:?usage: perf-kernel.sh <kernel source> <test kernel build directory> <new build directory>}
base=${2:?}
out=${3:?}
jobs=${TLFS_JOBS:-8}
mkdir -p "$out"
cp "$base/.config" "$out/.config"
"$src/scripts/config" --file "$out/.config" \
  -d KASAN -d PROVE_LOCKING -d LOCKDEP -d DEBUG_LOCK_ALLOC -d DEBUG_SPINLOCK -d DEBUG_MUTEXES -d DEBUG_RWSEMS \
  -d DEBUG_ATOMIC_SLEEP -d DEBUG_LIST -d PROVE_RCU -d FAULT_INJECTION -d DEBUG_VM -d DEBUG_PAGEALLOC \
  -d SLUB_DEBUG_ON -d DEBUG_OBJECTS -d UBSAN -d KCSAN -d DEBUG_KMEMLEAK -d DEBUG_WW_MUTEX_SLOWPATH \
  -e XFS_FS -e BTRFS_FS
make -s -C "$src" O="$out" olddefconfig
nice -n 10 make -C "$src" O="$out" -j"$jobs" bzImage modules >"$out/build.log" 2>&1 || {
  tail -20 "$out/build.log"; exit 1; }
echo "built: $out/arch/x86/boot/bzImage"
