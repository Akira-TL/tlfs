. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" && cd "$MNT" || fail "mount failed"
seq 1 300 | sed 's/^/c/' >c && cp c /tmp/c && printf 'r1\r\nr2\r\nr3\r\n' >r && settle || fail "setup failed"
last() { tlfs log "$1" | tail -1 | awk '{ print $2 }'; }
edit() {
	echo "$3" >/tmp/t && tlfs edit c "$1" "$2" 1 /tmp/t >/dev/null || fail "edit of line $2 on v$1 failed"
	sed -i "$2s/.*/$3/" /tmp/c
}
check() { cmp c /tmp/c || { diff c /tmp/c | head; fail "content $1"; }; }

n=$(tlfs log c | wc -l)
edit "$(last c)" 10 e1
prev=$(last c)
edit "$prev" 20 e2
edit "$prev" 30 e3
check "after edits on the cached current and previous versions"
expect_eq "$(tlfs log c | wc -l)" "$((n + 3))" "one version per edit"

echo c301 >>c && echo c301 >>/tmp/c && settle || fail "append failed"
edit "$(last c)" 40 e4
check "after an edit on a version written through write()"

tlfs gc -k 0 . >/dev/null && tlfs gc -a . >/dev/null || fail "collecting history failed"
edit "$(last c)" 50 e5
edit "$(last c)" 60 e6
check "after history was trimmed"

echo 2 >/proc/sys/vm/drop_caches
edit "$(last c)" 70 e7
check "after the inode was evicted"

echo x >e && seq 1 64 >s && settle && : >e && settle || fail "setup of the empty and 64-line files failed"
echo first >/tmp/t && tlfs edit e "$(last e)" 1 0 /tmp/t >/dev/null || fail "edit of an empty file failed"
expect_eq "$(cat e)" "first" "content after inserting into an empty file"
echo mid >/tmp/t && tlfs edit s "$(last s)" 32 1 /tmp/t >/dev/null || fail "edit of the 64-line file failed"
echo end >/tmp/t && tlfs edit s "$(last s)" 64 1 /tmp/t >/dev/null || fail "second edit of the 64-line file failed"
expect_eq "$(sed -n '32p;64p' s | tr '\n' ' ')$(wc -l <s)" "mid end 64" "64-line file after two edits"

echo x >/tmp/t && tlfs edit r "$(last r)" 2 1 /tmp/t >/dev/null || fail "edit of the CRLF file failed"
echo y >/tmp/t && tlfs edit r "$(last r)" 3 1 /tmp/t >/dev/null || fail "second edit of the CRLF file failed"
expect_eq "$(od -An -c r | tr -s ' ')" " r 1 \\r \\n x \\r \\n y \\r \\n" "CRLF content from the cached text"

cd / && umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after the edits"; }
