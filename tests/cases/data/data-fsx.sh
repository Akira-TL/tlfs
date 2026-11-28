. /lib.sh
fresh
mount -t tlfs "$DISK" "$MNT" || fail "mount failed"
for seed in 11 23 37; do
  tlfs-test fsx "$MNT/f$seed" 50000 $seed "/tmp/model$seed" || fail "fsx seed $seed"
done
umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" || fail "fsck not clean"
mount -t tlfs "$DISK" "$MNT" || fail "remount failed"
for seed in 11 23 37; do cmp "$MNT/f$seed" "/tmp/model$seed" || fail "f$seed differs after remount"; done
umount "$MNT" || fail "second umount failed"
