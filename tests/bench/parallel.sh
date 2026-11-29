. /opt/tlfs/common.sh
writers=8
events=/sys/kernel/tracing/events/tlfs/tlfs_tree_wait

waits() {
  awk '/tlfs_tree_wait/ { for (i = 1; i < NF; i++) if ($i == "ns") s += $(i + 1); n++ }
       END { printf "%d %.0f", n, s / 1e6 }' /sys/kernel/tracing/trace
}

phase() {
  local name=$1 seconds count ms
  shift
  [ -d "$events" ] && : >/sys/kernel/tracing/trace
  seconds=$(timed sh -c "$*")
  report "parallel_${name}_seconds" "$seconds"
  if [ "${fs%%-*}" = tlfs ] && [ -d "$events" ]; then
    read -r count ms < <(waits)
    report "tree_waits_${name}" "$count"
    report "tree_wait_ms_${name}" "$ms"
  fi
}

measure() {
  case $fs in
  tlfs) mkfs.tlfs -f "$dev" >/dev/null && mount -t tlfs "$dev" "$mnt" ;;
  ext4) mkfs.ext4 -qF "$dev" && mount -t ext4 "$dev" "$mnt" ;;
  btrfs) mkfs.btrfs -qf "$dev" >/dev/null && mount -t btrfs "$dev" "$mnt" ;;
  esac || { echo "bench $fs mount failed"; return; }
  phase unpack "for i in \$(seq $writers); do mkdir $mnt/d\$i && tar -C $mnt/d\$i -xf /tmp/tree.tar & done; wait; sync"
  drop
  phase remove "for i in \$(seq $writers); do rm -rf $mnt/d\$i & done; wait; sync"
  umount "$mnt"
}

mountpoint -q /sys/kernel/tracing || mount -t tracefs nodev /sys/kernel/tracing 2>/dev/null
tar -C /usr -cf /tmp/tree.tar include share/perl 2>/dev/null
[ -d "$events" ] && echo 1 >"$events/enable"
for round in 1 2 3; do
  for fs in tlfs ext4 btrfs; do
    measure
  done
done
