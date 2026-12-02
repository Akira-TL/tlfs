dev=/dev/vdc
mnt=/mnt/scratch
failed=0
export HOME=/root GIT_CONFIG_NOSYSTEM=1
git config --global user.name tester
git config --global user.email tester@example.invalid
git config --global init.defaultBranch main
git config --global advice.detachedHead false
git config --global --add safe.directory '*'
git config --global gc.auto 0
dmesg -C

ok() { echo "scenario $name PASS $*"; }
bad() {
	echo "scenario $name FAIL $*"
	failed=1
}
metric() { echo "metric $name $1 $2"; }
check() {
	local what=$1
	shift
	if "$@" >/tmp/check.out 2>&1; then ok "$what"; else bad "$what: $(tail -3 /tmp/check.out | tr '\n' ' ')"; fi
}
same() { if [ "$2" = "$3" ]; then ok "$1"; else bad "$1: got '$2', want '$3'"; fi; }
drop() { sync && echo 3 >/proc/sys/vm/drop_caches; }

timed() {
	local start end
	start=$(date +%s.%N)
	"$@" >/tmp/timed.out 2>&1 || { echo fail; return 1; }
	end=$(date +%s.%N)
	echo "$start $end" | awk '{ printf "%.2f", $2 - $1 }'
}

kernel_clean() {
	local pattern="WARNING:|BUG:|KASAN|circular locking|inconsistent lock|hung_task|tlfs .*(abort|corrupt|cannot)"
	if dmesg | grep -E "$pattern" >/tmp/dmesg.bad
	then
		bad "kernel log: $(head -3 /tmp/dmesg.bad | tr '\n' ' ')"
	else
		ok "kernel log clean"
	fi
}

fresh_tlfs() {
	mkfs.tlfs -f "$dev" >/dev/null && mount -t tlfs "$@" "$dev" "$mnt"
}

finish() {
	cd /
	sync
	if mountpoint -q "$mnt"; then umount "$mnt" || bad "umount"; fi
	if [ "${fstype:-tlfs}" = tlfs ]; then
		check "fsck at the end" fsck.tlfs "$dev"
	fi
	kernel_clean
	echo "scenario $name DONE failed=$failed"
}
