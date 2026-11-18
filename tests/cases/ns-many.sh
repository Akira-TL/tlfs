. /lib.sh
fresh
mount -t tlfs "$DISK" "$MNT" || fail "mount failed"
mkdir "$MNT/big" "$MNT/race" || fail "mkdir failed"
tlfs-test many "$MNT/big" 10000 || fail "many entries"
umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" || fail "fsck not clean after many entries"
mount -t tlfs "$DISK" "$MNT" || fail "remount failed"
expect_eq "$(ls "$MNT/big" | wc -l)" "5000" "entries after remount"
tlfs-test race "$MNT/race" 300 5 || fail "readdir during concurrent changes"
umount "$MNT" || fail "second umount failed"
fsck.tlfs "$DISK" || fail "fsck not clean after the race"
