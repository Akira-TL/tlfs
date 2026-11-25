#!/usr/bin/env bash
set -uo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
out=${TLFS_BENCH_DIR:-$root/logs/bench}
mkdir -p "$out"
TLFS_JOB="$root/tests/bench/compare.sh" TLFS_RUN="$out/run" TLFS_SMP="${TLFS_SMP:-4}" \
  bash "$root/scripts/xfstests.sh" >"$out/run.log" 2>&1
grep -a "^tlfsxfs: bench " "$out/run.log" | awk '
  function median(k,    i, j, x, c) {
    c = cnt[k]
    for (i = 2; i <= c; i++)
      for (j = i; j > 1 && all[k, j] < all[k, j - 1]; j--) {
        x = all[k, j]; all[k, j] = all[k, j - 1]; all[k, j - 1] = x
      }
    return all[k, int((c + 1) / 2)]
  }
  { k = $3 SUBSEP $4; all[k, ++cnt[k]] = $5 + 0; if (!($4 in seen)) { seen[$4] = 1; order[++n] = $4 } }
  function ratio(m, t, o) { return (o > 0 && t > 0) ? (m ~ /_seconds$/ ? o / t : t / o) * 100 : 0 }
  END {
    print "| 项目（3 轮中位数） | tlfs | ext4 | XFS | btrfs | tlfs 相对 ext4 | tlfs 相对 btrfs |"
    print "| --- | --- | --- | --- | --- | --- | --- |"
    for (i = 1; i <= n; i++) {
      m = order[i]; t = median("tlfs" SUBSEP m); e = median("ext4" SUBSEP m); b = median("btrfs" SUBSEP m)
      printf "| %s | %s | %s | %s | %s | %.0f%% | %.0f%% |\n", m, t, e, median("xfs" SUBSEP m), b,
        ratio(m, t, e), ratio(m, t, b)
    }
  }' | tee "$out/table.md"
