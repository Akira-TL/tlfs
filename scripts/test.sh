#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
kbuild=${TLFS_KBUILD:-$root/../logs/kbuild-tlfs}
kernel=${TLFS_KERNEL:-$kbuild/arch/x86/boot/bzImage}
busybox=${BUSYBOX:-$(command -v busybox)}
work="${TLFS_TEST_RUN:-$root/logs/test}"
shards=${TLFS_TEST_SHARDS:-2}
cases() { find "$@" -name '*.sh' -printf '%f\n' | sed 's/\.sh$//' | sort; }
if [ "${1:-}" = "-g" ]; then
  shift
  mapfile -t all < <(cases "${@/#/$root/tests/cases/}")
  set -- "${all[@]}"
elif [ $# -eq 0 ]; then
  mapfile -t all < <(cases "$root/tests/cases")
fi
if [ -n "${all+x}" ] && [ "$shards" -gt 1 ]; then
  rm -rf "$work"-*
  for ((s = 0; s < shards; s++)); do
    part=()
    for ((i = s; i < ${#all[@]}; i += shards)); do part+=("${all[i]}"); done
    TLFS_TEST_RUN="$work-$s" TLFS_TEST_SHARDS=1 bash "$0" "${part[@]}" >"$work-$s.log" 2>&1 &
  done
  wait || true
  cat "$work"-*.log | grep "^tlfstest: \(PASS\|FAIL\)" | sort
  grep -h "^elapsed" "$work"-*.log
  done=$(grep -l '^tlfstest: done' "$work"-*/results.txt | wc -l)
  ! grep -q "^tlfstest: FAIL" "$work"-*.log && [ "$done" -eq "$shards" ]
  exit
fi
rm -rf "$work" && mkdir -p "$work/initramfs"/{bin,dev,proc,sys,tmp,mnt,cases,extra}
cd "$work/initramfs"
cp "$busybox" bin/busybox
tools="$root/logs/build/tools"
cp "$tools/mkfs.tlfs" "$tools/fsck.tlfs" "$tools/tlfs-test" "$tools/tlfs-debug" "$tools/tlfs" "$tools/tlfs-fuzz" bin/
cp "$root/fs/tlfs/tlfs.ko" tlfs.ko
[ ! -f "$root/tests/tl-stub/tl_stub.ko" ] || cp "$root/tests/tl-stub/tl_stub.ko" tl_stub.ko
cp "$root/tests/vm/lib.sh" lib.sh
[ -n "${TLFS_EXTRA:-}" ] && cp -r "$TLFS_EXTRA"/. extra/
if [ $# -gt 0 ]; then
  for name in "$@"; do
    src=$(find "$root/tests/cases" -name "$name.sh")
    [ -f "$src" ] || src="$root/tests/bench/$name.sh"
    cp "$src" cases/
  done
else
  find "$root/tests/cases" -name '*.sh' -exec cp {} cases/ \;
fi
cp "$root/tests/vm/init.sh" init && chmod +x init
[ -z "${TLFS_IN_WORKTREE:-}" ] || touch worktree-mode
find . | cpio -o -H newc --quiet | gzip -1 >"$work/initramfs.cpio.gz"
cd "$work"
truncate -s "${TLFS_DISK_A:-1G}" disk-a.img && truncate -s 64M disk-b.img
start=$(date +%s)
timeout --foreground "${TLFS_TIMEOUT:-600}" qemu-system-x86_64 \
  -enable-kvm -cpu host -smp "${TLFS_SMP:-4}" -m "${TLFS_MEM:-2G}" \
  -nographic -no-reboot -kernel "$kernel" -initrd initramfs.cpio.gz \
  -append "console=ttyS0 panic=-1 loglevel=4" \
  -drive file=disk-a.img,if=virtio,format=raw,cache=unsafe,discard=unmap \
  -drive file=disk-b.img,if=virtio,format=raw,cache=unsafe,discard=unmap \
  </dev/null >console.log 2>&1 || true
grep -ao "tlfstest: .*" console.log | sed 's/\r$//' | tee results.txt
echo "elapsed $(($(date +%s) - start)) s, console log $work/console.log"
grep -q "^tlfstest: done" results.txt || { echo "tlfstest: FAIL run did not finish"; exit 1; }
! grep -q "^tlfstest: FAIL" results.txt
