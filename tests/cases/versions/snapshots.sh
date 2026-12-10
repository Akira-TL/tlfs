. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
cd "$MNT" || fail "cd failed"
check() { sync && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after $1"; }; }

mkdir d && echo a1 >d/a && echo b1 >d/b && echo c1 >d/c && settle || fail "setup of d failed"
tlfs ls d >/tmp/ls.before || fail "listing d failed"
expect_eq "$(tlfs snapshot create s1 d)" "snapshot 1" "creating a snapshot"
echo a2 >d/a && rm d/b && mv d/c d/c2 && echo n >d/new && settle || fail "changing d failed"
tlfs snapshot create s1 d >/dev/null 2>&1 && fail "a second snapshot with the same name was created"
tlfs snapshot create "$(printf '%065d' 0)" d >/dev/null 2>&1 && fail "a snapshot with a long name was created"
expect_eq "$(tlfs snapshot list . | awk '{ print $2 " " $3 }')" "1 s1" "snapshot list"

tlfs ls -s s1 d >/tmp/ls.snap || fail "listing d at the snapshot failed"
cmp /tmp/ls.before /tmp/ls.snap || fail "listing at the snapshot differs from the listing before it"
expect_eq "$(tlfs cat -s s1 d/a)" "a1" "changed file read at the snapshot"
expect_eq "$(tlfs cat -s s1 d/b)" "b1" "removed file read at the snapshot"
expect_eq "$(tlfs cat -s s1 d/c)" "c1" "renamed file read at the snapshot"
tlfs cat -s s1 d/new >/dev/null 2>&1 && fail "a file created after the snapshot was read at the snapshot"
mkdir -m 700 priv && echo secret >priv/f && mkdir -m 777 pub && settle || fail "setup of priv failed"
tlfs snapshot create s2 . >/dev/null || fail "creating s2 failed"
id=$(tlfs snapshot list . | awk '$3 == "s2" { print $2 }')
expect_eq "$(tlfs-test as 1000 tlfs-test read-at pub "$id" "$(stat -c %i priv/f)")" "No such file or directory" \
	"a file outside the directory read at a snapshot"
tlfs-test as 1000 tlfs snapshot delete s2 pub >/dev/null 2>&1 && fail "an ordinary user deleted another user's snapshot"
tlfs snapshot delete s2 . || fail "deleting s2 failed"
check "snapshot reads"

tlfs revert -s s1 d >/tmp/out || fail "reverting d to the snapshot failed"
got=$(ls d | tr '\n' ' ')$(cat d/a d/b d/c | tr -d '\n')
expect_eq "$got" "a b c a1b1c1" "directory after reverting to the snapshot"
echo a3 >d/a && settle && tlfs revert -s s1 d/a >/dev/null || fail "reverting d/a to the snapshot failed"
expect_eq "$(cat d/a)" "a1" "file after reverting to the snapshot"
tlfs snapshot delete s1 d || fail "deleting the snapshot failed"
expect_eq "$(tlfs snapshot list . | wc -l)" "0" "snapshot list after deleting"
tlfs snapshot delete s1 d >/dev/null 2>&1 && fail "deleting a missing snapshot succeeded"
check "snapshot revert and delete"
cd / && umount "$MNT" || fail "umount failed"

fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount for the history limit failed"
dd if=/dev/urandom of="$MNT/h" bs=1M count=1 2>/dev/null && cp "$MNT/h" /tmp/h1 && sync || fail "writing h failed"
tlfs snapshot create keep "$MNT" >/dev/null || fail "creating the snapshot keep failed"
i=0
while [ $i -lt 20 ]; do
	dd if=/dev/urandom of="$MNT/h" bs=1M count=1 conv=notrunc 2>/dev/null || fail "rewrite $i failed"
	i=$((i + 1))
done
sync && sleep 1 && sync
expect_eq "$(tlfs log "$MNT/h" | awk 'NR == 1 { print $2 }')" "1" "oldest version kept by the snapshot"
tlfs cat -s keep "$MNT/h" | cmp - /tmp/h1 || fail "content kept by the snapshot"
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck with a kept version"; }

mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "remount failed"
tlfs snapshot delete keep "$MNT" || fail "deleting the snapshot keep failed"
sync && sleep 1 && sync
first=$(tlfs log "$MNT/h" | awk 'NR == 1 { print $2 }')
[ "$first" -gt 1 ] || fail "versions kept only by the deleted snapshot were not cleaned up"
expect_eq "$(tlfs log "$MNT/h" | awk 'END { print $2 }')" "21" "latest version after cleanup"
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after cleanup"; }
