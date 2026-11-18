. /lib.sh
fresh
mount -t tlfs "$DISK" "$MNT" || fail "mount failed"
echo -n before >"$MNT/before" || fail "write before failed"
tlfs-test freeze "$MNT" || fail "freeze failed"
fsck.tlfs "$DISK" || fail "fsck not clean while frozen"
(echo -n during >"$MNT/during"; echo finished >/tmp/writer) &
sleep 2
[ -e /tmp/writer ] && fail "a write finished while frozen"
tlfs-test thaw "$MNT" || fail "thaw failed"
wait
[ -e /tmp/writer ] || fail "the blocked write did not finish after thaw"
expect_eq "$(cat "$MNT/during")" "during" "file written across the freeze"
umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" || fail "fsck not clean after thaw"
mount -t tlfs "$DISK" "$MNT" || fail "remount failed"
expect_eq "$(cat "$MNT/before")$(cat "$MNT/during")" "beforeduring" "contents after remount"
umount "$MNT" || fail "second umount failed"
