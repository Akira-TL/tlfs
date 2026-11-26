dev=/dev/vdc
mnt=/mnt/scratch
nfiles=50000

report() { echo "bench $fs $1 $2"; }
drop() { sync && echo 3 >/proc/sys/vm/drop_caches; }

fio_field() {
  local field=$1
  shift
  fio --name=b --directory="$mnt" --ioengine=psync --minimal "$@" | awk -F';' -v f="$field" '{ print $f }'
}

mib_per_s() { fio_field "$1" "${@:2}" | awk '{ printf "%.0f", $1 / 1024 }'; }

timed() {
  local start end
  start=$(date +%s.%N)
  "$@" >/dev/null 2>&1
  end=$(date +%s.%N)
  echo "$start $end" | awk '{ printf "%.2f", $2 - $1 }'
}

files() {
  mkdir "$mnt/m" && cd "$mnt/m" || return 1
  local create walk remove
  create=$(timed sh -c "seq 1 $nfiles | xargs touch && sync")
  drop
  walk=$(timed sh -c "find '$mnt/m' -type f | wc -l")
  remove=$(timed sh -c "rm -rf '$mnt/m' && sync")
  cd /
  report create_files_per_s "$(awk -v n="$nfiles" -v t="$create" 'BEGIN { printf "%.0f", n / t }')"
  report walk_files_per_s "$(awk -v n="$nfiles" -v t="$walk" 'BEGIN { printf "%.0f", n / t }')"
  report remove_files_per_s "$(awk -v n="$nfiles" -v t="$remove" 'BEGIN { printf "%.0f", n / t }')"
}

tree() {
  local unpack read
  tar -C /usr -cf /tmp/tree.tar include share/perl 2>/dev/null
  unpack=$(timed sh -c "tar -C '$mnt' -xf /tmp/tree.tar && sync")
  drop
  read=$(timed sh -c "tar -C '$mnt' -cf - . | wc -c")
  report tree_unpack_seconds "$unpack"
  report tree_read_seconds "$read"
  rm -f /tmp/tree.tar
}

measure() {
  case $fs in
  tlfs) mkfs.tlfs -f "$dev" >/dev/null ;;
  ext4) mkfs.ext4 -qF "$dev" ;;
  xfs) mkfs.xfs -qf "$dev" ;;
  btrfs) mkfs.btrfs -qf "$dev" >/dev/null ;;
  esac
  mount -t "$fs" "$dev" "$mnt" || { echo "bench $fs mount failed"; return; }
  report fsync_write_iops "$(fio_field 49 --rw=write --bs=4k --size=64M --fsync=1 --runtime=8 --time_based)"
  rm -f "$mnt"/b.*
  report seq_write_mib_per_s "$(mib_per_s 48 --rw=write --bs=1M --size=512M --end_fsync=1)"
  drop
  report seq_read_mib_per_s "$(mib_per_s 7 --rw=read --bs=1M --size=512M)"
  rm -f "$mnt"/b.*
  report rand_write_iops "$(fio_field 49 --rw=randwrite --bs=4k --size=256M --runtime=16 --time_based --end_fsync=1)"
  drop
  report rand_read_iops "$(fio_field 8 --rw=randread --bs=4k --size=256M --runtime=8 --time_based)"
  rm -f "$mnt"/b.*
  files
  tree
  umount "$mnt"
}

for round in 1 2 3; do
  for fs in tlfs ext4 xfs btrfs; do
    measure
  done
done
