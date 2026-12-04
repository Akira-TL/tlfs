. /lib.sh
DISK=/dev/vdb
fresh
remount() { umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck: $1"; }
	mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount: $1"; }
blocks() { stat -c %b "$MNT/$1"; }
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
head -c 100 /dev/urandom >/tmp/a && cp /tmp/a "$MNT/a" && sync || fail "writing a small file failed"
expect_eq "$(blocks a)" "0" "a small file takes no data blocks"
remount "small file"
cmp "$MNT/a" /tmp/a || fail "small file after remount"
dd if="$MNT/a" of=/tmp/ad bs=4096 iflag=direct 2>/dev/null && cmp /tmp/ad /tmp/a || fail "direct read of a small file"

head -c 1500 /dev/urandom >/tmp/a && cp /tmp/a "$MNT/a" && sync || fail "rewriting the small file failed"
remount "rewritten small file"
cmp "$MNT/a" /tmp/a || fail "rewritten small file"

head -c 3000 /dev/urandom >>/tmp/a && cp /tmp/a "$MNT/a" && sync || fail "growing the file failed"
[ "$(blocks a)" -gt 0 ] || fail "a grown file still takes no blocks"
remount "grown file"
cmp "$MNT/a" /tmp/a || fail "grown file"
truncate -s 700 "$MNT/a" && head -c 700 /tmp/a >/tmp/a7 && sync || fail "shrinking the file failed"
expect_eq "$(blocks a)" "0" "a file shrunk below the inline limit"
remount "shrunk file"
cmp "$MNT/a" /tmp/a7 || fail "shrunk file"

truncate -s 10 "$MNT/a" && truncate -s 50 "$MNT/a" || fail "truncating the inline file failed"
head -c 10 /tmp/a7 >/tmp/a50 && head -c 40 /dev/zero >>/tmp/a50
cmp "$MNT/a" /tmp/a50 || fail "inline file after shrinking and extending"
remount "inline file truncated"
truncate -s 5 "$MNT/a" && truncate -s 50 "$MNT/a" || fail "truncating without cached pages failed"
head -c 5 /tmp/a7 >/tmp/a5 && head -c 45 /dev/zero >>/tmp/a5
cmp "$MNT/a" /tmp/a5 || fail "inline file truncated without cached pages"
remount "inline file truncated without cached pages"
cmp "$MNT/a" /tmp/a5 || fail "truncated inline file after remount"

echo -n x | dd of="$MNT/a" bs=1 seek=8000 conv=notrunc 2>/dev/null || fail "writing past the inline limit failed"
cp /tmp/a5 /tmp/ax && head -c 7950 /dev/zero >>/tmp/ax && echo -n x >>/tmp/ax
cmp "$MNT/a" /tmp/ax || fail "write past the inline limit"
remount "write past the inline limit"
cmp "$MNT/a" /tmp/ax || fail "write past the inline limit after remount"

echo -n hello >"$MNT/b" && sync && tlfs-test falloc "$MNT/b" 1 0 65536 || fail "preallocating an inline file failed"
expect_eq "$(cat "$MNT/b")" "hello" "inline file after preallocation"
echo -n hello >"$MNT/c" && sync && truncate -s 100000 "$MNT/c" || fail "extending an inline file failed"
expect_eq "$(head -c 5 "$MNT/c")" "hello" "inline file extended past the limit"
remount "preallocated and extended inline files"
expect_eq "$(cat "$MNT/b")" "hello" "preallocated inline file after remount"
expect_eq "$(head -c 5 "$MNT/c")" "hello" "extended inline file after remount"

tlfs-test fsx "$MNT/fsx" 20000 7 /tmp/model 6000 || fail "fsx across the inline limit"
remount "fsx across the inline limit"
cmp "$MNT/fsx" /tmp/model || fail "fsx file after remount"

generation() { fsck.tlfs "$1" | awk '/problem/ { print $NF }'; }
echo -n two >"$MNT/e" && sync && gen0=$(generation "$DISK") || fail "setting up the fsync check failed"
echo -n one >"$MNT/d" && tlfs-test fsync "$MNT/d" || fail "fsync of a new inline file failed"
echo -n three >"$MNT/e" && tlfs-test fsync "$MNT/e" || fail "fsync of a rewritten inline file failed"
expect_eq "$(generation "$DISK")" "$gen0" "superblock generation after fsync of inline files"
tlfs-test copy-direct "$DISK" /dev/vda || fail "copying the crash image failed"
umount "$MNT" || fail "umount failed"
mount -t tlfs /dev/vda "$MNT" || fail "mounting the crash image failed"
expect_eq "$(cat "$MNT/d")" "one" "new inline file after replay"
expect_eq "$(cat "$MNT/e")" "three" "rewritten inline file after replay"
mkdir "$MNT/cl" || fail "mkdir cl failed"
tlfs-test clone-fresh "$MNT/cl" 3000 || fail "cloning small files right after close"
umount "$MNT" && fsck.tlfs /dev/vda >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after replay"; }
