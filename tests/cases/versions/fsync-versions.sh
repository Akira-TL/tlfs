. /lib.sh
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" && cd "$MNT" || fail "mount failed"
tlfs-test osync f 1048576 4096 && settle || fail "256 synchronous writes in one open"
expect_eq "$(tlfs log f | wc -l)" "1" "versions after 256 synchronous writes in one open"
echo one >g && settle || fail "first save of g"
exec 3>>g
echo two >&3 && tlfs-test fsync g || fail "fsync of g while it stays open"
cd / && tlfs-test shutdown "$MNT" 2 || fail "shutdown without flushing"
exec 3>&-
umount "$MNT" && mount -t tlfs "$DISK" "$MNT" || fail "remount after the shutdown"
expect_eq "$(cat "$MNT/g" | tr '\n' ' ')" "one two " "content synced before the shutdown"
expect_eq "$(tlfs log "$MNT/g" | wc -l)" "1" "no version from the fsync itself"
: >>"$MNT/g" && settle || fail "closing g after the remount"
expect_eq "$(tlfs log "$MNT/g" | wc -l)" "2" "content written before the shutdown sealed on the next close"
expect_eq "$(tlfs cat -v 2 "$MNT/g" | tr '\n' ' ')" "one two " "second version holds the synced content"
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck at the end"; }
