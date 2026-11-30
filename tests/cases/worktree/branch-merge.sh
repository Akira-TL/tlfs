. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
cd "$MNT" || fail "cd failed"
check() { sync && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after $1"; }; }
merge() { tlfs worktree merge "$@" >/tmp/merge || fail "merge $* failed: $(cat /tmp/merge)"; head -1 /tmp/merge; }

mkdir -p s/d && echo a >s/a && echo keep >s/k && echo x >s/d/x && echo del >s/del && settle || fail "setup failed"
tlfs worktree add s wt >/dev/null || fail "adding the worktree failed"
echo a2 >wt/a && echo new >wt/new && mkdir wt/nd && echo y >wt/nd/y && rm wt/del || fail "changing wt failed"
mv wt/k wt/k2 && ln -s a wt/l && settle || fail "renaming in wt failed"

got=$(merge -n wt s)
expect_eq "$got" "would merge: created 4 added 5 removed 2 updated 1 merged 0 conflicts 0" "checking the merge"
expect_eq "$(cat s/a)" "a" "source unchanged by a check"
expect_eq "$(merge wt s)" "merged: created 4 added 5 removed 2 updated 1 merged 0 conflicts 0" "merging the worktree"
expect_eq "$(cat s/a s/new s/nd/y s/k2 s/d/x | tr '\n' ' ')" "a2 new y keep x " "content after merging"
expect_eq "$(readlink s/l)" "a" "symbolic link after merging"
[ -e s/del ] || [ -e s/k ] && fail "removed names are still in the target"
expect_eq "$(stat -c %i s/new)" "$(stat -c %i wt/new)" "inode number of a merged file"
expect_eq "$(tlfs log s/a | wc -l)" "2" "versions of a merged file"
check "the first merge"

echo a3 >wt/a && settle || fail "second change failed"
got=$(merge wt s)
expect_eq "$got" "merged: created 0 added 0 removed 0 updated 1 merged 0 conflicts 0" "merging only new changes"
expect_eq "$(cat s/a)" "a3" "content after the second merge"

echo m >s/new && echo w >wt/new && settle && sleep 1 || fail "changing both sides failed"
merge wt s >/dev/null
expect_eq "$(grep -c '^conflict ino .* lines' /tmp/merge)" "1" "line conflict when both sides changed a line"
expect_eq "$(cat s/new)" "m" "target keeps its line in a conflict"
id=$(tlfs conflicts s/new | awk '/^conflict/ && $3 == "open" { print $2; exit }')
[ -n "$id" ] || fail "the line conflict of s/new is not listed as open"
tlfs resolve "$id" ours s/new || fail "resolving the line conflict with the worktree side failed"
expect_eq "$(cat s/new)" "w" "content after taking the worktree side of the conflict"
expect_eq "$(tlfs conflicts s/new | awk '/^conflict/ { print $3 }')" "resolved" "conflict resolved after merging"
seq 1 6 >s/t && settle && merge s wt >/dev/null && sleep 1 || fail "sharing s/t failed"
sed -i 's/^1$/one/' s/t && sed -i 's/^6$/six/' wt/t && settle && sleep 1 || fail "changing s/t and wt/t failed"
expect_eq "$(merge wt s)" "merged: created 0 added 0 removed 0 updated 0 merged 1 conflicts 0" "merging lines"
expect_eq "$(tr '\n' ' ' <s/t)" "one 2 3 4 5 six " "both line changes after merging"
echo bin >s/b && settle && merge s wt >/dev/null || fail "sharing s/b failed"
printf 'a\0b' >s/b && printf 'c\0d' >wt/b && settle || fail "changing binary files failed"
merge wt s >/dev/null
grep -q "^conflict ino .* content" /tmp/merge || fail "no content conflict for a binary file changed on both sides"
expect_eq "$(od -c s/b | head -1 | tr -s ' ')" "0000000 a \\0 b" "binary file keeps the target content"

echo p >s/p && settle || fail "changing the parent failed"
merge s wt >/dev/null
expect_eq "$(cat wt/p)" "p" "parent change merged into the worktree"
rm s/k2 && echo k3 >wt/k2 && settle || fail "delete against change setup failed"
merge wt s >/dev/null
grep -q "^conflict ino .* delete" /tmp/merge || fail "no conflict for a change to a deleted file"
[ -e s/k2 ] && fail "a file deleted in the target came back"
check "conflicts"

echo z >wt/a && echo zz >wt/new2 && chmod 777 s && settle || fail "setup for permissions failed"
tlfs-test as 1000 tlfs worktree merge wt s >/dev/null 2>&1 && fail "a merge into a file without write permission ran"
expect_eq "$(cat s/a)$([ -e s/new2 ] && echo leaked)" "a3" "target after a refused merge"
tlfs worktree add s wt2 >/dev/null && echo sib >wt2/sib && settle || fail "adding a sibling worktree failed"
merge wt2 wt >/dev/null
expect_eq "$(cat wt/sib)" "sib" "merging between sibling worktrees"
merge wt s >/dev/null
expect_eq "$(cat s/a s/new2 s/sib | tr '\n' ' ')" "z zz sib " "merging the worktree back after a sibling merge"
check "permissions and sibling merges"

cd / && umount "$MNT" && mount -t tlfs "$DISK" "$MNT" || fail "remount failed"
expect_eq "$(cat "$MNT/s/a" "$MNT/s/nd/y" "$MNT/wt/p" | tr '\n' ' ')" "z y p " "content after remount"
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after remount"; }
