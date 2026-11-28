. /lib.sh
mounts() { mount -t tlfs "$@" "$DISK" "$MNT" 2>/dev/null && umount "$MNT"; }
reason() { dmesg | tail -n +$((before + 1)) | grep -q "tlfs.*$1" || fail "no '$1' in the kernel log"; }

fresh
tlfs-debug set-feature "$DISK" incompat 40 || fail "setting an incompatible bit failed"
before=$(dmesg | wc -l)
mounts && fail "mounted with an unknown incompatible feature"
reason "unknown incompatible features 0x10000000000"
mounts -o ro && fail "mounted read-only with an unknown incompatible feature"
fsck.tlfs "$DISK" >/tmp/fsck.out && fail "fsck passed an unknown incompatible feature"
grep -q "incompatible 0x10000000000.*cannot check" /tmp/fsck.out || fail "fsck did not report the incompatible feature"

fresh
tlfs-debug set-feature "$DISK" ro_compat 41 || fail "setting a read-only compatible bit failed"
before=$(dmesg | wc -l)
mounts && fail "mounted read-write with an unknown read-only compatible feature"
reason "unknown read-only compatible features 0x20000000000, mount read-only"
mount -t tlfs -o ro "$DISK" "$MNT" || fail "read-only mount refused"
ls "$MNT" >/dev/null || fail "listing the read-only mount failed"
mount -o remount,rw "$MNT" 2>/dev/null && fail "remounted read-write with an unknown read-only compatible feature"
umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" >/tmp/fsck.out && fail "fsck passed an unknown read-only compatible feature"
grep -q "read-only compatible 0x20000000000; cannot" /tmp/fsck.out || fail "fsck missed the read-only compatible bit"

fresh
tlfs-debug set-feature "$DISK" compat 42 || fail "setting a compatible bit failed"
mount -t tlfs "$DISK" "$MNT" || fail "mount refused with only an unknown compatible feature"
echo data >"$MNT/f" || fail "write failed"
umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck failed with only an unknown compatible feature"; }
grep -q "unknown compatible features 0x40000000000" /tmp/fsck.out || fail "fsck did not note the compatible feature"
mount -t tlfs "$DISK" "$MNT" && grep -qx data "$MNT/f" || fail "data or the compatible bit did not survive a commit"
umount "$MNT"
