#!/usr/bin/env bash
set -uo pipefail
bin=${TLFS_BIN:-$(cd "$(dirname "$0")" && pwd)}
work=${TLFS_WORK:-/var/tmp/tlfs-acceptance}
failures=0

check() {
  local name=$1
  shift
  if "$@" >/dev/null 2>&1; then echo "PASS $name"; else echo "FAIL $name"; failures=$((failures + 1)); fi
}

contains() { grep -q -- "$2" "$1"; }
equals() { [ "$(cat "$1")" = "$2" ]; }

cleanup() {
  [ -n "${watcher:-}" ] && kill "$watcher" 2>/dev/null && wait "$watcher" 2>/dev/null
  fusermount3 -u "$work/mnt" 2>/dev/null || umount "$work/mnt" 2>/dev/null || true
  [ -n "${daemon:-}" ] && kill "$daemon" 2>/dev/null && wait "$daemon" 2>/dev/null
  watcher='' daemon=''
}
trap cleanup EXIT

rm -rf "$work" && mkdir -p "$work/backing" "$work/mnt" "$work/plain"
"$bin/tlfsd" "$work/backing" "$work/mnt" --passthrough --allow-other >"$work/tlfsd.log" 2>&1 &
daemon=$!
mounted() { awk -v m="$work/mnt" '$2 == m { f = 1 } END { exit !f }' /proc/self/mounts; }
for _ in $(seq 100); do mounted && break; sleep 0.1; done
check "mounted" mounted
cd "$work/mnt" || exit 1
t() { "$bin/tlfs" "$@"; }

echo "== performance (64 MiB, passthrough)"
for dir in "$work/plain" "$work/mnt"; do
  sync
  start=$(date +%s%N)
  dd if=/dev/zero of="$dir/big" bs=1M count=64 conv=fsync status=none
  mid=$(date +%s%N)
  echo 3 >/proc/sys/vm/drop_caches
  dd if="$dir/big" of=/dev/null bs=1M status=none
  end=$(date +%s%N)
  echo "$dir: write $(((mid - start) / 1000000)) ms, read $(((end - mid) / 1000000)) ms"
  rm -f "$dir/big"
done
check "passthrough active" sh -c "! grep -q 'passthrough unavailable' '$work/tlfsd.log'"

echo "== ordinary files stay ordinary"
printf 'x\n' >plain.txt && printf 'y\n' >>plain.txt
t status plain.txt >"$work/out"
check "plain file not managed" contains "$work/out" "not managed"

echo "== line management"
printf 'one\ntwo\nthree\nfour\n' >notes.txt
t manage notes.txt >"$work/out"
check "manage" contains "$work/out" "managed"
"$bin/tlfs" watch . >"$work/watch.log" 2>&1 &
watcher=$!
sleep 0.3
TLFS_AGENT=agent-a t edit notes.txt --base 0 --at 1 --delete 1 --line ONE >"$work/a.out" &
first=$!
TLFS_AGENT=agent-b t edit notes.txt --base 0 --at 4 --delete 1 --line FOUR >"$work/b.out" &
wait "$first" "$!"
check "two agents on different lines both land" equals notes.txt "$(printf 'ONE\ntwo\nthree\nFOUR')"
TLFS_AGENT=agent-a t edit notes.txt --at 2 --delete 1 --line TWO-a >/dev/null
TLFS_AGENT=agent-b t edit notes.txt --base 0 --at 2 --delete 1 --line TWO-b >"$work/clash.out"
check "clash reported to the later writer" contains "$work/clash.out" "held back| TWO-b"
check "clash kept the earlier line" contains notes.txt "TWO-a"
sleep 0.3
check "watcher heard the clash" contains "$work/watch.log" "new conflict"
id=$(t conflicts notes.txt | awk '/unresolved/ { print $2; exit }')
t resolve notes.txt "$id" --take ours >/dev/null
check "resolve takes our line" contains notes.txt "TWO-b"
sleep 0.3
check "watcher heard the resolution" contains "$work/watch.log" "settled conflict"

echo "== plain writes to a managed file"
sed -i 's/three/THREE/' notes.txt
for _ in $(seq 50); do t log notes.txt | grep -q "external .* sed" && break; sleep 0.1; done
t log notes.txt >"$work/out"
check "sed save recorded with its program" grep -q "external .* sed" "$work/out"
check "blame names sed" sh -c "'$bin/tlfs' blame notes.txt | grep -q 'sed .*THREE'"

echo "== snapshots, restore, groups"
mkdir -p src
printf 'fn f() {}\n' >src/lib.rs && printf 'f();\n' >src/main.rs
t manage src/lib.rs >/dev/null && t manage src/main.rs >/dev/null
t snapshot . before >/dev/null
cat <<'EOF' | t apply . >"$work/out"
{"agent": "refactor", "files": [
  {"path": "src/lib.rs", "base": null, "replaces": [{"start": 1, "delete": 1, "lines": ["fn f(x: u8) {}"]}]},
  {"path": "src/main.rs", "base": null, "replaces": [{"start": 1, "delete": 1, "lines": ["f(1);"]}]}
]}
EOF
check "multi-file edit is one group" sh -c "grep -c 'group 1' '$work/out' | grep -q 2"
t undo-group . 1 >/dev/null
check "undo group" equals src/main.rs "f();"
t edit src/lib.rs --at 1 --delete 1 --line 'fn g() {}' >/dev/null
t restore src --snapshot before >/dev/null
check "restore directory to snapshot" equals src/lib.rs "fn f() {}"

echo "== leaving line management"
t release notes.txt >"$work/out" 2>&1
check "release asks for confirmation" contains "$work/out" "needs_confirmation"
t release notes.txt --confirm >/dev/null
printf 'later\n' >>notes.txt
sleep 0.3
t status notes.txt >"$work/out"
check "released file is ordinary again" contains "$work/out" "not managed"

echo "== speed of interface edits"
printf 'a\n' >speed.txt
start=$(date +%s%N)
for n in $(seq 200); do t edit speed.txt --at 1 --line "$n" >/dev/null; done
end=$(date +%s%N)
echo "200 edits: $(((end - start) / 1000000)) ms"

cd / && cleanup
trap - EXIT
echo "== $failures failure(s)"
exit "$failures"
