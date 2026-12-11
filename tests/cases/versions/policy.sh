. /lib.sh
DISK=/dev/vdb
fresh
mount -t tlfs -o commit=600,inplace "$DISK" "$MNT" || fail "mount failed"
cd "$MNT" || fail "cd failed"
check() { sync && fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck after $1"; }; }
saves() { tlfs log "$1" | wc -l; }
save2() { echo "$2-1" >"$1" && echo "$2-2" >"$1" || fail "saving $1 failed"; }

mkdir db && tlfs policy no-history db || fail "setting no-history on db failed"
expect_eq "$(tlfs policy db)" "no-history set-here" "policy set on the directory"
expect_eq "$(tlfs policy .)" "full" "policy of the parent"
echo a >db/f && echo b >db/f && echo c >db/f && sync || fail "saving db/f failed"
expect_eq "$(tlfs policy db/f)" "no-history from /mnt/db" "policy inherited by a new file"
expect_eq "$(saves db/f)" "0" "versions of a file in a no-history directory"
tlfs blame db/f >/dev/null 2>&1 && fail "a no-history file has line records"
mkdir db/sub && expect_eq "$(tlfs policy db/sub)" "no-history from /mnt/db" "policy inherited by a new directory"
expect_eq "$(saves db)" "0" "changes kept by a no-history directory"
rm db/f && echo x >db/f || fail "deleting and creating in db failed"
expect_eq "$(saves db/f)" "0" "a deleted no-history file is not kept"

save2 g g
tlfs policy no-history g || fail "setting no-history on g failed"
save2 g h
expect_eq "$(saves g)" "2" "versions recorded before switching are kept"
expect_eq "$(tlfs cat -v 1 g)" "g-1" "version 1 of g"
expect_eq "$(tlfs cat -v 2 g)" "g-2" "version 2 of g"
expect_eq "$(cat g)" "h-2" "current content of g"
check "switching a file to no-history"

mkdir -p t/a/b && save2 t/x x && save2 t/a/y y && save2 t/a/b/z z || fail "setting up t failed"
tlfs policy full t/a/b || fail "setting full on t/a/b failed"
tlfs policy no-history t || fail "setting no-history on t failed"
expect_eq "$(tlfs policy t/x)" "no-history from /mnt/t" "existing file below the changed directory"
expect_eq "$(tlfs policy t/a/y)" "no-history from /mnt/t" "existing file two levels below"
expect_eq "$(tlfs policy t/a/b)" "full set-here" "a directory set on its own keeps its policy"
expect_eq "$(tlfs policy t/a/b/z)" "full from /mnt/t/a/b" "files below a directory set on its own keep theirs"
save2 t/x x2 && save2 t/a/y y2 && save2 t/a/b/z z2
expect_eq "$(saves t/x)" "2" "no new versions after switching the directory"
expect_eq "$(saves t/a/y)" "2" "no new versions two levels below"
expect_eq "$(saves t/a/b/z)" "4" "versions continue below a directory set on its own"
expect_eq "$(cat t/a/y)" "y2-2" "content below the switched directory"
tlfs policy inherit t/a/b || fail "clearing the policy of t/a/b failed"
expect_eq "$(tlfs policy t/a/b)" "no-history from /mnt/t" "a cleared directory inherits again"
expect_eq "$(tlfs policy t/a/b/z)" "no-history from /mnt/t" "files below a cleared directory inherit again"
touch t/a/m && mv t/a/m m || fail "moving t/a/m out failed"
expect_eq "$(tlfs policy m)" "full" "a file moved out takes the policy of its new directory"
mv m t/a/m && expect_eq "$(tlfs policy t/a/m)" "no-history from /mnt/t" "a file moved back takes the policy again"
tlfs policy full t || fail "setting full on t failed"
expect_eq "$(tlfs policy t/a/y)" "full from /mnt/t" "switching back reaches existing files"
save2 t/a/y y3
expect_eq "$(saves t/a/y)" "4" "versions resume after switching back"
tlfs policy no-history t/a/b && tlfs policy -R full t || fail "forcing full on t failed"
expect_eq "$(tlfs policy t)" "full set-here forced" "a forced directory"
expect_eq "$(tlfs policy t/a/b)" "full from /mnt/t forced" "a forced ancestor overrides a direct setting"
expect_eq "$(tlfs policy t/a/b/z)" "full from /mnt/t forced" "files below follow the forced ancestor"
tlfs policy full t || fail "dropping the force on t failed"
expect_eq "$(tlfs policy t/a/b)" "no-history set-here" "the direct setting returns after dropping the force"
tlfs policy inherit t/a/b || fail "clearing t/a/b again failed"
check "switching a directory"

as() { u=$1; shift; tlfs-test as "$u" "$@"; }
mkdir -p P/Q && touch P/m P/o P/Q/mq P/Q/oq && chown 1000 P P/m P/Q/mq && chown 1001 P/o P/Q P/Q/oq ||
	fail "setup of P failed"
as 1001 tlfs policy full P/o && as 1000 tlfs policy -R no-history P || fail "forcing as the owner of P failed"
expect_eq "$(tlfs policy P/m)" "no-history from /mnt/P forced" "the owner's file follows the force"
expect_eq "$(tlfs policy P/Q/mq)" "no-history from /mnt/P forced" "the owner's file below another user's directory"
expect_eq "$(tlfs policy P/Q/oq)" "no-history from /mnt/P" "another user's file only inherits the setting"
expect_eq "$(tlfs policy P/o)" "full set-here" "another user's own setting stays"
as 1001 tlfs policy full P/Q/oq || fail "another user setting back their file failed"
expect_eq "$(tlfs policy P/Q/oq)" "full set-here" "another user set their file back"
chown 1000 P/Q/oq && expect_eq "$(tlfs policy P/Q/oq)" "no-history from /mnt/P forced" "the force after a chown"
tlfs policy -R no-history P && expect_eq "$(tlfs policy P/o)" "no-history from /mnt/P forced" "an admin force" ||
	fail "forcing P as root failed"
check "forcing only the owner's objects"

mkdir raw && tlfs-test flags raw 0x00800000 || fail "setting no-copy-on-write on raw failed"
expect_eq "$(tlfs policy raw)" "no-history set-here in-place" "policy shown for a no-copy-on-write directory"
dd if=/dev/urandom of=raw/img bs=1M count=4 2>/dev/null && sync || fail "writing raw/img failed"
before=$(tlfs-test where raw/img | tr '\n' ' ')
overwrite() { dd if=/dev/urandom of="$1" bs=4k count=64 seek=100 conv=notrunc 2>/dev/null && sync; }
overwrite raw/img || fail "overwriting raw/img failed"
expect_eq "$(tlfs-test where raw/img | tr '\n' ' ')" "$before" "blocks after overwriting in place"
dd if=/dev/urandom of=db/img bs=1M count=4 2>/dev/null && sync || fail "writing db/img failed"
before=$(tlfs-test where db/img | tr '\n' ' ')
overwrite db/img || fail "overwriting db/img failed"
[ "$(tlfs-test where db/img | tr '\n' ' ')" != "$before" ] || fail "a no-history file was overwritten in place"
cp raw/img /tmp/img && cp db/img /tmp/dbimg || fail "copying the images failed"
cd / && umount "$MNT" && mount -t tlfs "$DISK" "$MNT" || fail "remount failed"
cmp /tmp/img "$MNT/raw/img" || fail "in-place data after remount"
cmp /tmp/dbimg "$MNT/db/img" || fail "no-history data after remount"
expect_eq "$(tlfs policy "$MNT/db")" "no-history set-here" "policy after remount"
expect_eq "$(tlfs policy "$MNT/db/sub")" "no-history from /mnt/db" "inherited policy after remount"
expect_eq "$(tlfs policy "$MNT/t/a/b/z")" "full from /mnt/t" "default policy after remount"
umount "$MNT" || fail "umount failed"
fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck at the end"; }
