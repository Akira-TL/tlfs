. /lib.sh
rmmod tlfs && insmod /tlfs.ko rc_cache_pages=2 || fail "reloading the module with a tiny cache failed"
fresh
mount -t tlfs "$DISK" "$MNT" || fail "mount failed"
for i in 1 2 3 4; do
  dd if=/dev/urandom of="/tmp/f$i" bs=1M count=24 2>/dev/null || fail "making data $i failed"
  cp "/tmp/f$i" "$MNT/f$i" && sync || fail "write $i failed"
done
rm "$MNT/f2" && sync || fail "rm failed"
tlfs-test fsx "$MNT/fsx" 20000 5 /tmp/model || fail "fsx with a tiny cache"
umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" || fail "fsck not clean"
mount -t tlfs "$DISK" "$MNT" || fail "remount failed"
for i in 1 3 4; do cmp "$MNT/f$i" "/tmp/f$i" || fail "f$i differs"; done
cmp "$MNT/fsx" /tmp/model || fail "fsx file differs"
umount "$MNT" || fail "second umount failed"
rmmod tlfs && insmod /tlfs.ko || fail "restoring the module failed"
