dev=/dev/vdc
mnt=/mnt/scratch
seg=${TLFS_STRESS_SEG:-1}
secs=${TLFS_STRESS_SECS:-420}
ltp=/opt/xfstests/ltp

say() { echo "STRESS $SECONDS s: $*"; }

dump_state() {
	echo w >/proc/sysrq-trigger
	echo l >/proc/sysrq-trigger
	sleep 1
	dmesg | tail -n 200 | sed "s/^/STRESS dmesg: /"
	ps -eo pid,stat,wchan:32,args | awk '$2 !~ /^I/' | sed "s/^/STRESS ps: /"
}

watchdog() {
	(sleep 60; say "stuck in $1"; dump_state) &
	dog=$!
}

calm() { kill $dog 2>/dev/null; wait $dog 2>/dev/null; }

latest() { tlfs log "$1" 2>/dev/null | awk 'END { print $1 }'; }

lines_loop() {
	local dir=$1 n=0 v
	mkdir -p "$dir"
	seq 1 200 >"$dir/text"
	while :; do
		n=$((n + 1))
		v=$(latest "$dir/text")
		[ -n "$v" ] && printf 'edit %s\n' "$n" | tlfs edit "$dir/text" "$v" $((n % 150 + 1)) 1 - >/dev/null 2>&1
		echo "append $n" >>"$dir/text"
		tlfs diff "$dir/text" >/dev/null 2>&1
		[ $((n % 7)) -eq 0 ] && tlfs blame "$dir/text" >/dev/null 2>&1
		[ $((n % 11)) -eq 0 ] && tlfs revert -v 1 "$dir/text" >/dev/null 2>&1
		sleep 0.2
	done
}

tree_loop() {
	local n=0
	mkdir -p $mnt/src
	seq 1 50 >$mnt/src/shared
	tlfs worktree add $mnt/src $mnt/wt >/dev/null 2>&1
	while :; do
		n=$((n + 1))
		echo $n >/tmp/tree.n
		echo "wt $n" >>$mnt/wt/shared
		echo "src $n" >$mnt/src/own.$((n % 5))
		[ $((n % 3)) -eq 0 ] && tlfs worktree merge $mnt/wt $mnt/src >/dev/null 2>>/tmp/merge.err
		[ $((n % 5)) -eq 0 ] && tlfs snapshot create s$n $mnt/src >/dev/null 2>&1
		[ $((n % 5)) -eq 0 ] && tlfs snapshot delete s$((n - 10)) $mnt/src >/dev/null 2>&1
		[ $((n % 13)) -eq 0 ] && tlfs gc $mnt >/dev/null 2>&1
		sleep 0.5
	done
}

start_load() {
	local s=$1
	mkdir -p $mnt/fss
	$ltp/fsstress -d $mnt/fss -p 4 -n 100000000 -l 0 -s $s >/dev/null 2>&1 &
	$ltp/fsx -q -N 100000000 -S $s $mnt/fsx.file >/dev/null 2>&1 &
	lines_loop $mnt/lines &
	tree_loop &
}

stop_load() {
	kill $(jobs -p) 2>/dev/null
	pkill -9 -f "$mnt" 2>/dev/null
	wait 2>/dev/null
}

unmount() {
	local i
	for i in 1 2 3 4 5 6 7 8 9 10; do
		umount $mnt 2>/dev/null && return 0
		pkill -9 -f "$mnt" 2>/dev/null
		sleep 1
	done
	say "umount failed after $1"
	return 1
}

count() { "$@" 2>/dev/null | wc -l; }

report() {
	say "files $(find $mnt -type f | wc -l) snapshots $(count tlfs snapshot list $mnt)"
	say "versions: text $(count tlfs log $mnt/lines/text) shared $(count tlfs log $mnt/src/shared)"
	say "tree rounds $(cat /tmp/tree.n 2>/dev/null) merge errors $(count cat /tmp/merge.err)"
	sort /tmp/merge.err 2>/dev/null | uniq -c | head -3 | sed "s/^/STRESS merge: /"
}

check() {
	timeout 120 fsck.tlfs $dev >/tmp/fsck.out 2>&1
	local rc=$?
	[ $rc -le 1 ] && return 0
	say "fsck failed after $1 rc $rc"
	head -20 /tmp/fsck.out
	return 1
}

mkfs.tlfs $dev >/dev/null || { say "mkfs failed"; exit 1; }
mount -t tlfs $dev $mnt || { say "mount failed"; exit 1; }
half=$((secs / 2 + seg % 60))
say "segment $seg secs $secs shutdown at $half"
start_load $((seg * 2))
sleep $half
xfs_io -x -c "shutdown" $mnt
stop_load
watchdog "unmount after shutdown"
unmount shutdown || exit 1
check shutdown || exit 1
calm
mount -t tlfs $dev $mnt || { say "mount after shutdown failed"; exit 1; }
start_load $((seg * 2 + 1))
sleep $((secs - half))
stop_load
report
watchdog "final unmount"
unmount end || exit 1
check end || exit 1
calm
say "segment $seg ok"
