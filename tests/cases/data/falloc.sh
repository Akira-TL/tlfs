. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
dd if=/dev/urandom of=/tmp/d bs=1k count=64 2>/dev/null && cp /tmp/d "$MNT/f" && sync || fail "setup failed"
blocks0=$(stat -c %b "$MNT/f")
tlfs-test falloc "$MNT/f" 1 65536 1048576 || fail "keep-size preallocation failed"
sync && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "committed state after preallocation"; }
expect_eq "$(stat -c %s "$MNT/f")" "65536" "size after keep-size preallocation"
[ "$(stat -c %b "$MNT/f")" -ge $((blocks0 + 2048)) ] || fail "preallocation did not add blocks"
tlfs-test falloc "$MNT/f" 3 0 16384 || fail "punch hole failed"
head -c 16384 /dev/zero >/tmp/want && tail -c +16385 /tmp/d >>/tmp/want
cmp "$MNT/f" /tmp/want || fail "content after punching a hole"
blocks1=$(stat -c %b "$MNT/f")
tlfs-test fsync "$MNT/f" || fail "fsync failed"
tlfs-test copy-direct "$DISK" /dev/vda || fail "copying the crash image failed"
umount "$MNT" || fail "umount failed"
mount -t tlfs /dev/vda "$MNT" || fail "mounting the crash image failed"
cmp "$MNT/f" /tmp/want || fail "content after replay"
expect_eq "$(stat -c '%s %b' "$MNT/f")" "65536 $blocks1" "size and blocks after replay"
umount "$MNT" || fail "second umount failed"
fsck.tlfs /dev/vda || fail "fsck not clean"
