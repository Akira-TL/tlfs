. /lib.sh
fresh
mount -t tlfs -o bogus "$DISK" "$MNT" 2>/dev/null && { umount "$MNT"; fail "accepted an unknown option"; }
mount -t tlfs -o discard "$DISK" "$MNT" || fail "mount with discard failed"
opts() { awk -v m="$MNT" '$2 == m { print $4 }' /proc/mounts; }
expect_eq "$(opts)" "rw,relatime,discard" "options shown in /proc/mounts"
dd if=/dev/urandom of="$MNT/f" bs=1M count=4 2>/dev/null && sync || fail "write with discard failed"
rm "$MNT/f" && sync || fail "remove with discard failed"
echo -n one >"$MNT/one" || fail "write one failed"
mount -o remount,ro "$MNT" || fail "remount ro failed"
echo x >"$MNT/two" 2>/dev/null && fail "wrote on a read-only mount"
expect_eq "$(opts)" "ro,relatime,discard" "a remount keeps the options it does not name"
fsck.tlfs "$DISK" || fail "fsck not clean while mounted read-only"
mount -o remount,rw,nodiscard "$MNT" || fail "remount rw failed"
echo -n two >"$MNT/two" || fail "write after remount rw failed"
mkfs.tlfs -f "$DISK" >/dev/null 2>&1 && fail "formatted a mounted device"
fsck.tlfs -y "$DISK" >/dev/null 2>&1
expect_eq "$?" "8" "repairing a mounted device"
expect_eq "$(cat "$MNT/one")" "one" "content after refusing to format a mounted device"
umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" || fail "fsck not clean"
mount -t tlfs "$DISK" "$MNT" || fail "remount failed"
expect_eq "$(cat "$MNT/one")$(cat "$MNT/two")" "onetwo" "contents after remounts"
umount "$MNT" || fail "second umount failed"
