. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
sync || fail "sync failed"
yes log-csum | head -c 262144 >/tmp/h
cp /tmp/h "$MNT/h" && tlfs-test fsync "$MNT/h" || fail "fsync h failed"
i=0
while [ $i -lt 8 ]; do
	yes "append $i" | head -c 4096 >/tmp/a && cat /tmp/a >>/tmp/h && cat /tmp/a >>"$MNT/h" &&
		tlfs-test fsync "$MNT/h" || fail "appending to h with fsync"
	i=$((i + 1))
done
at=$(tlfs-test where "$MNT/h" | head -1)
tlfs-test copy-direct "$DISK" /dev/vda || fail "copying the crash image failed"
umount "$MNT" || fail "umount failed"
DISK=/dev/vda
mount -t tlfs "$DISK" "$MNT" && cmp "$MNT/h" /tmp/h && umount "$MNT" || fail "replaying h failed"
fsck.tlfs -c "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck -c after replay"; }
flip $((at + 100))
fsck.tlfs -c "$DISK" >/tmp/fsck.out && fail "the replayed block lost its checksum"
mount -t tlfs "$DISK" "$MNT" || fail "remount failed"
cat "$MNT/h" >/dev/null 2>&1 && fail "read the damaged replayed file without an error"
umount "$MNT" || fail "final umount failed"
