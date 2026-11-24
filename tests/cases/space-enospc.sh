. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs "$DISK" "$MNT" || fail "mount failed"
free0=$(df -k "$MNT" | awk 'NR==2 { print $4 }')
before=$(dmesg | wc -l)
dd if=/dev/zero of="$MNT/fill" bs=1M count=100 2>/tmp/dd.err && fail "wrote 100M to a 64M disk"
grep -q "No space left" /tmp/dd.err || fail "no ENOSPC: $(cat /tmp/dd.err)"
sync || fail "sync after ENOSPC failed"
size=$(stat -c %s "$MNT/fill")
[ "$size" -gt $((50 * 1024 * 1024)) ] || fail "only $size bytes fit"
expect_eq "$(tr -d '\000' <"$MNT/fill" | wc -c)" "0" "content of the filled file"
mkdir "$MNT/dir-at-full" && touch "$MNT/dir-at-full/empty" || fail "metadata changes at full failed"
if dmesg | tail -n +$((before + 1)) | grep -E "writeback error|transaction aborted"; then
  fail "write-back failed near full"
fi
rm "$MNT/fill" && rm -r "$MNT/dir-at-full" || fail "rm at full failed"
sync || fail "sync after rm failed"
dd if=/dev/zero of="$MNT/again" bs=1M count=10 2>/dev/null || fail "write after freeing space failed"
rm "$MNT/again" || fail "second rm failed"
umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" || fail "fsck not clean"
mount -t tlfs "$DISK" "$MNT" || fail "remount failed"
free1=$(df -k "$MNT" | awk 'NR==2 { print $4 }')
[ "$free1" -ge $((free0 - 512)) ] ||
	fail "expected about $free0 KiB available, got $free1: free space after removing everything"
umount "$MNT" || fail "second umount failed"
fresh
mount -t tlfs "$DISK" "$MNT" || fail "mount for the small-file fill failed"
before=$(dmesg | wc -l)
dd if=/dev/zero of="$MNT/fill" bs=1M count=100 2>/dev/null
mkdir "$MNT/m" && tlfs-test many "$MNT/m" 20000 >/tmp/many.out 2>&1
if dmesg | tail -n +$((before + 1)) | grep -E "transaction aborted|writeback error"; then
  fail "filling with small files aborted a transaction"
fi
touch "$MNT/probe" 2>/dev/null
rm -rf "$MNT/m" "$MNT/fill" "$MNT/probe" && sync || fail "freeing space after the small-file fill failed"
umount "$MNT" && fsck.tlfs "$DISK" || fail "fsck after the small-file fill"
