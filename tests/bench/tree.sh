. /opt/tlfs/common.sh
t=/sys/kernel/tracing
mountpoint -q $t || mount -t tracefs nodev $t
ram=/mnt/ram
mkdir -p $ram && mount -t tmpfs -o size=2G none $ram
tar -C /usr -cf $ram/tree.tar include share/perl 2>/dev/null
echo "PROF files $(tar -tf $ram/tree.tar | wc -l) bytes $(stat -c %s $ram/tree.tar)"
disk=$(basename "$dev")
export GIT_CONFIG_NOSYSTEM=1 GIT_AUTHOR_NAME=t GIT_AUTHOR_EMAIL=t@t GIT_COMMITTER_NAME=t GIT_COMMITTER_EMAIL=t@t
written() { awk '{ print $7 }' /sys/block/$disk/stat; }
kcpu() { awk '/^cpu / { print $4 + $7 + $8 }' /proc/stat; }
now() { date +%s.%N; }
span() { echo "$1 $2" | awk '{ printf "%.3f", $2 - $1 }'; }

extract() { mkdir "$mnt/t" && tar -C "$mnt/t" -xf $ram/tree.tar; }
import() { (cd "$mnt/t" && git init -q && git add -A && git commit -qm base); }
remove() { rm -rf "$mnt/t"; }
PHASES="extract:tar import:git remove:rm"

fresh() {
  case $fs in
  tlfs) mkfs.tlfs -f "$dev" >/dev/null && mount -t tlfs "$dev" "$mnt" ;;
  tlfs-full) mkfs.tlfs -f "$dev" >/dev/null && mount -t tlfs -o noautopolicy "$dev" "$mnt" ;;
  tlfs-nohist) mkfs.tlfs -f "$dev" >/dev/null && mount -t tlfs "$dev" "$mnt" && tlfs policy no-history "$mnt" ;;
  ext4) mkfs.ext4 -qF "$dev" && mount -t ext4 "$dev" "$mnt" ;;
  btrfs) mkfs.btrfs -qf "$dev" >/dev/null && mount -t btrfs "$dev" "$mnt" ;;
  esac
}

phase() {
  local name=$1 w0 c0 a b c
  w0=$(written); c0=$(kcpu); a=$(now)
  $name >/dev/null 2>&1 || echo "PROF $fs $name failed"
  b=$(now)
  sync
  c=$(now)
  report "${name}_seconds" "$(span "$a" "$b")"
  report "${name}_sync_seconds" "$(span "$b" "$c")"
  report "${name}_total_seconds" "$(span "$a" "$c")"
  report "${name}_written_mib" "$(( ($(written) - w0) / 2048 ))"
  report "${name}_kernel_cpu_seconds" "$(echo "$c0 $(kcpu)" | awk '{ printf "%.2f", ($2 - $1) / 100 }')"
}

measure() {
  fresh || { echo "bench $fs mount failed"; return; }
  drop
  local p
  for p in $PHASES; do phase "${p%%:*}"; done
  umount "$mnt"
}

offcpu() {
  local name=$1 comm=$2
  echo 0 >$t/tracing_on
  : >$t/trace
  echo 1 >$t/options/stacktrace
  echo "prev_comm == \"$comm\"" >$t/events/sched/sched_switch/filter
  echo 1 >$t/events/sched/sched_switch/enable
  echo 1 >$t/tracing_on
  $name >/dev/null 2>&1
  echo 0 >$t/tracing_on
  echo 0 >$t/events/sched/sched_switch/enable
  echo 0 >$t/options/stacktrace
  sync
  awk -v f="$fs" -v p="$name" '
    function flush() { if (on) n[stack]++; on = 0 }
    /sched_switch:/ { flush(); on = 1; stack = ""; depth = 0; next }
    / => / && on {
      g = $2; sub(/\+.*/, "", g)
      if (g ~ /^(__schedule|schedule|schedule_timeout|io_schedule|stack_trace|__traceiter|trace_)/) next
      if (depth < 7) { stack = stack " " g; depth++ }
      next
    }
    END { flush(); for (k in n) printf "PROF %s %s offcpu %d%s\n", f, p, n[k], k }
  ' $t/trace | sort -k5,5nr | head -12
}

waits() {
  fresh || return
  drop
  local p
  for p in $PHASES; do offcpu "${p%%:*}" "${p##*:}"; done
  umount "$mnt"
}

counters() {
  fs=tlfs
  fresh || return
  drop
  echo 0 >$t/tracing_on
  echo 262144 >$t/buffer_size_kb
  : >$t/trace
  for e in tlfs_tree_modify tlfs_commit tlfs_endio_batch tlfs_log_inode tlfs_tree_wait; do
    echo 1 >$t/events/tlfs/$e/enable
  done
  echo 1 >$t/tracing_on
  local p
  for p in $PHASES; do
    echo "PROF mark ${p%%:*}" >$t/trace_marker
    ${p%%:*} >/dev/null 2>&1
    echo "PROF mark ${p%%:*}_sync" >$t/trace_marker
    sync
  done
  echo 0 >$t/tracing_on
  echo 0 >$t/events/tlfs/enable
  echo "PROF lost $(awk '/overrun/ { s += $2 } END { print s + 0 }' $t/per_cpu/cpu*/stats)"
  awk '
    /PROF mark / { sub(/.*PROF mark /, ""); phase = $1; next }
    / tlfs_[a-z_]+:/ {
      match($0, / tlfs_[a-z_]+:/); ev = substr($0, RSTART + 1, RLENGTH - 2)
      if (ev == "tlfs_tree_modify") {
        match($0, / (put|delete|take|batch) /); op = substr($0, RSTART + 1, RLENGTH - 2)
        match($0, /key \([0-9]+ [0-9]+/); split(substr($0, RSTART + 5, RLENGTH - 5), kk, " ")
        ev = ev "/" op "/type" kk[2]
      }
      k = phase " " ev; n[k]++
      if (match($0, /ns [0-9]+/)) ns[k] += substr($0, RSTART + 3, RLENGTH - 3)
    }
    END { for (k in n) printf "PROF count %s %d %.0f ms\n", k, n[k], ns[k] / 1e6 }
  ' $t/trace | sort
  umount "$mnt"
}

for round in 1 2 3 4 5; do
  for fs in tlfs tlfs-full tlfs-nohist ext4 btrfs; do
    measure
  done
done
counters
for fs in tlfs tlfs-nohist ext4 btrfs; do
  waits
done
