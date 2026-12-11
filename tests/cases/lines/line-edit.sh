. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
cd "$MNT" || fail "cd failed"
seq 1 20 | sed 's/^/a/' >a && seq 1 10 | sed 's/^/b/' >b && printf 'x\0y\n' >c || fail "setup failed"
settle
printf 'new 2\n' >/tmp/n2 && printf 'ins 1\nins 2\n' >/tmp/ins || fail "temp files failed"
tlfs edit a 1 2 1 /tmp/n2 a 1 10 0 /tmp/ins a 1 15 2 - >/tmp/out || fail "single-file edit failed"
seq 1 20 | sed 's/^/a/' | awk 'NR == 2 { print "new 2"; next } NR == 10 { print "ins 1"; print "ins 2" }
	NR == 15 || NR == 16 { next } { print }' >/tmp/a2
cmp a /tmp/a2 || { cat a; fail "content after a single-file edit"; }
expect_eq "$(head -1 /tmp/out)" "group 1" "first group"
expect_eq "$(tlfs log a | awk 'END { print $2, $14, $15, $NF }')" "2 group 1 lines" "new version of a"
seq 1 20 | sed 's/^/a/' >/tmp/a1 && tlfs cat -v 1 a | cmp - /tmp/a1 || fail "old version of a"
expect_eq "$(tlfs blame a | sed -n 2p | awk '{ print $1 }')" "v2" "blame of the edited line"
expect_eq "$(tlfs blame a | sed -n 3p | awk '{ print $1 }')" "v1" "blame of an untouched line"

printf 'x 1\n' >/tmp/x && printf 'y 5\n' >/tmp/y || fail "temp files failed"
tlfs edit -a agent-7 a 2 1 1 /tmp/x b 1 5 1 /tmp/y >/tmp/out || fail "multi-file edit failed"
expect_eq "$(head -1 a)$(sed -n 5p b)" "x 1y 5" "content after a multi-file edit"
expect_eq "$(tlfs group 2 . | head -1 | awk '{ print $1, $2, $NF }')" "group 2 agent-7" "group record"
expect_eq "$(tlfs group 2 . | tail -n +2 | awk '{ print $2 "@" $4 }' | sort | tr '\n' ' ')" \
	"$(stat -c %i a)@3 $(stat -c %i b)@2 " "files and versions in the group"

err() { tlfs edit "$@" 2>&1 >/dev/null | sed 's/^tlfs: edit: //'; }
expect_eq "$(err a 9 1 1 /tmp/x)" "Stale file handle" "edit on a base newer than the current version"
expect_eq "$(err c 1 1 1 /tmp/x)" "Invalid or incomplete multibyte or wide character" "edit of a binary file"
expect_eq "$(err a 3 30 1 /tmp/x)" "Numerical result out of range" "line out of range"
awk 'BEGIN { for (i = 0; i < 5000; i++) printf "z"; print "" }' >/tmp/long
expect_eq "$(err a 3 1 1 /tmp/long)" "Argument list too long" "line too long"
expect_eq "$(err a 3 5 2 /tmp/x a 3 6 1 /tmp/x)" "Invalid argument" "overlapping ranges"
expect_eq "$(err b 2 1 1 /tmp/x a 9 1 1 /tmp/x)" "Stale file handle" "one bad base in a group"
expect_eq "$(tlfs log b | wc -l)" "2" "no new version after a failed group"
expect_eq "$(head -1 b)" "b1" "content after a failed group"
n=$(tlfs log a | wc -l)
tlfs edit a 3 x1 1 /tmp/x 2>/dev/null && fail "a line number that is not a number was accepted"
tlfs edit a 3 0 1 /tmp/x 2>/dev/null && fail "line 0 was accepted"
expect_eq "$(tlfs log a | wc -l)" "$n" "no version after rejected line numbers"
timeout 10 tlfs edit a 3 1 1 / 2>/dev/null
expect_eq "$?" "1" "new lines read from a directory"
expect_eq "$(tlfs-test bad-edit a 1)" "Invalid argument" "line count that does not match the text, on a stale base"

seq 1 100 | sed 's/^/l/' >big && settle || fail "setup of big failed"
{ echo new; seq 1 100 | sed 's/^/l/'; } >/tmp/p && echo q >/tmp/q || fail "temp files for big failed"
tlfs edit big 1 1 100 /tmp/p >/dev/null || fail "replacing all of big failed"
tlfs edit big 1 51 0 /tmp/q >/dev/null || fail "inserting into big on the old base failed"
expect_eq "$(grep -x -e l50 -e q -e l51 big | tr '\n' ' ')" "l50 q l51 " "insert after a line a large replacement kept"
seq 1 60 | sed 's/^/s/' >s && settle && seq 1 60 | sed 's/^/s/; s/^s5$/s5x/' >s && settle || fail "setup of s failed"
awk 'BEGIN { for (i = 0; i < 5000; i++) printf "w"; print "" }' >>s && settle || fail "a long line in s failed"
seq 1 60 | sed 's/^/s/; s/^s5$/s5y/' >s && settle || fail "s back to short lines failed"
tlfs edit s 2 10 1 - s 2 51 0 /tmp/q >/dev/null || fail "editing s on a base before the long line failed"
expect_eq "$(grep -c -x s10 s)$(grep -x -A1 s50 s | tail -1)" "0q" "edit across a version without line records"

mkdir g && i=0 || fail "mkdir g failed"
while [ $i -lt 33 ]; do seq 1 5 >g/f$i && i=$((i + 1)) || fail "writing g/f$i failed"; done
settle && expect_eq "$(tlfs-test wide-edit g 33)" "Invalid argument" "a group of 33 files"
echo ok >g/probe && rm g/probe || fail "the volume is not writable after a group of 33 files"
expect_eq "$(tlfs-test wide-edit g 32)$(cat g/f* | grep -c -x X)" "ok32" "a group of 32 files"
dmesg | grep -q "possible recursive\|possible circular\|BUG:\|WARNING:" &&
	fail "lockdep warning for a group of 32 files"

last() { tlfs log "$1" | tail -1 | awk '{ print $2 }'; }
tr=/sys/kernel/tracing
[ -d $tr/events ] || mount -t tracefs none $tr || fail "mounting tracefs failed"
seq 1 5 >c && i=0 || fail "writing c failed"
while [ $i -lt 16 ]; do seq 1 5 >e$i && i=$((i + 1)) || fail "writing e$i failed"; done
settle && echo 1 >$tr/events/tlfs/tlfs_commit/enable && : >$tr/trace || fail "enabling tlfs_commit failed"
i=0
while [ $i -lt 20 ]; do echo "c$i" >/tmp/c && tlfs edit c "$(last c)" 1 1 /tmp/c >/dev/null && i=$((i + 1)) ||
	fail "edit $i of c failed"; done
expect_eq "$(grep -c tlfs_commit: $tr/trace)" "0" "commits during a burst of line edits"
expect_eq "$(stat -c %b c)$(head -1 c)" "0c19" "a small edited file stored inline"
: >$tr/trace && i=0
while [ $i -lt 16 ]; do tlfs edit -s e$i "$(last e$i)" 1 1 /tmp/c >/dev/null & i=$((i + 1)); done
wait
n=$(grep -c tlfs_commit: $tr/trace)
[ "$n" -ge 1 ] && [ "$n" -lt 16 ] || fail "16 synchronous edits made $n commits"
echo 0 >$tr/events/tlfs/tlfs_commit/enable

before="$(head -1 a)$(head -1 b)"
tlfs edit a 3 1 1 /tmp/y b 2 1 1 /tmp/x >/dev/null || fail "edit before crash failed"
after="$(head -1 a)$(head -1 b)"
tlfs-test copy-direct "$DISK" /dev/vda || fail "copying the crash image failed"
cd / && umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck at the end"; }
mount -t tlfs /dev/vda "$MNT" || fail "mounting the crash image failed"
got="$(head -1 "$MNT/a")$(head -1 "$MNT/b")"
[ "$got" = "$before" ] || [ "$got" = "$after" ] || fail "a group half applied after a crash: $got"
umount "$MNT" && fsck.tlfs /dev/vda >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck of the crash image"; }
mount -t tlfs -o commit=600 "$DISK" "$MNT" && cd "$MNT" && echo z >/tmp/z || fail "remount failed"
tlfs edit -s a "$(last a)" 1 1 /tmp/z b "$(last b)" 1 1 /tmp/z >/dev/null || fail "durable edit failed"
tlfs-test copy-direct "$DISK" /dev/vda || fail "copying the second crash image failed"
cd / && umount "$MNT" && mount -t tlfs /dev/vda "$MNT" || fail "mounting the second crash image failed"
expect_eq "$(head -1 "$MNT/a")$(head -1 "$MNT/b")" "zz" "a group after tlfs edit -s and a crash"
umount "$MNT" && fsck.tlfs /dev/vda >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck of the second crash image"; }
