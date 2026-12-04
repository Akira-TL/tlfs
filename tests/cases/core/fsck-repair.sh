. /lib.sh
fresh
mount -t tlfs "$DISK" "$MNT" && mkdir "$MNT/d" || fail "mount failed"
i=0
while [ $i -lt 600 ]; do
	echo "file $i" >"$MNT/d/f$i" || fail "writing f$i failed"
	i=$((i + 1))
done
umount "$MNT" || fail "umount failed"
set -- $(tlfs-debug nodes "$DISK" | awk '$2 == 0 { print $1 }' | sed -n '2p;3p')
flip $((4096 * $1 + 3000))
flip $((4096 * ($2 + NODE_SPAN) + 3000))
fsck.tlfs "$DISK" >/tmp/fsck.out && fail "fsck missed the damaged copies"
fsck.tlfs -y "$DISK" >/tmp/fsck.out
expect_eq "$?" 1 "exit code after repairing everything"
grep -q "block $1: rewritten from the other copy" /tmp/fsck.out || { cat /tmp/fsck.out; fail "node not rewritten"; }
grep -q "block $(($2 + NODE_SPAN)): rewritten" /tmp/fsck.out || { cat /tmp/fsck.out; fail "copy not rewritten"; }
fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "not clean after repair"; }
mount -t tlfs "$DISK" "$MNT" || fail "mount after repair failed"
expect_eq "$(cat "$MNT/d/f300")" "file 300" "a file after repair"
echo new >"$MNT/d/new" && umount "$MNT" || fail "writing after repair failed"

set -- $(tlfs-debug nodes "$DISK" | awk '$2 == 0 { print $1 }' | sed -n '4p')
flip $((4096 * $1 + 3000))
flip $((4096 * ($1 + NODE_SPAN) + 3000))
fsck.tlfs -y "$DISK" >/tmp/fsck.out
grep -q "removed the pointer to block $1" /tmp/fsck.out || { cat /tmp/fsck.out; fail "the lost leaf was not removed"; }
fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "not clean after losing both copies of a leaf"; }
mount -t tlfs "$DISK" "$MNT" && ls "$MNT/d" >/dev/null && echo again >"$MNT/d/again" && umount "$MNT" ||
	fail "using the volume after losing a leaf failed"

DISK=/dev/vdb
fresh
mount -t tlfs "$DISK" "$MNT" && mkdir -p "$MNT/a/b" || fail "mount of the fuzz volume failed"
i=0
while [ $i -lt 200 ]; do
	head -c $((i * 37)) /dev/urandom >"$MNT/a/f$i" && echo "$i" >"$MNT/a/b/t$i" || fail "writing $i failed"
	i=$((i + 1))
done
tlfs-test clone "$MNT/a/f199" "$MNT/a/clone" && umount "$MNT" || fail "populating the fuzz volume failed"
seed=1
while [ $seed -le 20 ]; do
	tlfs-test copy-direct "$DISK" /dev/vda || fail "copying for seed $seed failed"
	blocks=$(tlfs-fuzz /dev/vda $seed | awk '{ print $5 }' | sort -n)
	[ -n "$blocks" ] || fail "seed $seed damaged nothing"
	fsck.tlfs -y /dev/vda >/tmp/fsck.out
	if grep -q "^unknown features" /tmp/fsck.out; then
		seed=$((seed + 1))
		continue
	fi
	fsck.tlfs /dev/vda >/tmp/fsck.out || { cat /tmp/fsck.out; fail "seed $seed not clean after repair"; }
	mount -t tlfs /dev/vda "$MNT" && ls -R "$MNT" >/dev/null && echo "$seed" >"$MNT/after" && umount "$MNT" ||
		fail "using the volume repaired from seed $seed failed"
	fsck.tlfs /dev/vda >/tmp/fsck.out || { cat /tmp/fsck.out; fail "seed $seed not clean after use"; }
	seed=$((seed + 1))
done
