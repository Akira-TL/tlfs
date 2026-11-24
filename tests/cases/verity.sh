. /lib.sh
[ -e /sys/fs/tlfs/features/verity ] || { echo "skipped: no verity support in this kernel"; exit 0; }
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
cd "$MNT" || fail "cd failed"
check() { sync && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after $1"; }; }

dd if=/dev/urandom of=big bs=4096 count=300 2>/dev/null && echo small >small && sync || fail "setup failed"
sum=$(md5sum <big)
tlfs-test verity-enable big && tlfs-test verity-enable small || fail "enabling verity failed"
d1=$(tlfs-test verity-measure big) && [ ${#d1} -eq 64 ] || fail "measuring failed"
tlfs-test verity-enable big 2>/dev/null && fail "enabled verity twice"
expect_eq "$(md5sum <big)" "$sum" "content after enabling"
echo x >>big 2>/dev/null && fail "appended to a verity file"
sh -c ': >big' 2>/dev/null && fail "truncated a verity file"
tlfs-test falloc big 0 0 4096 2>/dev/null && fail "preallocated in a verity file"
mv big big2 && mv big2 big || fail "renaming a verity file failed"
check "enabling verity"

cd / && umount "$MNT" && mount -t tlfs -o commit=600 "$DISK" "$MNT" && cd "$MNT" || fail "remount failed"
expect_eq "$(tlfs-test verity-measure big)" "$d1" "digest after a remount"
expect_eq "$(md5sum <big)" "$sum" "content after a remount"
expect_eq "$(cat small)" "small" "small file"
b=$(tlfs-test where big | sed -n 1p)
cd / && umount "$MNT" || fail "umount failed"
at=$((b + 4096 * 7 + 100))
printf 'X' | dd of="$DISK" bs=1 seek=$at conv=notrunc 2>/dev/null || fail "corrupting a block failed"
mount -t tlfs -o commit=600 "$DISK" "$MNT" && cd "$MNT" || fail "mount after corrupting failed"
dd if=big of=/dev/null bs=4096 count=7 2>/dev/null || fail "reading untouched blocks failed"
cat big >/dev/null 2>&1 && fail "read a corrupted block of a verity file"
cd / && umount "$MNT" || fail "umount failed"
