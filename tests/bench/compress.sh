. /opt/tlfs/common.sh

used_kib() { sync && df -k "$mnt" | awk 'NR == 2 { print $3 }'; }

mib_per_s() {
  fio --name=b --directory="$mnt" --ioengine=psync --minimal --bs=1M --size=256M --fallocate=none "$@" |
    awk -F';' '{ printf "%.0f", ($7 + $48) / 1024 }'
}

tree() {
  local before unpack read
  before=$(used_kib)
  unpack=$(timed sh -c "tar -C '$mnt' -xf /tmp/tree.tar && sync")
  report tree_used_mib "$(( ($(used_kib) - before) / 1024 ))"
  drop
  read=$(timed sh -c "tar -C '$mnt' -cf - . | wc -c")
  report tree_unpack_seconds "$unpack"
  report tree_read_seconds "$read"
  rm -rf "${mnt:?}"/*
}

stream() {
  local name=$1 before
  shift
  before=$(used_kib)
  report "${name}_write_mib_per_s" "$(mib_per_s --rw=write --end_fsync=1 "$@")"
  report "${name}_used_mib" "$(( ($(used_kib) - before) / 1024 ))"
  drop
  report "${name}_read_mib_per_s" "$(mib_per_s --rw=read "$@")"
  rm -f "$mnt"/b.*
}

measure() {
  case $fs in
  tlfs) mkfs.tlfs -f "$dev" >/dev/null && mount -t tlfs -o noautopolicy "$dev" "$mnt" ;;
  tlfs-zstd) mkfs.tlfs -f "$dev" >/dev/null && mount -t tlfs -o noautopolicy "$dev" "$mnt" &&
    tlfs policy --compress full "$mnt" ;;
  ext4) mkfs.ext4 -qF "$dev" && mount -t ext4 "$dev" "$mnt" ;;
  btrfs) mkfs.btrfs -qf "$dev" >/dev/null && mount -t btrfs "$dev" "$mnt" ;;
  btrfs-zstd) mkfs.btrfs -qf "$dev" >/dev/null && mount -t btrfs -o compress=zstd:3 "$dev" "$mnt" ;;
  esac || { echo "bench $fs mount failed"; return; }
  tree
  stream text --buffer_compress_percentage=70 --refill_buffers
  stream noise
  umount "$mnt"
}

tar -C /usr -cf /tmp/tree.tar include share/perl 2>/dev/null
for round in 1 2 3; do
  for fs in tlfs tlfs-zstd ext4 btrfs btrfs-zstd; do
    measure
  done
done
