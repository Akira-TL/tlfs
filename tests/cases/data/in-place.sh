. /lib.sh
fresh
where() { tlfs-test where "$1" | tr '\n' ' '; }
rewrite() {
	i=0
	while [ $i -lt "$2" ]; do
		dd if=/dev/urandom of="$1" bs=4k count=1 seek=$((RANDOM % 4096)) conv=notrunc 2>/dev/null ||
			fail "rewriting $1 failed"
		i=$((i + 1))
	done
	sync
}
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
mkdir "$MNT/vm" "$MNT/db" "$MNT/full" || fail "mkdir failed"
tlfs policy --in-place no-history "$MNT/vm" 2>/dev/null && fail "in-place accepted without the mount option"
tlfs-test flags "$MNT/db" 0x00800000 || fail "chattr +C failed"
expect_eq "$(tlfs policy "$MNT/db")" "no-history set-here in-place:inactive" "chattr +C without the mount option"
umount "$MNT" && mount -t tlfs -o commit=600,inplace "$DISK" "$MNT" || fail "mounting with inplace failed"
expect_eq "$(tlfs policy "$MNT/db")" "no-history set-here in-place" "chattr +C with the mount option"
tlfs policy --in-place full "$MNT/full" 2>/dev/null && fail "in-place accepted on a full-history directory"
tlfs policy --in-place no-history "$MNT/vm" || fail "setting in-place failed"
dd if=/dev/urandom of="$MNT/vm/img" bs=1M count=16 2>/dev/null && sync || fail "writing img failed"
expect_eq "$(tlfs policy "$MNT/vm/img")" "no-history from /mnt/vm in-place" "inherited in-place"
case "$(tlfs-test flags "$MNT/vm/img")" in *800000) ;; *) fail "lsattr does not show C on img" ;; esac
before=$(where "$MNT/vm/img")
rewrite "$MNT/vm/img" 300
expect_eq "$(where "$MNT/vm/img")" "$before" "extents after random rewrites in place"
tlfs-test clone "$MNT/vm/img" "$MNT/vm/copy" || fail "clone failed"
cp "$MNT/vm/copy" /tmp/copy && shared=$(where "$MNT/vm/img") || fail "saving the clone failed"
rewrite "$MNT/vm/img" 50
cmp "$MNT/vm/copy" /tmp/copy || fail "a clone changed when the original was rewritten"
[ "$(where "$MNT/vm/img")" != "$shared" ] || fail "shared blocks were overwritten in place"
tlfs-test flags "$MNT/vm/img" 0 || fail "chattr -C failed"
expect_eq "$(tlfs policy "$MNT/vm/img")" "no-history set-here" "chattr -C below an in-place directory"
before=$(where "$MNT/vm/img")
rewrite "$MNT/vm/img" 20
[ "$(where "$MNT/vm/img")" != "$before" ] || fail "a file with -C was still rewritten in place"
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after in-place rewrites"; }
mount -t tlfs -o commit=600,inplace "$DISK" "$MNT" || fail "remount for preallocated writes failed"
: >"$MNT/vm/pre" && tlfs-test falloc "$MNT/vm/pre" 0 0 1048576 && head -c 1048576 /dev/zero >/tmp/pre ||
	fail "preallocating failed"
i=0
while [ $i -lt 20 ]; do
	dd if=/dev/urandom of=/tmp/b bs=4k count=1 2>/dev/null &&
		dd if=/tmp/b of=/tmp/pre bs=4k seek=$((i * 3)) conv=notrunc 2>/dev/null &&
		dd if=/tmp/b of="$MNT/vm/pre" bs=4k seek=$((i * 3)) conv=notrunc,fsync 2>/dev/null ||
		fail "writing preallocated block $i"
	i=$((i + 1))
done
cmp "$MNT/vm/pre" /tmp/pre || fail "preallocated file before the shutdown"
tlfs-test shutdown "$MNT" 2 && umount "$MNT" && mount -t tlfs -o commit=600,inplace "$DISK" "$MNT" ||
	fail "remount after shutting down over preallocated writes"
cmp "$MNT/vm/pre" /tmp/pre || fail "preallocated file after replay"
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after preallocated writes"; }
