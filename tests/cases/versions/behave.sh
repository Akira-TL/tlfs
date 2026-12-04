. /lib.sh
DISK=/dev/vdb
fresh
tr=/sys/kernel/tracing
[ -d $tr/events ] || mount -t tracefs none $tr || fail "mounting tracefs failed"
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
mkdir "$MNT/d" "$MNT/quiet" || fail "mkdir failed"
echo >$tr/trace
for e in tlfs_activity tlfs_file_behave tlfs_dir_behave; do
	echo 1 >$tr/events/tlfs/$e/enable || fail "enabling $e failed"
done
d=$(stat -c %i "$MNT/d")
q=$(stat -c %i "$MNT/quiet")
(cd "$MNT/d" && touch $(seq 1 40)) || fail "creating files failed"
mv "$MNT/d/1" "$MNT/quiet/" || fail "moving a file out failed"
dd if=/dev/zero of="$MNT/quiet/f" bs=1M count=1 conv=fsync 2>/dev/null || fail "writing f failed"
for i in 1 2 3 4 5; do
	dd if=/dev/zero of="$MNT/quiet/f" bs=4k count=1 seek=$((i * 37)) conv=notrunc,fsync 2>/dev/null ||
		fail "overwriting f failed"
done
f=$(stat -c %i "$MNT/quiet/f")
sleep 2
for e in tlfs_activity tlfs_file_behave tlfs_dir_behave; do echo 0 >$tr/events/tlfs/$e/enable; done
stamp() { awk -v want="$1" '$0 ~ want { sub(":", "", $4); print $4; exit }' $tr/trace; }
first=$(stamp "tlfs_activity: .* parent $d create")
early=$(stamp "tlfs_dir_behave: .* ino $d ")
[ -n "$first" ] && [ -n "$early" ] || { grep behave $tr/trace; fail "no snapshot of d"; }
awk -v a="$first" -v b="$early" 'BEGIN { exit !(b - a < 0.5) }' ||
	fail "the first snapshot of d came $first -> $early, not before the one-second tick"
sum() {
	n=0
	for v in $(sed -n "s/^.*tlfs_$1_behave: .* ino $2 .*$3 {\([^}]*\)}.*$/\1/p" $tr/trace | cut -d, -f"$4"); do
		n=$((n + v))
	done
	echo $n
}
expect_eq "$(sum dir "$q" made 1) $(sum dir "$q" renames 1)" "1 1" "quiet: one create and one move in"
expect_eq "$(sum dir "$d" made 1) $(sum dir "$d" renames 2)" "40 1" "d: forty creates and one move out"
expect_eq "$(sum file "$f" kinds 4)" "5" "f: overwrites"
n=0
for v in $(sed -n "s/^.*tlfs_file_behave: .* ino $f .* fsyncs \([0-9]*\) .*$/\1/p" $tr/trace); do n=$((n + v)); done
expect_eq "$n" "6" "f: fsyncs"
! grep -q "behave: .*quiet" $tr/trace || fail "a snapshot carries a name"
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after behave"; }
