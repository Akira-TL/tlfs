. /lib.sh
DISK=/dev/vdb
fresh
check() { umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after $1"; }; }
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
cd "$MNT" || fail "cd failed"
mkdir a b c && for i in 1 2 3 4 5; do echo "$i" >"a/f$i"; done || fail "setup failed"
ln -s f1 a/link && mknod a/fifo p || fail "special files failed"
ln a/f1 b/hard && mv a/f2 b/moved && mv a/f3 a/f4 && mv b/moved b/hard && rm a/f5 || fail "file moves failed"
mkdir a/sub a/empty && echo x >a/sub/x || fail "subdirectories failed"
mv a/sub c/ && mv a/empty c/ && rmdir c/empty || fail "dir moves failed"
tlfs-test rename2 exchange a/f1 c/sub || fail "exchanging a file and a directory failed"
cd / && check "moves"
mount -t tlfs -o commit=600 "$DISK" "$MNT" && cd "$MNT" && sync || fail "remount failed"
echo new >b/new && tlfs-test fsync b || fail "create and fsync failed"
mv b/new c/new && tlfs-test fsync c || fail "rename and fsync failed"
rm b/hard && mv a/f1/x a/x && tlfs-test fsync a && tlfs-test fsync b && tlfs-test fsync a/f1 ||
	fail "unlink and fsync failed"
cd / && tlfs-test copy-direct "$DISK" /dev/vda || fail "copying the crash image failed"
umount "$MNT" || fail "umount failed"
mount -t tlfs /dev/vda "$MNT" || fail "mounting the crash image failed"
expect_eq "$(cd "$MNT" && find . -type f | sort | tr '\n' ' ')" "./a/f4 ./a/x ./c/new ./c/sub " "files after replay"
umount "$MNT" && fsck.tlfs /dev/vda >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after replay"; }
