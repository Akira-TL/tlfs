. /lib.sh
fresh
root=$(layout "root tree")
flip $((4096 * root + 4000))
before=$(dmesg | wc -l)
mount -t tlfs "$DISK" "$MNT" 2>/dev/null && { umount "$MNT"; fail "mounted a damaged root tree"; }
dmesg | tail -n +$((before + 1)) | grep -q "tlfs.*root tree at block $root" || fail "no reason in the kernel log"
fsck.tlfs "$DISK" >/tmp/fsck.out && fail "fsck passed a damaged node"
grep -q "block $root: bad checksum" /tmp/fsck.out || fail "fsck did not locate the damage"
