#!/usr/bin/env bash
set -uo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
name=${1:-}
if [ ! -f "$root/tests/scenarios/$name.sh" ] || [ "$name" = common ]; then
	echo "usage: $0 dev [auto] | db | build [full|auto|lines4k|ext4|btrfs] | capture"
	exit 2
fi
out=${TLFS_SCENARIO_DIR:-$root/logs/scenarios}/$name${2:+-$2}
mkdir -p "$out"
TLFS_DISCARD="${TLFS_DISCARD:-ignore}" TLFS_TIMEOUT="${TLFS_TIMEOUT:-900}" TLFS_DISK_SIZE="${TLFS_DISK_SIZE:-16G}" \
  TLFS_JOB="$root/tests/scenarios/$name.sh" TLFS_FILES="$root/tests/scenarios/common.sh" TLFS_RUN="$out/run" \
  TLFS_SMP="${TLFS_SMP:-4}" bash "$root/scripts/xfstests.sh" "${@:2}" >"$out/run.log" 2>&1
grep -a "^tlfsxfs: \(scenario\|metric\) " "$out/run.log" | sed 's/^tlfsxfs: //' | tee "$out/result.txt"
grep -q "scenario .* DONE failed=0" "$out/result.txt"
