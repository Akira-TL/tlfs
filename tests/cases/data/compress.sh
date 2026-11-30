. /lib.sh
fresh
cold() { sync && echo 3 >/proc/sys/vm/drop_caches; }
same() { cold && cmp "$MNT/z/$1" "/tmp/$1" || fail "content of $1 $2"; }
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
mkdir "$MNT/z" || fail "mkdir failed"
tlfs policy --in-place --compress no-history "$MNT/z" 2>/dev/null && fail "in-place and compress were both accepted"
tlfs policy --compress full "$MNT/z" || fail "setting compress failed"
case "$(tlfs policy "$MNT/z")" in *compress*) ;; *) fail "policy does not show compress" ;; esac

seq 1 400000 >/tmp/text
free0=$(stat -f -c %f "$MNT")
cp /tmp/text "$MNT/z/text" && cold || fail "writing text failed"
free1=$(stat -f -c %f "$MNT")
size=$(($(stat -c %s /tmp/text) / 4096))
[ $((free0 - free1)) -lt $((size / 2)) ] || fail "text of $size blocks took $((free0 - free1)) blocks"
same text "after writing"
[ "$(tlfs-test where "$MNT/z/text" | grep -c encoded)" -gt 0 ] || fail "fiemap shows no encoded extent"
dd if="$MNT/z/text" of=/tmp/dio bs=4k iflag=direct 2>/dev/null && cmp /tmp/dio /tmp/text ||
	fail "direct read of compressed data"

for f in /tmp/text "$MNT/z/text"; do
	printf 'changed in the middle' | dd of="$f" bs=1 seek=50000 conv=notrunc 2>/dev/null || fail "patching $f failed"
done
same text "after a small overwrite"
tlfs cat -v 1 "$MNT/z/text" >/tmp/v1 && seq 1 400000 | cmp /tmp/v1 - || fail "old version of compressed text"
truncate -s 70001 "$MNT/z/text" && truncate -s 70001 /tmp/text || fail "truncating failed"
same text "after truncating inside a unit"
truncate -s 300000 "$MNT/z/text" && truncate -s 300000 /tmp/text || fail "extending failed"
same text "after extending past the old end"

seq 1 200000 >/tmp/base && cp /tmp/base "$MNT/z/base" && sync || fail "writing base failed"
tlfs-test clone "$MNT/z/base" "$MNT/z/clone" || fail "clone failed"
printf 'only in the clone' | dd of="$MNT/z/clone" bs=1 seek=4096 conv=notrunc 2>/dev/null || fail "patching clone"
cp /tmp/base /tmp/clone && printf 'only in the clone' | dd of=/tmp/clone bs=1 seek=4096 conv=notrunc 2>/dev/null
same base "after its clone changed"
same clone "after patching it"

dd if=/dev/urandom of=/tmp/noise bs=64k count=20 2>/dev/null && cp /tmp/noise "$MNT/z/noise" || fail "writing noise"
same noise "that does not compress"
expect_eq "$(tlfs-test where "$MNT/z/noise" | grep -c encoded)" "0" "encoded extents in data that does not compress"
seq 1 100000 >/tmp/synced && cp /tmp/synced "$MNT/z/synced" && tlfs-test fsync "$MNT/z/synced" ||
	fail "writing and syncing synced failed"
tlfs-test shutdown "$MNT" 2 && umount "$MNT" || fail "sudden stop failed"
fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after compressed writes and a sudden stop"; }
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "remount failed"
for f in text base clone noise synced; do same $f "after a sudden stop"; done
rm "$MNT/z/text" "$MNT/z/base" "$MNT/z/clone" "$MNT/z/noise" "$MNT/z/synced" && sync || fail "removing failed"
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after removing"; }
