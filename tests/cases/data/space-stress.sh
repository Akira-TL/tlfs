. /lib.sh
fresh
mount -t tlfs "$DISK" "$MNT" || fail "mount failed"
free0=$(df -k "$MNT" | awk 'NR==2 { print $4 }')
mkdir "$MNT/s" || fail "mkdir failed"
tlfs-test stress "$MNT/s" 8 60 || fail "stress"
umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" || fail "fsck not clean after stress"
mount -t tlfs "$DISK" "$MNT" || fail "remount failed"
rm -rf "$MNT/s" || fail "rm -rf failed"
tlfs gc -a "$MNT" >/dev/null || fail "history cleanup failed"
umount "$MNT" || fail "second umount failed"
fsck.tlfs "$DISK" || fail "fsck not clean after removing everything"
mount -t tlfs "$DISK" "$MNT" || fail "third mount failed"
free1=$(df -k "$MNT" | awk 'NR==2 { print $4 }')
[ "$free1" -ge $((free0 - 512)) ] ||
	fail "expected about $free0 KiB available, got $free1: free space after removing everything"
umount "$MNT" || fail "third umount failed"
