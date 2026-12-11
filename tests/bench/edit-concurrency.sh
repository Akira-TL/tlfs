. /opt/tlfs/common.sh
fs=tlfs
seconds=${TLFS_EDIT_SECONDS:-10}
tracing=/sys/kernel/tracing

events() {
  awk -v e="$1:" '$0 ~ e { for (i = 1; i < NF; i++) if ($i == "ns") s += $(i + 1); n++ }
       END { printf "%d %.0f", n, s / 1e6 }' "$tracing/trace"
}

measure() {
  local mode=$1 n=$2 out c
  mkfs.tlfs -f "$dev" >/dev/null && mount -t tlfs "$dev" "$mnt" && mkdir "$mnt/w" ||
    { echo "bench $fs ${mode}_${n} mount failed"; return; }
  out=$(TLFS_BENCH_STAT=/sys/block/${dev#/dev/}/stat TLFS_BENCH_TRACE=$tracing/trace \
    tlfs-edit-bench "$mode" "$n" "$seconds" "$mnt/w") || out=
  set -- $out
  if [ $# -ge 14 ]; then
    report "${mode}_${n}_ops_per_s" "$6"
    report "${mode}_${n}_p50_us" "$8"
    report "${mode}_${n}_p99_us" "${10}"
    report "${mode}_${n}_written_mib" "${14}"
    for c in commit tree_wait tx_wait; do
      read -r count ms < <(events "tlfs_$c")
      report "${mode}_${n}_${c}s" "$count"
      report "${mode}_${n}_${c}_ms" "$ms"
    done
  else
    report "${mode}_${n}_ops_per_s" fail
  fi
  umount "$mnt"
}

mountpoint -q "$tracing" || mount -t tracefs nodev "$tracing" 2>/dev/null
echo 65536 >"$tracing/buffer_size_kb"
for c in commit tree_wait tx_wait; do echo 1 >"$tracing/events/tlfs/tlfs_$c/enable"; done
for mode in files groups overlap same; do
  for n in 1 4 16 64; do
    measure "$mode" "$n"
  done
done
