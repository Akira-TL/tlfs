. /lib.sh
DISK=/dev/vdb
fresh
blocks() { fsck.tlfs "$DISK" | awk '/pending log/ { print $3 }'; }
rewrite() {
	head -c 4096 /dev/urandom >/tmp/b &&
		dd if=/tmp/b of="/tmp/$1" bs=4k seek="$2" conv=notrunc 2>/dev/null &&
		dd if=/tmp/b of="$MNT/$1" bs=4k seek="$2" conv=notrunc 2>/dev/null &&
		tlfs-test fdatasync "$MNT/$1" || fail "rewriting block $2 of $1 failed"
}
mount -t tlfs -o commit=600,inplace "$DISK" "$MNT" || fail "mount failed"
mkdir "$MNT/db" /tmp/db && tlfs policy --in-place no-history "$MNT/db" || fail "setting in-place failed"
head -c 262144 /dev/urandom >/tmp/db/w && head -c 262144 /dev/urandom >/tmp/full &&
	cp /tmp/db/w "$MNT/db/w" && cp /tmp/full "$MNT/full" && sync || fail "writing the files failed"
tlfs-test fdatasync "$MNT/db/w" || fail "first fdatasync of w failed"
logged=$(blocks)
for i in 0 7 14 21 28 35; do rewrite db/w $i; done
expect_eq "$(blocks)" "$logged" "log blocks after in-place rewrites with fdatasync"
rewrite full 3
[ "$(blocks)" -gt "$logged" ] || fail "a copy-on-write rewrite with fdatasync wrote no log"
logged=$(blocks)
echo -n tail >>"$MNT/db/w" && echo -n tail >>/tmp/db/w && tlfs-test fdatasync "$MNT/db/w" ||
	fail "appending to w failed"
[ "$(blocks)" -gt "$logged" ] || fail "an append with fdatasync wrote no log"
rewrite db/w 9
tlfs-test copy-direct "$DISK" /dev/vda || fail "copying the crash image failed"
umount "$MNT" && mount -t tlfs -o inplace /dev/vda "$MNT" || fail "mounting the crash image failed"
cmp "$MNT/db/w" /tmp/db/w || fail "w differs after replay"
cmp "$MNT/full" /tmp/full || fail "full differs after replay"
umount "$MNT" && fsck.tlfs /dev/vda >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after replay"; }
