#!/usr/bin/env bash
set -uo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
out=${TLFS_ACCEPT_DIR:-$root/logs/acceptance}
known=${TLFS_KNOWN_FAILURES:-generic/417}
rm -rf "$out" && mkdir -p "$out"
passed=1
note() { echo "acceptance: $*" | tee -a "$out/summary.txt"; }

start=$(date +%s)
if TLFS_TEST_RUN="$out/lines" bash "$root/scripts/test.sh" -g lines >"$out/lines.log" 2>&1; then
  note "line scenarios PASS"
else
  note "line scenarios FAIL"
  passed=0
fi
grep -h "^tlfstest: FAIL\|^elapsed" "$out/lines.log" | sed 's/^/  /' | tee -a "$out/summary.txt"
note "line scenarios took $(($(date +%s) - start)) s"

start=$(date +%s)
export TLFS_SHARDS=${TLFS_SHARDS:-16} TLFS_PARALLEL=${TLFS_PARALLEL:-4} TLFS_SMP=${TLFS_SMP:-4}
bash "$root/scripts/xfstests.sh" \
  -g quick -g log generic/620 tlfs/001 tlfs/002 tlfs/003 tlfs/004 >"$out/xfstests.log" 2>&1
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
[ "$passed" = 1 ] && note "milestone 3 acceptance PASS" || note "milestone 3 acceptance FAIL"
[ "$passed" = 1 ]
