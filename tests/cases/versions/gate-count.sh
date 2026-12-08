. /lib.sh
DISK=/dev/vdb
fresh
tr=/sys/kernel/tracing
[ -d $tr/events ] || mount -t tracefs none $tr || fail "mounting tracefs failed"
rewrite() { dd if=/dev/zero of="$1" bs=8 count=1 seek=$(($2 / 8)) conv=notrunc 2>/dev/null; }
mount -t tlfs -o commit=600,noautopolicy "$DISK" "$MNT" || fail "mount failed"
mkdir "$MNT/a" "$MNT/b" || fail "mkdir failed"
a=$(stat -c %i "$MNT/a")
b=$(stat -c %i "$MNT/b")
root=$(stat -c %i "$MNT")
echo 1 >$tr/events/tlfs/tlfs_gate_dir/enable || fail "enabling tlfs_gate_dir failed"
tick() { sleep 2; }
gate() {
	awk -v i="ino $1 " 'index($0, "tlfs_gate_dir:") && index($0, i) { sub(/.* ino [0-9]+ /, ""); l = $0 }
		END { print l }' $tr/trace
}
counts() { echo "stuck $1 files $2 subdirs $3 proof $4 tree_proof $5 switched 0"; }
check() {
	expect_eq "$(gate $a)" "$(counts $2)" "a $1"
	[ "$3" = - ] || expect_eq "$(gate $b)" "$(counts $3)" "b $1"
	expect_eq "$(gate $root | awk '{ print $8, $10 }')" "$4" "root $1"
}
echo >$tr/trace
touch "$MNT/b/t" && rm "$MNT/b/t" || fail "touching b failed"
echo x >"$MNT/a/f1" && mkdir "$MNT/a/e" "$MNT/a/n" && echo y >"$MNT/a/n/x" || fail "creating in a failed"
dd if=/dev/zero of="$MNT/a/p" bs=4k count=4 2>/dev/null && rewrite "$MNT/a/p" 100 && rewrite "$MNT/a/p" 200 ||
	fail "writing p failed"
tick
check "after creating" "0 1 1 1 1" "0 0 0 0 0" "0 1"
echo >$tr/trace
mv "$MNT/a/f1" "$MNT/a/n" "$MNT/a/p" "$MNT/b/" && mv "$MNT/a/e" "$MNT/a/e2" || fail "moving failed"
tick
check "after moving" "0 0 0 0 0" "0 1 1 1 1" "0 1"
echo >$tr/trace
ln "$MNT/b/p" "$MNT/a/p2" || fail "linking failed"
tick
check "after a hard link" "0 0 0 1 1" - "0 2"
echo >$tr/trace
rm "$MNT/a/p2" "$MNT/b/n/x" "$MNT/b/f1" && tlfs-test rename2 exchange "$MNT/b/p" "$MNT/a/e2" ||
	fail "removing and exchanging failed"
tick
check "after removing and exchanging" "0 0 0 1 1" "0 0 0 0 0" "0 1"
echo >$tr/trace
rmdir "$MNT/b/n" "$MNT/b/p" && mkdir "$MNT/b/s" && mv "$MNT/a/e2" "$MNT/b/s/p" || fail "final moves failed"
tick
check "after moving into a subdirectory" "0 0 0 0 0" "0 0 1 0 1" "0 1"
echo 0 >$tr/events/tlfs/tlfs_gate_dir/enable
umount "$MNT" && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after gate counts"; }
