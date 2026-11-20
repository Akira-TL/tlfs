. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
chmod 755 "$MNT" && cd "$MNT" || fail "cd failed"
seq 1 6 | sed 's/^/x/' >c && chmod 644 c && sleep 1
tlfs watch -n 2 -t 20 "$MNT" >/tmp/w0 &
tlfs-test as 1000 tlfs watch -t 8 "$MNT" >/tmp/w1 &
sleep 1
printf 'T2\n' >/tmp/t && tlfs edit c 1 2 1 /tmp/t >/dev/null || fail "theirs failed"
printf 'O2\n' >/tmp/o && tlfs edit -a agent-9 c 1 2 1 /tmp/o >/tmp/out || fail "ours failed"
id=$(awk '/ conflict / { print $3 }' /tmp/out)
[ -n "$id" ] || fail "no conflict"
tlfs resolve "$id" theirs c || fail "resolve failed"
wait
got=$(awk '/^event/ { print $2, $4, $6 }' /tmp/w0 | tr '\n' ' ')
expect_eq "$got" "new $id $ROOTPATH/c resolved $id $ROOTPATH/c " \
	"events of a conflict"
grep -q "ours uid 0 pid [0-9]* tlfs agent agent-9" /tmp/w0 || { cat /tmp/w0; fail "our identity in the event"; }
grep -q "theirs uid 0 pid [0-9]* tlfs" /tmp/w0 || fail "their identity in the event"
grep -q "| O2" /tmp/w0 && grep -q "| T2" /tmp/w0 || fail "contents in the event"
grep -q "base v1 theirs v2 ours v3 lines 2-2" /tmp/w0 || fail "versions and lines in the event"
expect_eq "$(grep -c '^event' /tmp/w1)" "0" "events seen by a user who is not a party"

tlfs watch -d 25 -t 3 "$MNT" >/tmp/w2 &
sleep 1
i=1
while [ $i -le 150 ]; do
	b=$(tlfs log c | tail -1 | awk '{ print $2 }')
	echo "t$i" >/tmp/t && tlfs edit c "$b" 1 1 /tmp/t >/dev/null || fail "theirs $i failed"
	echo "o$i" >/tmp/o && tlfs edit c "$b" 1 1 /tmp/o >/dev/null || fail "ours $i failed"
	i=$((i + 1))
done
wait
head -2 /tmp/w2 | grep -q "^event lost [1-9]" || { head -3 /tmp/w2; fail "no loss marker after the backlog filled"; }
[ "$(grep -c '^event new\|^event resolved' /tmp/w2)" -le 256 ] || fail "more queued events than the limit"
cd / && umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck at the end"; }
