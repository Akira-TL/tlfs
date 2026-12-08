. /lib.sh
DISK=/dev/vdb
fresh
rewrite() { dd if=/dev/zero of="$1" bs=8 count=1 seek=$(($2 / 8)) conv=notrunc 2>/dev/null; }
output() { dd if=/dev/zero of="$1" bs=4k count=4 2>/dev/null && rewrite "$1" 100 && rewrite "$1" 200; }
policy() { tlfs policy "$MNT/$1"; }
settle() { sleep 3; sync; }
mount -t tlfs -o commit=600,autopolicy,inplace "$DISK" "$MNT" || fail "mount failed"
mkdir "$MNT/src" "$MNT/pinned" || fail "mkdir failed"
for i in $(seq 1 20); do echo "$i" >"$MNT/src/s$i.c"; done
tlfs policy full "$MNT/pinned" || fail "pinning failed"
sleep 11
mkdir "$MNT/out" && for i in 1 2 3; do output "$MNT/out/o$i"; done || fail "writing build output failed"
mkdir -p "$MNT/deep/a/b" "$MNT/deep/c" && for i in 1 2 3; do output "$MNT/deep/a/b/o$i"; done &&
	output "$MNT/deep/c/o1" || fail "writing nested build output failed"
output "$MNT/src/s1.o" && output "$MNT/pinned/p.o" && output "$MNT/root.o" || fail "writing objects failed"
mkdir "$MNT/clone" && for i in $(seq 1 30); do echo "$i" >"$MNT/clone/c$i.c"; done && output "$MNT/clone/c1.o" ||
	fail "writing the fresh clone failed"
dd if=/dev/zero of="$MNT/db" bs=4k count=16 2>/dev/null || fail "writing the database file failed"
for i in $(seq 1 8); do rewrite "$MNT/db" $((i * 512)) || fail "rewriting the database file failed"; done
settle
expect_eq "$(policy out)" "no-history auto:gate-dir" "fresh build output directory"
expect_eq "$(policy deep)" "no-history auto:gate-dir" "root of nested build output"
expect_eq "$(policy src)" "full" "source directory with an object written into it"
expect_eq "$(policy src/s1.o)" "no-history auto:gate-file" "object file in the source directory"
expect_eq "$(policy src/s2.c)" "full" "source file next to it"
expect_eq "$(policy clone)" "full" "freshly cloned directory built in place"
expect_eq "$(policy pinned)" "full set-here" "directory a person set"
expect_eq "$(policy pinned/p.o)" "full from /mnt/pinned" "object in a directory a person set"
expect_eq "$(policy root.o)" "no-history auto:gate-file" "object in the volume root"
expect_eq "$(policy .)" "full" "volume root"
expect_eq "$(policy db)" "no-history auto:gate-in-place in-place" "database file"
for i in $(seq 3 8); do rewrite "$MNT/out/o1" $((i * 512)) || fail "rewriting o1 failed"; done
settle
expect_eq "$(policy out/o1)" "no-history auto:gate-in-place in-place" "file rewritten 8 times in a switched directory"
expect_eq "$(policy out/o2 | cut -d' ' -f1)" "no-history" "file rewritten twice in a switched directory"
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after gate"; }
