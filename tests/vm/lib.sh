DISK=/dev/vda
MNT=/mnt
fail() { echo "$*"; exit 1; }
settle() { sleep 2; sync; }

expect_eq() { [ "$1" = "$2" ] || fail "expected [$2], got [$1]: $3"; }
expect_near() {
	[ $(($2 - $1)) -le "$SLACK" ] && [ $(($1 - $2)) -le "$SLACK" ] || fail "expected [$2] (slack $SLACK), got [$1]: $3"
}
ROOTPATH=
SLACK=0
fresh() { mkfs.tlfs "$DISK" >/tmp/mkfs.out || fail "mkfs failed"; }
layout() { awk -v k="$1" '$0 ~ "^"k" " { print $NF }' /tmp/mkfs.out; }
NODE_SPAN=4
flip() { printf '\125' | dd of="$DISK" bs=1 seek="$1" conv=notrunc 2>/dev/null; }
if [ -e /worktree-mode ]; then
	REAL=/real
	ROOTPATH=/w
	SLACK=64
	mkdir -p "$REAL"
	mount() {
		if [ "$1" != "-t" ] || [ "$2" != "tlfs" ]; then
			command mount "$@"
			return
		fi
		local target count i arg
		eval "target=\${$#}"
		count=$#
		i=0
		for arg; do
			i=$((i + 1))
			[ $i -lt "$count" ] && set -- "$@" "$arg"
		done
		shift "$count"
		command mount "$@" "$REAL" || return 1
		if [ ! -d "$REAL/w" ]; then
			mkdir "$REAL/s" && tlfs worktree add "$REAL/s" "$REAL/w" >/dev/null || return 1
		fi
		command mount -o bind "$REAL/w" "$target"
	}
	umount() {
		command umount "$@" || return 1
		[ "$1" != "$MNT" ] || command umount "$REAL"
	}
fi
