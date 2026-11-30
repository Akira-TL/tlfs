. /lib.sh
fresh
mount -t tlfs -o commit=600 "$DISK" "$MNT" || fail "mount failed"
mkfs.tlfs /dev/vdb >/dev/null && mkdir -p /r && mount -t tlfs -o commit=600 /dev/vdb /r || fail "second volume"
id_of() { tlfs branch list "$1" | awk -v n="$2" '$3 == n { print $2 }'; }
describe() {
	(cd "$1" && find . ! -name . | sort | while read -r p; do
		stat -c '%n %F %a %u %g %h %Y' "$p"
		[ -L "$p" ] && readlink "$p"
		[ -f "$p" ] && [ ! -L "$p" ] && stat -c '%s' "$p" && md5sum <"$p"
		for x in $(tlfs-test listxattr "$p" 2>/dev/null); do echo "$x=$(tlfs-test getxattr "$p" "$x")"; done
	done)
}
same_tree() {
	describe "$1" >/tmp/want && describe "$2" >/tmp/got || fail "describing trees"
	cmp /tmp/want /tmp/got || { diff /tmp/want /tmp/got | head -20; fail "received tree differs $3"; }
}
received() {
	rm -rf "/r/$1" && tlfs worktree add -b "$1" -f "$(id_of /r "$2")" /r/dst "/r/$1" >/dev/null ||
		fail "opening the received branch $2"
}

cd "$MNT" && mkdir -p src/d1/d2 src/e outside/od || fail "mkdir failed"
seq 1 5000 >src/d1/a && dd if=/dev/urandom of=src/d1/d2/bin bs=1k count=300 2>/dev/null || fail "writing files"
echo small >src/s && ln src/s src/e/hard && ln -s ../s src/e/link && mkfifo src/fifo || fail "links"
echo x >src/x && echo y >src/y && seq 1 100 >outside/od/inner || fail "more files"
mkdir -p src/p src/q src/u/v && echo p >src/p/f && echo q >src/q/f && echo v >src/u/v/f || fail "dirs to swap"
dd if=/dev/urandom of=src/sparse bs=4k count=3 seek=200 2>/dev/null || fail "sparse file"
chmod 640 src/d1/a && chown 1000:1000 src/e && tlfs-test setxattr src/s user.k v1 || fail "attributes"
touch -d @1000000000 src/d1/a && sync || fail "times"
tlfs branch create -r s1 . >/dev/null || fail "freezing s1"
mkdir /r/dst && tlfs send s1 src >/tmp/full || fail "full send"
tlfs receive /r/dst </tmp/full || fail "full receive"
tlfs branch list /r | grep -q " s1 .* readonly$" || fail "received branch is not read-only"
received view1 s1
same_tree src /r/view1 "after a full send"
cp /tmp/got /tmp/view1

mv src/d1/a src/e/a2 && mv src/x src/t && mv src/y src/x && mv src/t src/y || fail "renames"
mv src/d1/d2 src/e/moved && rm src/fifo && mv outside/od src/od && mv src/e/moved outside/gone || fail "moves"
dd if=/dev/urandom of=src/d1/d2b bs=1k count=8 2>/dev/null && echo more >>src/e/a2 || fail "new data"
truncate -s 4096 src/sparse && mkdir -p src/n/m && echo new >src/n/m/f && ln src/e/a2 src/n/a3 || fail "new"
chmod 600 src/s && tlfs-test setxattr src/s user.k v2 && tlfs-test setxattr src/y user.only y || fail "attrs"
rm src/x && mkdir src/x && echo inside >src/x/z && sync || fail "type change"
mv src/p src/tmp && mv src/q src/p && mv src/tmp src/q && mv src/u/v src/v && mv src/u src/v/u || fail "dir swaps"
tlfs branch create -r s2 . >/dev/null || fail "freezing s2"
tlfs send -p s1 s2 src >/tmp/inc || fail "incremental send"
[ "$(stat -c %s /tmp/inc)" -lt $(($(stat -c %s /tmp/full) / 4)) ] || fail "incremental stream is not small"
tlfs receive /r/dst </tmp/inc || fail "incremental receive"
received view2 s2
same_tree src /r/view2 "after an incremental send"
describe /r/view1 | cmp - /tmp/view1 || fail "the first received branch changed"
mkdir /r/other && tlfs send -p s1 s2 src | tlfs receive /r/other 2>/dev/null && fail "receiving twice succeeded"
cd / && umount /r && umount "$MNT" || fail "umount"
fsck.tlfs /dev/vdb >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck of the receiving volume"; }
fsck.tlfs "$DISK" >/tmp/fsck.out || { cat /tmp/fsck.out; fail "fsck of the sending volume"; }
