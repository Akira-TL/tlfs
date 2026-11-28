. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
cd "$MNT" || fail "cd failed"
check() { sync && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after $1"; }; }

mkdir db && tlfs versions off db || fail "turning versions off failed"
expect_eq "$(tlfs versions db)" "off" "flag on the directory"
expect_eq "$(tlfs versions .)" "on" "flag on the parent"
echo a >db/f && echo b >db/f && echo c >db/f || fail "saving db/f failed"
expect_eq "$(tlfs versions db/f)" "off" "flag inherited by a new file"
expect_eq "$(tlfs log db/f | wc -l)" "0" "versions of a file in a directory without versions"
mkdir db/sub && expect_eq "$(tlfs versions db/sub)" "off" "flag inherited by a new directory"

echo 1 >g && echo 2 >g || fail "saving g failed"
tlfs versions off g || fail "turning versions off on g failed"
echo 3 >g && echo 4 >g || fail "saving g without versions failed"
expect_eq "$(tlfs log g | wc -l)" "2" "old versions are kept"
expect_eq "$(tlfs cat -v 1 g)" "1" "version 1 of g"
expect_eq "$(tlfs cat -v 2 g)" "2" "version 2 of g"
expect_eq "$(cat g)" "4" "current content of g"
check "turning versions off"

dd if=/dev/urandom of=db/img bs=1M count=4 2>/dev/null && sync || fail "writing db/img failed"
before=$(tlfs-test where db/img | tr '\n' ' ')
dd if=/dev/urandom of=db/img bs=4k count=64 seek=100 conv=notrunc 2>/dev/null && sync ||
	fail "overwriting db/img failed"
expect_eq "$(tlfs-test where db/img | tr '\n' ' ')" "$before" "blocks after overwriting in place"
dd if=/dev/urandom of=on bs=1M count=4 2>/dev/null && sync || fail "writing on failed"
before=$(tlfs-test where on | tr '\n' ' ')
dd if=/dev/urandom of=on bs=4k count=64 seek=100 conv=notrunc 2>/dev/null && sync || fail "overwriting on failed"
[ "$(tlfs-test where on | tr '\n' ' ')" != "$before" ] || fail "a file with versions was overwritten in place"
cp db/img /tmp/img && cd / && umount "$MNT" && mount -t tlfs "$DISK" "$MNT" || fail "remount failed"
cmp /tmp/img "$MNT/db/img" || fail "in-place data after remount"
rm "$MNT/db/img" && echo x >"$MNT/db/img" || fail "deleting and creating in db failed"
expect_eq "$(tlfs log "$MNT/db/img" | wc -l)" "0" "a deleted file without versions is not kept"
tlfs versions on "$MNT/db" && expect_eq "$(tlfs versions "$MNT/db")" "on" "turning versions back on"
umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck at the end"; }
