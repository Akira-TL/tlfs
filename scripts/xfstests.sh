#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
kbuild=${TLFS_KBUILD:-$root/../logs/kbuild-tlfs}
kernel=${TLFS_KERNEL:-$kbuild/arch/x86/boot/bzImage}
work=${TLFS_XFSTESTS:-$root/../logs/xfstests}
image="$work/root.img"

setup() {
  [ -d "$work/root/usr" ] || { echo "missing $work/root; create it with debootstrap first (docs/xfstests.md)"; exit 1; }
  [ -d "$work/src" ] || git clone --depth 1 https://git.kernel.org/pub/scm/fs/xfs/xfstests-dev.git "$work/src"
  git -C "$work/src" diff --quiet || git -C "$work/src" checkout -- .
  git -C "$work/src" apply "$root/tests/xfstests/tlfs.patch"
  sudo rm -rf "$work/root/opt/xfstests"
  sudo cp -a "$work/src" "$work/root/opt/xfstests"
  sudo chroot "$work/root" sh -c 'cd /opt/xfstests && make -j8' >"$work/build.log" 2>&1 || {
    tail -30 "$work/build.log"; exit 1; }
  for user in fsgqa fsgqa2 123456-fsgqa; do
    sudo chroot "$work/root" sh -c "id $user >/dev/null 2>&1 || useradd -m $user"
  done
  sudo chroot "$work/root" sh -c 'getent group fsgqa >/dev/null || groupadd fsgqa'
  sudo mkdir -p "$work/root/mnt/test" "$work/root/mnt/scratch" "$work/root/opt/tlfs"
  sudo cp "$root/tests/xfstests/init.sh" "$work/root/opt/tlfs/init.sh"
  sudo chmod +x "$work/root/opt/tlfs/init.sh"
  rm -f "$image"
  sudo mkfs.ext4 -q -F -L xfstests-root -d "$work/root" "$image" 4G
  sudo chown "$(id -u):$(id -g)" "$image"
  echo "root image ready: $image"
}

run() {
  local run="${TLFS_RUN:-$work/run}" args="${*:--g quick}"
  [ -f "$image" ] || { echo "missing $image; run $0 setup"; exit 1; }
  rm -rf "$run" && mkdir -p "$run/payload/opt/tlfs" "$run/payload/sbin"
  cp "$root/fs/tlfs/tlfs.ko" "$run/payload/opt/tlfs/"
  make -s -C "$kbuild" modules_install INSTALL_MOD_PATH="$run/payload/usr" INSTALL_MOD_STRIP=1 >"$run/modules.log" 2>&1
  cp "$root/logs/build/tools/mkfs.tlfs" "$root/logs/build/tools/fsck.tlfs" "$root/logs/build/tools/tlfs-debug" \
    "$run/payload/sbin/"
  cp "$root/tests/xfstests/init.sh" "$run/payload/opt/tlfs/init.sh"
  echo "$args" >"$run/payload/opt/tlfs/args"
  echo "${TLFS_WATCH:-0}" >"$run/payload/opt/tlfs/watch"
  mkdir -p "$run/payload/opt/xfstests/tests/tlfs"
  cp "$root"/tests/xfstests/tlfs/* "$run/payload/opt/xfstests/tests/tlfs/"
  env | grep -E "^TLFS_(REPLAY|FSX)_" | sed "s/^/export /" >"$run/payload/opt/tlfs/env" || true
  tar -C "$run/payload" -cf "$run/payload.tar" .
  truncate -s 4G "$run/test.img" "$run/scratch.img" "$run/logwrites.img"
  truncate -s 256M "$run/results.tar"
  local start; start=$(date +%s)
  timeout "${TLFS_TIMEOUT:-14400}" qemu-system-x86_64 -enable-kvm -cpu host -smp "${TLFS_SMP:-4}" -m "${TLFS_MEM:-4G}" \
    -nographic -no-reboot -kernel "$kernel" \
    -append "console=ttyS0 root=/dev/vda rw init=/opt/tlfs/init.sh panic=-1 loglevel=4" \
    -drive file="$image",if=virtio,format=raw,cache=unsafe,snapshot=on \
    -drive file="$run/test.img",if=virtio,format=raw,cache=unsafe \
    -drive file="$run/scratch.img",if=virtio,format=raw,cache=unsafe \
    -drive file="$run/payload.tar",if=virtio,format=raw,readonly=on \
    -drive file="$run/results.tar",if=virtio,format=raw \
    -drive file="$run/logwrites.img",if=virtio,format=raw,cache=unsafe \
    </dev/null >"$run/console.log" 2>&1 || true
  mkdir -p "$run/results" && tar -C "$run/results" -xf "$run/results.tar" 2>/dev/null || true
  grep -a "^tlfsxfs:" "$run/console.log" | sed 's/\r$//' || true
  echo "elapsed $(($(date +%s) - start)) s; console $run/console.log; results $run/results"
  grep -aq "^tlfsxfs: done" "$run/console.log"
}

case "${1:-}" in
setup) setup ;;
*) run "$@" ;;
esac
