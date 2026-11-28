. /lib.sh
DISK=/dev/vdb
P=/sys/module/tl_stub/parameters
[ -f /tl_stub.ko ] || { echo "skipped: the kernel has the real tl functions, no stand-in"; exit 0; }
rmmod tlfs && insmod /tl_stub.ko boss=2 worker=3 && insmod /tlfs.ko || fail "loading the stand-in failed"
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
cd "$MNT" || fail "cd failed"
check() { sync && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after $1"; }; }
as() { u=$1; shift; tlfs-test as "$u" "$@" >/dev/null 2>&1; }
A2=$((0x70000002)) A3=$((0x70000003)) B2=$((0x70000000 + 2000 + 2))

mkdir work && chmod 777 work || fail "setup failed"
as $A3 sh -c 'echo a >work/a && chmod 600 work/a' || fail "an agent cannot create a file"
expect_eq "$(stat -c %u work/a)" "$A3" "owner of an agent file"
as 1000 sh -c 'cat work/a && echo b >>work/a' || fail "the owning user cannot use its agent's file"
as 1001 cat work/a && fail "another user can read the agent's file"
as $A2 cat work/a || fail "the superior agent cannot read its worker's file"
as $B2 cat work/a && fail "another user's agent can read the file"
as 1000 tlfs acl set owner::rw everyone::r work/a || fail "the owning user cannot set the list"
as 1001 cat work/a || fail "the list set by the owning user is not in effect"

mkdir shared && tlfs acl set owner::rwxl everyone::xl user:$A2:rwxl shared || fail "shared list failed"
as $A2 sh -c 'echo x >shared/x' || fail "a listed agent cannot create"
expect_eq "$(tlfs acl get shared/x | grep -c "user:$A2:rwxl")" "1" "an agent inherits the whole list"
echo y >shared/y && expect_eq "$(tlfs acl get shared/y | grep -c "user:$A2")" "0" "a user inherits marked entries only"

echo s >secret && chmod 600 secret && echo p >plain && chmod 600 plain || fail "setup of private files failed"
tlfs acl set owner::rw secret || fail "secret list failed"
as $A2 cat secret && fail "an agent read a private file without a grant"
as $A2 cat plain && fail "an agent read a private plain file without a grant"
[ "$(cat $P/denials)" -ge 2 ] || fail "denials were not reported: $(cat $P/denials)"
n=$(cat $P/denials)
as 1001 cat plain
expect_eq "$n" "$(cat $P/denials)" "a non-agent denial is not reported"
echo "$(stat -c %i secret)" >$P/granted_ino && as $A2 cat secret || fail "a granted agent cannot read"
echo "$(stat -c %i plain)" >$P/granted_ino && as $A2 cat plain || fail "a grant does not cover a plain file"
check "agent access"

cd / && umount "$MNT" && rmmod tlfs && rmmod tl_stub && insmod /tlfs.ko || fail "restoring the module failed"
