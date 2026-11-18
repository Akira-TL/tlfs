. /lib.sh
fresh
for i in $(seq 20); do
  mount -t tlfs "$DISK" "$MNT" || fail "mount $i failed"
  mkdir -p "$MNT/s"
  tlfs-test stress "$MNT/s" 4 $((2 + i % 4)) >/dev/null &
  sleep $((1 + i % 4))
  tlfs-test shutdown "$MNT" 2 || fail "shutdown $i failed"
  wait
  umount "$MNT" || fail "umount $i failed"
  fsck.tlfs "$DISK" >/tmp/fsck.out || { head -20 /tmp/fsck.out; fail "fsck not clean after sudden stop $i"; }
done
