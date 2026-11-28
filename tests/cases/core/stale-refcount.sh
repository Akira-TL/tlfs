. /lib.sh
fresh
mount -t tlfs "$DISK" "$MNT" || fail "mount failed"
dd if=/dev/urandom of=/tmp/big bs=1M count=8 2>/dev/null
cp /tmp/big "$MNT/big" || fail "write failed"
umount "$MNT" || fail "umount failed"
tlfs-debug stale-refcount "$DISK" 1 || fail "could not plant a refcount page from a failed commit"
fsck.tlfs "$DISK" || fail "fsck did not ignore the page from the failed commit"
mount -t tlfs "$DISK" "$MNT" || fail "remount failed"
echo -n small >"$MNT/small" || fail "second write failed"
umount "$MNT" || fail "second umount failed"
fsck.tlfs "$DISK" || fail "the page from the failed commit came back after the next commit"
mount -t tlfs "$DISK" "$MNT" || fail "third mount failed"
cmp "$MNT/big" /tmp/big || fail "data changed"
umount "$MNT" || fail "third umount failed"
