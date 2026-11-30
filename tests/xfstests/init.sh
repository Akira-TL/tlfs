#!/bin/bash
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
if [ -z "$TLFS_PAYLOAD" ]; then
  mount -t proc proc /proc
  mount -t sysfs sysfs /sys
  mount -t devtmpfs devtmpfs /dev
  tar -C / -xf /dev/vdd
  export TLFS_PAYLOAD=1
  exec /opt/tlfs/init.sh
fi
mkdir -p /dev/pts /dev/shm
mount -t devpts devpts /dev/pts
mount -t tmpfs tmpfs /dev/shm
mount -t tmpfs tmpfs /tmp
mount -t tmpfs tmpfs /run
ln -sf /proc/self/fd /dev/fd
ln -sf /proc/self/fd/0 /dev/stdin
ln -sf /proc/self/fd/1 /dev/stdout
ln -sf /proc/self/fd/2 /dev/stderr
hostname tlfs-test
ip link set lo up
mkdir -p /usr/local/sbin
printf '#!/bin/sh\nexec /usr/sbin/dmsetup --noudevsync "$@"\n' >/usr/local/sbin/dmsetup
chmod +x /usr/local/sbin/dmsetup
/usr/lib/systemd/systemd-udevd --daemon
udevadm trigger --action=add
udevadm settle
insmod /opt/tlfs/tlfs.ko || echo "tlfsxfs: FAIL insmod"
mkfs.tlfs -f /dev/vdb >/dev/null || echo "tlfsxfs: FAIL mkfs of the test device"
cat >/opt/xfstests/local.config <<'EOF'
export FSTYP=tlfs
export TEST_DEV=/dev/vdb
export TEST_DIR=/mnt/test
export SCRATCH_DEV=/dev/vdc
export SCRATCH_MNT=/mnt/scratch
export LOGWRITES_DEV=/dev/vdf
EOF
watch=$(cat /opt/tlfs/watch 2>/dev/null || echo 0)
[ "$watch" -gt 0 ] && (while sleep "$watch"; do
  echo w >/proc/sysrq-trigger
  echo l >/proc/sysrq-trigger
  dmesg | tail -n 300 | sed "s/^/tlfsxfs-watch: /" >/dev/console
  ps -eo pid,stat,wchan:32,args | sed "s/^/tlfsxfs-watch: /" >/dev/console
done) &
cd /opt/xfstests || exit 1
read -r args </opt/tlfs/args
. /opt/tlfs/env
if [ -f /opt/tlfs/job ]; then
  bash /opt/tlfs/job 2>&1 | tee /tmp/check.log | sed -u 's/^/tlfsxfs: /'
else
  keyctl session - ./check $args 2>&1 | tee /tmp/check.log | sed -u 's/^/tlfsxfs: /'
fi
mkdir -p results && cp /tmp/check.log results/
dmesg >results/dmesg.log
tar -cf /dev/vde results
sync
echo "tlfsxfs: done"
poweroff -f 2>/dev/null || { echo 1 >/proc/sys/kernel/sysrq; echo o >/proc/sysrq-trigger; }
