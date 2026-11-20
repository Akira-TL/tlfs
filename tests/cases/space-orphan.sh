. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs "$DISK" "$MNT" || fail "mount failed"
free_now() { df -k "$MNT" | awk 'NR==2 { print $4 }'; }
free0=$(free_now)
dd if=/dev/urandom of="$MNT/held" bs=1M count=8 2>/dev/null && sync || fail "write failed"
exec 3<"$MNT/held"
rm "$MNT/held" && sync || fail "rm failed"
[ $((free0 - $(free_now))) -ge 8000 ] || fail "space released while the file was still open"
expect_eq "$(head -c 4 <&3 | wc -c)" "4" "reading the open unlinked file"
fsck.tlfs "$DISK" || fail "fsck not clean with an open unlinked file"
exec 3<&-
sync
expect_near "$(free_now)" "$free0" "free space after the last close"
dd if=/dev/urandom of="$MNT/held2" bs=1M count=8 2>/dev/null && sync || fail "second write failed"
exec 3<"$MNT/held2"
rm "$MNT/held2" && sync || fail "second rm failed"
tlfs-test copy-direct "$DISK" /dev/vda || fail "copying the crash image failed"
exec 3<&-
umount "$MNT" || fail "umount failed"
fsck.tlfs /dev/vda || fail "crash image not clean"
before=$(dmesg | wc -l)
mount -t tlfs /dev/vda "$MNT" || fail "mounting the crash image failed"
dmesg | tail -n +$((before + 1)) | grep -q "reclaimed 1 orphan" || fail "orphan not reclaimed at mount"
sync
expect_near "$(free_now)" "$free0" "free space after reclaiming the orphan"
umount "$MNT" || fail "second umount failed"
fsck.tlfs /dev/vda || fail "fsck not clean after reclaiming the orphan"
