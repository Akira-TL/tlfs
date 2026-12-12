. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
dd if=/dev/urandom of=/tmp/d bs=1k count=64 2>/dev/null && cp /tmp/d "$MNT/f" && sync || fail "setup failed"
blocks0=$(stat -c %b "$MNT/f")
tlfs-test falloc "$MNT/f" 1 65536 1048576 || fail "keep-size preallocation failed"
sync && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "committed state after preallocation"; }
expect_eq "$(stat -c %s "$MNT/f")" "65536" "size after keep-size preallocation"
[ "$(stat -c %b "$MNT/f")" -ge $((blocks0 + 2048)) ] || fail "preallocation did not add blocks"
tlfs-test falloc "$MNT/f" 3 0 16384 || fail "punch hole failed"
head -c 16384 /dev/zero >/tmp/want && tail -c +16385 /tmp/d >>/tmp/want
cmp "$MNT/f" /tmp/want || fail "content after punching a hole"
blocks1=$(stat -c %b "$MNT/f")
tlfs-test fsync "$MNT/f" || fail "fsync failed"
tlfs-test copy-direct "$DISK" /dev/vda || fail "copying the crash image failed"
umount "$MNT" || fail "umount failed"
mount -t tlfs /dev/vda "$MNT" || fail "mounting the crash image failed"
cmp "$MNT/f" /tmp/want || fail "content after replay"
expect_eq "$(stat -c '%s %b' "$MNT/f")" "65536 $blocks1" "size and blocks after replay"
umount "$MNT" || fail "second umount failed"
fsck.tlfs /dev/vda || fail "fsck not clean"
mount -t tlfs -o commit=1 "$DISK" "$MNT" && mkdir "$MNT/n" && tlfs policy no-history "$MNT/n" >/dev/null ||
	fail "mount for writing into a zeroed range failed"
head -c 120000 /dev/urandom >"$MNT/n/z" && sync &&
	dd if=/dev/urandom of="$MNT/n/z" bs=4k seek=63 count=1 conv=notrunc 2>/dev/null &&
	tlfs-test falloc "$MNT/n/z" 17 135168 24576 &&
	dd if=/dev/urandom of="$MNT/n/z" bs=4k seek=33 count=1 conv=notrunc 2>/dev/null &&
	tlfs-test sync-range "$MNT/n/z" 135168 4096 || fail "writing into a zeroed range failed"
sleep 3
fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "committed state after zeroing ahead"; }
umount "$MNT" || fail "unmounting after writing into a zeroed range failed"
mount -t tlfs -o commit=600,inplace "$DISK" "$MNT" && mkdir "$MNT/k" "$MNT/c" &&
	tlfs policy --in-place no-history "$MNT/k" >/dev/null && tlfs policy no-history "$MNT/c" >/dev/null ||
	fail "mount for the zero-ahead switch failed"
knob=/sys/fs/tlfs/$(basename "$DISK")/extent_max_zeroout_kb
layout() { tlfs-test extents "$MNT/k/f" | tr '\n' ' '; }
expect_eq "$(cat "$knob")" "32" "default zero-ahead"
echo 0 >"$knob" && : >"$MNT/k/f" && tlfs-test falloc "$MNT/k/f" 0 0 65536 &&
	dd if=/dev/urandom of="$MNT/k/f" bs=4k count=1 conv=notrunc 2>/dev/null && sync ||
	fail "writing into preallocated space with zero-ahead off failed"
expect_eq "$(layout)" "0 4096 written 4096 61440 unwritten " "extents with zero-ahead off"
echo 32 >"$knob" && dd if=/dev/urandom of="$MNT/k/f" bs=4k seek=4 count=1 conv=notrunc 2>/dev/null && sync ||
	fail "writing into preallocated space with zero-ahead on failed"
expect_eq "$(layout)" "0 4096 written 4096 12288 unwritten 16384 36864 written 53248 12288 unwritten " \
	"extents with 32 KiB zero-ahead"
: >"$MNT/c/f" && tlfs-test falloc "$MNT/c/f" 0 0 65536 &&
	dd if=/dev/urandom of="$MNT/c/f" bs=4k seek=4 count=1 conv=notrunc 2>/dev/null && sync ||
	fail "writing into preallocated space of a copy-on-write file failed"
expect_eq "$(tlfs-test extents "$MNT/c/f" | tr '\n' ' ')" \
	"0 16384 unwritten 16384 4096 written 20480 45056 unwritten " "no zero-ahead on a copy-on-write file"
umount "$MNT" || fail "unmounting after the zero-ahead switch failed"
