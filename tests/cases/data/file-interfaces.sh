. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
tlfs-test tmpfile "$MNT" "$MNT/named" || fail "linked O_TMPFILE failed"
tlfs-test tmpfile "$MNT" &
holder=$!
sleep 1
sync
tlfs-test copy-direct "$DISK" /dev/vda || fail "copying the crash image failed"
kill $holder
wait $holder 2>/dev/null
echo -n data >"$MNT/frozen" && tlfs-test flags "$MNT/frozen" 0x10 || fail "setting immutable failed"
echo x >"$MNT/frozen" 2>/dev/null && fail "wrote an immutable file"
rm -f "$MNT/frozen" 2>/dev/null && fail "removed an immutable file"
echo -n a >"$MNT/log" && tlfs-test flags "$MNT/log" 0x20 || fail "setting append-only failed"
echo -n b >>"$MNT/log" || fail "append to an append-only file failed"
echo -n c >"$MNT/log" 2>/dev/null && fail "overwrote an append-only file"
touch "$MNT/swap" && tlfs-test flags "$MNT/swap" 0x00800000 || fail "chattr +C on the swap file failed"
dd if=/dev/zero of="$MNT/swap" bs=1M count=8 2>/dev/null || fail "writing the swap file failed"
chmod 600 "$MNT/swap" && sync || fail "swap file setup failed"
dd if=/dev/zero of="$MNT/full-swap" bs=1M count=8 2>/dev/null || fail "writing a swap file with history failed"
mkswap "$MNT/full-swap" >/dev/null || fail "mkswap on a swap file with history failed"
swapon "$MNT/full-swap" 2>/dev/null && fail "a swap file that keeps history was activated"
mkswap "$MNT/swap" >/dev/null && swapon "$MNT/swap" || fail "swapon failed"
swapoff "$MNT/swap" || fail "swapoff failed"
umount "$MNT" || fail "umount failed"
mount -t tlfs "$DISK" "$MNT" || fail "remount failed"
expect_eq "$(tlfs-test flags "$MNT/frozen")" "0x10" "immutable flag after remount"
tlfs-test flags "$MNT/frozen" 0 && tlfs-test flags "$MNT/log" 0 || fail "clearing flags failed"
rm "$MNT/frozen" "$MNT/log" "$MNT/swap" "$MNT/full-swap" || fail "cleanup failed"
umount "$MNT" || fail "second umount failed"
fsck.tlfs "$DISK" || fail "fsck not clean"
before=$(dmesg | wc -l)
mount -t tlfs /dev/vda "$MNT" || fail "mounting the crash image failed"
dmesg | tail -n +$((before + 1)) | grep -q "reclaimed 1 orphan" || fail "open O_TMPFILE not reclaimed after the crash"
expect_eq "$(cat "$MNT/named")" "tmp" "linked O_TMPFILE after the crash"
umount "$MNT" || fail "third umount failed"
fsck.tlfs /dev/vda || fail "fsck not clean after the crash"
