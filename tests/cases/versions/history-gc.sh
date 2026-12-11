. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
cd "$MNT" || fail "cd failed"
check() { sync && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after $1"; }; }
field() { tlfs df . | awk -v k="$1" '{ for (i = 1; i < NF; i++) if ($i == k) { print $(i + 1); exit } }'; }
oldest() { tlfs log "$1" | awk 'NR == 1 { print $2 }'; }
count() { tlfs log "$1" | wc -l; }
rewrite() {
	i=0
	while [ $i -lt "$2" ]; do
		dd if=/dev/urandom of="$1" bs=1M count=1 conv=notrunc 2>/dev/null || fail "rewrite $i of $1 failed"
		i=$((i + 1))
	done
}

expect_eq "$(tlfs df . | awk '/limit/ { print $NF }')" "(10%)" "default history share"
tlfs-test as 1000 tlfs gc -p 20 . >/dev/null 2>&1 && fail "an ordinary user changed the history share"
tlfs gc -p 95 . >/dev/null 2>&1 && fail "a history share above 90% was accepted"
tlfs gc -p 20 -k 3 . >/dev/null || fail "changing the history rules failed"
tlfs gc -k three . >/dev/null 2>&1 && fail "a keep count that is not a number was accepted"
cd / && umount "$MNT" && mount -t tlfs -o commit=600 "$DISK" "$MNT" && cd "$MNT" || fail "remount failed"
expect_eq "$(tlfs df . | awk '/limit/ { print $NF }')$(field keep-versions)" "(20%)3" "history rules after remount"
tlfs gc -p 10 . >/dev/null || fail "restoring the history share failed"

echo p1 >p && settle && tlfs snapshot create keep . >/dev/null || fail "snapshot of p failed"
echo p2 >p && echo p3 >p && settle || fail "saving p failed"
seq 1 6 | sed 's/^/x/' >k && settle || fail "writing k failed"
printf 'T2\n' >/tmp/t && tlfs edit k 1 2 1 /tmp/t >/dev/null || fail "first edit of k failed"
printf 'O2\n' >/tmp/o && tlfs edit k 1 2 1 /tmp/o >/tmp/out || fail "second edit of k failed"
expect_eq "$(grep -c ' conflict ' /tmp/out)" "1" "open conflict on k"
cid=$(awk '/ conflict / { print $3 }' /tmp/out)
rewrite h 30
sync && sleep 2 && sync
limit=$(tlfs df . | awk '/limit/ { print $8 }')
used=$(tlfs df . | awk '/limit/ { print $2 + $5 }')
[ "$used" -le "$limit" ] || fail "history $used KiB stays above the limit $limit KiB"
[ "$(oldest h)" -gt 1 ] || fail "old versions of h were not cleaned up"
expect_eq "$(tlfs cat -s keep p)$(oldest k)" "p11" "versions held by the snapshot and the conflict"
check "cleanup with protected versions"

tlfs gc -a . >/tmp/out || fail "collecting all history failed"
grep -q '^freed [1-9]' /tmp/out || fail "collecting all history freed nothing"
expect_eq "$(count h)$(oldest k)$(tlfs cat -s keep p)" "31p1" "versions after collecting with three kept per file"
tlfs gc -k 0 . >/dev/null && tlfs gc -a . >/dev/null || fail "collecting without kept versions failed"
expect_eq "$(count h)$(oldest k)$(tlfs cat -s keep p)" "11p1" "protected versions after collecting everything"
tlfs resolve "$cid" ours k >/dev/null && tlfs snapshot delete keep . && tlfs gc -a . >/dev/null ||
	fail "releasing the protections failed"
expect_eq "$(count p)$(count k)" "11" "versions after releasing the protections"
check "collecting everything"
cd / && umount "$MNT" || fail "umount failed"

fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" && cd "$MNT" || fail "mount for the change groups failed"
seq 1 4 >e && settle || fail "writing e failed"
i=0
while [ $i -lt 260 ]; do
	echo "e$i" >/tmp/t && tlfs edit e "$(tlfs log e | tail -1 | awk '{ print $2 }')" 1 1 /tmp/t >/dev/null ||
		fail "edit $i of e failed"
	i=$((i + 1))
done
seq 1 4 | sed 's/^/g/' >g && settle && printf 'G2\n' >/tmp/t || fail "writing g failed"
grp=$(tlfs edit g "$(count g)" 2 1 /tmp/t | awk '/^group/ { print $2 }') || fail "the group on g failed"
rewrite h 30
sync && sleep 2 && sync
[ "$(oldest h)" -gt 1 ] || fail "routine cleanup did not run"
[ "$(oldest e)" -gt 1 ] || fail "versions of groups older than the window were kept"
tlfs revert -g "$grp" . >/dev/null || fail "reverting a recent group after routine cleanup failed"
expect_eq "$(tr '\n' ' ' <g)" "g1 g2 g3 g4 " "content after reverting a recent group"
tlfs gc -a . >/dev/null && [ "$(oldest g)" -gt 1 ] || fail "collecting all history kept the group versions"
check "recent change groups"
cd / && umount "$MNT" || fail "umount failed"

fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" && cd "$MNT" || fail "mount for the full volume failed"
rewrite h 12
sync && sleep 2 && sync
[ "$(field history)" -gt 2048 ] || fail "too little history before filling the volume"
avail=$(df -k . | awk 'NR == 2 { print $4 }')
dd if=/dev/zero of=big bs=1M 2>/dev/null
got=$(($(stat -c %s big) / 1024))
[ "$got" -ge $((avail - 2048)) ] || fail "the volume filled at $got KiB with $avail KiB available"
rm big && check "filling the volume"

tlfs gc -p 90 . >/dev/null && rewrite h 20 && sync || fail "building history for the crash failed"
tlfs gc -p 1 . >/dev/null &
sleep 1
tlfs-test copy-direct "$DISK" /dev/vda || fail "copying the crash image failed"
wait
cp h /tmp/h.now || fail "saving h failed"
cd / && umount "$MNT" || fail "umount failed"
mount -t tlfs /dev/vda "$MNT" || fail "mounting the crash image failed"
cmp "$MNT/h" /tmp/h.now || fail "h after a crash during cleanup"
umount "$MNT" && fsck.tlfs /dev/vda >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck of the crash image"; }
