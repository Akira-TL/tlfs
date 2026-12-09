. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" && cd "$MNT" || fail "mount failed"
check() { sync && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after $1"; }; }
versions() { tlfs log "$1" | wc -l; }
history() { sync && tlfs df . | awk '/limit/ { print $2 }'; }

echo 1 >a && echo 2 >a && rm a && echo n >t && mv t a || fail "renaming over a deleted name failed"
expect_eq "$(versions a)" "3" "versions after deleting and renaming over in one transaction"
expect_eq "$(tlfs cat -v 2 a)" "2" "history kept across the rename"

echo 1 >z && rm z && echo 2 >z && rm z && echo 3 >z || fail "burying z twice failed"
expect_eq "$(versions z)" "3" "versions after burying the same name twice in one transaction"
expect_eq "$(tlfs cat -v 1 z) $(tlfs cat -v 2 z) $(tlfs cat z)" "1 2 3" "the chain of z"
check "graves in one transaction"

before=$(history)
mkdir e && for i in $(seq 1 30); do echo "$i" >e/f$i && echo "$i$i" >e/f$i || fail "saving e/f$i"; done
rm e/f* && rmdir e || fail "removing e failed"
expect_eq "$(history)" "$before" "history after removing a directory with pending graves"
check "removing a directory with pending graves"

mkdir g && echo 1 >g/x && echo 2 >g/x && rm g/x && sync || fail "committing a grave failed"
echo 3 >g/x || fail "recreating g/x after the commit failed"
expect_eq "$(versions g/x)" "3" "history from a grave already in the tree"
echo 4 >g/y && rm g/y && echo 5 >g/y && rm g/x g/y && echo 6 >g/x || fail "replacing graves failed"
expect_eq "$(versions g/x)" "4" "history after a grave in the tree is replaced in one transaction"
rm -r g || fail "removing g failed"
check "replacing a grave in the tree and removing its directory"

mkdir h && for i in $(seq 1 2000); do echo "$i" >h/f$i && echo "$i" >>h/f$i || fail "saving h/f$i"; done
rm -rf h || fail "removing h failed"
check "removing 2000 versioned files"

echo one >k && echo two >k && sync || fail "saving k failed"
rm k && echo three >k && tlfs-test fsync k || fail "recreating and syncing k failed"
cd / && tlfs-test shutdown "$MNT" 2 || fail "shutdown without flushing"
umount "$MNT" && mount -t tlfs "$DISK" "$MNT" || fail "remount after the shutdown"
expect_eq "$(cat "$MNT/k")" "three" "content of k after replaying the log"
expect_eq "$(versions "$MNT/k")" "3" "versions of k after replaying the log"
expect_eq "$(tlfs cat -v 1 "$MNT/k") $(tlfs cat -v 2 "$MNT/k")" "one two" "history of k after replaying the log"
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck at the end"; }
