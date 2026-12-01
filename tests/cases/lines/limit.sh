. /lib.sh
mkfs.tlfs -l 1K "$DISK" >/dev/null 2>&1 && fail "mkfs accepted a 1K line limit"
mkfs.tlfs -l 32K "$DISK" >/tmp/mkfs.out || fail "mkfs -l 32K failed"
mount -t tlfs -o commit=600 "$DISK" "$MNT" && cd "$MNT" || fail "mount failed"
field() { tlfs df . | awk -v k="$1" '{ for (i = 1; i < NF; i++) if ($i == k) { print $(i + 1); exit } }'; }
gen() { awk -v n="$1" -v s="$2" 'BEGIN { for (i = 1; i <= n; i++) printf "line %d of version %d\n", i, s }'; }
kinds() { tlfs log "$1" | awk '{ print $NF == "lines" }' | tr -d '\n'; }

expect_eq "$(field line-max)" "32" "limit set by mkfs"
gen 800 1 >small && gen 800 2 >small && gen 1600 1 >big && gen 1600 2 >big || fail "first saves"
settle
expect_eq "$(kinds small)" "11" "a 20K file under a 32K limit"
expect_eq "$(kinds big)" "00" "a 40K file over a 32K limit"
tlfs gc -l 1K . >/dev/null 2>&1 && fail "gc accepted a 1K line limit"
tlfs gc -l 512K . >/dev/null 2>&1 && fail "gc accepted a 512K line limit"
tlfs gc -l 64K . >/dev/null || fail "raising the limit to 64K"
gen 1600 3 >big || fail "saving after raising the limit"
settle
expect_eq "$(kinds big)" "111" "earlier 40K versions converted once the limit is 64K"
tlfs cat -v 3 big | cmp - big || fail "the version recorded by lines differs"
cd / && umount "$MNT" && mount -t tlfs "$DISK" "$MNT" || fail "remount failed"
expect_eq "$(cd "$MNT" && field line-max)" "64" "limit after remount"
umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck at the end"; }
