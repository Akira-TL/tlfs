. /lib.sh
fresh
mount -t tlfs -o commit=2 "$DISK" "$MNT" || fail "mount failed"
body() { yes "id$1" | head -c "$2"; }
worker() {
	d="$MNT/w$1"
	mkdir "$d" || exit 1
	i=0
	while [ ! -e /tmp/stop ]; do
		size=$(((RANDOM % 64 + 1) * 1000))
		body "$1x$i" $size >"$d/.t" && mv "$d/.t" "$d/f_${1}x${i}_$size" || exit 1
		case $((i % 4)) in
		1) mv "$d/f_${1}x${i}_$size" "$d/g_${1}x${i}_$size" ;;
		2) ln "$d/f_${1}x${i}_$size" "$d/h_${1}x${i}_$size" && rm "$d/f_${1}x${i}_$size" ;;
		3) rm -f "$d/f_${1}x$((i - 3))_"* "$d/g_${1}x$((i - 2))_"* ;;
		esac
		i=$((i + 1))
	done
}
rewriter() {
	d="$MNT/r$1"
	mkdir "$d" || exit 1
	for k in 1 2 3 4 5 6 7 8; do body "r$1k$k" $((k * 9000)) >"$d/f_r$1k${k}_$((k * 9000))" || exit 1; done
	while [ ! -e /tmp/stop ]; do
		k=$((RANDOM % 8 + 1))
		b=$((RANDOM % (k * 2)))
		body "r$1k$k" $((k * 9000)) >/tmp/rw.$1
		dd if=/tmp/rw.$1 of="$d/f_r$1k${k}_$((k * 9000))" bs=4096 skip=$b seek=$b count=1 conv=notrunc \
			2>/dev/null
	done
}
reader() {
	while [ ! -e /tmp/stop ]; do
		echo 1 >/proc/sys/vm/drop_caches
		for f in "$MNT"/w*/* "$MNT"/r*/*; do
			n=${f##*/}; size=${n##*_}; id=${n#?_}; id=${id%_*}
			body "$id" "$size" >/tmp/want.$1 2>/dev/null
			cat "$f" >/tmp/got.$1 2>/dev/null || continue
			cmp -s /tmp/got.$1 /tmp/want.$1 && continue
			[ -e /tmp/bad ] || { echo "content of $n differs:"; cmp /tmp/got.$1 /tmp/want.$1 2>&1 | head -1; }
			touch /tmp/bad
		done
	done
}
rm -f /tmp/stop /tmp/bad
for w in 1 2 3 4 5 6; do worker $w & done
for w in 1 2 3; do rewriter $w & done
reader 1 &
reader 2 &
sleep 60
touch /tmp/stop
wait
[ ! -e /tmp/bad ] || fail "a reader saw wrong content"
sync
for f in "$MNT"/w*/* "$MNT"/r*/*; do
	n=${f##*/}; size=${n##*_}; id=${n#?_}; id=${id%_*}
	body "$id" "$size" | cmp -s - "$f" || fail "content of $n after the run"
done
umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after the parallel run"; }
