. /opt/tlfs/common.sh
name=db
pgbin=$(ls -d /usr/lib/postgresql/*/bin | tail -1)
export PATH=$pgbin:$PATH
mkdir -p /run/postgresql && chown postgres /run/postgresql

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

sqlite_crash() {
	python3 - "$1" >/tmp/committed <<'EOF' &
import sqlite3, sys
db = sqlite3.connect(sys.argv[1], isolation_level=None)
db.execute("pragma journal_mode=wal")
db.execute("create table t (id integer primary key, v text)")
i = 0
while True:
    i += 1
    db.execute("begin")
    db.execute("insert into t (id, v) values (?, ?)", (i, "z" * 200))
    db.execute("commit")
    print(i, flush=True)
EOF
}

pg() { su postgres -c "PATH=$pgbin:\$PATH $*"; }
pg_up() { pg "pg_ctl -D $mnt/pg -l /tmp/pg.log -w -t 120 start" >/tmp/pg.err 2>&1; }
pg_why() { echo "$(tail -2 /tmp/pg.err /tmp/pg.log 2>/dev/null | tr '\n' ' ')"; }
pg_sums() {
	pg "psql -At -c \"select (select sum(abalance) from pgbench_accounts) = (select sum(delta) from pgbench_history) and
		(select sum(tbalance) from pgbench_tellers) = (select sum(delta) from pgbench_history) and
		(select sum(bbalance) from pgbench_branches) = (select sum(delta) from pgbench_history)\""
}

perf_run() {
	local label=$1
	mkdir -p "$mnt/d" && chown postgres "$mnt" "$mnt/d"
	metric "sqlite_wal_insert_${label}_seconds" "$(timed sqlite_insert "$mnt/d/wal.db" wal 200000)"
	metric "sqlite_rollback_insert_${label}_seconds" "$(timed sqlite_insert "$mnt/d/del.db" delete 100000)"
	same "sqlite integrity on $label" "$(sqlite3 "$mnt/d/wal.db" 'pragma integrity_check')" ok
	pg "initdb -D $mnt/pg" >/tmp/pg.err 2>&1 && pg_up || { bad "postgres on $label: $(pg_why)"; return; }
	metric "pgbench_init_${label}_seconds" "$(timed pg 'pgbench -q -i -s 10')"
	tps=$(pg "pgbench -c 4 -j 2 -T 20" 2>/dev/null | awk '/^tps/ { printf "%.0f", $3 }')
	metric "pgbench_tps_${label}" "${tps:-fail}"
	same "pgbench balances on $label" "$(pg_sums)" t
	pg "pg_ctl -D $mnt/pg -w stop" >/dev/null
}

fresh_tlfs -o noautopolicy || { bad mount; finish; exit; }
perf_run tlfs_full
for f in "$mnt"/pg/base/*/*; do
	[ -f "$f" ] && [ "$(stat -c %s "$f")" -gt 8000000 ] || continue
	echo "metric $name pg_relation_versions $(tlfs log "$f" | wc -l)"
	break
done
tlfs df "$mnt" | sed "s/^/metric $name df_full /"
cd / && umount "$mnt"
check "fsck after the full tier" fsck.tlfs "$dev"

fresh_tlfs -o noautopolicy || { bad mount; finish; exit; }
for d in d pg; do
	mkdir -p "$mnt/$d" && chown postgres "$mnt/$d" && tlfs policy no-history "$mnt/$d" >/dev/null || bad "no-history $d"
done
perf_run tlfs_nohistory
cd / && umount "$mnt"

fresh_tlfs -o autopolicy,inplace || { bad mount; finish; exit; }
perf_run tlfs_auto
metric auto_switched "$(tlfs policy --auto "$mnt" | awk '{ print $2 }' | sort | uniq -c | tr -s ' ' | tr '\n' ';')"
tlfs df "$mnt" | sed "s/^/metric $name df_auto /"
cd / && umount "$mnt"
check "fsck after automatic policy" fsck.tlfs "$dev"

fstype=ext4
mkfs.ext4 -qF "$dev" && mount -t ext4 "$dev" "$mnt" && perf_run ext4
cd / && umount "$mnt"
fstype=btrfs
mkfs.btrfs -qf "$dev" >/dev/null && mount -t btrfs "$dev" "$mnt" && perf_run btrfs
cd / && umount "$mnt"
fstype=tlfs

fresh_tlfs || { bad mount; finish; exit; }
chown postgres "$mnt"
sqlite_crash "$mnt/crash.db"
sleep 3
pg "initdb -D $mnt/pg" >/tmp/pg.err 2>&1 && pg_up && pg 'pgbench -q -i -s 5' >/dev/null 2>&1 ||
	bad "postgres before the crash: $(pg_why)"
pg "pgbench -c 4 -j 2 -T 60" >/dev/null 2>&1 &
sleep 8
xfs_io -x -c shutdown "$mnt" || bad "shutdown"
sleep 1
pkill -9 -f "python3 - $mnt/crash.db"
pkill -9 postgres
wait 2>/dev/null
last=$(tail -1 /tmp/committed)
umount "$mnt" && mount -t tlfs "$dev" "$mnt" || bad "remount after the crash"
same "sqlite integrity after the crash" "$(sqlite3 "$mnt/crash.db" 'pragma integrity_check')" ok
got=$(sqlite3 "$mnt/crash.db" 'select max(id) from t')
if [ "${got:-0}" -ge "${last:-0}" ]; then
	ok "sqlite kept every committed row ($got >= $last)"
else
	bad "sqlite lost committed rows: $got < $last"
fi
metric sqlite_crash_committed_rows "$last"
pg_up || bad "postgres recovery after the crash: $(pg_why)"
same "pgbench balances after the crash" "$(pg_sums)" t
check "pg_amcheck after the crash" pg "pg_amcheck --all --heapallindexed --install-missing"
pg "pg_ctl -D $mnt/pg -w stop" >/dev/null
finish
