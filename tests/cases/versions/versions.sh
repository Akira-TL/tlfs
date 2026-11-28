. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
free0=$(stat -f -c %f "$MNT")
echo one >"$MNT/f" || fail "first save failed"
echo two >>"$MNT/f" || fail "second save failed"
echo three >"$MNT/f" || fail "third save failed"
expect_eq "$(tlfs log "$MNT/f" | wc -l)" "3" "number of versions"
tlfs log "$MNT/f" | awk '{ print $2, $4, $8, $13 }' >/tmp/log
printf '1 4 0 sh\n2 8 0 sh\n3 6 0 sh\n' >/tmp/want
cmp /tmp/log /tmp/want || { cat /tmp/log; fail "version list"; }
expect_eq "$(tlfs cat -v 1 "$MNT/f")" "one" "content of version 1"
expect_eq "$(tlfs cat -v 2 "$MNT/f" | tr '\n' ' ')" "one two " "content of version 2"
expect_eq "$(tlfs cat "$MNT/f")" "three" "content of the latest version"
cat "$MNT/f" >/dev/null || fail "reading without writing failed"
expect_eq "$(tlfs log "$MNT/f" | wc -l)" "3" "a read-only open adds no version"

dd if=/dev/urandom of=/tmp/big bs=1M count=4 2>/dev/null
cp /tmp/big "$MNT/big" && sync || fail "writing the large file failed"
free1=$(stat -f -c %f "$MNT")
dd if=/dev/urandom of="$MNT/big" bs=4k count=1 seek=100 conv=notrunc 2>/dev/null && sync ||
	fail "overwriting one block failed"
free2=$(stat -f -c %f "$MNT")
[ $((free1 - free2)) -le 8 ] || fail "one changed block cost $((free1 - free2)) blocks"
tlfs cat -v 1 "$MNT/big" >/tmp/v1 && cmp /tmp/v1 /tmp/big || fail "old version of the large file"
tlfs cat -v 2 "$MNT/big" >/tmp/v2 && cmp /tmp/v2 "$MNT/big" || fail "new version of the large file"
truncate -s 8192 "$MNT/big" && sync || fail "truncating failed"
tlfs cat -v 2 "$MNT/big" >/tmp/v2b && cmp /tmp/v2b /tmp/v2 || fail "version 2 after truncating"
expect_eq "$(tlfs cat -v 3 "$MNT/big" | wc -c)" "8192" "size of the truncated version"
sync && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after versions"; }

echo a >"$MNT/g" && sync || fail "committing g failed"
echo b >"$MNT/g" || fail "second save of g failed"
tlfs-test fsync "$MNT/g" || fail "fsync failed"
tlfs-test copy-direct "$DISK" /dev/vda || fail "copying the crash image failed"
rm -f "$MNT/f" "$MNT/big" "$MNT/g" && sync || fail "deleting failed"
free=$(stat -f -c %f "$MNT")
[ $((free0 - free)) -le $((SLACK + 8)) ] && [ $((free - free0)) -le "$SLACK" ] ||
	fail "free blocks after deleting files with versions: $free, $free0 before"
umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after deleting"; }
mount -t tlfs /dev/vda "$MNT" || fail "mounting the crash image failed"
expect_eq "$(tlfs log "$MNT/g" | wc -l)" "2" "versions after replay"
expect_eq "$(tlfs cat -v 1 "$MNT/g")" "a" "version 1 after replay"
expect_eq "$(tlfs cat -v 2 "$MNT/g")" "b" "version 2 after replay"
umount "$MNT" || fail "second umount failed"
fsck.tlfs /dev/vda || fail "fsck of the crash image not clean"

fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount for the history limit failed"
i=0
while [ $i -lt 20 ]; do
	dd if=/dev/urandom of="$MNT/h" bs=1M count=1 conv=notrunc 2>/dev/null || fail "rewrite $i failed"
	i=$((i + 1))
done
sync && sleep 1 && sync
first=$(tlfs log "$MNT/h" | awk 'NR == 1 { print $2 }')
[ "$first" -gt 1 ] || fail "the oldest versions were not cleaned up"
expect_eq "$(tlfs log "$MNT/h" | awk 'END { print $2 }')" "20" "latest version after cleanup"
tlfs cat "$MNT/h" | cmp - "$MNT/h" || fail "latest version after cleanup"
tlfs cat -v 1 "$MNT/h" >/dev/null 2>&1 && fail "a cleaned version is still readable"
umount "$MNT" || fail "umount after cleanup failed"
fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after cleanup"; }
