. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
cd "$MNT" || fail "cd failed"
oldest() { tlfs log "$1" | awk 'NR == 1 { print $2 }'; }
rewrite() {
	i=0
	while [ $i -lt 20 ]; do
		dd if=/dev/urandom of="$1" bs=1M count=1 conv=notrunc 2>/dev/null || fail "rewrite $i of $1 failed"
		i=$((i + 1))
	done
	cp "$1" "$2" || fail "saving $1 failed"
}

mkdir s && dd if=/dev/urandom of=s/h bs=1M count=1 2>/dev/null && sync || fail "writing s/h failed"
tlfs worktree add s wt >/dev/null || fail "adding the worktree failed"
rewrite s/h /tmp/main && rewrite wt/h /tmp/branch
sync && sleep 2 && sync
cmp s/h /tmp/main || fail "latest content on the main branch"
cmp wt/h /tmp/branch || fail "latest content in the worktree"
tlfs cat s/h | cmp - /tmp/main || fail "latest version on the main branch"
tlfs cat wt/h | cmp - /tmp/branch || fail "latest version in the worktree"
[ "$(oldest s/h)" -gt 1 ] || fail "old versions on the main branch were not cleaned up"
[ "$(oldest wt/h)" -gt 1 ] || fail "old versions in the worktree were not cleaned up"
limit=$(tlfs df . | awk '/limit/ { print $8 }')
used=$(tlfs df . | awk '/limit/ { print $2 + $5 }')
[ "$used" -le "$limit" ] || fail "history $used KiB stays above the limit $limit KiB"
sync && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after cleanup in two branches"; }
usage() { sync && tlfs df "$MNT" | awk '/limit/ { print $2, $5 }'; }
remounted() { before=$(usage) && cd / && umount "$MNT" && mount -t tlfs "$DISK" "$MNT" || fail "remount failed"
	expect_eq "$(usage)" "$before" "history and line usage recounted from disk $1"; }
remounted "with two branches"
cmp "$MNT/wt/h" /tmp/branch && cmp "$MNT/s/h" /tmp/main || fail "content after remount"
tlfs worktree remove --delete-branch "$MNT/wt" >/dev/null || fail "deleting the branch"
remounted "after deleting a branch"
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after remount"; }
