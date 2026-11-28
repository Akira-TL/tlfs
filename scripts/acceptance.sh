#!/usr/bin/env bash
set -uo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
out=${TLFS_ACCEPT_DIR:-$root/logs/acceptance}
known=${TLFS_KNOWN_FAILURES-}
rm -rf "$out" && mkdir -p "$out"
passed=1
note() { echo "acceptance: $*" | tee -a "$out/summary.txt"; }

scenarios() {
  local name=$1 group=$2 mode=$3 start
  start=$(date +%s)
  if TLFS_IN_WORKTREE=$mode TLFS_TEST_RUN="$out/$name" bash "$root/scripts/test.sh" -g $group \
    >"$out/$name.log" 2>&1; then
    note "$name scenarios PASS"
  else
    note "$name scenarios FAIL"
    passed=0
  fi
  grep -h "^tlfstest: FAIL\|^elapsed" "$out/$name.log" | sed 's/^/  /' | tee -a "$out/summary.txt"
  note "$name scenarios took $(($(date +%s) - start)) s"
}

scenarios lines "versions lines" ""
scenarios worktree worktree ""
scenarios lines-in-worktree "versions lines" 1
scenarios general general ""

start=$(date +%s)
export TLFS_SHARDS=${TLFS_SHARDS:-64} TLFS_PARALLEL=${TLFS_PARALLEL:-6} TLFS_SMP=${TLFS_SMP:-3}
bash "$root/scripts/xfstests.sh" -g auto -g log tlfs/001 tlfs/002 tlfs/003 tlfs/004 >"$out/xfstests.log" 2>&1
grep -h "^tlfsxfs: [0-9]* test\|^tlfsxfs: Failures\|^tlfsxfs: not run" "$out/xfstests.log" |
  sed 's/^/  /' | tee -a "$out/summary.txt"
failed=$(sed -n 's/^tlfsxfs: Failures: //p' "$out/xfstests.log" | tr ' ' '\n' | grep . |
  grep -vxF -f <(tr ' ' '\n' <<<"$known") | tr '\n' ' ')
lost=$(sed -n 's/.*shards without a summary: //p' "$out/xfstests.log")
if [ -z "$failed" ] && [ "${lost:-1}" = 0 ] && grep -q "^tlfsxfs: [0-9]* test" "$out/xfstests.log"; then
  note "xfstests PASS (known failures: $known)"
else
  note "xfstests FAIL: new failures [$failed], shards without a summary ${lost:-?}"
  passed=0
fi
note "xfstests took $(($(date +%s) - start)) s"
[ "$passed" = 1 ] && note "acceptance PASS" || note "acceptance FAIL"
[ "$passed" = 1 ]
