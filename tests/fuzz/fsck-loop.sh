#!/usr/bin/env bash
set -u
tools=$1 template=$2 out=$3 first=$4 count=$5 workers=${6:-8}
mkdir -p "$out"
worker() {
	local w=$1 seed img="$out/work-$1.img" log="$out/fsck-$1.out" bad=0 runs=0
	for ((seed = first + w; seed < first + count; seed += workers)); do
		cp "$template" "$img"
		"$tools/tlfs-fuzz" "$img" "$seed" >/dev/null || continue
		timeout 10 "$tools/fsck-asan" "$img" >"$log" 2>&1
		rc=$?
		runs=$((runs + 1))
		if [ $rc -gt 1 ] || grep -q "AddressSanitizer\|runtime error" "$log"; then
			bad=$((bad + 1))
			cp "$log" "$out/fail-$seed.log"
			echo "FUZZ fsck seed $seed rc $rc"
		fi
	done
	rm -f "$img" "$log"
	echo "FUZZ worker $w runs $runs bad $bad"
}
for ((w = 0; w < workers; w++)); do worker "$w" & done
wait
