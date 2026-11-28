. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
cd "$MNT" || fail "cd failed"
check() { sync && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after $1"; }; }
free_kib() { sync && tlfs df . | awk 'NR == 1 { print $5 }'; }

mkdir d && tlfs policy no-history d || fail "setting no-history on d failed"
dd if=/dev/urandom of=d/big bs=1M count=8 2>/dev/null || fail "writing d/big failed"
seq 1 2000 >small && sync || fail "writing small failed"
free0=$(free_kib)
tlfs branch list . | awk '{ print $3 }' >/tmp/names0
names0=$(tr '\n' ' ' </tmp/names0)
base=$(wc -l </tmp/names0)
i=1
while [ $i -le 100 ]; do
	tlfs branch create "b$i" . >/dev/null || fail "creating branch b$i failed"
	i=$((i + 1))
done
expect_eq "$(tlfs branch list . | wc -l)" "$((base + 100))" "branches listed"
free1=$(free_kib)
[ $((free0 - free1)) -le 256 ] || fail "100 branches took $((free0 - free1)) KiB"
expect_eq "$(tlfs branch create -p 2 nested . | awk '{ print $1 }')" "branch" "creating a nested branch"
expect_eq "$(tlfs branch list . | awk '$3 == "nested" { print $5 }')" "2" "parent of the nested branch"
tlfs branch create b1 . >/dev/null 2>&1 && fail "a branch with a used name was created"
tlfs branch create main . >/dev/null 2>&1 && fail "a branch named main was created"
tlfs branch delete main . >/dev/null 2>&1 && fail "the main branch was deleted"
tlfs-test as 1000 tlfs branch create user . >/dev/null 2>&1 && fail "an ordinary user created a branch"
check "creating branches"

cd / && umount "$MNT" && mount -t tlfs -o commit=600 "$DISK" "$MNT" && cd "$MNT" || fail "remount failed"
expect_eq "$(tlfs branch list . | wc -l)" "$((base + 101))" "branches after remount"
rm d/big && seq 1 3000 >small || fail "changing the main branch failed"
free2=$(free_kib)
[ "$free2" -lt $((free0 + 4096)) ] || fail "space of d/big came back while branches still hold it"
tlfs branch list . | awk '{ print $3 }' | grep -vxF -f /tmp/names0 >/tmp/names
while read -r name; do
	tlfs branch delete "$name" . || fail "deleting branch $name failed"
done </tmp/names
expect_eq "$(tlfs branch list . | awk '{ print $3 }' | tr '\n' ' ')" "$names0" "branches after deleting"
free3=$(free_kib)
[ "$free3" -ge $((free0 + 8192 - 512)) ] || fail "space after deleting the branches: $free3 KiB, at the start $free0"
check "deleting branches"

tlfs branch create crash . >/dev/null || fail "creating the branch crash failed"
tlfs-test copy-direct "$DISK" /dev/vda || fail "copying the crash image failed"
cd / && umount "$MNT" || fail "umount failed"
mount -t tlfs /dev/vda "$MNT" || fail "mounting the crash image failed"
expect_eq "$(tlfs branch list "$MNT" | awk '{ print $3 }' | tr '\n' ' ')" "${names0}crash " "branches after a crash"
umount "$MNT" && fsck.tlfs /dev/vda >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck of the crash image"; }
