dev=/dev/vdc
mnt=/mnt/scratch
mkfs.tlfs -f -s 16777216 $dev >/dev/null
mount -t tlfs $dev $mnt
mkdir -p $mnt/a/b/c $mnt/d $mnt/text
for i in $(seq 1 120); do head -c $((i * 97)) /dev/urandom >$mnt/a/f$i; done
for i in $(seq 1 30); do seq 1 $((i * 20)) >$mnt/text/t$i; done
for round in 1 2 3; do
	for i in $(seq 1 3 30); do sed -i "s/^$round\$/changed $round/" $mnt/text/t$i; done
	sync
	sleep 2
done
for i in $(seq 1 20); do setfattr -n user.k$i -v "value $i" $mnt/a/f$i; done
setfattr -n user.big -v "$(head -c 3000 /dev/zero | tr '\0' x)" $mnt/a/f1
for i in $(seq 1 10); do ln -s ../a/f$i $mnt/d/l$i; ln $mnt/a/f$i $mnt/a/b/h$i; done
dd if=/dev/urandom of=$mnt/a/b/c/big bs=64k count=40 status=none
fallocate -l 1M $mnt/d/pre
truncate -s 5M $mnt/d/sparse
for i in $(seq 1 10); do mv $mnt/a/f$((i + 100)) $mnt/d/m$i; rm $mnt/a/f$((i + 50)); done
cp $mnt/text/t5 $mnt/text/t5.new && mv $mnt/text/t5.new $mnt/text/t5
tlfs snapshot create fuzz $mnt/text >/dev/null 2>&1
mkdir $mnt/z && tlfs policy --compress full $mnt/z && seq 1 60000 >$mnt/z/text && sync
printf 'patched' | dd of=$mnt/z/text bs=1 seek=70000 conv=notrunc status=none
tlfs branch create -r frozen $mnt >/dev/null
sync
sleep 3
umount $mnt
fsck.tlfs $dev
mkdir -p results
dd if=$dev of=results/template.img bs=1M count=16 status=none
echo "FUZZ template done"
