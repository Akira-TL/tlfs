. /opt/tlfs/common.sh
name=capture
pgbin=$(ls -d /usr/lib/postgresql/*/bin | tail -1)
mkdir -p /run/postgresql && chown postgres /run/postgresql
pg() { su postgres -c "PATH=$pgbin:\$PATH $*"; }
export CARGO_HOME=/tmp/cargo-home
out=/opt/xfstests/results/capture
mkdir -p "$out"
tr=/sys/kernel/tracing
[ -d $tr/events ] || mount -t tracefs none $tr
echo 131072 >$tr/buffer_size_kb

label() { [ -e "$mnt/$2" ] && echo "$(stat -c %i "$mnt/$2") $1" >>"$out/$w.labels"; }
lost() { cat $tr/per_cpu/cpu*/stats | awk '/^overrun/ { n += $2 } /^dropped/ { n += $3 } END { print n + 0 }'; }

capture() {
	w=$1
	fresh_tlfs -o inplace && chmod 777 "$mnt" || { bad "$w: mount"; return; }
	echo "$(stat -c %i "$mnt") root" >"$out/$w.labels"
	echo >$tr/trace
	echo 1 >$tr/events/tlfs/tlfs_activity/enable
	local start=$(date +%s)
	(cd "$mnt" && "${w}_work") >"/tmp/$w.log" 2>&1
	same "$w workload" "$?" 0
	echo 0 >$tr/events/tlfs/tlfs_activity/enable
	metric "${w}_seconds" "$(($(date +%s) - start))"
	same "$w: no events lost" "$(lost)" 0
	sed -nE "s/^.* ([0-9]+\.[0-9]+): tlfs_activity: /\1 /p" $tr/trace | gzip -1 >"$out/$w.trace.gz"
	metric "${w}_events" "$(zcat "$out/$w.trace.gz" | wc -l)"
	"${w}_labels"
	pg "pg_ctl -D $mnt/pg -w stop" >/dev/null 2>&1
	cd / && umount "$mnt"
}

rust_work() {
	tar xzf /opt/src/ripgrep.tar.gz && cd rg && cargo build --offline -j4 || return 1
	for i in 1 2 3 4 5; do
		echo "// $i" >>crates/core/main.rs && cargo build --offline -j4 || return 1
	done
}
rust_labels() { label source rg; label build-output rg/target; }

kernel_work() { tar xzf /opt/src/linux.tar.gz && cd ackernel && make O=../build tinyconfig && make O=../build -j4; }
kernel_labels() { label source ackernel; label build-output build; }

vm_work() { fio --name=vm --directory=. --ioengine=psync --rw=randwrite --bs=4k --size=2G --runtime=60 --time_based; }
vm_labels() { label vm-image vm.0.0; }

db_work() {
	pg "initdb -D $mnt/pg" && pg "pg_ctl -D $mnt/pg -l /tmp/pg.log -w start" && pg 'pgbench -q -i -s 10' &&
		pg 'pgbench -c 4 -j 2 -T 60'
}
db_labels() { label database pg; }

sqlite_insert() {
	python3 - "$1" "$2" "$3" <<'EOF'
import sqlite3, sys
db = sqlite3.connect(sys.argv[1], isolation_level=None)
db.execute("pragma journal_mode=" + sys.argv[2])
db.execute("create table if not exists t (id integer primary key, v text)")
rows = int(sys.argv[3])
for start in range(0, rows, 1000):
    db.execute("begin")
    db.executemany("insert into t (v) values (?)", (("x" * 100,) for _ in range(1000)))
    db.execute("commit")
db.execute("begin")
db.executemany("update t set v = ? where id = ?", (("y" * 100, (i * 7919) % rows + 1) for i in range(20000)))
db.execute("commit")
EOF
}
sqlite_work() { mkdir d && sqlite_insert d/wal.db wal 200000 && sqlite_insert d/del.db delete 100000; }
sqlite_labels() { label database d; }

edit_work() {
	tar xzf /opt/src/git.tar.gz && mv git-* git && cd git && git init -q && git add -A && git commit -qm base || return 1
	for r in $(seq 1 20); do
		for f in $(ls *.c | head -20); do sed -i "1s/^/\/* $r *\/\n/" "$f"; done
		git commit -qam "r$r" || return 1
	done
}
edit_labels() { label source git; }

for w in rust kernel vm db sqlite edit; do capture $w; done
metric dataset_kib "$(du -sk "$out" | cut -f1)"
finish
