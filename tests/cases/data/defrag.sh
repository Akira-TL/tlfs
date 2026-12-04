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
[ "$after" -le $((before + 256)) ] ||
	fail "defrag moved blocks kept by versions: $before KiB used before, $after after (a few 32 KiB tree nodes allowed)"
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
tr=/sys/kernel/tracing
[ -d $tr/events ] || mount -t tracefs none $tr || fail "mounting tracefs failed"
echo 1 >$tr/events/tlfs/tlfs_defrag_file/enable || fail "enabling the defrag tracepoint failed"
moved() { awk -v ino="$(stat -c %i "$MNT/$1")" '/tlfs_defrag_file/ && $0 ~ " ino " ino " moved " {
	for (i = 1; i < NF; i++) if ($i == "moved") n += $(i + 1); print n + 0 }' $tr/trace | tail -1; }
passes() { awk -v ino="$(stat -c %i "$MNT/$1")" '/tlfs_defrag_file/ && $0 ~ " ino " ino " moved [1-9]" { n++ }
	END { print n + 0 }' $tr/trace; }
dd if=/dev/urandom of="$MNT/nh/hot" bs=1M count=16 2>/dev/null && sync && echo >$tr/trace || fail "writing hot failed"
end=$(($(date +%s) + 30))
while [ "$(date +%s)" -lt $end ]; do
	dd if=/dev/urandom of="$MNT/nh/hot" bs=4k count=1 seek=$((RANDOM % 4096)) conv=notrunc 2>/dev/null ||
		fail "rewriting hot failed"
done
n=$(passes nh/hot)
[ "$n" -le 3 ] || fail "a file under constant random writes was defragmented $n times in 30s"
dd if=/dev/urandom of="$MNT/nh/spans" bs=1M count=32 2>/dev/null && sync || fail "writing spans failed"
i=0
while [ $i -lt 100 ]; do
	dd if=/dev/urandom of="$MNT/nh/spans" bs=128k count=1 seek=$((128 + RANDOM % 128)) conv=notrunc 2>/dev/null ||
		fail "fragmenting the second window of spans failed"
	i=$((i + 1))
done
sync && echo >$tr/trace
scatter nh/spans 100 4
sleep 12
n=$(moved nh/spans)
[ "$n" -gt 0 ] && [ "$n" -le 4096 ] || fail "background defrag moved $n blocks instead of only the written window"
cmp "$MNT/nh/spans" /tmp/spans || fail "spans changed after background defrag"
echo 0 >$tr/events/tlfs/tlfs_defrag_file/enable
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after defrag"; }
