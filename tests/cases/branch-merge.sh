. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
cd "$MNT" || fail "cd failed"
settle() { sleep 1; sync; }
check() { sync && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after $1"; }; }
merge() { tlfs worktree merge "$@" >/tmp/merge || fail "merge $* failed: $(cat /tmp/merge)"; head -1 /tmp/merge; }

mkdir -p s/d && echo a >s/a && echo keep >s/k && echo x >s/d/x && echo del >s/del && settle || fail "setup failed"
tlfs worktree add s wt >/dev/null || fail "adding the worktree failed"
echo a2 >wt/a && echo new >wt/new && mkdir wt/nd && echo y >wt/nd/y && rm wt/del || fail "changing wt failed"
mv wt/k wt/k2 && ln -s a wt/l && settle || fail "renaming in wt failed"

expect_eq "$(merge -n wt s)" "would merge: created 4 added 5 removed 2 updated 1 conflicts 0" "checking the merge"
expect_eq "$(cat s/a)" "a" "source unchanged by a check"
expect_eq "$(merge wt s)" "merged: created 4 added 5 removed 2 updated 1 conflicts 0" "merging the worktree"
expect_eq "$(cat s/a s/new s/nd/y s/k2 s/d/x | tr '\n' ' ')" "a2 new y keep x " "content after merging"
expect_eq "$(readlink s/l)" "a" "symbolic link after merging"
[ -e s/del ] || [ -e s/k ] && fail "removed names are still in the target"
expect_eq "$(stat -c %i s/new)" "$(stat -c %i wt/new)" "inode number of a merged file"
expect_eq "$(tlfs log s/a | wc -l)" "2" "versions of a merged file"
check "the first merge"

echo a3 >wt/a && settle || fail "second change failed"
expect_eq "$(merge wt s)" "merged: created 0 added 0 removed 0 updated 1 conflicts 0" "merging only new changes"
expect_eq "$(cat s/a)" "a3" "content after the second merge"

echo m >s/new && echo w >wt/new && settle || fail "changing both sides failed"
merge wt s >/dev/null
expect_eq "$(grep -c '^conflict ino .* content' /tmp/merge)" "1" "conflict when both sides changed a file"
expect_eq "$(cat s/new)" "m" "target keeps its content in a conflict"

echo p >s/p && settle || fail "changing the parent failed"
merge s wt >/dev/null
expect_eq "$(cat wt/p)" "p" "parent change merged into the worktree"
rm s/k2 && echo k3 >wt/k2 && settle || fail "delete against change setup failed"
merge wt s >/dev/null
grep -q "^conflict ino .* delete" /tmp/merge || fail "no conflict for a change to a deleted file"
[ -e s/k2 ] && fail "a file deleted in the target came back"
check "conflicts"

cd / && umount "$MNT" && mount -t tlfs "$DISK" "$MNT" || fail "remount failed"
expect_eq "$(cat "$MNT/s/a" "$MNT/s/nd/y" "$MNT/wt/p" | tr '\n' ' ')" "a3 y p " "content after remount"
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after remount"; }
