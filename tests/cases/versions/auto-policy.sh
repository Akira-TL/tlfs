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

DISK=/dev/vda
fresh
mount -t tlfs -o commit=600,autopolicy "$DISK" "$MNT" || fail "mounting the large disk failed"
mkdir "$MNT/scratch" "$MNT/docs" || fail "mkdir failed"
i=0
while [ $i -lt 300 ]; do
	echo "$i" >"$MNT/scratch/t$i" && rm "$MNT/scratch/t$i" || fail "creating and removing t$i failed"
	echo "note $i" >"$MNT/docs/n$i" || fail "writing n$i failed"
	i=$((i + 1))
done
sync
expect_eq "$(tlfs policy "$MNT/scratch")" "no-history auto:short-lived" "a directory of short-lived small files"
expect_eq "$(tlfs policy "$MNT/docs")" "full" "a directory of kept documents"
dd if=/dev/urandom of="$MNT/docs/disk.img" bs=1M count=64 2>/dev/null || fail "writing disk.img failed"
yes "a line of text" | head -c 67108864 >"$MNT/docs/log.txt" || fail "writing log.txt failed"
echo "another line" >/tmp/line
i=0
while [ $i -lt 300 ]; do
	at=$((RANDOM * 2 % 16000))
	dd if=/dev/urandom of="$MNT/docs/disk.img" bs=4k count=1 seek=$at conv=notrunc 2>/dev/null &&
		dd if=/tmp/line of="$MNT/docs/log.txt" bs=4k count=1 seek=$at conv=notrunc 2>/dev/null ||
		fail "random write $i failed"
	i=$((i + 1))
done
sleep 3
sync
expect_eq "$(tlfs policy "$MNT/docs/disk.img")" "no-history auto:random-writes" "a large binary file rewritten in place"
expect_eq "$(tlfs policy "$MNT/docs/log.txt")" "no-history auto:gate-in-place in-place:inactive" \
	"a large text file rewritten in place"
expect_eq "$(tlfs policy "$MNT/docs")" "full" "the directory of the rewritten files"
expect_eq "$(auto)" "short-lived /scratch random-writes /docs/disk.img gate-in-place /docs/log.txt " \
	"automatic choices listed"
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after the usage signals"; }
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mounting without autopolicy failed"
mkdir "$MNT/s2" || fail "mkdir s2 failed"
i=0
while [ $i -lt 300 ]; do
	echo "$i" >"$MNT/s2/t$i" && rm "$MNT/s2/t$i" || fail "churn without autopolicy failed"
	i=$((i + 1))
done
sync
expect_eq "$(tlfs policy "$MNT/s2")" "full" "no automatic choice without the mount option"
umount "$MNT" || fail "final umount failed"
