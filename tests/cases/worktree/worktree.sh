. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
cd "$MNT" || fail "cd failed"
check() { sync && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after $1"; }; }
branch_of() { awk '{ print $NF }' "$1"; }
name_of() { tlfs branch list . | awk -v id="$1" '$2 == id { print $3 }'; }

wt0=$(tlfs worktree list . | wc -l)
mkdir -p src/sub && echo a >src/a && echo s >src/sub/s && echo keep >src/k && settle || fail "setup of src failed"
tlfs worktree add src wt >/tmp/wt || fail "adding the worktree failed"
grep -q "^worktree .*/wt  branch [0-9]" /tmp/wt || fail "unexpected output: $(cat /tmp/wt)"
b1=$(branch_of /tmp/wt)
expect_eq "$(cat wt/a wt/sub/s wt/k | tr '\n' ' ')" "a s keep " "worktree content"
expect_eq "$(stat -c %i wt/a)" "$(stat -c %i src/a)" "inode number in the worktree"
[ "$(stat -c %d wt/a)" != "$(stat -c %d src/a)" ] || fail "the worktree shares the device number of its source"

echo b >wt/a && echo new >wt/new && rm wt/k || fail "changing files in the worktree failed"
mv wt/sub/s wt/sub/s2 && mkdir wt/d2 || fail "renaming in the worktree failed"
expect_eq "$(cat src/a src/k src/sub/s | tr '\n' ' ')" "a keep s " "source after changing the worktree"
[ -e src/new ] || [ -e src/d2 ] || [ -e src/sub/s2 ] && fail "worktree changes leaked into the source"
echo c >src/a2 && [ -e wt/a2 ] && fail "a source change leaked into the worktree"
ln src/a wt/x 2>/dev/null && fail "a hard link crossed the worktree boundary"
mv src/a2 wt/a2 && expect_eq "$(cat wt/a2)" "c" "file moved into the worktree" && [ ! -e src/a2 ] ||
	fail "moving a file into the worktree failed"
rmdir wt 2>/dev/null && fail "the worktree root was removed with rmdir"
mv wt wt-moved 2>/dev/null && fail "the worktree root was renamed"
check "changes in a worktree"

tlfs worktree add wt/sub wt/nest >/tmp/nest || fail "adding a nested worktree failed"
b2=$(branch_of /tmp/nest)
expect_eq "$(tlfs branch list . | awk -v id="$b2" '$2 == id { print $5 }')" "$b1" "parent of the nested branch"
echo n >wt/nest/n && [ -e wt/sub/n ] && fail "the nested worktree leaked into its source"
expect_eq "$(cat wt/nest/s2)" "s" "nested worktree content"
expect_eq "$(tlfs worktree list . | wc -l)" "$((wt0 + 2))" "worktrees listed"
tlfs branch delete "$(name_of "$b1")" . 2>/dev/null && fail "a branch used by a worktree was deleted"

cd / && umount "$MNT" && mount -t tlfs -o commit=600 "$DISK" "$MNT" && cd "$MNT" || fail "remount failed"
expect_eq "$(cat wt/a wt/nest/n src/a | tr '\n' ' ')" "b n a " "worktrees after remount"
check "nested worktrees"

mkdir priv && echo p >priv/p && chmod 700 priv && chmod 777 . || fail "setup of priv failed"
tlfs-test as 1000 tlfs worktree add priv pwt 2>/dev/null && fail "a user without read permission opened a worktree"
chmod 755 priv || fail "chmod of priv failed"
tlfs-test as 1000 tlfs worktree add priv pwt >/dev/null || fail "a user with read permission was refused"
expect_eq "$(stat -c %u pwt/p)" "0" "owner of a file in the worktree"
mkdir -p repo/.git || fail "mkdir of repo failed"
tlfs worktree add repo rwt >/dev/null 2>/tmp/err || fail "adding a worktree of a git repository failed"
grep -q "warning" /tmp/err || fail "no warning for a source with .git"

tlfs worktree remove wt/nest || fail "removing the nested worktree failed"
[ -e wt/nest ] && fail "the nested worktree is still there"
tlfs branch delete "$(name_of "$b2")" . || fail "deleting the branch of a removed worktree failed"
expect_eq "$(tlfs worktree list . | wc -l)" "$((wt0 + 3))" "worktrees after removing one"
check "removing a worktree"

tlfs-test as 1000 tlfs worktree add src uwt >/tmp/uwt || fail "a user could not add a worktree"
ub=$(branch_of /tmp/uwt)
exec 4<uwt/a
tlfs-test as 1000 tlfs worktree remove --delete-branch uwt 2>/dev/null && fail "a branch with an open file was deleted"
[ -e uwt ] && fail "the worktree was kept when its branch was busy"
[ -n "$(name_of "$ub")" ] || fail "the busy branch was deleted"
exec 4<&-
tlfs branch delete "$(name_of "$ub")" . || fail "deleting the kept branch failed"
tlfs-test as 1000 tlfs worktree add src uwt >/tmp/uwt || fail "a user could not add a second worktree"
ub=$(branch_of /tmp/uwt)
tlfs-test as 2000 tlfs worktree remove --delete-branch uwt 2>/dev/null &&
	fail "another user deleted the branch of a worktree"
[ -e uwt ] && [ -n "$(name_of "$ub")" ] || fail "the worktree or its branch went with another user's request"
tlfs-test as 1000 tlfs worktree remove --delete-branch uwt || fail "a user could not remove a worktree with its branch"
[ -e uwt ] && fail "the worktree removed with its branch is still there"
[ -z "$(name_of "$ub")" ] || fail "the branch of the removed worktree is still there"
check "removing a worktree with its branch"

used() { sync && df -k . | awk 'NR == 2 { print $3 }'; }
dd if=/dev/urandom of=src/big bs=1M count=4 2>/dev/null && cp src/big /tmp/big && settle ||
	fail "writing src/big failed"
tlfs worktree add src cwt >/dev/null || fail "adding the clone worktree failed"
before=$(used)
tlfs-test clone src/big cwt/copy || fail "cloning into the worktree failed"
[ $(($(used) - before)) -lt 1024 ] || fail "cloning into the worktree copied the blocks"
cmp src/big cwt/copy || fail "content of the clone in the worktree"
echo x | dd of=cwt/copy bs=1 seek=4096 conv=notrunc 2>/dev/null && sync || fail "rewriting the clone failed"
cmp src/big /tmp/big || fail "rewriting the clone in the worktree changed the source"
tlfs-test clone cwt/copy src/back || fail "cloning out of the worktree failed"
cmp src/back cwt/copy || fail "content of the clone out of the worktree"
tlfs worktree remove --delete-branch cwt || fail "removing the clone worktree failed"
cmp src/big /tmp/big || fail "the source changed after removing the clone worktree"
expect_eq "$(dd if=src/back bs=1 skip=4096 count=1 2>/dev/null)" "x" "the copy cloned back after removing the worktree"
check "cloning between a worktree and the main tree"
