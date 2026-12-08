. /opt/tlfs/common.sh
read -r cfg </opt/tlfs/args
name=build-$cfg
case $cfg in
full) fresh_tlfs -o noautopolicy ;;
auto) fresh_tlfs -o autopolicy,inplace ;;
lines4k) mkfs.tlfs -f -l 4096 "$dev" >/dev/null && mount -t tlfs -o noautopolicy "$dev" "$mnt" ;;
ext4)
	fstype=ext4
	mkfs.ext4 -qF "$dev" && mount -t ext4 "$dev" "$mnt"
	;;
btrfs)
	fstype=btrfs
	mkfs.btrfs -qf "$dev" >/dev/null && mount -t btrfs "$dev" "$mnt"
	;;
*) false ;;
esac || { bad "mount $cfg"; finish; exit; }
cd "$mnt" || exit 1
metric unpack_seconds "$(timed tar xzf /opt/src/linux.tar.gz)"
cd ackernel || exit 1
t=$(timed sh -c 'git init -q && git add -A && git commit -qm base') ||
	bad "git import: $(tail -2 /tmp/timed.out | tr '\n' ' ')"
metric git_import_seconds "$t"
drop
metric git_status_cold_seconds "$(timed git status --porcelain)"
same "git sees no change" "$(git status --porcelain 2>&1 | wc -l)" 0
metric make_config_seconds "$(timed make -s O=build tinyconfig)"
metric clean_build_seconds "$(timed make -s O=build -j4)" || bad "clean build: $(tail -3 /tmp/timed.out | tr '\n' ' ')"
[ -f build/vmlinux ] && ok "vmlinux built" || bad "no vmlinux"
echo "/* touched */" >>kernel/fork.c
metric incremental_build_seconds "$(timed make -s O=build -j4)"
metric noop_build_seconds "$(timed make -s O=build -j4)"
git checkout -q kernel/fork.c
metric used_mib "$(df -m "$mnt" | awk 'NR == 2 { print $3 }')"
if [ "${fstype:-tlfs}" = tlfs ]; then
	echo "metric $name fork_o_versions $(tlfs log build/kernel/fork.o | wc -l)"
	echo "metric $name build_policy $(tlfs policy build | tr '\n' ' ')"
	tlfs df "$mnt" | sed "s/^/metric $name df /"
fi
metric make_clean_seconds "$(timed make -s O=build clean)"
same "git still clean after building" "$(git status --porcelain --untracked-files=no 2>&1)" ""
finish
