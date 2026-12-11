. /lib.sh
DISK=/dev/vdb
fresh
rewrite() { dd if=/dev/zero of="$1" bs=8 count=1 seek=$(($2 / 8)) conv=notrunc 2>/dev/null; }
output() { dd if=/dev/zero of="$1" bs=4k count=4 2>/dev/null && rewrite "$1" 100 && rewrite "$1" 200; }
build() { mkdir -p "$MNT/$1" && for i in 1 2 3; do output "$MNT/$1/o$i" || return 1; done; }
policy() { tlfs policy "$MNT/$1"; }
settle() { sleep 3; sync; }
saves() { tlfs log "$1" | wc -l; }
dirs() { tlfs policy --auto "$MNT" | awk '$2 == "gate-dir" { print $3 }' | tr '\n' ' '; }
mount -t tlfs -o commit=600,noautopolicy "$DISK" "$MNT" || fail "mount failed"
build p/a || fail "writing build output without autopolicy failed"
settle
expect_eq "$(policy p/a)" "full" "build output without the mount option"
switch=/sys/fs/tlfs/$(basename "$DISK")/auto_policy
expect_eq "$(cat $switch)" "0" "sysfs switch without the mount option"
echo 1 >$switch && build p/e || fail "turning on automatic policy through sysfs failed"
settle
expect_eq "$(policy p/e)" "no-history auto:gate-dir" "build output after turning the sysfs switch on"
rm -r "$MNT/p/e" || fail "removing e failed"
umount "$MNT" && mount -t tlfs -o commit=600,autopolicy "$DISK" "$MNT" || fail "mounting with autopolicy failed"
expect_eq "$(cat $switch)" "1" "sysfs switch with the mount option"
build p/b && build p/c && build p/d || fail "writing build output failed"
settle
expect_eq "$(policy p/b)" "no-history auto:gate-dir" "build output directory"
expect_eq "$(policy p)" "full" "parent that also holds an older directory"
echo a >"$MNT/p/b/x" && echo b >"$MNT/p/b/x" || fail "saving in an automatic directory failed"
expect_eq "$(saves "$MNT/p/b/x")" "0" "versions inside an automatic directory"
expect_eq "$(dirs)" "$ROOTPATH/p/b $ROOTPATH/p/c $ROOTPATH/p/d " "automatic directories listed"
expect_eq "$(tlfs-test as 1000 tlfs policy --auto "$MNT" | wc -l)" "0" \
	"automatic entries of root listed to another user"
tlfs policy full "$MNT/p/c" || fail "setting full on c failed"
expect_eq "$(policy p/c)" "full set-here" "a person overrides an automatic choice"
rm -r "$MNT/p/d" || fail "removing d failed"
expect_eq "$(dirs)" "$ROOTPATH/p/b " "list after a person changed c and d was removed"
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after automatic policies"; }
mount -t tlfs -o commit=600,autopolicy "$DISK" "$MNT" || fail "remount failed"
expect_eq "$(policy p/b)" "no-history auto:gate-dir" "automatic policy after remount"
tlfs policy inherit "$MNT/p/c" && for i in 4 5 6; do output "$MNT/p/c/o$i"; done || fail "writing into c failed"
settle
expect_eq "$(policy p/c)" "full" "a directory cleared by a person is not switched again"
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck at the end"; }

DISK=/dev/vda
fresh
mount -t tlfs -o commit=600,autopolicy "$DISK" "$MNT" || fail "mounting the large disk failed"
mkdir "$MNT/docs" || fail "mkdir failed"
for i in $(seq 1 300); do echo "note $i" >"$MNT/docs/n$i" || fail "writing n$i failed"; done
dd if=/dev/urandom of="$MNT/docs/disk.img" bs=1M count=64 2>/dev/null || fail "writing disk.img failed"
yes "a line of text" | head -c 67108864 >"$MNT/docs/log.txt" || fail "writing log.txt failed"
echo "another line" >/tmp/line
for i in $(seq 1 300); do
	at=$((RANDOM * 2 % 16000))
	dd if=/dev/urandom of="$MNT/docs/disk.img" bs=4k count=1 seek=$at conv=notrunc 2>/dev/null &&
		dd if=/tmp/line of="$MNT/docs/log.txt" bs=4k count=1 seek=$at conv=notrunc 2>/dev/null ||
		fail "random write $i failed"
done
settle
for f in disk.img log.txt; do
	expect_eq "$(policy docs/$f)" "no-history auto:gate-in-place in-place:inactive" "$f rewritten in place"
done
expect_eq "$(policy docs)" "full" "the directory of the rewritten files and 300 notes"
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after the large files"; }
