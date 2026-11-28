. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
cd "$MNT" || fail "cd failed"
check() { sync && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after $1"; }; }
get() { tlfs-test getxattr "$1" "$2" 2>/dev/null; }

echo a >f && mkdir d && ln -s f l || fail "setup failed"
tlfs-test setxattr f user.a hello && tlfs-test setxattr f user.big size=65536 || fail "setting xattrs on f failed"
tlfs-test setxattr d user.x 1 && tlfs-test setxattr l trusted.t v || fail "setting xattrs on d and l failed"
expect_eq "$(get f user.a)" "hello" "small value"
expect_eq "$(get f user.big | wc -c)" "65536" "64 KiB value"
expect_eq "$(tlfs-test listxattr f | sort | tr '\n' ' ')" "user.a user.big " "listing"
expect_eq "$(get d user.x)$(get l trusted.t)" "1v" "directory and symbolic link"
tlfs-test setxattr f user.big size=65537 >/dev/null 2>&1 && tlfs-test getxattr f user.big | wc -c | grep -q 65537 &&
	fail "a value above 64 KiB was stored"
tlfs-test setxattr f user.a world && expect_eq "$(get f user.a)" "world" "replaced value"
tlfs-test rmxattr f user.a && get f user.a && fail "a removed xattr is still readable"
tlfs-test as 1000 tlfs-test setxattr f trusted.u v >/dev/null 2>&1 && fail "an ordinary user set a trusted xattr"
check "setting xattrs"

cd / && umount "$MNT" && mount -t tlfs -o commit=600 "$DISK" "$MNT" && cd "$MNT" || fail "remount failed"
expect_eq "$(get f user.big | wc -c)$(get d user.x)" "655361" "values after remount"
tlfs-test setxattr f user.c v && tlfs-test fsync f || fail "setting and syncing f failed"
tlfs-test copy-direct "$DISK" /dev/vda || fail "copying the crash image failed"
mkdir -p src && echo s >src/s && tlfs worktree add src wt >/dev/null || fail "adding a worktree failed"
tlfs-test setxattr wt/s user.w branch && sync || fail "setting an xattr in the worktree failed"
get src/s user.w && fail "a worktree xattr leaked into the source"
tlfs worktree merge wt src >/dev/null || fail "merging the worktree failed"
expect_eq "$(get src/s user.w)" "branch" "xattr after merging"
check "xattrs in a worktree"
cd / && umount "$MNT" || fail "umount failed"
mount -t tlfs /dev/vda "$MNT" || fail "mounting the crash image failed"
expect_eq "$(get "$MNT/f" user.c)" "v" "xattr after fsync and a crash"
umount "$MNT" && fsck.tlfs /dev/vda >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck of the crash image"; }
