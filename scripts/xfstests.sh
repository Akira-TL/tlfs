#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
kbuild=${TLFS_KBUILD:-$root/../logs/kbuild-tlfs}
kernel=${TLFS_KERNEL:-$kbuild/arch/x86/boot/bzImage}
work=${TLFS_XFSTESTS:-$root/../logs/xfstests}
image="$work/root.img"

make_image() {
  rm -f "$image"
  sudo mkfs.ext4 -q -F -L xfstests-root -d "$work/root" "$image" 4G
  sudo chown "$(id -u):$(id -g)" "$image"
  echo "root image ready: $image"
}

quota_tools() {
  local src="$work/quota-tools" rev=59061fd243335db0be6e1d47beb94eee32307dcb
  [ -d "$src" ] || git clone https://git.code.sf.net/p/linuxquota/code "$src"
  git -C "$src" checkout -q -f "$rev"
  git -C "$src" apply "$root/tests/xfstests/quota-tools.patch"
  sudo rm -rf "$work/root/opt/quota-tools"
  sudo cp -a "$src" "$work/root/opt/quota-tools"
  sudo chroot "$work/root" env LANG=C sh -c 'cd /opt/quota-tools && ./autogen.sh &&
    ./configure --prefix=/usr --disable-rpc --disable-ldapmail --disable-netlink --disable-nls &&
    make -j8 && make install' >"$work/quota-tools.log" 2>&1 || { tail -30 "$work/quota-tools.log"; exit 1; }
}

setup() {
  if [ ! -d "$work/root/usr" ]; then
    echo "missing $work/root; create it with debootstrap first (docs/agents/xfstests.md)"
    exit 1
  fi
  [ -d "$work/src" ] || git clone --depth 1 https://git.kernel.org/pub/scm/fs/xfs/xfstests-dev.git "$work/src"
  git -C "$work/src" diff --quiet || git -C "$work/src" checkout -- .
  git -C "$work/src" apply "$root/tests/xfstests/tlfs.patch"
  sudo rm -rf "$work/root/opt/xfstests"
  sudo cp -a "$work/src" "$work/root/opt/xfstests"
  sudo chroot "$work/root" sh -c 'cd /opt/xfstests && make -j8' >"$work/build.log" 2>&1 || {
    tail -30 "$work/build.log"; exit 1; }
  quota_tools
  for user in fsgqa fsgqa2 123456-fsgqa; do
    sudo chroot "$work/root" sh -c "id $user >/dev/null 2>&1 || useradd -m $user"
  done
  sudo chroot "$work/root" sh -c 'getent group fsgqa >/dev/null || groupadd fsgqa'
  sudo mkdir -p "$work/root/mnt/test" "$work/root/mnt/scratch" "$work/root/opt/tlfs"
  sudo cp "$root/tests/xfstests/init.sh" "$work/root/opt/tlfs/init.sh"
  sudo chmod +x "$work/root/opt/tlfs/init.sh"
  make_image
}

run() {
  local run="${TLFS_RUN:-$work/run}" args="${*:--g quick}"
  [ -f "$image" ] || { echo "missing $image; run $0 setup"; exit 1; }
  rm -rf "$run" && mkdir -p "$run/payload/opt/tlfs" "$run/payload/sbin"
  cp "$root/fs/tlfs/tlfs.ko" "$run/payload/opt/tlfs/"
  make -s -C "$kbuild" modules_install INSTALL_MOD_PATH="$run/payload/usr" INSTALL_MOD_STRIP=1 >"$run/modules.log" 2>&1
  cp "$root/logs/build/tools/mkfs.tlfs" "$root/logs/build/tools/fsck.tlfs" "$root/logs/build/tools/tlfs-debug" \
    "$root/logs/build/tools/tlfs" "$root/logs/build/tools/tlfs-fuzz" "$root/logs/build/tools/tlfs-edit-bench" \
    "$run/payload/sbin/"
  cp "$root/tests/xfstests/init.sh" "$run/payload/opt/tlfs/init.sh"
  [ -z "${TLFS_JOB:-}" ] || cp "$TLFS_JOB" "$run/payload/opt/tlfs/job"
  [ -z "${TLFS_FILES:-}" ] || cp $TLFS_FILES "$run/payload/opt/tlfs/"
  echo "$args" >"$run/payload/opt/tlfs/args"
  echo "${TLFS_WATCH:-0}" >"$run/payload/opt/tlfs/watch"
  mkdir -p "$run/payload/opt/xfstests/tests/tlfs"
  cp "$root"/tests/xfstests/tlfs/* "$run/payload/opt/xfstests/tests/tlfs/"
  local v
  for v in $(compgen -e | grep -E "^TLFS_(REPLAY|FSX|FUZZ|STRESS|CAPTURE)_"); do
    printf 'export %s=%q\n' "$v" "${!v}"
  done >"$run/payload/opt/tlfs/env"
  tar -C "$run/payload" -cf "$run/payload.tar" .
  truncate -s "${TLFS_DISK_SIZE:-4G}" "$run/test.img" "$run/scratch.img" "$run/logwrites.img"
  truncate -s 256M "$run/results.tar"
  local start; start=$(date +%s)
  timeout --foreground "${TLFS_TIMEOUT:-600}" qemu-system-x86_64 \
    -enable-kvm -cpu host -smp "${TLFS_SMP:-4}" -m "${TLFS_MEM:-4G}" \
    -nographic -no-reboot -kernel "$kernel" \
    -append "console=ttyS0 root=/dev/vda rw init=/opt/tlfs/init.sh panic=-1 loglevel=4" \
    -drive file="$image",if=virtio,format=raw,cache=unsafe,snapshot=on \
    -drive file="$run/test.img",if=virtio,format=raw,cache=unsafe,discard=${TLFS_DISCARD:-unmap}${TLFS_DISK_OPTS:-} \
    -drive file="$run/scratch.img",if=virtio,format=raw,cache=unsafe,discard=${TLFS_DISCARD:-unmap}${TLFS_DISK_OPTS:-} \
    -drive file="$run/payload.tar",if=virtio,format=raw,readonly=on \
    -drive file="$run/results.tar",if=virtio,format=raw \
    -drive file="$run/logwrites.img",if=virtio,format=raw,cache=unsafe \
    </dev/null >"$run/console.log" 2>&1 || true
  mkdir -p "$run/results" && tar -C "$run/results" -xf "$run/results.tar" 2>/dev/null || true
  grep -a "^tlfsxfs:" "$run/console.log" | sed 's/\r$//' || true
  echo "elapsed $(($(date +%s) - start)) s; console $run/console.log; results $run/results"
  grep -aq "^tlfsxfs: done" "$run/console.log" || return 1
  rm -f "$run/test.img" "$run/scratch.img" "$run/logwrites.img" "$run/results.tar"
}

expand_tests() {
  local want="" t
  while [ $# -gt 0 ]; do
    case "$1" in
    -g) want="$want $2"; shift 2 ;;
    *) echo "$1"; shift ;;
    esac
  done
  [ -n "$want" ] || return 0
  for g in $want; do
    awk -v g="$g" '!/^#/ { for (i = 2; i <= NF; i++) if ($i == g) { print "generic/" $1; break } }' \
      "$work/root/opt/xfstests/tests/generic/group.list"
    awk -v g="$g" '!/^#/ { for (i = 2; i <= NF; i++) if ($i == g) { print "tlfs/" $1; break } }' \
      "$root/tests/xfstests/tlfs/group.list"
  done | if [ -n "${TLFS_XFS_SLOW:-}" ]; then cat; else grep -vxF -f "$root/tests/xfstests/slow.list"; fi
}

plan_shards() {
  local n=$1
  shift
  expand_tests "$@" | sort -u | awk -v n="$n" -v times="$work/times" '
    BEGIN { while ((getline line < times) > 0) { split(line, f, " "); t[f[1]] = f[2] } }
    { name[NR] = $1; cost[NR] = ($1 in t) ? t[$1] : 10 }
    END {
      for (i = 1; i <= NR; i++) order[i] = i
      for (i = 2; i <= NR; i++) for (j = i; j > 1 && cost[order[j]] > cost[order[j - 1]]; j--) {
        k = order[j]; order[j] = order[j - 1]; order[j - 1] = k }
      for (i = 1; i <= NR; i++) {
        best = 0
        for (s = 1; s < n; s++) if (load[s] < load[best]) best = s
        load[best] += cost[order[i]]; part[best] = part[best] " " name[order[i]]
      }
      for (s = 0; s < n; s++) print part[s]
    }'
}

record_times() {
  local new; new=$(mktemp)
  grep -ah "^tlfsxfs: \(generic\|tlfs\)/[0-9]* " "$work"/shard*.log |
    awk '$3 ~ /^[0-9]+s$/ { sub(/s$/, "", $3); print $2, $3 } $3 == "[not" { print $2, 1 }' >"$new"
  cat "$new" "$work/times" 2>/dev/null | awk '!seen[$1]++' | sort >"$new.all"
  mv "$new.all" "$work/times"
  rm -f "$new"
}

wait_for_room() {
  local half=$(($(nproc) / 2))
  while [ "$(jobs -rp | wc -l)" -ge "${TLFS_PARALLEL:-4}" ] ||
    [ "$(cut -d. -f1 /proc/loadavg)" -ge "$half" ]; do
    sleep 5
  done
}

sharded() {
  local n=$1 s=0 i t
  shift
  local -a parts
  mapfile -t parts < <(plan_shards "$n" "$@")
  i=$(echo ${parts[@]} | wc -w)
  local start; start=$(date +%s)
  rm -f "$work"/shard*.log
  for ((s = 0; s < n; s++)); do
    [ -n "${parts[s]:-}" ] || continue
    wait_for_room
    TLFS_RUN="$work/shard$s" TLFS_MEM="${TLFS_MEM:-2G}" run ${parts[s]} >"$work/shard$s.log" 2>&1 &
  done
  wait
  record_times
  echo "tlfsxfs: $i test(s) in $n shard(s), $(($(date +%s) - start)) s"
  cat "$work"/shard*.log | grep -a "^tlfsxfs: generic\|^tlfsxfs: tlfs" | grep -av "not run" |
    grep -a "failed\|mismatch\|_check" || true
  grep -ah "^tlfsxfs: Failures:" "$work"/shard*.log | sed 's/^tlfsxfs: Failures://' | tr ' ' '\n' | grep . | sort |
    tr '\n' ' ' | sed 's/^/tlfsxfs: Failures: /' || true
  echo
  echo "tlfsxfs: not run $(grep -ach '\[not run\]' "$work"/shard*.log | paste -sd+ | bc)," \
    "shards without a summary: $(grep -L '^tlfsxfs: done' "$work"/shard*.log | wc -l)"
}

case "${1:-}" in
setup) setup ;;
image) make_image ;;
*) if [ "${TLFS_SHARDS:-1}" -gt 1 ]; then sharded "$TLFS_SHARDS" "$@"; else run "$@"; fi ;;
esac
