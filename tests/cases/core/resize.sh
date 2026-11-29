. /lib.sh
mkfs.tlfs -s $((64 << 20)) "$DISK" >/dev/null || fail "mkfs of a small volume failed"
blocks() { df -k "$MNT" | awk 'NR == 2 { print $2 / 4 }'; }
check() { umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after $1"; }; }
mount -t tlfs "$DISK" "$MNT" || fail "mount failed"
dd if=/dev/urandom of="$MNT/a" bs=1M count=40 2>/dev/null && sync || fail "writing a failed"
cp "$MNT/a" /tmp/a || fail "saving a failed"
small=$(blocks)

tlfs resize "$MNT" 1000 >/dev/null 2>&1 && fail "shrinking was accepted"
tlfs resize "$MNT" $((1 << 40)) >/dev/null 2>&1 && fail "growing past the device was accepted"
tlfs resize "$MNT" 32768 >/dev/null || fail "growing to 128M failed"
[ "$(blocks)" -gt "$small" ] || fail "statfs did not grow: $(blocks) blocks"
dd if=/dev/urandom of="$MNT/b" bs=1M count=60 2>/dev/null && sync || fail "writing past the old size failed"
cp "$MNT/b" /tmp/b || fail "saving b failed"
check "growing to 128M"

mount -t tlfs "$DISK" "$MNT" || fail "mount after growing failed"
tlfs resize "$MNT" max >/dev/null || fail "growing to the whole device failed"
full=$(blocks)
tlfs-test shutdown "$MNT" 2 || fail "shutdown after growing failed"
umount "$MNT" && mount -t tlfs "$DISK" "$MNT" || fail "mount after a sudden stop failed"
expect_eq "$(blocks)" "$full" "blocks after a sudden stop right after growing"
dd if=/dev/urandom of="$MNT/c" bs=1M count=200 2>/dev/null && sync || fail "writing after the second grow failed"
cmp "$MNT/a" /tmp/a && cmp "$MNT/b" /tmp/b || fail "content after growing twice"
check "growing to the whole device"

mount -t tlfs "$DISK" "$MNT" || fail "mount after growing twice failed"
cmp "$MNT/a" /tmp/a && cmp "$MNT/b" /tmp/b && [ "$(stat -c %s "$MNT/c")" -eq $((200 << 20)) ] ||
	fail "content after remounting"
rm "$MNT/a" "$MNT/b" "$MNT/c" && sync || fail "removing the files failed"
check "removing everything after growing"
