#!/usr/bin/env bash
set -uo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
suite=${1:-compare}
suites="compare|build|parallel|profile|compress|tree|edit-concurrency"
[ -f "$root/tests/bench/$suite.sh" ] || { echo "usage: $0 [$suites]"; exit 2; }
out=${TLFS_BENCH_DIR:-$root/logs/bench}/$suite
mkdir -p "$out"
TLFS_DISCARD="${TLFS_DISCARD:-ignore}" \
  TLFS_JOB="$root/tests/bench/$suite.sh" TLFS_FILES="$root/tests/bench/common.sh" TLFS_RUN="$out/run" \
  TLFS_SMP="${TLFS_SMP:-4}" bash "$root/scripts/xfstests.sh" >"$out/run.log" 2>&1
grep -a "^tlfsxfs: bench " "$out/run.log" | awk '
  function median(k,    i, j, x, c) {
    c = cnt[k]
    for (i = 2; i <= c; i++)
      for (j = i; j > 1 && all[k, j] + 0 < all[k, j - 1] + 0; j--) {
        x = all[k, j]; all[k, j] = all[k, j - 1]; all[k, j - 1] = x
      }
    return all[k, int((c + 1) / 2)]
  }
  function ratio(m, t, o) {
    t += 0; o += 0
    return (o > 0 && t > 0) ? (m ~ /_(seconds|used_mib|written_mib)$/ ? o / t : t / o) * 100 : 0
  }
  {
    k = $3 SUBSEP $4; all[k, ++cnt[k]] = $5
    if (!($4 in seen)) { seen[$4] = 1; order[++n] = $4 }
    if (!($3 in fseen)) { fseen[$3] = 1; fs[++nf] = $3 }
  }
  END {
    head = "| 项目（各轮中位数） |"; rule = "| --- |"
    for (f = 1; f <= nf; f++) { head = head " " fs[f] " |"; rule = rule " --- |" }
    for (f = 1; f <= nf; f++)
      if (fs[f] ~ /^(tlfs|tmpfs)/ && ("ext4" in fseen)) {
        head = head " " fs[f] " 相对 ext4 | " fs[f] " 相对 btrfs |"; rule = rule " --- | --- |"
      }
    print head; print rule
    for (i = 1; i <= n; i++) {
      m = order[i]; line = "| " m " |"
      for (f = 1; f <= nf; f++) line = line " " median(fs[f] SUBSEP m) " |"
      for (f = 1; f <= nf; f++)
        if (fs[f] ~ /^(tlfs|tmpfs)/ && ("ext4" in fseen)) {
          t = median(fs[f] SUBSEP m); e = median("ext4" SUBSEP m); b = median("btrfs" SUBSEP m)
          line = line sprintf(" %.0f%% | %.0f%% |", ratio(m, t, e), ratio(m, t, b))
        }
      print line
    }
  }' | tee "$out/table.md"
