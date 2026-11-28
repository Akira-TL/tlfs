. /lib.sh
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
yes owners | head -c 262144 >"$MNT/f" && sync || fail "writing f failed"
tlfs-test clone "$MNT/f" "$MNT/g" || fail "clone failed"
dd if=/dev/urandom of="$MNT/f" bs=4k count=1 seek=3 conv=notrunc 2>/dev/null && sync || fail "rewriting f failed"
cd "$MNT" && tlfs branch create side . >/dev/null && cd / || fail "creating a branch failed"
echo more >>"$MNT/g" && sync || fail "appending to g failed"
check() {
	for at in $(tlfs-test where "$MNT/f"; tlfs-test where "$MNT/g"); do
		b=$((at / 4096))
		tlfs owners "$b" "$MNT" | sed 's/ refs [0-9]*$//' | sort >/tmp/kernel || fail "owners of $b failed"
		tlfs-debug owners "$DISK" "$b" | sort >/tmp/walk
		[ -s /tmp/kernel ] || fail "block $b has no owners"
		cmp /tmp/kernel /tmp/walk || { diff /tmp/kernel /tmp/walk; fail "owners of block $b ($1)"; }
	done
}
check "with a clone, a version and a branch"
first=$(($(tlfs-test where "$MNT/f" | head -1) / 4096))
tlfs owners "$first" "$MNT" | grep -q "^branch 2 object" || fail "the branch does not share the first block of f"
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck with back references"; }
mount -t tlfs -o commit=600 "$DISK" "$MNT" && rm "$MNT/g" && cd "$MNT" && tlfs branch delete side . && cd / ||
	fail "removing the clone and the branch failed"
sync
check "after removing the clone and the branch"
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after removals"; }
