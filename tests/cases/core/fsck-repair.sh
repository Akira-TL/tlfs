. /lib.sh
fresh
mount -t tlfs "$DISK" "$MNT" && mkdir "$MNT/d" || fail "mount failed"
i=0
while [ $i -lt 600 ]; do
	echo "file $i" >"$MNT/d/f$i" || fail "writing f$i failed"
	i=$((i + 1))
done
umount "$MNT" || fail "umount failed"
set -- $(tlfs-debug nodes "$DISK" | awk '$2 == 0 { print $1 }' | sed -n '2p;3p')
flip $((4096 * $1 + 3000))
flip $((4096 * ($2 + 1) + 3000))
fsck.tlfs "$DISK" >/tmp/fsck.out && fail "fsck missed the damaged copies"
fsck.tlfs -y "$DISK" >/tmp/fsck.out
expect_eq "$?" 1 "exit code after repairing everything"
grep -q "block $1: rewritten from the other copy" /tmp/fsck.out || { cat /tmp/fsck.out; fail "node not rewritten"; }
grep -q "block $(($2 + 1)): rewritten" /tmp/fsck.out || { cat /tmp/fsck.out; fail "copy not rewritten"; }
fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "not clean after repair"; }
mount -t tlfs "$DISK" "$MNT" || fail "mount after repair failed"
expect_eq "$(cat "$MNT/d/f300")" "file 300" "a file after repair"
echo new >"$MNT/d/new" && umount "$MNT" || fail "writing after repair failed"
