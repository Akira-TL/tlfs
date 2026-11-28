. /lib.sh
fresh
mount -t tlfs "$DISK" "$MNT" || fail "mount failed"
chmod 700 "$MNT" || fail "chmod failed"
touch -d "2001-02-03 04:05:06" "$MNT" || fail "touch failed"
umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" || fail "fsck not clean after umount"
mount -t tlfs "$DISK" "$MNT" || fail "remount failed"
expect_eq "$(stat -c %a "$MNT")" "700" "mode after remount"
expect_eq "$(stat -c %Y "$MNT")" "$(date -d '2001-02-03 04:05:06' +%s)" "mtime after remount"
chmod 750 "$MNT" || fail "second chmod failed"
sleep 7
fsck.tlfs "$DISK" || fail "fsck not clean after the periodic commit"
umount "$MNT" || fail "second umount failed"
mount -t tlfs "$DISK" "$MNT" || fail "third mount failed"
expect_eq "$(stat -c %a "$MNT")" "750" "mode after the periodic commit"
for i in $(seq 200); do chmod 7$((i % 8))$((i / 8 % 8)) "$MNT" || fail "chmod $i failed"; done
umount "$MNT" || fail "third umount failed"
fsck.tlfs "$DISK" || fail "fsck not clean after many changes"
