dev=/dev/vdc
mnt=/mnt/scratch
first=${TLFS_FUZZ_FIRST:-1}
end=$(($(date +%s) + ${TLFS_FUZZ_SECS:-480}))
runs=0
for ((seed = first; $(date +%s) < end; seed++)); do
	dd if=/opt/tlfs/template.img of=$dev bs=1M status=none conv=fsync
	tlfs-fuzz $dev $seed >/dev/null || continue
	echo "FUZZ seed $seed" >/dev/kmsg
	if mount -t tlfs $dev $mnt 2>/dev/null; then
		ls -lR $mnt >/dev/null 2>&1
		find $mnt -type f 2>/dev/null | head -60 | xargs -r cat >/dev/null 2>&1
		echo fuzz >$mnt/new 2>/dev/null
		rm -rf $mnt/a/b 2>/dev/null
		mv $mnt/text $mnt/moved 2>/dev/null
		sync
		umount $mnt
	fi
	timeout 10 fsck.tlfs $dev >/dev/null 2>&1
	[ $? -le 1 ] || echo "FUZZ fsck failed seed $seed"
	runs=$((runs + 1))
done
echo "FUZZ kernel first $first last $((seed - 1)) runs $runs"
