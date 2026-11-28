. /lib.sh
fresh
mount -t tlfs "$DISK" "$MNT" || fail "mount failed"
free0=$(df -k "$MNT" | awk 'NR==2 { print $4 }')
cd "$MNT" || fail "cd failed"
dd if=/dev/urandom of=/tmp/r bs=1k count=1500 2>/dev/null
cp /tmp/r big || fail "copy failed"
cmp big /tmp/r || fail "copy differs"
echo -n hello >small && echo -n world >>small || fail "append failed"
expect_eq "$(cat small)" "helloworld" "append"
echo x | dd of=sparse bs=1 seek=10485760 2>/dev/null || fail "sparse write failed"
expect_eq "$(stat -c %s sparse)" "10485762" "sparse size"
expect_eq "$(head -c 10485760 sparse | tr -d '\000' | wc -c)" "0" "hole reads as zeros"
[ "$(stat -c %b sparse)" -le 16 ] || fail "sparse file uses $(stat -c %b sparse) sectors"
truncate -s 1000 big || fail "truncate down failed"
head -c 1000 /tmp/r >/tmp/r1000
cmp big /tmp/r1000 || fail "truncated content differs"
truncate -s 5000 big || fail "truncate up failed"
expect_eq "$(tail -c 4000 big | tr -d '\000' | wc -c)" "0" "extension reads as zeros"
tlfs-test fsx fsx 20000 1 /tmp/model || fail "fsx"
cd / && umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" || fail "fsck not clean"
mount -t tlfs "$DISK" "$MNT" || fail "remount failed"
cd "$MNT" || fail "cd after remount failed"
head -c 5000 /dev/zero >/tmp/z && cp /tmp/r1000 /tmp/want && tail -c 4000 /tmp/z >>/tmp/want
cmp big /tmp/want || fail "truncated file differs after remount"
expect_eq "$(cat small)" "helloworld" "append after remount"
expect_eq "$(tail -c 2 sparse)" "x" "sparse tail after remount"
cmp fsx /tmp/model || fail "fsx file differs after remount"
rm big small sparse fsx || fail "rm failed"
cd / && umount "$MNT" || fail "second umount failed"
fsck.tlfs "$DISK" || fail "fsck not clean after removing files"
mount -t tlfs "$DISK" "$MNT" || fail "third mount failed"
free1=$(df -k "$MNT" | awk 'NR==2 { print $4 }')
[ "$free1" -ge $((free0 - 512)) ] ||
	fail "expected about $free0 KiB available, got $free1: free space after removing files"
umount "$MNT" || fail "third umount failed"
