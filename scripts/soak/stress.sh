#!/usr/bin/env bash
set -u
root=$(cd "$(dirname "$0")/../.." && pwd)
cd "$root"
progress=logs/stress-progress
vms=${TLFS_STRESS_VMS:-4}
secs=${TLFS_STRESS_SECS:-400}
[ -f $progress ] || printf 'next=1\nseconds=0\nbad=0\n' >$progress
. $progress
for ((v = 0; v < vms; v++)); do
	TLFS_STRESS_SEG=$((next + v)) TLFS_STRESS_SECS=$secs TLFS_JOB=$root/tests/stress/mixed.sh \
		TLFS_RUN=$root/logs/stress-$v TLFS_SMP=2 TLFS_TIMEOUT=$((secs + 170)) \
		timeout $((secs + 190)) bash scripts/xfstests.sh >logs/stress-$v.out 2>&1 &
done
wait
ok=0
for ((v = 0; v < vms; v++)); do
	c=logs/stress-$v/console.log
	grep -a "^tlfsxfs: STRESS" $c | tr -d '\r' | sed 's/^tlfsxfs: //'
	if grep -aq "STRESS .*segment [0-9]* ok" $c &&
		! grep -aq "BUG:\|WARNING:\|KASAN:\|Oops\|possible circular\|suspicious RCU" $c; then
		ok=$((ok + 1))
	else
		bad=$((bad + 1))
		cp $c logs/stress-fail-$((next + v)).log
	fi
done
next=$((next + vms)) seconds=$((seconds + ok * secs))
printf 'next=%s\nseconds=%s\nbad=%s\n' $next $seconds $bad >$progress
total="$((seconds / 3600)) h $((seconds % 3600 / 60)) min"
echo "stress: $ok of $vms segments clean; total $total, failed segments $bad"
