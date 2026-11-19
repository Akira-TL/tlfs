#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
kbuild=${TLFS_KBUILD:-$root/../logs/kbuild-tlfs}
kernel=${TLFS_KERNEL:-$kbuild/arch/x86/boot/bzImage}
busybox=${BUSYBOX:-$(command -v busybox)}
work="${TLFS_TEST_RUN:-$root/logs/test}"
rm -rf "$work" && mkdir -p "$work/initramfs"/{bin,dev,proc,sys,tmp,mnt,cases,extra}
cd "$work/initramfs"
cp "$busybox" bin/busybox
tools="$root/logs/build/tools"
cp "$tools/mkfs.tlfs" "$tools/fsck.tlfs" "$tools/tlfs-test" "$tools/tlfs-debug" "$tools/tlfs" bin/
cp "$root/fs/tlfs/tlfs.ko" tlfs.ko
cp "$root/tests/lib.sh" lib.sh
[ -n "${TLFS_EXTRA:-}" ] && cp -r "$TLFS_EXTRA"/. extra/
if [ $# -gt 0 ]; then
  for name in "$@"; do
    src="$root/tests/cases/$name.sh"
    [ -f "$src" ] || src="$root/tests/bench/$name.sh"
    cp "$src" cases/
  done
else
  cp "$root"/tests/cases/*.sh cases/
fi
cp "$root/tests/init.sh" init && chmod +x init
find . | cpio -o -H newc --quiet | gzip -1 >"$work/initramfs.cpio.gz"
cd "$work"
truncate -s "${TLFS_DISK_A:-1G}" disk-a.img && truncate -s 64M disk-b.img
start=$(date +%s)
timeout "${TLFS_TIMEOUT:-600}" qemu-system-x86_64 -enable-kvm -cpu host -smp "${TLFS_SMP:-4}" -m "${TLFS_MEM:-2G}" \
  -nographic -no-reboot -kernel "$kernel" -initrd initramfs.cpio.gz \
  -append "console=ttyS0 panic=-1 loglevel=4" \
  -drive file=disk-a.img,if=virtio,format=raw,cache=unsafe,discard=unmap \
  -drive file=disk-b.img,if=virtio,format=raw,cache=unsafe,discard=unmap \
  </dev/null >console.log 2>&1 || true
grep -ao "tlfstest: .*" console.log | sed 's/\r$//' | tee results.txt
echo "elapsed $(($(date +%s) - start)) s, console log $work/console.log"
grep -q "^tlfstest: done" results.txt || { echo "tlfstest: FAIL run did not finish"; exit 1; }
! grep -q "^tlfstest: FAIL" results.txt
