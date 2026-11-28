. /opt/tlfs/common.sh
export PATH=/opt/bench/rust/bin:$PATH CARGO_HOME=/tmp/cargo CARGO_TERM_QUIET=true
nfiles=20000
cargo_in() { (cd "$mnt/rg" && cargo "$@" --offline); }

prepare() {
  case $fs in
  tlfs-*)
    mkfs.tlfs -f "$dev" >/dev/null && mount -t tlfs -o volatile "$dev" "$mnt" && tlfs policy "${fs#tlfs-}" "$mnt" ;;
  tmpfs) mount -t tmpfs -o size=3G tmpfs "$mnt" ;;
  ext4) mkfs.ext4 -qF "$dev" && mount -t ext4 "$dev" "$mnt" ;;
  xfs) mkfs.xfs -qf "$dev" && mount -t xfs "$dev" "$mnt" ;;
  btrfs) mkfs.btrfs -qf "$dev" >/dev/null && mount -t btrfs "$dev" "$mnt" ;;
  esac
}

files() {
  mkdir "$mnt/m" && cd "$mnt/m" || return 1
  local create rename remove
  create=$(timed sh -c "seq 1 $nfiles | xargs touch && sync")
  rename=$(timed sh -c "perl -e 'rename(\$_, \"\$_.r\") or die for 1..$nfiles' && sync")
  remove=$(timed sh -c "rm -rf '$mnt/m' && sync")
  cd /
  report create_files_per_s "$(per_s "$nfiles" "$create")"
  report rename_files_per_s "$(per_s "$nfiles" "$rename")"
  report remove_files_per_s "$(per_s "$nfiles" "$remove")"
}

measure() {
  prepare || { echo "bench $fs mount failed"; return; }
  cp -a /opt/bench/ripgrep "$mnt/rg" && drop
  report clean_build_seconds "$(timed cargo_in build -j4)"
  echo "// bench" >>"$mnt/rg/crates/core/main.rs"
  report incremental_build_seconds "$(timed cargo_in build -j4)"
  report noop_build_seconds "$(timed cargo_in build -j4)"
  report cargo_clean_seconds "$(timed cargo_in clean)"
  files
  umount "$mnt"
}

for round in 1 2 3; do
  for fs in tlfs-full tlfs-no-history tlfs-volatile tmpfs ext4 xfs btrfs; do
    measure
  done
done
