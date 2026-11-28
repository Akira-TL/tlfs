. /lib.sh
fresh
phase() {
  mount -t tlfs "$DISK" "$MNT" || fail "mount before $1 failed"
  tlfs-test osync "$MNT/$1" 1048576 $2 $3 || fail "O_SYNC write of $1 failed"
  tlfs-test shutdown "$MNT" 2 || fail "shutdown after $1 failed"
  umount "$MNT" || fail "umount after $1 failed"
  fsck.tlfs "$DISK" >/tmp/fsck.out || { head -8 /tmp/fsck.out; fail "fsck not clean before replaying $1"; }
  mount -t tlfs "$DISK" "$MNT" || fail "remount after $1 failed"
  expect_eq "$(tr -d 'Z' <"$MNT/$1" | wc -c) $(stat -c %s "$MNT/$1")" "0 1048576" "$1 after replay"
  umount "$MNT" || fail "second umount after $1 failed"
  fsck.tlfs "$DISK" >/tmp/fsck.out || { head -20 /tmp/fsck.out; fail "fsck not clean after $1"; }
}
phase t1 4096
phase t2 65536 direct
phase t3 1048576 direct
