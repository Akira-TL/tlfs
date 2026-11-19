. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
mkdir "$MNT/d" "$MNT/other" && cd "$MNT/d" || fail "mkdir failed"
check() { sync && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after $1"; }; }
names() { tlfs ls "$@" | awk '{ print $1 $3 }' | tr '\n' ' '; }

echo a >a && echo b >b && mkdir s || fail "creating failed"
expect_eq "$(names -c 3 .)" "-a -b ds " "listing after three changes"
t0=$(date +%s)
sleep 1
echo f1 >f && echo f2 >f || fail "saving f failed"
rm f && mv b c && ln c h && mv s ../other/s && echo z >y || fail "changing the directory failed"
tlfs-test rename2 exchange a c || fail "exchanging failed"
tlfs log . >/tmp/log || fail "tlfs log on a directory failed"
expect_eq "$(awk '{ print $5 }' /tmp/log | tr '\n' ' ')" \
	"add add add add remove rename add move-out add exchange " "kinds of directory changes"
expect_eq "$(names -t "$t0" .)" "-a -b ds " "listing at a time point"
expect_eq "$(names -c 4 .)" "-a -b -f ds " "listing after the file was created"
expect_eq "$(names .)" "-a -c -h -y " "current listing"
expect_eq "$(tlfs ls . | awk '$3 == "a" { print $2 }')" "$(stat -c %i a)" "inode of a after exchange"
n=$(awk '$5 == "remove" { print $2 }' /tmp/log)
grep -q "removed version 2" /tmp/log || fail "the removal does not name the last version"
expect_eq "$(tlfs cat -r "$n" .)" "f2" "content of the deleted file"
expect_eq "$(awk '$5 == "move-in" { print $6 }' "$(cd ../other && tlfs log . >/tmp/olog && echo /tmp/olog)")" "s" \
	"move into the other directory"
echo again >f || fail "recreating f failed"
expect_eq "$(tlfs cat -r "$n" .)" "f2" "deleted file after its history moved to a new file"
check "directory changes"

cd / && umount "$MNT" && mount -t tlfs "$DISK" "$MNT" || fail "remount failed"
tlfs log "$MNT/d" >/tmp/log2 || fail "tlfs log after remount failed"
expect_eq "$(wc -l </tmp/log2)" "$(($(wc -l </tmp/log) + 1))" "changes kept across remount"
expect_eq "$(tlfs cat -r "$n" "$MNT/d")" "f2" "deleted file after remount"
long=$(printf "%0200d" 0)
mkdir "$MNT/long" && touch "$MNT/long/$long" && rm "$MNT/long/$long" || fail "long names failed"
touch "$MNT/long/a" && expect_eq "$(ls "$MNT/long")" "a" "readdir with a long-name change record after the entries"
rm -r "$MNT/long" || fail "removing a directory with long-name change records failed"
rmdir "$MNT/other/s" && rm -r "$MNT/d" || fail "removing everything failed"
umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck at the end"; }
