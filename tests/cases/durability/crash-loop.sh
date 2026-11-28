. /lib.sh
evidence() {
  for ino in $(awk '$1 == "inode" { sub(":", "", $2); print $2 }' /tmp/fsck.out | sort -u | head -5); do
    echo "== items of $ino"
    tlfs-debug dump-items "$DISK" "$ino" | head -40
    echo "== references to $ino"
    tlfs-debug find-refs "$DISK" "$ino" | head -20
  done
  tlfs-debug dump-log "$DISK" | head -40
}
fresh
for i in $(seq 20); do
  mount -t tlfs "$DISK" "$MNT" || fail "mount $i failed"
  mkdir -p "$MNT/s"
  tlfs-test stress "$MNT/s" 4 $((2 + i % 4)) >/dev/null &
  sleep $((1 + i % 4))
  tlfs-test shutdown "$MNT" 2 || fail "shutdown $i failed"
  wait
  umount "$MNT" || fail "umount $i failed"
  fsck.tlfs "$DISK" >/tmp/fsck.out || { head -20 /tmp/fsck.out; evidence; fail "fsck not clean after sudden stop $i"; }
done
