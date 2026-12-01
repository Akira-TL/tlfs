. /lib.sh
DISK=/dev/vdb
fresh
generation() { fsck.tlfs "$1" | awk '/problem/ { print $NF }'; }
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
for f in a b c; do dd if=/dev/urandom of=/tmp/${f}0 bs=1k count=300 2>/dev/null; cp /tmp/${f}0 "$MNT/$f"; done
sync || fail "sync failed"
gen0=$(generation "$DISK")
dd if=/dev/urandom of=/tmp/a1 bs=1k count=500 2>/dev/null
cp /tmp/a1 "$MNT/a" || fail "overwrite a failed"
truncate -s 50000 "$MNT/b" && head -c 50000 /tmp/b0 >/tmp/b1 || fail "truncate b failed"
echo -n tail >>"$MNT/c" || fail "append c failed"
tlfs-test fsync "$MNT/a" "$MNT/b" || fail "fsync a b failed"
echo -n more >>"$MNT/a" && cp /tmp/a1 /tmp/a2 && echo -n more >>/tmp/a2 || fail "append a failed"
tlfs-test fdatasync "$MNT/a" || fail "second fsync of a failed"
expect_eq "$(generation "$DISK")" "$gen0" "superblock generation after fsync (no full commit)"
tlfs-test copy-direct "$DISK" /dev/vda || fail "copying the crash image failed"
umount "$MNT" || fail "umount failed"
fsck.tlfs /dev/vda >/tmp/fsck.out || { cat /tmp/fsck.out; fail "crash image not clean"; }
grep -q "pending log: [1-9]" /tmp/fsck.out || fail "fsck did not see the pending log"
blockdev --setro /dev/vda || fail "setting the crash image read-only"
mount -t tlfs -o ro /dev/vda "$MNT" 2>/dev/null && fail "a log needing replay was mounted from a read-only device"
mount -t tlfs -o ro,norecovery /dev/vda "$MNT" && umount "$MNT" || fail "norecovery on a read-only device"
blockdev --setrw /dev/vda || fail "setting the crash image writable"
before=$(dmesg | wc -l)
mount -t tlfs /dev/vda "$MNT" || fail "mounting the crash image failed"
dmesg | tail -n +$((before + 1)) | grep -q "replayed" || fail "log not replayed"
cmp "$MNT/a" /tmp/a2 || fail "a differs after replay"
cmp "$MNT/b" /tmp/b1 || fail "b differs after replay"
cmp "$MNT/c" /tmp/c0 || fail "c changed although it was never fsynced"
umount "$MNT" || fail "umount after replay failed"
fsck.tlfs /dev/vda || fail "fsck not clean after replay"
mount -t tlfs /dev/vda "$MNT" || fail "mount after replay failed"
cmp "$MNT/a" /tmp/a2 && cmp "$MNT/b" /tmp/b1 || fail "replayed contents did not stay"
umount "$MNT" || fail "final umount failed"
