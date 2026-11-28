. /lib.sh
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
yes tlfs-csum | head -c 1048576 >/tmp/f && cp /tmp/f "$MNT/f" || fail "writing f failed"
tail -c 8192 /tmp/f >/tmp/f.tail
dd if=/dev/urandom of=/tmp/g bs=64k count=1 2>/dev/null && cp /tmp/g "$MNT/g" || fail "writing g failed"
echo small >"$MNT/s" && sync || fail "writing s failed"
at=$(tlfs-test where "$MNT/f" | head -1)
umount "$MNT" || fail "umount failed"
fsck.tlfs -c "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck -c before damage"; }
flip $((at + 100))
fsck.tlfs "$DISK" >/dev/null || fail "fsck without -c reads data"
fsck.tlfs -c "$DISK" >/tmp/fsck.out && fail "fsck -c missed the damaged block"
grep -q "data checksum mismatch" /tmp/fsck.out || fail "fsck -c did not name the damage"
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "remount failed"
before=$(dmesg | wc -l)
cat "$MNT/f" >/dev/null 2>&1 && fail "read the damaged file without an error"
dmesg | tail -n +$((before + 1)) | grep -q "data checksum mismatch" || fail "no checksum message in the kernel log"
dd if="$MNT/f" of=/dev/null bs=64k iflag=direct 2>/dev/null && fail "direct read of the damaged file succeeded"
tail -c 8192 "$MNT/f" | cmp - /tmp/f.tail || fail "undamaged blocks of f"
cmp "$MNT/g" /tmp/g && expect_eq "$(cat "$MNT/s")" "small" "other files" || fail "other files after damage"
cp /tmp/f "$MNT/f" && sync && cmp "$MNT/f" /tmp/f || fail "rewriting f failed"
umount "$MNT" || fail "umount after rewriting"
fsck.tlfs -c "$DISK" >/tmp/fsck.out && fail "fsck -c missed the damaged block kept by history"
grep -q "block $((at / 4096)): data checksum mismatch" /tmp/fsck.out || fail "fsck -c named another block"
expect_eq "$(grep -c "checksum mismatch" /tmp/fsck.out)" 1 "damaged blocks after rewriting"
mount -t tlfs -o commit=600,inplace "$DISK" "$MNT" && mkdir "$MNT/d" || fail "mounting with inplace failed"
tlfs policy --in-place no-history "$MNT/d" || fail "setting in-place failed"
yes in-place | head -c 65536 >"$MNT/d/p" && sync || fail "writing p failed"
cp /tmp/f "$MNT/q" && sync && old=$(tlfs-test where "$MNT/q" | head -1) || fail "writing q failed"
tlfs-test flags "$MNT/q" 0x00800000 || fail "chattr +C on q failed"
dd if=/tmp/g of="$MNT/q" bs=4k count=1 conv=notrunc 2>/dev/null && sync || fail "first overwrite of q failed"
moved=$(tlfs-test where "$MNT/q" | head -1)
[ "$moved" != "$old" ] || fail "q overwrote a checksummed block in place"
dd if=/tmp/g of="$MNT/q" bs=4k count=1 skip=1 conv=notrunc 2>/dev/null && sync || fail "second overwrite of q failed"
expect_eq "$(tlfs-test where "$MNT/q" | head -1)" "$moved" "q after the second overwrite"
at=$(tlfs-test where "$MNT/d/p" | head -1)
umount "$MNT" || fail "umount with inplace failed"
flip $((at + 100))
fsck.tlfs -c "$DISK" >/tmp/fsck.out
expect_eq "$(grep -c "checksum mismatch" /tmp/fsck.out)" 1 "mismatches with an in-place file damaged"
