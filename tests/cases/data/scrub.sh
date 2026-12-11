. /lib.sh
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" && mkdir "$MNT/d" || fail "mount failed"
i=0
while [ $i -lt 600 ]; do
	echo "file $i" >"$MNT/d/f$i" || fail "writing f$i failed"
	i=$((i + 1))
done
yes scrub | head -c 1048576 >"$MNT/big" && sync || fail "writing big failed"
tlfs scrub "$MNT" >/tmp/scrub.out || { cat /tmp/scrub.out; fail "scrub of a clean volume"; }
grep -q "damaged: 0$" /tmp/scrub.out && grep -q "copies repaired: 0," /tmp/scrub.out || fail "clean scrub counts"
at=$(tlfs-test where "$MNT/big" | head -1)
umount "$MNT" || fail "umount failed"
set -- $(tlfs-debug nodes "$DISK" | awk '$2 == 0 { print $1 }' | sed -n '3p;4p')
[ $# -eq 2 ] || fail "the main tree has fewer than four leaves"
flip $((4096 * $1 + 2000))
flip $((4096 * ($2 + NODE_SPAN) + 2000))
flip $((at + 100))
fsck.tlfs "$DISK" >/tmp/fsck.out && fail "fsck missed the damaged copies"
before=$(dmesg | wc -l)
mount -t tlfs "$DISK" "$MNT" || fail "mount with damaged copies failed"
tlfs scrub "$MNT" >/tmp/scrub.out && fail "scrub missed the damaged data"
grep -q "not repairable: 0" /tmp/scrub.out || { cat /tmp/scrub.out; fail "copies not repairable"; }
expect_eq "$(dmesg | tail -n +$((before + 1)) | grep -c "repaired from its copy\|rewritten by scrub")" 2 \
	"copies repaired on read or by scrub"
grep -q "damaged: 1$" /tmp/scrub.out || { cat /tmp/scrub.out; fail "damaged data count"; }
grep -q "damaged data: $MNT/big at offset 0 " /tmp/scrub.out || { cat /tmp/scrub.out; fail "damaged file not named"; }
tlfs scrub "$MNT" >/tmp/scrub.out
grep -q "copies repaired: 0," /tmp/scrub.out && grep -q "damaged: 1$" /tmp/scrub.out || fail "second scrub"
expect_eq "$(cat "$MNT/d/f300")" "file 300" "a file in a repaired leaf"
umount "$MNT" || fail "final umount failed"
fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "metadata not clean after scrub"; }
fsck.tlfs -c "$DISK" >/tmp/fsck.out && fail "fsck -c missed the damaged data"
grep -q "data checksum mismatch" /tmp/fsck.out || fail "fsck -c did not name the damaged data"

fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" && mkdir "$MNT/s" && yes main | head -c 65536 >"$MNT/s/x" && sync ||
	fail "setup of the worktree volume failed"
tlfs worktree add "$MNT/s" "$MNT/w" >/dev/null && yes work | head -c 65536 >"$MNT/w/x" && sync ||
	fail "rewriting in the worktree failed"
at=$(tlfs-test where "$MNT/w/x" | head -1)
umount "$MNT" && flip $((at + 100)) && mount -t tlfs "$DISK" "$MNT" || fail "damaging the worktree copy failed"
tlfs scrub "$MNT" >/tmp/scrub.out && fail "scrub missed the damaged worktree data"
grep -q "damaged data: object .* of branch " /tmp/scrub.out || fail "worktree damage not listed"
grep -q "damaged data: $MNT/s/x" /tmp/scrub.out && fail "damage in a worktree named as the source file"
umount "$MNT" || fail "umount of the worktree volume failed"
