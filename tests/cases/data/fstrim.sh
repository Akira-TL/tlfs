. /lib.sh
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
dd if=/dev/urandom of=/tmp/keep bs=1M count=8 2>/dev/null
cp /tmp/keep "$MNT/keep" && echo one >"$MNT/v" && echo two >"$MNT/v" || fail "writing files failed"
dd if=/dev/urandom of="$MNT/gone" bs=1M count=64 2>/dev/null && sync || fail "writing gone failed"
rm "$MNT/gone" || fail "removing gone failed"
out=$(fstrim -v "$MNT") || fail "fstrim failed"
largest() { tr -c '0-9' ' ' | awk '{ for (i = 1; i <= NF; i++) if ($i + 0 > m) m = $i + 0 } END { print m + 0 }'; }
bytes=$(echo "$out" | largest)
[ "$bytes" -ge 67108864 ] || fail "trimmed only $bytes bytes: $out"
fstrim -o 1099511627776 "$MNT" 2>/dev/null && fail "accepted a start beyond the volume"
cmp "$MNT/keep" /tmp/keep || fail "data after fstrim"
expect_eq "$(tlfs cat -v 1 "$MNT/v")" "one" "an old version after fstrim"
expect_eq "$(cat "$MNT/v")" "two" "the latest version after fstrim"
dd if=/dev/urandom of="$MNT/big" bs=1M count=32 2>/dev/null && sync && rm "$MNT/big" && sync || fail "big file"
out=$(fstrim -v -m 16777216 "$MNT") || fail "fstrim with a large minimum failed"
bytes=$(echo "$out" | largest)
[ "$bytes" -ge 33554432 ] || fail "a minimum above one refcount page trimmed only $bytes bytes: $out"
dd if=/dev/urandom of="$MNT/again" bs=1M count=16 2>/dev/null && sync || fail "writing after fstrim failed"
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after fstrim"; }
mount -t tlfs -o ro "$DISK" "$MNT" || fail "read-only mount failed"
fstrim "$MNT" 2>/dev/null && fail "fstrim on a read-only mount"
umount "$MNT"
