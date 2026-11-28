. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
cd "$MNT" || fail "cd failed"
mkdir a b && echo -n one >a/f && echo -n two >a/g && echo -n three >a/h && sync || fail "setup failed"
mv a/f b/f2 && tlfs-test fsync b/f2 || fail "rename and fsync the file failed"
ln a/g b/g2 && tlfs-test fsync a/g || fail "link and fsync failed"
rm a/h && tlfs-test fsync a || fail "unlink and fsync the directory failed"
touch b/new && mv b/new b/renamed && tlfs-test fsync b || fail "create, rename, fsync failed"
echo -n lost >b/unsynced
cd / && tlfs-test copy-direct "$DISK" /dev/vda || fail "copying the crash image failed"
umount "$MNT" || fail "umount failed"
mount -t tlfs /dev/vda "$MNT" || fail "mounting the crash image failed"
cd "$MNT" || fail "cd after the crash failed"
expect_eq "$(find . -type f | sort | tr '\n' ' ')" "./a/g ./b/f2 ./b/g2 ./b/renamed " "files after the crash"
expect_eq "$(cat b/f2)$(cat b/g2)$(stat -c %h a/g)" "onetwo2" "contents and links after the crash"
cd / && umount "$MNT" || fail "second umount failed"
fsck.tlfs /dev/vda || fail "fsck not clean"
