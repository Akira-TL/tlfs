. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
mkdir "$MNT/d" && touch "$MNT/d/foo" && ln "$MNT/d/foo" "$MNT/d/bar" && sync || fail "setup failed"
rm "$MNT/d/bar" || fail "unlink failed"
echo 2 >/proc/sys/vm/drop_caches
tlfs-test fsync "$MNT/d/foo" || fail "fsync failed"
tlfs-test copy-direct "$DISK" /dev/vda || fail "copying the crash image failed"
umount "$MNT" || fail "umount failed"
mount -t tlfs /dev/vda "$MNT" || fail "mounting the crash image failed"
expect_eq "$(ls "$MNT/d" | tr '\n' ' ')" "foo " "entries after the crash"
expect_eq "$(stat -c %h "$MNT/d/foo")" "1" "link count after the crash"
umount "$MNT" || fail "second umount failed"
fsck.tlfs /dev/vda || fail "fsck not clean"
