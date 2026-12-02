. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
cd "$MNT" || fail "cd failed"
check() { sync && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after $1"; }; }
want() { expect_eq "$(tlfs cat -v "$2" "$1")" "$3" "version $2 of $1"; }

echo a >f && echo b >f || fail "rewriting in place failed"
echo c >f.tmp && mv f.tmp f || fail "renaming over failed"
expect_eq "$(tlfs log f | wc -l)" "3" "versions after renaming over"
want f 1 a && want f 2 b && want f 3 c
mv f f~ && echo d >f && rm f~ || fail "saving through a backup failed"
expect_eq "$(tlfs log f | wc -l)" "4" "versions after saving through a backup"
want f 3 c && want f 4 d
rm f && echo e >f || fail "deleting and creating failed"
expect_eq "$(tlfs log f | wc -l)" "5" "versions after deleting and creating"
want f 4 d && want f 5 e
sed -i s/e/s/ f || fail "sed -i failed"
expect_eq "$(tlfs log f | wc -l)" "6" "versions after sed -i"
want f 1 a && want f 6 s
check "the four ways of saving"

mkdir d && mv f d/f && echo x >f || fail "moving away failed"
expect_eq "$(tlfs log f | wc -l)" "1" "a new file after moving the old one to another directory"
expect_eq "$(tlfs log d/f | wc -l)" "6" "the moved file keeps its history"
echo g >g && mv g g2 || fail "renaming g failed"
sleep 11
echo h >g || fail "creating g late failed"
expect_eq "$(tlfs log g | wc -l)" "1" "a new file long after renaming the old one"
expect_eq "$(tlfs cat g2)" "g" "the renamed file keeps its content"
check "moving away"

rm d/f && sync || fail "deleting d/f failed"
cd / && umount "$MNT" && mount -t tlfs -o commit=600 "$DISK" "$MNT" && cd "$MNT" || fail "remount failed"
fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck with a deleted file kept"; }
echo back >d/f || fail "recreating d/f after remount failed"
expect_eq "$(tlfs log d/f | wc -l)" "7" "history of a deleted file after remount"
want d/f 6 s
check "recreating after remount"

history() { sync && tlfs df . | awk '/limit/ { print $2 }'; }
before=$(history)
mkdir -p tree/sub || fail "mkdir tree failed"
for i in $(seq 1 40); do
	head -c 65536 /dev/urandom >tree/sub/f$i && head -c 65536 /dev/urandom >tree/sub/f$i || fail "saving tree/sub/f$i"
done
expect_eq "$(tlfs log tree/sub/f40 | wc -l)" "2" "versions in the tree"
rm -rf tree || fail "removing the tree failed"
expect_eq "$(history)" "$before" "history after removing a tree with versioned files"
check "removing a tree"

echo one >k && echo two >k || fail "saving k failed"
tlfs-test fsync k || fail "fsync of k failed"
rm k && echo three >k || fail "recreating k failed"
tlfs-test fsync k || fail "fsync of the new k failed"
tlfs-test copy-direct "$DISK" /dev/vda || fail "copying the crash image failed"
cd / && umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck at the end"; }
mount -t tlfs /dev/vda "$MNT" || fail "mounting the crash image failed"
expect_eq "$(tlfs log "$MNT/k" | wc -l)" "3" "versions of k after replay"
expect_eq "$(tlfs cat -v 2 "$MNT/k")" "two" "version 2 of k after replay"
umount "$MNT" || fail "umount of the crash image failed"
fsck.tlfs /dev/vda || fail "fsck of the crash image not clean"
