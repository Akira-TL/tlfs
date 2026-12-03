. /lib.sh
fresh
extents() { tlfs-test where "$1" | wc -l; }
used() { sync && df -k "$MNT" | awk 'NR == 2 { print $3 }'; }
settled() {
	prev=-1 cur=$(used)
	while [ "$cur" != "$prev" ]; do
		prev=$cur
		sleep 2
		cur=$(used)
	done
	echo "$cur"
}
scatter() {
	bs=${3:-68}
	cp "$MNT/$1" "/tmp/${1##*/}" || fail "saving $1 failed"
	i=0
	while [ $i -lt "$2" ]; do
		at=$((RANDOM % (16384 / bs)))
		dd if=/dev/urandom of=/tmp/blk bs=${bs}k count=1 2>/dev/null
		put() { dd if=/tmp/blk of="$1" bs=${bs}k seek=$at conv=notrunc 2>/dev/null; }
		put "$MNT/$1" && put "/tmp/${1##*/}" || fail "rewriting $1 failed"
		i=$((i + 1))
	done
	sync
}
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
mkdir "$MNT/nh" && tlfs policy no-history "$MNT/nh" || fail "setting no-history failed"
for f in nh/auto nh/manual nh/shared full; do
	dd if=/dev/urandom of="$MNT/$f" bs=1M count=16 2>/dev/null || fail "writing $f failed"
done
sync

scatter nh/manual 60
[ "$(extents "$MNT/nh/manual")" -gt 30 ] || fail "manual has only $(extents "$MNT/nh/manual") extents after rewriting"
tlfs defrag -v "$MNT/nh/manual" >/dev/null || fail "manual defrag failed"
[ "$(extents "$MNT/nh/manual")" -le 16 ] || fail "manual defrag left $(extents "$MNT/nh/manual") extents"
cmp "$MNT/nh/manual" /tmp/manual || fail "manual changed after defrag"

scatter nh/shared 60
tlfs-test clone "$MNT/nh/shared" "$MNT/nh/copy" || fail "clone failed"
n=$(extents "$MNT/nh/shared")
before=$(used)
tlfs defrag "$MNT/nh/shared" || fail "defrag of a cloned file failed"
expect_eq "$(extents "$MNT/nh/shared")" "$n" "extents of a file whose blocks are shared"
[ "$(used)" -le "$before" ] || fail "defrag split shared blocks"
cmp "$MNT/nh/copy" /tmp/shared && cmp "$MNT/nh/shared" /tmp/shared || fail "content after defrag of shared blocks"

cp "$MNT/full" /tmp/full1 || fail "saving the first version failed"
scatter full 30
versions=$(tlfs log "$MNT/full" | wc -l)
before=$(settled)
tlfs defrag "$MNT/full" || fail "defrag of a file with versions failed"
expect_eq "$(tlfs log "$MNT/full" | wc -l)" "$versions" "versions after defrag"
after=$(used)
[ "$after" -le "$before" ] || fail "defrag moved blocks kept by versions: $before KiB used before, $after after"
cmp "$MNT/full" /tmp/full || fail "content of the file with versions after defrag"
tlfs cat -v 1 "$MNT/full" | cmp - /tmp/full1 || fail "the first version after defrag"

scatter nh/auto 300 4
times=$(stat -c "%Y %Z" "$MNT/nh/auto")
waited=0
while sleep 2 && sync && [ "$(extents "$MNT/nh/auto")" -gt 64 ] && [ $waited -lt 30 ]; do
	waited=$((waited + 2))
done
[ "$(extents "$MNT/nh/auto")" -le 64 ] || fail "background defrag left $(extents "$MNT/nh/auto") extents"
cmp "$MNT/nh/auto" /tmp/auto || fail "auto changed after background defrag"
expect_eq "$(stat -c "%Y %Z" "$MNT/nh/auto")" "$times" "timestamps after background defrag"

dd if=/dev/urandom of="$MNT/nh/race" bs=1M count=16 2>/dev/null || fail "writing race failed"
scatter nh/race 60 4
tlfs-test mapwrite "$MNT/nh/race" 20 &
writer=$!
while kill -0 $writer 2>/dev/null; do
	tlfs defrag "$MNT/nh/race" >/dev/null || fail "defrag while the file is written through a mapping failed"
done
wait $writer || fail "writing race through a mapping failed"
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after defrag"; }
