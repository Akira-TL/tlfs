. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
cd "$MNT" || fail "cd failed"
check() { sync && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after $1"; }; }
settle() { sleep 1; sync; }
gen() {
	awk -v n="$1" -v s="$2" 'BEGIN { srand(s)
		for (i = 1; i <= n; i++) printf "line %d of the file %d\n", i, int(rand() * 1000) }'
}
edit() { awk -v s="$2" 'BEGIN { srand(s); a = int(rand() * 90) + 1; b = a + int(rand() * 12) }
	NR >= a && NR <= b { print "changed " s " " $0; next } NR == a + 20 { print "inserted " s } { print }' "$1"; }

gen 120 1 >/tmp/v1 && cp /tmp/v1 code.c || fail "first save failed"
i=1
while [ $i -lt 30 ]; do
	edit /tmp/v$i $i >/tmp/v$((i + 1)) && cat /tmp/v$((i + 1)) >code.c || fail "save $i failed"
	i=$((i + 1))
done
settle
expect_eq "$(tlfs log code.c | grep -c ' lines$')" "30" "versions recorded by lines"
i=1
while [ $i -le 30 ]; do
	tlfs cat -v $i code.c | cmp - /tmp/v$i || fail "version $i read by lines differs"
	i=$((i + 1))
done
check "line records"

printf 'a\nb\n' >m && printf 'a\0b\n' >m && printf 'a\nc\n' >m || fail "text, binary, text failed"
printf 'a\nc\nd' >m && printf 'a\r\nc\r\nd' >m || fail "no final newline and CRLF failed"
settle
expect_eq "$(tlfs log m | awk '{ print $NF == "lines" }' | tr -d '\n')" "10111" "which versions are recorded by lines"
expect_eq "$(tlfs cat -v 2 m | od -An -c | tr -s ' ')" " a \\0 b \\n" "binary version"
expect_eq "$(tlfs cat -v 4 m)" "$(printf 'a\nc\nd')" "version without a final newline"
expect_eq "$(tlfs cat -v 5 m | od -An -c | tr -s ' ')" " a \\r \\n c \\r \\n d" "CRLF version"
printf '\n\n\n' >e && : >e && printf 'x\n' >e || fail "empty lines and empty file failed"
settle
expect_eq "$(tlfs cat -v 1 e | wc -c)" "3" "three empty lines"
expect_eq "$(tlfs cat -v 2 e | wc -c)" "0" "empty file"
long=$(awk 'BEGIN { for (i = 0; i < 3000; i++) printf "y" }')
printf '%s\nshort\n' "$long" >l && printf '%s\nshorter\n' "$long" >l || fail "long line failed"
settle
expect_eq "$(tlfs cat -v 1 l | head -1 | wc -c)" "3001" "line of 3000 bytes"
expect_eq "$(tlfs cat -v 2 l | tail -1)" "shorter" "second version with a long line"
check "special files"

cd / && umount "$MNT" && mount -t tlfs "$DISK" "$MNT" || fail "remount failed"
tlfs cat -v 7 "$MNT/code.c" | cmp - /tmp/v7 || fail "version 7 after remount"
umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck at the end"; }

fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount for cleanup failed"
gen 4000 7 >/tmp/w1 && cp /tmp/w1 "$MNT/w" || fail "writing w failed"
i=1
while [ $i -lt 60 ]; do
	awk -v s=$i 'NR % 3 == s % 3 { print "c" s " " $0; next } { print }' /tmp/w$i >/tmp/w$((i + 1)) &&
		cat /tmp/w$((i + 1)) >"$MNT/w" || fail "rewrite $i of w failed"
	rm -f /tmp/w$((i - 1))
	i=$((i + 1))
done
settle && sleep 2 && sync
first=$(tlfs log "$MNT/w" | awk 'NR == 1 { print $2 }')
[ "$first" -gt 1 ] || fail "old line versions were not cleaned up"
tlfs cat -v 60 "$MNT/w" | cmp - /tmp/w60 || fail "latest version after cleanup"
tlfs cat -v 59 "$MNT/w" | cmp - /tmp/w59 || fail "version 59 after cleanup"
umount "$MNT" || fail "umount after cleanup failed"
fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after cleanup"; }
