#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
usage="usage: scripts/mount.sh <backing-dir> <mountpoint> [--passthrough] [--allow-other]"
[ $# -ge 2 ] || { echo "$usage" >&2; exit 2; }
backing=$(realpath "$1"); mountpoint=$(realpath "$2"); shift 2
bin=${TLFSD:-${CARGO_TARGET_DIR:-$root/target}/debug/tlfsd}
[ -x "$bin" ] || { echo "tlfsd not found at $bin (set TLFSD or build first)" >&2; exit 1; }
mkdir -p "$root/logs"
name=$(printf '%s' "$mountpoint" | tr '/' '_')
log="$root/logs/tlfsd$name.log"; pidfile="$root/logs/tlfsd$name.pid"
nohup "$bin" "$backing" "$mountpoint" "$@" >>"$log" 2>&1 &
echo $! >"$pidfile"
for _ in $(seq 50); do
  if awk -v m="$mountpoint" '$2 == m && $3 ~ /^fuse/ { found = 1 } END { exit !found }' /proc/self/mounts; then
    echo "mounted $mountpoint (log $log)"
    exit 0
  fi
  kill -0 "$(cat "$pidfile")" 2>/dev/null || { echo "tlfsd exited, see $log" >&2; exit 1; }
  sleep 0.1
done
echo "mount did not appear, see $log" >&2; exit 1
