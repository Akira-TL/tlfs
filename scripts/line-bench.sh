#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
work=${TLFS_BENCH_WORK:-$root/logs/line-bench}
mkdir -p "$work/extra"
cp "$root/tests/vm/tlfs-test.c" "$work/extra/code.c"
msgunfmt /usr/share/locale/zh_CN/LC_MESSAGES/aria2.mo -o "$work/aria2.po"
head -n 1975 "$work/aria2.po" >"$work/extra/tr.po"
TLFS_EXTRA="$work/extra" TLFS_TEST_RUN="$work/run" bash "$root/scripts/test.sh" line-bench
grep -a "^bench" "$work/run/console.log" | sed 's/\r$//'
