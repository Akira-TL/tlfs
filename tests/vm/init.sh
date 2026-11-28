#!/bin/busybox sh
/bin/busybox --install -s /bin
export PATH=/bin
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
mount -t tmpfs tmpfs /tmp
insmod /tlfs.ko || echo "tlfstest: FAIL insmod"
splat='WARNING:|BUG:|KASAN|lockdep|possible recursive locking|circular locking'
splat="$splat|suspicious RCU|Oops|general protection|refcount_t:|list_(add|del) corruption"
for t in /cases/*.sh; do
  name=$(basename "$t" .sh)
  base=$(dmesg | wc -l)
  if sh "$t" >/tmp/out 2>&1; then
    echo "tlfstest: PASS $name"
  else
    echo "tlfstest: FAIL $name"
    sed 's/^/  | /' /tmp/out
  fi
  cd / && umount "/mnt" 2>/dev/null
  umount /real 2>/dev/null
  if dmesg | tail -n +$((base + 1)) | grep -E "$splat" >/tmp/splat; then
    echo "tlfstest: FAIL splat in $name"
    sed 's/^/  ! /' /tmp/splat
  fi
done
echo "tlfstest: done"
poweroff -f
