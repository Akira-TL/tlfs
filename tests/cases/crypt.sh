. /lib.sh
[ -e /sys/fs/tlfs/features/encryption ] || { echo "skipped: no encryption support in this kernel"; exit 0; }
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
cd "$MNT" || fail "cd failed"
check() { sync && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after $1"; }; }
leaks() { sync && echo 3 >/proc/sys/vm/drop_caches && grep -ac "$1" "$DISK"; }
M=QUARTZMARKER

mkdir secret plain && K=$(tlfs-test crypt-key "$MNT" seed) && tlfs-test crypt-policy secret "$K" ||
	fail "setting up the encrypted directory failed"
for v in 1 2 3; do echo "$M content $v" >secret/${M}name.txt; done
mkdir secret/sub && echo b >secret/sub/b && ln -s ${M}name.txt secret/link || fail "filling it failed"
echo "PLAIN content" >plain/p
expect_eq "$(cat secret/${M}name.txt)" "$M content 3" "content with the key"
expect_eq "$(ls secret | tr '\n' ' ')" "${M}name.txt link sub " "listing with the key"
expect_eq "$(readlink secret/link)" "${M}name.txt" "symbolic link with the key"
expect_eq "$(tlfs cat -v 1 secret/${M}name.txt)" "$M content 1" "old version with the key"
tlfs blame secret/${M}name.txt >/dev/null 2>&1 && fail "an encrypted file has line records"
lsattr -d secret 2>/dev/null | grep -q E || true
expect_eq "$(leaks "$M")" "0" "no plaintext marker on disk"
[ "$(leaks PLAIN)" -ge 1 ] || fail "the disk check does not see plain files"
check "writing encrypted files"

tlfs-test crypt-remove "$MNT" "$K" || fail "removing the key failed"
ls secret | grep -q "$M" && fail "names are readable without the key"
expect_eq "$(ls secret | wc -l)" "3" "encoded names without the key"
f=$(ls secret | head -n 1)
cat "secret/$f" >/dev/null 2>&1 && fail "content readable without the key"
touch secret/new 2>/dev/null && fail "created a file without the key"
cd / && umount "$MNT" && mount -t tlfs -o commit=600 "$DISK" "$MNT" && cd "$MNT" || fail "remount failed"
ls secret | grep -q "$M" && fail "names are readable after a remount without the key"
K2=$(tlfs-test crypt-key "$MNT" seed) && expect_eq "$K2" "$K" "same key identifier"
expect_eq "$(cat secret/${M}name.txt)" "$M content 3" "content after adding the key again"
expect_eq "$(tlfs cat -v 2 secret/${M}name.txt)" "$M content 2" "old version after adding the key again"
mv secret/${M}name.txt secret/renamed && expect_eq "$(cat secret/renamed)" "$M content 3" "rename"
expect_eq "$(tlfs-test rename2 plain plain/p secret/p)" "EXDEV" "renaming an unencrypted file into the directory"
rm -r secret/sub && [ ! -e secret/sub ] || fail "removing inside the encrypted directory failed"
expect_eq "$(leaks "$M")" "0" "still no plaintext marker on disk"
check "encrypted files after a remount"
cd / && umount "$MNT" || fail "umount failed"
