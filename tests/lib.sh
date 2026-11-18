DISK=/dev/vda
MNT=/mnt
fail() { echo "$*"; exit 1; }
expect_eq() { [ "$1" = "$2" ] || fail "expected [$2], got [$1]: $3"; }
fresh() { mkfs.tlfs "$DISK" >/tmp/mkfs.out || fail "mkfs failed"; }
layout() { awk -v k="$1" '$0 ~ "^"k" " { print $NF }' /tmp/mkfs.out; }
flip() { printf '\125' | dd of="$DISK" bs=1 seek="$1" conv=notrunc 2>/dev/null; }
