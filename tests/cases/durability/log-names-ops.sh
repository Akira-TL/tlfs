. /lib.sh
DISK=/dev/vdb

begin() {
  fresh
  mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
  mkdir "$MNT/d" && echo old >"$MNT/d/keep" && sync || fail "setup failed"
}

crash() {
  tlfs-test fsync "$1" || fail "fsync of $1 failed"
  tlfs-test copy-direct "$DISK" /dev/vda || fail "copying the crash image failed"
  umount "$MNT" || fail "umount failed"
  before=$(dmesg | wc -l)
  mount -t tlfs /dev/vda "$MNT" || fail "mounting the crash image failed ($2)"
  replayed=$(dmesg | tail -n +$((before + 1)) | grep -c "replayed [1-9][0-9]* log record")
  [ -n "$3" ] || [ "$replayed" -gt 0 ] || fail "no log replay ($2)"
}

finish() {
  umount "$MNT" || fail "umount of the crash image failed ($1)"
  fsck.tlfs /dev/vda >/tmp/fsck.out || { head -20 /tmp/fsck.out; fail "fsck not clean ($1)"; }
}

list() { ls "$1" | tr '\n' ' '; }

begin
echo new >"$MNT/d/created"
crash "$MNT/d/created" create
expect_eq "$(list "$MNT/d")" "created keep " "entries after create"
expect_eq "$(cat "$MNT/d/created")" "new" "content after create"
finish create

begin
mkdir -p "$MNT/d/a/b" && echo deep >"$MNT/d/a/b/f"
crash "$MNT/d/a/b/f" "new directories"
expect_eq "$(cat "$MNT/d/a/b/f")" "deep" "content in new directories"
expect_eq "$(stat -c %h "$MNT/d/a")" "3" "link count of a new directory"
finish "new directories"

begin
mv "$MNT/d/keep" "$MNT/d/moved"
crash "$MNT/d/moved" rename
expect_eq "$(list "$MNT/d")" "moved " "entries after rename"
finish rename

begin
echo other >"$MNT/d/victim" && sync && echo winner >"$MNT/d/src" && mv "$MNT/d/src" "$MNT/d/victim"
crash "$MNT/d/victim" "rename over" takeover
expect_eq "$(list "$MNT/d")" "keep victim " "entries after rename over"
expect_eq "$(cat "$MNT/d/victim")" "winner" "content after rename over"
finish "rename over"

begin
ln "$MNT/d/keep" "$MNT/d/twin"
crash "$MNT/d/keep" link
expect_eq "$(list "$MNT/d")" "keep twin " "entries after link"
expect_eq "$(stat -c %h "$MNT/d/keep")" "2" "link count after link"
finish link

begin
ln "$MNT/d/keep" "$MNT/d/twin" && sync && rm "$MNT/d/twin"
crash "$MNT/d/keep" unlink
expect_eq "$(list "$MNT/d")" "keep " "entries after unlink"
expect_eq "$(stat -c %h "$MNT/d/keep")" "1" "link count after unlink"
finish unlink
