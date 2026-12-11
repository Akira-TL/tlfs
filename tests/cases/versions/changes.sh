. /lib.sh
fresh
mount -t tlfs -o commit=600,noatime "$DISK" "$MNT" && mkdir "$MNT/d" || fail "mount failed"
tlfs policy no-history "$MNT/d" || fail "setting no-history failed"
before=$(($(tlfs changes 0 "$MNT" | grep -vc generation) - $(find "$MNT" | wc -l)))
i=0
while [ $i -lt 400 ]; do
	echo "file $i" >"$MNT/d/f$i" || fail "writing f$i failed"
	i=$((i + 1))
done
tlfs changes 0 "$MNT" >/tmp/all || fail "listing every file failed"
expect_eq "$(grep -vc generation /tmp/all)" "$(($(find "$MNT" | wc -l) + before))" "files listed"
since=$(awk '/^generation/ { print $2 }' /tmp/all)
round=1
while [ $round -le 5 ]; do
	: >/tmp/want
	n=0
	while [ $n -lt 20 ]; do
		k=$((RANDOM % 400))
		echo "round $round" >>"$MNT/d/f$k" || fail "changing f$k failed"
		stat -c %i "$MNT/d/f$k" >>/tmp/want
		n=$((n + 1))
	done
	[ $round -eq 3 ] && sync
	tlfs changes "$since" "$MNT" >/tmp/got || fail "changes of round $round failed"
	since=$(awk '/^generation/ { print $2 }' /tmp/got)
	sort -un /tmp/want >/tmp/want.sorted
	grep -v generation /tmp/got | awk '{ print $1 }' | sort -un >/tmp/got.sorted
	cmp /tmp/want.sorted /tmp/got.sorted ||
		{ diff /tmp/want.sorted /tmp/got.sorted | head; fail "changes of round $round"; }
	round=$((round + 1))
done
tlfs changes "$since" "$MNT" >/tmp/got && expect_eq "$(grep -vc generation /tmp/got)" 0 "changes with nothing changed"
rm "$MNT/d/f7" && tlfs changes "$since" "$MNT" >/tmp/got || fail "changes after a delete failed"
got=$(grep -v generation /tmp/got | awk '{ print $1 }')
expect_eq "$got" "$(stat -c %i "$MNT/d")" "a delete changes only the directory"
