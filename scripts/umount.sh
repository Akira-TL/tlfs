#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
[ $# -eq 1 ] || { echo "usage: scripts/umount.sh <mountpoint>" >&2; exit 2; }
mountpoint=$(realpath "$1")
name=$(printf '%s' "$mountpoint" | tr '/' '_')
pidfile="$root/logs/tlfsd$name.pid"
fusermount3 -u "$mountpoint" 2>/dev/null || umount "$mountpoint" 2>/dev/null || true
if [ -f "$pidfile" ]; then
  pid=$(cat "$pidfile")
  for _ in $(seq 50); do kill -0 "$pid" 2>/dev/null || break; sleep 0.1; done
  kill "$pid" 2>/dev/null || true
  rm -f "$pidfile"
fi
echo "unmounted $mountpoint"
