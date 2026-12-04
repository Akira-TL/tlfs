. /lib.sh
fresh
root=$(layout "root tree")
flip $((4096 * root + 4000))
flip $((4096 * (root + NODE_SPAN) + 4000))
before=$(dmesg | wc -l)
mount -t tlfs "$DISK" "$MNT" 2>/dev/null && { umount "$MNT"; fail "mounted a root tree damaged in both copies"; }
dmesg | tail -n +$((before + 1)) | grep -q "tlfs.*root tree at block $root" || fail "no reason in the kernel log"
fsck.tlfs "$DISK" >/tmp/fsck.out && fail "fsck passed a node damaged in both copies"
grep -q "block $root: bad checksum" /tmp/fsck.out || fail "fsck did not locate the damage"

fresh
main=$(layout "main branch tree")
flip $((4096 * root + 4000))
flip $((4096 * main + 4000))
fsck.tlfs "$DISK" >/tmp/fsck.out && fail "fsck passed damaged nodes with intact copies"
grep -q "block $root: bad checksum" /tmp/fsck.out && grep -q "block $main: bad checksum" /tmp/fsck.out ||
	fail "fsck did not locate the damaged copies"
before=$(dmesg | wc -l)
mount -t tlfs "$DISK" "$MNT" || fail "nodes with an intact copy did not mount"
echo data >"$MNT/f" && expect_eq "$(cat "$MNT/f")" "data" "writing after the repair"
dmesg | tail -n +$((before + 1)) | grep -q "block $root: bad checksum, repaired from its copy" ||
	fail "no repair of the root tree in the kernel log"
dmesg | tail -n +$((before + 1)) | grep -q "block $main: bad checksum, repaired from its copy" ||
	fail "no repair of the main tree in the kernel log"
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after the repair"; }

fresh
flip $((4096 * (root + NODE_SPAN) + 4000))
fsck.tlfs "$DISK" >/tmp/fsck.out && fail "fsck passed a damaged copy"
grep -q "block $((root + NODE_SPAN)): bad checksum" /tmp/fsck.out || fail "fsck did not locate the damaged copy"
mount -t tlfs "$DISK" "$MNT" && echo data >"$MNT/f" && umount "$MNT" || fail "a damaged copy stopped the volume"
