. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
mkdir "$MNT/v" "$MNT/n" || fail "mkdir failed"
tlfs policy volatile "$MNT/v" 2>/dev/null && fail "volatile accepted without the mount option"
expect_eq "$(tlfs policy "$MNT/v")" "full" "policy after the refused change"
umount "$MNT" && mount -t tlfs -o commit=600,volatile "$DISK" "$MNT" || fail "mounting with volatile failed"
tlfs policy volatile "$MNT/v" || fail "setting volatile failed"
expect_eq "$(tlfs policy "$MNT/v")" "volatile set-here" "policy on the volatile directory"
echo kept >"$MNT/v/old" && sync || fail "writing before the crash failed"
echo lost >"$MNT/v/f" && tlfs-test fsync "$MNT/v/f" "$MNT/v" || fail "fsync in the volatile directory failed"
echo synced >"$MNT/n/g" && tlfs-test fsync "$MNT/n/g" || fail "fsync in the normal directory failed"
expect_eq "$(tlfs policy "$MNT/v/f")" "volatile from /mnt/v" "policy inherited by a new file"
expect_eq "$(tlfs log "$MNT/v/f" | wc -l)" "0" "versions of a volatile file"
tlfs-test copy-direct "$DISK" /dev/vda || fail "copying the crash image failed"
umount "$MNT" || fail "umount failed"
fsck.tlfs /dev/vda >/tmp/fsck.out || { cat /tmp/fsck.out; fail "crash image not clean"; }
mount -t tlfs /dev/vda "$MNT" || fail "mounting the crash image failed"
expect_eq "$(cat "$MNT/n/g")" "synced" "fsync in a normal directory survives"
[ -e "$MNT/v/f" ] && fail "fsync in a volatile directory was made durable"
expect_eq "$(cat "$MNT/v/old")" "kept" "committed volatile file survives"
expect_eq "$(tlfs policy "$MNT/v")" "volatile set-here inactive" "volatile without the mount option"
echo durable >"$MNT/v/h" && tlfs-test fsync "$MNT/v/h" || fail "fsync without the mount option failed"
tlfs-test shutdown "$MNT" 2 && umount "$MNT" || fail "shutting down without flushing failed"
mount -t tlfs /dev/vda "$MNT" || fail "mounting after the shutdown failed"
expect_eq "$(cat "$MNT/v/h")" "durable" "fsync is durable while volatile is not allowed"
umount "$MNT" && fsck.tlfs /dev/vda >/tmp/fsck.out || { cat /tmp/fsck.out; fail "not clean after the shutdown"; }
