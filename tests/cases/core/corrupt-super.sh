. /lib.sh
fresh
flip $((4096 * 2 + 200))
before=$(dmesg | wc -l)
mount -t tlfs "$DISK" "$MNT" 2>/dev/null && { umount "$MNT"; fail "mounted a damaged superblock"; }
dmesg | tail -n +$((before + 1)) | grep -q "tlfs.*no valid superblock" || fail "no reason in the kernel log"
fsck.tlfs "$DISK" >/tmp/fsck.out && fail "fsck passed a damaged superblock"
grep -q "block 2: bad checksum" /tmp/fsck.out || fail "fsck did not locate the damage"
