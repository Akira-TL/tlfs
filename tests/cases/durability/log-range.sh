. /lib.sh
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" && cd "$MNT" || fail "mount failed"
i=0
while [ $i -lt 512 ]; do
	dd if=/dev/urandom of=g bs=4096 seek=$((i * 2)) count=1 conv=notrunc 2>/dev/null || fail "writing g"
	i=$((i + 1))
done
sync && i=0
while [ $i -lt 40 ]; do
	dd if=/dev/urandom of=g bs=4096 seek=$((i * 24)) count=1 conv=notrunc 2>/dev/null || fail "rewriting g"
	i=$((i + 1))
done
tlfs-test fsync g || fail "syncing scattered rewrites of g"
logged=$(tlfs-debug dump-log "$DISK" | grep -c "^  extent $(stat -c %i g):")
[ "$logged" -le 120 ] || fail "logged $logged extents of g for 40 scattered rewrites"
dd if=/dev/urandom of=/tmp/model bs=4096 count=1024 2>/dev/null && cp /tmp/model f && sync || fail "writing f"
put() {
	dd if=/dev/urandom of=/tmp/chunk bs=4096 count="$2" 2>/dev/null &&
		dd if=/tmp/chunk of=/tmp/model bs=4096 seek="$1" conv=notrunc 2>/dev/null &&
		dd if=/tmp/chunk of=f bs=4096 seek="$1" conv="notrunc${3:+,$3}" 2>/dev/null || fail "writing at block $1"
}
i=0
while [ $i -lt 200 ]; do
	put $(((i * 389) % 1024)) $((i % 3 + 1)) fsync
	i=$((i + 1))
done
i=0
while [ $i -lt 40 ]; do
	put $(((i * 211 + 5) % 1024)) 1
	i=$((i + 1))
done
tlfs-test fsync f || fail "syncing scattered writes at once"
put 1100 4 fsync
truncate -s $((1024 * 4096)) /tmp/model && truncate -s $((1024 * 4096)) f && tlfs-test fsync f || fail "truncating back"
put 7 2 fsync
cd / && tlfs-test shutdown "$MNT" 2 || fail "shutdown without flushing"
umount "$MNT" && mount -t tlfs "$DISK" "$MNT" || fail "remount after the shutdown"
cmp "$MNT/f" /tmp/model || fail "content after replaying incremental extent logs"
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after replay"; }
