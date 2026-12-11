. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
cd "$MNT" || fail "cd failed"
put() { printf '%s\n' "$@" >/tmp/t; }
mk() { seq 1 6 | sed 's/^/x/' >"$1" && sleep 1; }
theirs() { put "$4"; [ "$4" = "-" ] && t=- || t=/tmp/t; tlfs edit "$1" 1 "$2" "$3" $t >/dev/null || fail "theirs $1"; }
ours() { put "$4"; [ "$4" = "-" ] && t=- || t=/tmp/t; tlfs edit "$1" 1 "$2" "$3" $t >/tmp/out || fail "ours $1"; }
now() { tr '\n' ' ' <"$1"; }
nconf() { grep -c ' conflict ' /tmp/out; }
last() { tlfs log "$1" | tail -1 | awk '{ print $2 }'; }
state() { tlfs conflicts "$1" | awk '/^conflict/ { print $3 }'; }

mk c1 && theirs c1 2 1 T2 && ours c1 2 1 O2
expect_eq "$(now c1)" "x1 T2 x3 x4 x5 x6 " "case 1 content" && expect_eq "$(nconf)" "1" "case 1 conflicts"
id1=$(awk '/ conflict / { print $3 }' /tmp/out)
mk c2 && theirs c2 2 1 S2 && ours c2 2 1 S2
expect_eq "$(now c2)" "x1 S2 x3 x4 x5 x6 " "case 2 content" && expect_eq "$(nconf)" "0" "case 2 conflicts"
mk c3 && theirs c3 2 1 - && ours c3 2 1 O2
expect_eq "$(now c3)" "x1 x3 x4 x5 x6 " "case 3 content" && expect_eq "$(nconf)" "1" "case 3 conflicts"
mk c3b && theirs c3b 2 1 T2 && ours c3b 2 1 -
expect_eq "$(now c3b)" "x1 T2 x3 x4 x5 x6 " "case 3 reversed content" && expect_eq "$(nconf)" "1" "case 3 reversed"
mk c4 && theirs c4 2 1 - && ours c4 2 1 -
expect_eq "$(now c4)" "x1 x3 x4 x5 x6 " "case 4 content" && expect_eq "$(nconf)" "0" "case 4 conflicts"
mk c5 && theirs c5 3 0 T && ours c5 3 0 O
expect_eq "$(now c5)" "x1 x2 T O x3 x4 x5 x6 " "case 5 content"
expect_eq "$(tlfs conflicts c5 | awk '/^conflict/ { print $3, $4 }')" "resolved same-place-insert" "case 5 hint"
mk c6 && theirs c6 3 0 S && ours c6 3 0 S
expect_eq "$(now c6)" "x1 x2 S x3 x4 x5 x6 " "case 6 content" && expect_eq "$(nconf)" "0" "case 6 conflicts"
mk c7 && theirs c7 2 1 - && ours c7 3 0 O
expect_eq "$(now c7)" "x1 x3 x4 x5 x6 " "case 7 content" && expect_eq "$(nconf)" "1" "case 7 conflicts"
mk c7b && theirs c7b 3 1 - && ours c7b 3 0 O
expect_eq "$(now c7b)" "x1 x2 x4 x5 x6 " "case 7 below content" && expect_eq "$(nconf)" "1" "case 7 below conflicts"
mk c8 && theirs c8 3 1 T3 && ours c8 3 0 O
expect_eq "$(now c8)" "x1 x2 O T3 x4 x5 x6 " "case 8 content" && expect_eq "$(nconf)" "0" "case 8 conflicts"
mk c9 && theirs c9 3 1 T3 && ours c9 2 3 R
expect_eq "$(now c9)" "x1 x2 T3 x4 x5 x6 " "case 9 content" && expect_eq "$(nconf)" "1" "case 9 conflicts"
mk c10 && theirs c10 2 1 T2 && ours c10 5 1 O5
expect_eq "$(now c10)" "x1 T2 x3 x4 O5 x6 " "case 10 content" && expect_eq "$(nconf)" "0" "case 10 conflicts"
mk c11 && theirs c11 4 0 T && ours c11 2 3 -
expect_eq "$(now c11)" "x1 x2 x3 T x4 x5 x6 " "case 11 content" && expect_eq "$(nconf)" "1" "case 11 conflicts"
mk c11b && theirs c11b 2 3 - && ours c11b 4 0 O
expect_eq "$(now c11b)" "x1 x5 x6 " "case 11 reversed content" && expect_eq "$(nconf)" "1" "case 11 reversed"
mk c11c && theirs c11c 5 0 T && ours c11c 2 3 -
expect_eq "$(now c11c)" "x1 x2 x3 x4 T x5 x6 " "case 11 after the block" && expect_eq "$(nconf)" "1" "case 11 after"

mk g1 && mk g2 && theirs g1 2 1 T2 && theirs g2 2 1 T2
put O2 && tlfs edit g1 1 2 1 /tmp/t g2 1 4 1 /tmp/t >/tmp/out || fail "group with a conflict failed"
expect_eq "$(now g1)$(now g2)" "x1 T2 x3 x4 x5 x6 x1 T2 x3 O2 x5 x6 " "group with a conflict in one file"
expect_eq "$(grep -c 'g1 conflict' /tmp/out)$(grep -c 'g2 conflict' /tmp/out)" "10" "conflicts of the group"

expect_eq "$(tlfs conflicts c1 | awk '/^conflict/ { print $3 }')" "open" "conflict listed as open"
tlfs conflicts c1 | grep -q '| O2' || fail "unwritten content not listed"
put fixed && tlfs edit c1 3 2 1 /tmp/t >/dev/null || fail "saving over the conflict failed"
expect_eq "$(tlfs conflicts c1 | awk '/^conflict/ { print $3 }')" "resolved" "conflict resolved by a later save"
id9=$(tlfs conflicts c9 | awk '/^conflict/ { print $2 }')
tlfs resolve "$id9" ours c9 || fail "resolving with ours failed"
expect_eq "$(now c9)" "x1 R x5 x6 " "content after choosing ours"
expect_eq "$(tlfs conflicts c9 | awk '/^conflict/ { print $3 }')" "resolved" "conflict resolved by choosing ours"
id3=$(tlfs conflicts c3 | awk '/^conflict/ { print $2 }')
tlfs resolve "$id3" theirs c3 && expect_eq "$(now c3)" "x1 x3 x4 x5 x6 " "content after choosing theirs"
expect_eq "$(tlfs conflicts c3 | awk '/^conflict/ { print $3 }')" "resolved" "conflict resolved by choosing theirs"

mk r1 && theirs r1 2 1 T2 && ours r1 2 1 O2 && put Z && tlfs edit r1 2 2 1 /tmp/t >/dev/null || fail "stale save"
expect_eq "$(now r1)$(state r1)" "x1 Z x3 x4 x5 x6 open" "a save not knowing the conflict leaves it open"
put F && tlfs edit r1 "$(last r1)" 2 1 /tmp/t >/dev/null && expect_eq "$(state r1)" "resolved" "a save knowing it"
mk r3 && theirs r3 2 1 - && ours r3 2 1 O2 && put L && tlfs edit r3 "$(last r3)" 4 1 /tmp/t >/dev/null
expect_eq "$(state r3)" "open" "a save elsewhere leaves a conflict over a deleted area open"
put O2b && tlfs edit r3 "$(last r3)" 2 0 /tmp/t >/dev/null || fail "filling the gap failed"
expect_eq "$(now r3)$(state r3)" "x1 O2b x3 x4 L x6 resolved" "filling the gap of a deleted area resolves it"
mk r4 && theirs r4 2 1 T2 && ours r4 2 1 O2 && put F
grp=$(tlfs edit r4 "$(last r4)" 2 1 /tmp/t | awk '/^group/ { print $2 }') && tlfs revert -g "$grp" . >/dev/null
expect_eq "$(now r4)$(state r4)" "x1 T2 x3 x4 x5 x6 open" "reverting the resolving group reopens the conflict"
put L && tlfs edit r4 "$(last r4)" 5 1 /tmp/t >/dev/null && expect_eq "$(state r4)" "open" "reopened stays open"
mk r5 && theirs r5 2 1 T2 && ours r5 2 1 O2 && put F && tlfs edit r5 3 2 1 /tmp/t >/dev/null
tlfs revert -v 3 r5 >/dev/null && expect_eq "$(now r5)$(state r5)" "x1 T2 x3 x4 x5 x6 open" "file revert reopens"
sed -i 's/x5/y5/' r5 && settle && put L && tlfs edit r5 "$(last r5)" 6 1 /tmp/t >/dev/null
expect_eq "$(now r5)$(state r5)" "x1 T2 x3 x4 y5 L open" "later saves keep it open"
put L && tlfs edit c3 "$(last c3)" 4 1 /tmp/t >/dev/null && tlfs revert -v 3 c3 >/dev/null
expect_eq "$(state c3)" "resolved" "a conflict resolved by choosing theirs stays resolved after a revert"

mk big && theirs big 2 1 T2 || fail "setup of big"
awk 'BEGIN { for (i = 0; i < 50; i++) { for (j = 0; j < 4000; j++) printf "o"; print "" } }' >/tmp/big
i=0
while [ $i -lt 24 ]; do tlfs edit big 1 2 1 /tmp/big >/dev/null || fail "big conflict $i"; i=$((i + 1)); done
expect_eq "$(tlfs conflicts big | grep -c '^conflict')" "24" "conflicts whose text fills more than one page"

seq 1 8 | sed 's/^/s/' >s && sleep 1
for p in 1 2 3 4; do
	(i=1; while [ $i -le 20 ]; do
		b=$(tlfs log s | tail -1 | awk '{ print $2 }')
		echo "p$p:$i" >/tmp/w$p
		tlfs edit s "$b" $((p * 2)) 1 /tmp/w$p >/tmp/o$p || exit 1
		grep -q ' conflict ' /tmp/o$p && exit 2
		i=$((i + 1))
	done) &
done
wait || fail "a concurrent editor failed"
expect_eq "$(sed -n '2p;4p;6p;8p' s | tr '\n' ' ')" "p1:20 p2:20 p3:20 p4:20 " "no lost edits under concurrency"
expect_eq "$(tlfs log s | wc -l)" "81" "one version per concurrent edit"
dmesg | grep -q "possible recursive\|possible circular\|BUG:" && fail "lockdep or kernel warning"
cd / && umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck at the end"; }
