. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
deep="$MNT/a/b/c/d/e/f/g/h/i/j/k/l"
mkdir -p "$deep" "$MNT/flat" && tlfs policy no-history "$MNT/a" && tlfs policy no-history "$MNT/flat" ||
	fail "setup failed"
now() { cut -d' ' -f1 /proc/uptime | tr -d .; }
churn() {
	mkdir "$1" || fail "mkdir $1 failed"
	start=$(now)
	tlfs-test many "$1" 3000 >/dev/null || fail "churn in $1 failed"
	echo $((($(now) - start) * 10))
}
churn "$deep/warm" >/dev/null
flat=$(churn "$MNT/flat/m")
deep_ms=$(churn "$deep/m")
echo "churn: flat ${flat} ms, twelve levels deep ${deep_ms} ms"
[ "$deep_ms" -le $((flat * 3 / 2 + 200)) ] || fail "churn twelve levels deep took ${deep_ms} ms against ${flat} ms"
expect_eq "$(tlfs policy "$deep")" "no-history from /mnt/a" "policy twelve levels below"
umount "$MNT" || fail "umount failed"
