. /lib.sh
for sample in /extra/code.c /extra/tr.po; do
	fresh
	mount -t tlfs -o noautopolicy "$DISK" "$MNT" || fail "mount failed"
	total=$(wc -l <"$sample")
	cp "$sample" /tmp/cur && cp "$sample" "$MNT/s" || fail "first save failed"
	i=1
	while [ $i -le 200 ]; do
		awk -v s=$i -v total="$total" 'BEGIN { srand(s); n = 1 + int(rand() * 12); a = 1 + int(rand() * total)
			act = rand() } NR >= a && NR < a + n { print $0 " /* edit " s " */"; if (act < 0.2) print "added " s
			next } NR == a + n && act > 0.8 { next } { print }' /tmp/cur >/tmp/next || fail "edit $i failed"
		mv /tmp/next /tmp/cur && cat /tmp/cur >"$MNT/s" || fail "save $i failed"
		total=$(wc -l </tmp/cur)
		i=$((i + 1))
	done
	sleep 3
	sync
	versions=$(tlfs log "$MNT/s" | wc -l)
	lines=$(tlfs log "$MNT/s" | grep -c ' lines$')
	tlfs cat -v 1 "$MNT/s" | cmp - "$sample" || fail "first version of $sample"
	size=$(stat -c %s "$MNT/s")
	umount "$MNT" || fail "umount failed"
	use=$(fsck.tlfs "$DISK" | awk '/^history:/ { print $2, $4 }')
	echo "bench $(basename "$sample") $total lines, $size bytes now, $versions versions ($lines by lines)," \
		"history blocks and line bytes: $use" >/dev/console
done
