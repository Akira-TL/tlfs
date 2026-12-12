. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs "$DISK" "$MNT" && mkdir "$MNT/s" && tlfs policy no-history "$MNT/s" >/dev/null || fail "mount failed"
before=$(dmesg | wc -l)
avail=$(df -k "$MNT" | awk 'NR==2 { print $4 }')
dd if=/dev/zero of="$MNT/s/big" bs=1M count=$(((avail - 16384) / 1024)) 2>/dev/null && sync || fail "bulk fill failed"
i=0
while head -c 4096 /dev/urandom >"$MNT/s/f$i" 2>/dev/null; do i=$((i + 1)); done
sync
[ "$i" -gt 1000 ] || fail "only $i small files fit"
j=0
while [ "$j" -lt "$i" ]; do
	rm -f "$MNT/s/f$j"
	j=$((j + 2))
done
sync
n=0
while head -c 4096 /dev/urandom >"$MNT/s/g$n" 2>/dev/null && tlfs-test clone "$MNT/s/g$n" "$MNT/s/h$n" 2>/dev/null &&
	mkdir "$MNT/s/d$n" 2>/dev/null; do
	n=$((n + 1))
done
sync
if dmesg | tail -n +$((before + 1)) | grep -E "transaction aborted|writeback error"; then
	fail "filling fragmented space aborted a transaction"
fi
[ "$n" -gt 100 ] || fail "only $n rounds fit into the fragmented space"
rm -rf "$MNT/s" && sync || fail "removing everything failed"
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after the fragmented fill"; }
