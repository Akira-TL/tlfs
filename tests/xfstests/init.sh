#!/bin/bash
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
mkdir -p /dev/pts /dev/shm
mount -t devpts devpts /dev/pts
mount -t tmpfs tmpfs /dev/shm
mount -t tmpfs tmpfs /tmp
mount -t tmpfs tmpfs /run
hostname tlfs-test
ip link set lo up
tar -C / -xf /dev/vdd
insmod /opt/tlfs/tlfs.ko || echo "tlfsxfs: FAIL insmod"
mkfs.tlfs /dev/vdb >/dev/null || echo "tlfsxfs: FAIL mkfs of the test device"
cat >/opt/xfstests/local.config <<'EOF'
export FSTYP=tlfs
export TEST_DEV=/dev/vdb
export TEST_DIR=/mnt/test
export SCRATCH_DEV=/dev/vdc
export SCRATCH_MNT=/mnt/scratch
EOF
cd /opt/xfstests || exit 1
read -r args </opt/tlfs/args
./check $args 2>&1 | tee /tmp/check.log | sed -u 's/^/tlfsxfs: /'
mkdir -p results && cp /tmp/check.log results/
dmesg >results/dmesg.log
tar -cf /dev/vde results
sync
echo "tlfsxfs: done"
poweroff -f
