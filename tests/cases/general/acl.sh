. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
cd "$MNT" || fail "cd failed"
check() { sync && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after $1"; }; }
as() { u=$1; shift; tlfs-test as "$u" "$@" >/dev/null 2>&1; }
mode() { stat -c %a "$1"; }

echo s >f && chmod 600 f || fail "setup failed"
tlfs acl set owner::rw everyone:: user:1001:r f || fail "setting an access control list failed"
as 1001 cat f || fail "a listed user cannot read"
as 1002 cat f && fail "an unlisted user can read"
as 1001 sh -c 'echo x >>f' && fail "a read-only user can write"
tlfs acl set owner::rw user:bob:r f 2>/dev/null && fail "a user name instead of a number was accepted"
expect_eq "$(tlfs acl get f | tr '\n' ' ')" "level 0 owner::rw everyone:: user:1001:r " "listing"
expect_eq "$(mode f)" "600" "mode shown from the list"
as 1001 tlfs acl set everyone::rw f && fail "a user without the admin right changed the list"
chmod 644 f && as 1002 cat f || fail "chmod did not reach the everyone entry"
expect_eq "$(tlfs acl get f | grep -c user:1001:r)$(mode f)" "1644" "named entry kept across chmod"
check "setting a list"

mkdir d && chmod 755 d && tlfs acl set owner::rwxl everyone::xl user:1001:rwxl+i d || fail "directory list failed"
as 1001 sh -c 'echo a >d/a' || fail "a listed user cannot create in the directory"
as 1002 sh -c 'echo b >d/b' && fail "an unlisted user created in the directory"
echo n >d/n || fail "root cannot create in the directory"
as 1001 sh -c 'echo more >>d/n' || fail "the inherited entry does not allow writing"
expect_eq "$(tlfs acl get d/n | grep -c 'user:1001:rwxl+i')" "1" "inherited entry"
mkdir d/sub && expect_eq "$(tlfs acl get d/sub | grep -c 'user:1001:rwxl+i')" "1" "inherited by a subdirectory"
echo plain >p && expect_eq "$(tlfs acl get p)" "no access control list" "a plain file has no list"
check "inheriting a list"

cd / && umount "$MNT" && mount -t tlfs -o commit=600 "$DISK" "$MNT" && cd "$MNT" || fail "remount failed"
as 1001 cat f || fail "the list did not survive a remount"
as 1001 sh -c 'echo again >>d/n' || fail "the inherited entry did not survive a remount"

mkdir -p src && echo w >src/w && tlfs worktree add src wt >/dev/null || fail "adding a worktree failed"
tlfs acl set owner::rw everyone:: user:1001:r wt/w && sync || fail "setting a list in the worktree failed"
expect_eq "$(tlfs acl get src/w)" "no access control list" "a worktree list leaked into the source"
tlfs worktree merge wt src >/dev/null || fail "merging the worktree failed"
expect_eq "$(tlfs acl get src/w | grep -c user:1001:r)$(mode src/w)" "1600" "list after merging"
tlfs worktree remove wt >/dev/null || fail "removing the worktree failed"
check "merging a list"

echo sys >sys && tlfs acl set -l 5 owner::rw everyone::r sys || fail "setting the system level failed"
sh -c 'echo x >>sys' 2>/dev/null && fail "root wrote a system object"
rm -f sys 2>/dev/null; [ -e sys ] || fail "root removed a system object"
chmod 666 sys 2>/dev/null && fail "root changed the mode of a system object"
tlfs acl drop sys 2>/dev/null && fail "root dropped the list of a system object"
expect_eq "$(cat sys)" "sys" "system object content"
chown 1000 p && tlfs-test as 1000 tlfs acl set -l 3 everyone::r p 2>/dev/null && fail "an ordinary user set a level"

tlfs acl drop f && as 1001 cat f && expect_eq "$(tlfs acl get f)" "no access control list" "drop" ||
	fail "dropping the list failed"
check "system level and drop"

echo c >c && chmod 600 c && tlfs acl set owner::rw everyone:: user:1001:r c && tlfs-test fsync c &&
	tlfs acl drop d/n && tlfs-test fsync d/n || fail "changing lists before the shutdown"
cd / && tlfs-test shutdown "$MNT" 2 && umount "$MNT" && mount -t tlfs -o commit=600 "$DISK" "$MNT" && cd "$MNT" ||
	fail "remount after the shutdown"
as 1001 cat c || fail "a list set before fsync was lost in the shutdown"
expect_eq "$(tlfs acl get d/n)" "no access control list" "a list dropped before fsync after the shutdown"
check "lists across a shutdown"
cd / && umount "$MNT" || fail "umount failed"
