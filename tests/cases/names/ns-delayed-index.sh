. /lib.sh
names() { ls "$1" | sort | tr '\n' ' '; }
list() { awk -v a="$1" -v b="$2" -v s="$3" 'BEGIN { for (i = a; i <= b; i += s) printf "f%04d\n", i }'; }
expected() { list "$@" | sort | tr '\n' ' '; }

fresh
mount -t tlfs -o commit=60 "$DISK" "$MNT" || fail "mount failed"
mkdir "$MNT/d" "$MNT/e" || fail "mkdir failed"
for n in $(list 1 500 1); do : >"$MNT/d/$n"; done
expect_eq "$(ls "$MNT/d" | wc -l)" "500" "entries listed before any commit"
expect_eq "$(names "$MNT/d")" "$(expected 1 500 1)" "names listed before any commit"
for n in $(list 2 500 2); do rm "$MNT/d/$n"; done
expect_eq "$(names "$MNT/d")" "$(expected 1 500 2)" "names after removing every other file"
: >"$MNT/d/brief" && rm "$MNT/d/brief" || fail "create then remove failed"
ls "$MNT/d" | grep -qx brief && fail "a file created and removed in the same transaction is still listed"
mv "$MNT/d/f0001" "$MNT/e/moved" || fail "rename across directories failed"
expect_eq "$(names "$MNT/e")" "moved " "the target directory after a rename"
ls "$MNT/d" | grep -qx f0001 && fail "the renamed file is still listed in the source directory"
before=$(names "$MNT/d")
umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" >/tmp/fsck.out || { head /tmp/fsck.out; fail "fsck failed"; }
mount -t tlfs "$DISK" "$MNT" || fail "remount failed"
expect_eq "$(names "$MNT/d")" "$before" "entries after remount"
expect_eq "$(names "$MNT/e")" "moved " "the target directory after remount"
umount "$MNT"
