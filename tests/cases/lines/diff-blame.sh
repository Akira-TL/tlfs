. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
cd "$MNT" || fail "cd failed"

seq 1 10 | sed 's/^/line /' >f && cp f /tmp/v1 || fail "first save failed"
sed -i 's/^line 3$/LINE 3/' f && cp f /tmp/v2 || fail "second save failed"
awk '{ print } NR == 5 { print "inserted" }' f >/tmp/t && cat /tmp/t >f && cp f /tmp/v3 || fail "third save failed"
sed -i '/^line 8$/d' f && cp f /tmp/v4 || fail "fourth save failed"
sed -i 's/^line 1$/LINE 1/; s/^line 10$/LINE 10/' f && cp f /tmp/v5 || fail "fifth save failed"
settle
expect_eq "$(tlfs log f | grep -c ' lines$')" "5" "versions recorded by lines"

for pair in "1 2" "1 5" "2 4" "3 5" "4 5"; do
	set -- $pair
	diff -u /tmp/v$1 /tmp/v$2 | tail -n +3 >/tmp/want
	tlfs diff -v $1 -v $2 f | tail -n +3 >/tmp/got || fail "tlfs diff $1 $2 failed"
	cmp /tmp/want /tmp/got || { cat /tmp/want /tmp/got; fail "diff between versions $1 and $2"; }
done
diff -u /tmp/v4 /tmp/v5 | tail -n +3 >/tmp/want
tlfs diff f | tail -n +3 | cmp - /tmp/want || fail "default diff of the last two versions"

tlfs blame f >/tmp/blame || fail "tlfs blame failed"
who() { awk -v n="$1" '$NF != "" { split($0, p, "|"); split(p[1], w, " ") } NR == n { print w[1], w[8] }' /tmp/blame; }
expect_eq "$(who 1)" "v5 sed" "origin of line 1"
expect_eq "$(who 2)" "v1 sed" "origin of line 2"
expect_eq "$(who 3)" "v2 sed" "origin of line 3"
expect_eq "$(who 6)" "v3 sh" "origin of the inserted line"
expect_eq "$(who 9)" "v1 sed" "origin of line 9 after a deletion"
expect_eq "$(who 10)" "v5 sed" "origin of the last line"
expect_eq "$(sed 's/^[^|]*| //' /tmp/blame | tr '\n' ' ')" "$(tr '\n' ' ' </tmp/v5)" "content in blame"
tlfs blame -v 3 f | sed 's/^[^|]*| //' | cmp - /tmp/v3 || fail "blame of version 3"
grep -q " agent " /tmp/blame && fail "an agent column without change groups"
echo agent-line >/tmp/x && tlfs edit -a bot-7 f "$(tlfs log f | tail -1 | awk '{ print $2 }')" 1 1 /tmp/x >/dev/null ||
	fail "agent edit of f failed"
expect_eq "$(tlfs blame f | sed -n 1p | awk '{ print $9, $10 }')" "agent bot-7" "agent tag in blame"
expect_eq "$(tlfs blame f | sed -n 2p | grep -c ' agent ')" "0" "no agent tag on an ordinary save"

chmod 600 f && chmod 755 . || fail "chmod failed"
tlfs-test as 1000 tlfs diff f >/tmp/denied 2>&1 && fail "an unprivileged user read the diff"
tlfs-test as 1000 tlfs blame f >/tmp/denied 2>&1 && fail "an unprivileged user read the blame"
chmod 644 f && tlfs-test as 1000 tlfs blame f >/dev/null || fail "a user with read permission was refused"
seq 1 3000 >big && seq 1 3000 | sed 's/^1500$/middle/' >big && settle || fail "writing a 3000 line file"
tlfs blame big | sed 's/^[^|]*| //' | cmp - big || fail "blame of a file longer than one page of lines"

seq 1 5 >/tmp/g1 && sed 's/^3$/three/' /tmp/g1 >/tmp/g2 && cp /tmp/g1 g && cp /tmp/g2 g || fail "saving g"
diff -u /tmp/g1 /tmp/g2 | tail -n +3 >/tmp/want
tlfs diff g | tail -n +3 | cmp - /tmp/want || fail "diff right after a save, before the background conversion"
tlfs blame g | sed 's/^[^|]*| //' | cmp - /tmp/g2 || fail "blame right after a save"

lines_kib() { tlfs df . | awk '/lines/ { print $5 }'; }
settle
before=$(lines_kib)
mkdir once && for i in $(seq 1 50); do seq 1 200 | sed "s/^/file $i line /" >once/f$i || fail "writing once/f$i"; done
settle && sleep 3
expect_eq "$(lines_kib)" "$before" "line records of files saved once"
expect_eq "$(tlfs log once/f7 | grep -c ' lines$')" "0" "a file saved once is not converted in the background"
expect_eq "$(tlfs blame once/f7 | awk '{ print $1 }' | sort -u)" "v1" "blame of a file saved once"
tlfs blame once/f7 | sed 's/^[^|]*| //' | cmp - once/f7 || fail "content in the blame of a file saved once"
sed -i 's/^file 7 line 100$/changed/' once/f7 && settle || fail "second save of once/f7"
expect_eq "$(tlfs log once/f7 | grep -c ' lines$')" "2" "both versions converted after the second save"
expect_eq "$(tlfs diff once/f7 | grep -c '^[-+][^-+]')" "2" "diff after the second save"
expect_eq "$(tlfs blame once/f7 | sed -n 100p | awk '{ print $1 }')" "v2" "blame of the changed line"
awk 'NR % 5 == 0 { print "x" $0; next } { print }' big >/tmp/big3 && cat /tmp/big3 >big && settle ||
	fail "rewriting every fifth line"
from_v1=$(tlfs blame big | awk '{ split($0, p, "|"); split(p[1], w, " ") } w[1] == "v1" { c++ } END { print c }')
expect_eq "$from_v1" "2400" "untouched lines keep their origin after 600 scattered changes"
printf 'a\nb\n' >many && settle && v=1 && i=0 || fail "setup of many"
while [ $i -lt 1030 ]; do
	echo "a$i" >/tmp/x && v=$(tlfs edit many "$v" 1 1 /tmp/x | awk '$2 == "version" { print $3 }') || fail "edit $i"
	i=$((i + 1))
done
expect_eq "$(tlfs blame many | awk 'NR == 1 { print $1 }')" "v$v" "blame of a file with more than 1024 versions"
tlfs cat many >/dev/full 2>/dev/null && fail "writing to a full device reported success"
cd / && umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck at the end"; }
