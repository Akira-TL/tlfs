dev=/dev/vdc
mnt=/mnt/scratch

report() { echo "bench $fs $1 $2"; }
drop() { sync && echo 3 >/proc/sys/vm/drop_caches; }

timed() {
  local start end
  start=$(date +%s.%N)
  "$@" >/dev/null 2>&1 || { echo fail; return; }
  end=$(date +%s.%N)
  echo "$start $end" | awk '{ printf "%.2f", $2 - $1 }'
}

per_s() { awk -v n="$1" -v t="$2" 'BEGIN { if (t + 0 > 0) printf "%.0f", n / t; else print "fail" }'; }
