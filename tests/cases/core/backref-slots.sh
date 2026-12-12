. /lib.sh
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" && mkdir "$MNT/d" && tlfs policy no-history "$MNT/d" || fail "mount failed"
TOP=$MNT
MNT=$TOP/d
yes slots | head -c 262144 >"$MNT/f" && sync || fail "writing f failed"
i=1
while [ $i -le 80 ]; do
	tlfs-test clone "$MNT/f" "$MNT/c$i" || fail "clone $i failed"
	i=$((i + 1))
done
sync
first=$(($(tlfs-test where "$MNT/f" | head -1) / 4096))
check() {
	tlfs owners "$first" "$MNT" | sed 's/ refs [0-9]*$//' | sort >/tmp/kernel || fail "owners failed ($1)"
	tlfs-debug owners "$DISK" "$first" | sort >/tmp/walk
	expect_eq "$(wc -l </tmp/kernel)" "$2" "owners of the first block ($1)"
	cmp /tmp/kernel /tmp/walk || { diff /tmp/kernel /tmp/walk | head; fail "owners disagree with the trees ($1)"; }
	umount "$TOP" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck ($1)"; }
	mount -t tlfs -o commit=600 "$DISK" "$TOP" || fail "remount failed ($1)"
}
check "81 holders over several slots" 81
i=1
while [ $i -le 35 ]; do
	rm "$MNT/c$i" || fail "removing c$i failed"
	i=$((i + 1))
done
sync
check "after emptying the first slots" 46
i=1
while [ $i -le 10 ]; do
	tlfs-test clone "$MNT/f" "$MNT/d$i" || fail "clone d$i failed"
	i=$((i + 1))
done
sync
check "after refilling" 56
umount "$TOP"
