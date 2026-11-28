. /lib.sh
DISK=/dev/vdb
fresh
names=/sys/fs/tlfs/$(basename "$DISK")/auto_names
saves() { tlfs log "$1" | wc -l; }
auto() { tlfs policy --auto "$MNT" | awk '{ print $2, $3 }' | tr '\n' ' '; }
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
mkdir -p "$MNT/p/target" "$MNT/p/q" || fail "mkdir failed"
expect_eq "$(tlfs policy "$MNT/p/target")" "full" "a listed name without the mount option"
umount "$MNT" && mount -t tlfs -o commit=600,autopolicy "$DISK" "$MNT" || fail "mounting with autopolicy failed"
expect_eq "$(tr '\n' ' ' <"$names")" "target node_modules __pycache__ build " "default name list"
mkdir "$MNT/p/node_modules" || fail "mkdir node_modules failed"
expect_eq "$(tlfs policy "$MNT/p/node_modules")" "no-history auto:name-list" "new directory with a listed name"
stat "$MNT/p/target" >/dev/null && sync || fail "looking up target failed"
expect_eq "$(tlfs policy "$MNT/p/target")" "no-history auto:name-list" "existing directory with a listed name"
echo a >"$MNT/p/node_modules/x" && echo b >"$MNT/p/node_modules/x" || fail "saving in node_modules failed"
expect_eq "$(saves "$MNT/p/node_modules/x")" "0" "versions inside an automatic directory"
expect_eq "$(auto)" "name-list /p/target name-list /p/node_modules " "automatic directories listed"

printf 'out\nbuild\n' >"$names" || fail "changing the name list failed"
expect_eq "$(tr '\n' ' ' <"$names")" "out build " "changed name list"
mkdir "$MNT/p/out" "$MNT/p/q/target" || fail "mkdir after changing the list failed"
expect_eq "$(tlfs policy "$MNT/p/out")" "no-history auto:name-list" "a name added to the list"
expect_eq "$(tlfs policy "$MNT/p/q/target")" "full" "a name removed from the list"
printf 'bad/name\n' >"$names" 2>/dev/null && fail "a name with a slash was accepted"
tlfs policy full "$MNT/p/out" || fail "setting full on out failed"
expect_eq "$(tlfs policy "$MNT/p/out")" "full set-here" "a person overrides an automatic choice"
expect_eq "$(auto)" "name-list /p/target name-list /p/node_modules " "list after a person changed out"

rm -r "$MNT/p/node_modules" || fail "removing node_modules failed"
expect_eq "$(auto)" "name-list /p/target " "list after removing an automatic directory"
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after automatic policies"; }
mount -t tlfs -o commit=600,autopolicy "$DISK" "$MNT" || fail "remount failed"
expect_eq "$(tr '\n' ' ' <"$names")" "out build " "name list after remount"
expect_eq "$(tlfs policy "$MNT/p/target")" "no-history auto:name-list" "automatic policy after remount"
rmdir "$MNT/p/out" && mkdir "$MNT/p/out" && tlfs policy inherit "$MNT/p/out" || fail "recreating out failed"
stat "$MNT/p/out" >/dev/null && sync
expect_eq "$(tlfs policy "$MNT/p/out")" "full" "a directory cleared by a person is not switched again"
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck at the end"; }
