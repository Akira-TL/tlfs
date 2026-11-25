#!/usr/bin/env bash
set -uo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
out=${TLFS_BENCH_DIR:-$root/logs/bench}
mkdir -p "$out"
TLFS_JOB="$root/tests/bench/compare.sh" TLFS_RUN="$out/run" TLFS_SMP="${TLFS_SMP:-4}" \
  bash "$root/scripts/xfstests.sh" >"$out/run.log" 2>&1
grep -a "^tlfsxfs: bench " "$out/run.log" | awk '
  { v[$3, $4] = $5; if (!($4 in seen)) { seen[$4] = 1; order[++n] = $4 } }
  END {
    print "| 项目 | tlfs | ext4 | XFS | tlfs 相对 ext4 |"
    print "| --- | --- | --- | --- | --- |"
    for (i = 1; i <= n; i++) {
      m = order[i]; t = v["tlfs", m]; e = v["ext4", m]
      ratio = (e > 0 && t > 0) ? (m ~ /_seconds$/ ? e / t : t / e) : 0
      printf "| %s | %s | %s | %s | %.0f%% |\n", m, t, e, v["xfs", m], ratio * 100
    }
  }' | tee "$out/table.md"
