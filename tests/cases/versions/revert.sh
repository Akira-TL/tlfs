. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
cd "$MNT" || fail "cd failed"
last() { tlfs log "$1" | tail -1 | awk '{ print $2 }'; }

echo a >t && echo b >t && echo c >t && settle || fail "saving t failed"
tlfs revert -v 1 t >/tmp/out || fail "reverting t to version 1 failed"
expect_eq "$(cat t)$(cat /tmp/out)" "aversion 4" "text file after reverting to version 1"
tlfs revert -v 3 t >/dev/null && expect_eq "$(cat t)" "c" "reverting the revert"
expect_eq "$(tlfs log t | wc -l)" "5" "versions after two reverts"

echo early >u && settle && sleep 1 && when=$(date +%s) && sleep 1 && echo late >u || fail "saving u failed"
tlfs revert -t "$when" u >/dev/null && expect_eq "$(cat u)" "early" "reverting to a point in time"

dd if=/dev/urandom of=/tmp/b1 bs=4k count=16 2>/dev/null && cp /tmp/b1 b || fail "writing b failed"
dd if=/dev/urandom of=b bs=4k count=2 seek=5 conv=notrunc 2>/dev/null && cp b /tmp/b2 || fail "changing b failed"
truncate -s 10000 b && sync || fail "truncating b failed"
tlfs revert -v 1 b >/dev/null && cmp b /tmp/b1 || fail "binary file after reverting to version 1"
tlfs revert -v 2 b >/dev/null && cmp b /tmp/b2 || fail "binary file after reverting to version 2"
tlfs revert -v 3 b >/dev/null || fail "reverting b to version 3 failed"
expect_eq "$(stat -c %s b)" "10000" "binary file after reverting to the truncated version"
check() { sync && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after $1"; }; }
check "file reverts"

seq 1 5 | sed 's/^/g/' >g1 && seq 1 5 | sed 's/^/h/' >g2 && settle || fail "setup of the group failed"
printf 'X\n' >/tmp/x && printf 'Y\n' >/tmp/y || fail "temp files failed"
grp=$(tlfs edit g1 1 2 1 /tmp/x g2 1 3 1 /tmp/y | awk '/^group/ { print $2 }')
printf 'g5 later\n' >/tmp/z && tlfs edit g1 2 5 1 /tmp/z >/dev/null || fail "a later edit failed"
chmod 666 g1 g2 && tlfs-test as 1000 tlfs revert -g "$grp" . >/dev/null 2>&1 && fail "another user reverted the group"
tlfs revert -g "$grp" . >/tmp/out || fail "reverting the group failed"
expect_eq "$(tr '\n' ' ' <g1)$(tr '\n' ' ' <g2)" "g1 g2 g3 g4 g5 later h1 h2 h3 h4 h5 " "group revert without conflicts"
expect_eq "$(grep -c '^conflict' /tmp/out)" "0" "no conflicts in the group revert"

seq 1 5 | sed 's/^/k/' >k && settle
grp=$(tlfs edit k 1 2 1 /tmp/x | awk '/^group/ { print $2 }')
printf 'Z\n' >/tmp/z2 && tlfs edit k 2 2 1 /tmp/z2 >/dev/null || fail "a conflicting later edit failed"
tlfs revert -g "$grp" . >/tmp/out || fail "reverting the group with a conflict failed"
expect_eq "$(sed -n 2p k)$(grep -c '^conflict' /tmp/out)" "Z1" "group revert with a conflict"
expect_eq "$(tlfs conflicts k | awk '/^conflict/ { print $3 }')" "open" "conflict of the group revert"
check "group reverts"

printf 'a\nX\nb\n' >rf && settle && printf 'a\nb\n' >rf && settle && echo q >/tmp/q || fail "setup of rf failed"
tlfs revert -v 1 rf >/dev/null || fail "reverting rf to version 1 failed"
tlfs edit rf 1 4 0 /tmp/q >/dev/null || fail "inserting after b on version 1 failed"
expect_eq "$(tr '\n' ' ' <rf)" "a X b q " "insert next to lines a revert brought back"
tlfs edit rf 1 2 1 - >/dev/null || fail "deleting X on version 1 failed"
expect_eq "$(tr '\n' ' ' <rf)" "a b q " "deletion of a line a revert brought back"
printf 'a\nX\nb\n' >gx && settle || fail "setup of gx failed"
grp=$(tlfs edit gx 1 2 1 - | awk '/^group/ { print $2 }')
tlfs revert -g "$grp" . >/dev/null || fail "reverting the group that deleted X failed"
expect_eq "$(tr '\n' ' ' <gx)" "a X b " "group revert brought X back"
tlfs edit gx 1 2 1 - >/dev/null || fail "deleting X on version 1 failed"
expect_eq "$(tr '\n' ' ' <gx)" "a b " "deletion of a line a group revert brought back"
printf 'a\nX\nb\n' >gy && settle || fail "setup of gy failed"
grp=$(tlfs edit gy 1 2 1 - | awk '/^group/ { print $2 }')
tlfs edit gy 2 3 0 /tmp/q >/dev/null || fail "a later insert into gy failed"
tlfs revert -g "$grp" . >/dev/null || fail "reverting the group on a stale base failed"
expect_eq "$(tr '\n' ' ' <gy)" "a X b q " "group revert merged with a later insert"
tlfs edit gy 1 2 1 - >/dev/null || fail "deleting X of gy on version 1 failed"
expect_eq "$(tr '\n' ' ' <gy)" "a b q " "deletion of a line a merged group revert brought back"
printf 'a\nX\nb\n' >gz && settle || fail "setup of gz failed"
grp=$(tlfs edit gz 1 2 1 /tmp/y | awk '/^group/ { print $2 }')
tlfs revert -g "$grp" . >/dev/null || fail "reverting the group that changed X failed"
expect_eq "$(tr '\n' ' ' <gz)" "a X b " "group revert changed X back"
tlfs edit gz 1 2 1 - >/dev/null || fail "deleting X of gz on version 1 failed"
expect_eq "$(tr '\n' ' ' <gz)" "a b " "deletion of a line a group revert changed back"

echo one >w && echo two >w && settle && tlfs revert -v 1 w >/dev/null || fail "revert before crash failed"
tlfs-test copy-direct "$DISK" /dev/vda || fail "copying the crash image failed"
cd / && umount "$MNT" || fail "umount failed"
mount -t tlfs /dev/vda "$MNT" || fail "mounting the crash image failed"
expect_eq "$(cat "$MNT/w")" "one" "revert after a crash right after it"
umount "$MNT" && fsck.tlfs /dev/vda >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck of the crash image"; }

mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "remount for directory revert failed"
cd "$MNT" && mkdir d || fail "mkdir d failed"
echo a1 >d/a && echo b1 >d/b && echo c1 >d/c && settle && sleep 1 || fail "setup of d failed"
before=$(date +%s)
sleep 2
echo a2 >d/a && rm d/b && mv d/c d/c2 && echo n >d/new && settle && sleep 1 || fail "changing d failed"
after=$(date +%s)
sleep 2
tlfs revert -t "$before" d >/tmp/out || fail "reverting d to a point in time failed"
expect_eq "$(cat /tmp/out)" "restored 2 removed 2 reverted 1 skipped 0" "directory revert counts"
expect_eq "$(ls d | tr '\n' ' ')" "a b c " "names after the directory revert"
expect_eq "$(cat d/a d/b d/c | tr '\n' ' ')" "a1 b1 c1 " "contents after the directory revert"
tlfs revert -t "$after" d >/dev/null || fail "reverting the directory revert failed"
expect_eq "$(ls d | tr '\n' ' ')" "a c2 new " "names after reverting the directory revert"
expect_eq "$(cat d/a d/c2 d/new | tr '\n' ' ')" "a2 c1 n " "contents after reverting the directory revert"
mkdir e && echo x >e/f && settle && sleep 1 || fail "setup of e failed"
before=$(date +%s)
sleep 2
mv e/f e/f2 && echo y >e/f && mkdir e/s && settle && sleep 1 || fail "changing e failed"
tlfs revert -t "$before" e >/tmp/out || fail "reverting a renamed file and a new directory in e failed"
expect_eq "$(ls e | tr '\n' ' ')" "f " "names after reverting a renamed file and a new directory"
mkdir g && echo a1 >g/ap && settle && sleep 1 || fail "setup of g failed"
before=$(date +%s)
sleep 2
echo a2 >g/ap && settle && tlfs-test flags g/ap 0x20 || fail "changing g failed"
tlfs revert -t "$before" g >/tmp/out || fail "reverting g failed"
expect_eq "$(cat /tmp/out)" "restored 0 removed 0 reverted 0 skipped 1" "directory revert skips an append-only file"
expect_eq "$(cat g/ap)" "a2" "append-only file after the directory revert"
tlfs-test flags g/ap 0 || fail "clearing append-only failed"
mkdir -m 1777 s && echo mine >s/other && chown 2000 s/other && settle && sleep 1 || fail "setup of s failed"
before=$(date +%s)
sleep 2
echo changed >s/other && echo late >s/late && chown 2000 s/late && echo own >s/w && chown 1000 s/w && settle &&
	sleep 1 || fail "changing s failed"
tlfs-test as 1000 tlfs revert -t "$before" s >/tmp/out || fail "reverting s as an ordinary user failed"
expect_eq "$(cat /tmp/out)" "restored 0 removed 1 reverted 0 skipped 2" "directory revert in a sticky directory"
expect_eq "$(ls s | tr '\n' ' ')" "late other " "names after reverting a sticky directory as an ordinary user"
expect_eq "$(cat s/other)" "changed" "a file the user cannot write is not reverted"
cd / && umount "$MNT" || fail "umount after directory revert failed"
fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after directory reverts"; }
