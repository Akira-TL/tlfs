. /opt/tlfs/common.sh
writers=8
t=/sys/kernel/tracing
mountpoint -q $t || mount -t tracefs nodev $t
tar -C /usr -cf /tmp/tree.tar include share/perl 2>/dev/null
fs=tlfs
mkfs.tlfs -f "$dev" >/dev/null && mount -t tlfs "$dev" "$mnt" || exit 1
for i in $(seq $writers); do mkdir $mnt/d$i && tar -C $mnt/d$i -xf /tmp/tree.tar & done; wait; sync
drop
echo 0 >$t/tracing_on
echo 262144 >$t/buffer_size_kb
: >$t/trace
echo 1 >$t/options/stacktrace
echo 1 >$t/events/tlfs/tlfs_tree_wait/enable
echo 1 >$t/events/lock/contention_begin/enable
echo 1 >$t/tracing_on
echo "PROF remove $(timed sh -c "for i in \$(seq $writers); do rm -rf $mnt/d\$i & done; wait; sync")"
echo 0 >$t/tracing_on
echo "PROF lost $(awk '/overrun/ { s += $2 } END { print s }' $t/per_cpu/cpu*/stats)"
awk '
  function flush() {
    if (ev == "") return
    key = ev " |" stack
    n[key]++; ns[key] += t
    ev = ""
  }
  /tlfs_tree_wait:/ {
    flush(); ev = "tree " ($0 ~ /shared/ ? "shared" : "exclusive")
    match($0, /ns [0-9]+/); t = substr($0, RSTART + 3, RLENGTH - 3); stack = ""; depth = 0; next
  }
  /contention_begin:/ { flush(); ev = "lock"; t = 0; stack = ""; depth = 0; next }
  / => / && ev != "" {
    f = $2; sub(/\+.*/, "", f)
    if (f ~ /^(trace_|__trace|contention|__bpf|rwsem_|__rwsem|down_|__down|mutex_|__mutex)/) next
    if (f ~ /^(_raw_|queued_|do_raw|lock_acquire|__lock|osq_|stack_trace)/) next
    if (depth < 6) { stack = stack " " f; depth++ }
    next
  }
  END {
    flush()
    for (k in n) printf "PROF %d %.0f %s\n", n[k], ns[k] / 1e6, k
  }
' $t/trace | sort -k2,2nr -k3,3nr | head -40
umount $mnt
