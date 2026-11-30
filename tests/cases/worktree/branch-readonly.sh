. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
cd "$MNT" || fail "cd failed"
id_of() { tlfs branch list . | awk -v n="$1" '$3 == n { print $2 }'; }
mkdir src && seq 1 1000 >src/a && echo b >src/b && sync || fail "writing src failed"
tlfs branch create -r snap . >/dev/null || fail "creating a read-only branch failed"
tlfs branch list . | grep -q " snap .* readonly$" || fail "the frozen branch is not listed as read-only"
echo changed >src/a && rm src/b && sync || fail "changing src after freezing failed"

snap=$(id_of snap)
tlfs worktree add -b view -f "$snap" src view >/dev/null || fail "forking a worktree from the frozen branch failed"
seq 1 1000 | cmp - view/a || fail "the fork does not show the frozen content"
expect_eq "$(cat view/b)" "b" "a file removed after freezing, seen in the fork"
echo forked >view/a && sync || fail "writing in the fork of a frozen branch failed"
tlfs worktree add -f 999 src bad >/dev/null 2>&1 && fail "forking from a missing branch succeeded"
mkdir late && tlfs worktree add -f "$snap" late bad2 >/dev/null 2>&1 &&
	fail "forking a directory the branch lacks succeeded"

tlfs worktree add -b live src live >/dev/null || fail "adding a worktree failed"
exec 3<live/a
tlfs branch freeze live . 2>/dev/null && fail "freezing a branch with an open file succeeded"
exec 3<&-
cd / && umount "$MNT" && mount -t tlfs -o commit=600 "$DISK" "$MNT" && cd "$MNT" || fail "remount failed"
tlfs branch freeze live . || fail "freezing a branch nobody uses failed"
for op in "echo x >live/a" "touch live/new" "rm -f live/a" "mv live/a live/c" "chmod 600 live/a" \
	"truncate -s 0 live/a" \
	"mkdir live/d" "ln live/a live/l" "tlfs-test setxattr live/a user.k v"; do
	sh -c "$op" 2>/dev/null && fail "read-only branch allowed: $op"
done
expect_eq "$(cat live/a)" "changed" "content of the frozen worktree"
tlfs branch list . | grep -q " snap .* readonly$" || fail "read-only flag lost across a remount"
seq 1 1000 | cmp - view/a >/dev/null && fail "the fork lost its own write"
cd / && umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out ||
	{ cat /tmp/fsck.out; fail "fsck after read-only branches"; }
