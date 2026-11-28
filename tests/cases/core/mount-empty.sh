. /lib.sh
fresh
mount -t tlfs "$DISK" "$MNT" || fail "mount failed"
expect_eq "$(ls -a "$MNT" | tr '\n' ' ')" ". .. " "root lists only dots"
expect_eq "$(stat -c %a "$MNT")" "755" "root mode"
df "$MNT" >/dev/null || fail "statfs failed"
umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" || fail "fsck not clean"
