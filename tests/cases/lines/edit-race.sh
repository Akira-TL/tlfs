. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" && cd "$MNT" && mkdir d s || fail "mount failed"
i=0
while [ $i -lt 8 ]; do
	seq 1 40 | sed "s/^/d$i /" >d/f$i && seq 1 40 | sed "s/^/s$i /" >s/t$i && i=$((i + 1)) || fail "setup $i failed"
done
settle && tlfs worktree add s w >/dev/null || fail "worktree failed"
start=$(date +%s)
end=$((start + 20))
last() { tlfs log "$1" | tail -1 | awk '{ print $2 }'; }

edits() {
	tag=$1 line=$2
	shift 2
	n=0
	while [ "$(date +%s)" -lt $end ]; do
		echo "$tag $n" >/tmp/x.$tag
		args=
		for f in "$@"; do args="$args $f $(last "$f") $((line + n % 3)) 1 /tmp/x.$tag"; done
		tlfs edit -a "$tag" $args >>/tmp/out.$tag 2>>/tmp/err.$tag
		n=$((n + 1))
	done
	touch /tmp/done.$tag
}

reverts() {
	while [ "$(date +%s)" -lt $end ]; do
		tlfs revert -t "$start" d >/dev/null 2>>/tmp/err.revert
		sleep 1
	done
	touch /tmp/done.revert
}

merges() {
	n=0
	while [ "$(date +%s)" -lt $end ]; do
		sed -i "1s/.*/w $n/" w/t1 && tlfs worktree merge w s >/dev/null 2>>/tmp/err.merge
		n=$((n + 1))
	done
	touch /tmp/done.merge
}

rm -f /tmp/out.* /tmp/err.* /tmp/done.*
edits a 1 d/f0 &
edits b 1 d/f1 &
edits c 10 d/f2 d/f3 d/f4 &
edits e 20 d/f3 d/f4 d/f5 &
edits g 5 s/t0 s/t1 &
reverts &
merges &
waited=0
while [ "$(ls /tmp/done.* 2>/dev/null | wc -l)" -lt 7 ] && [ $waited -lt 90 ]; do
	sleep 1
	waited=$((waited + 1))
done
[ $waited -lt 90 ] || { dmesg | grep -A20 "blocked for" | head -40; fail "a worker did not finish"; }
wait
expect_eq "$(cat /tmp/out.* | awk '/^group/ { print $2 }' | sort | uniq -d | wc -l)" "0" "unique group numbers"
[ "$(cat /tmp/out.* | grep -c '^group')" -gt 20 ] || fail "too few edits went through: $(cat /tmp/err.* | head -3)"
ids=$(for f in d/f0 d/f1 d/f2 d/f3 d/f4 d/f5 s/t0 s/t1; do tlfs conflicts "$f"; done | awk '/^conflict/ { print $2 }')
expect_eq "$(echo "$ids" | grep . | sort | uniq -d | wc -l)" "0" "unique conflict numbers"
dmesg | grep -q "possible recursive\|possible circular\|BUG:\|WARNING:" && fail "lockdep warning"
cd / && umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck at the end"; }
