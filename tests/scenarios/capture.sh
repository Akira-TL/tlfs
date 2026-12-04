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
	w=$1-$run
	fresh_tlfs -o inplace && chmod 777 "$mnt" || { bad "$w: mount"; return; }
	echo "$(stat -c %i "$mnt") root" >"$out/$w.labels"
	echo >$tr/trace
	echo 1 >$tr/events/tlfs/tlfs_activity/enable
	local start=$(date +%s)
	(cd "$mnt" && "$1_work") >"/tmp/$w.log" 2>&1
	same "$w workload" "$?" 0
	echo 0 >$tr/events/tlfs/tlfs_activity/enable
	metric "${w}_seconds" "$(($(date +%s) - start))"
	same "$w: no events lost" "$(lost)" 0
	sed -nE "s/^.* ([0-9]+\.[0-9]+): tlfs_activity: /\1 /p" $tr/trace | gzip -1 >"$out/$w.trace.gz"
	metric "${w}_events" "$(zcat "$out/$w.trace.gz" | wc -l)"
	"$1_labels"
	pg "pg_ctl -D $mnt/pg -w stop" >/dev/null 2>&1
	cd / && umount "$mnt"
}

pick() {
	shift "$((run - 1))"
	echo "$1"
}

rust_work() {
	local jobs=$(pick 2 4 8) rounds=$(pick 3 5 8)
	tar xzf /opt/src/ripgrep.tar.gz && cd rg && cargo build --offline -j"$jobs" || return 1
	for i in $(seq 1 "$rounds"); do
		echo "// $i" >>crates/core/main.rs && cargo build --offline -j"$jobs" || return 1
	done
}
rust_labels() { label source rg; label build-output rg/target; }

kernel_work() {
	tar xzf /opt/src/linux.tar.gz && cd ackernel && make O=../build tinyconfig && make O=../build -j"$(pick 2 4 8)"
}
kernel_labels() { label source ackernel; label build-output build; }

vm_work() {
	fio --name=vm --directory=. --ioengine=psync --rw=randwrite --bs="$(pick 4k 16k 64k)" --size="$(pick 1G 2G 4G)" \
		--runtime="$(pick 15 40 40)" --time_based
}
vm_labels() { label vm-image vm.0.0; }

db_work() {
	pg "initdb -D $mnt/pg" && pg "pg_ctl -D $mnt/pg -l /tmp/pg.log -w start" && pg "pgbench -q -i -s $(pick 5 10 20)" &&
		pg "pgbench -c $(pick 2 4 8) -j 2 -T 40"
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
sqlite_work() {
	local rows=$(pick 100000 200000 400000)
	mkdir d && sqlite_insert d/wal.db wal "$rows" && sqlite_insert d/del.db delete "$((rows / 2))"
}
sqlite_labels() { label database d; }

edit_round() {
	case $run in
	1) sed -i "1s/^/\/* $1 *\/\n/" "$2" ;;
	2) cp "$2" ".$2.swp" && { echo "/* $1 */"; cat ".$2.swp"; } >"$2" && rm ".$2.swp" ;;
	3) { echo "/* $1 */"; cat "$2"; } >"$2.tmp" && mv "$2" "$2~" && mv "$2.tmp" "$2" && rm "$2~" ;;
	esac
}
edit_work() {
	local rounds=$(pick 10 20 30) files=$(pick 10 20 40)
	tar xzf /opt/src/git.tar.gz && mv git-* git && cd git && git init -q && git add -A && git commit -qm base || return 1
	for r in $(seq 1 "$rounds"); do
		for f in $(ls *.c | head -"$files"); do edit_round "$r" "$f" || return 1; done
		git commit -qam "r$r" || return 1
		[ $((r % 5)) -ne 0 ] || { git checkout -q HEAD~3 && git checkout -q - ; } || return 1
	done
}
edit_labels() { label source git; }

npm_work() {
	tar xzf /opt/src/npm-cache.tar.gz && mv npm-cache .npm && tar xzf /opt/src/web.tar.gz && cd web || return 1
	export npm_config_cache=$mnt/.npm npm_config_offline=true npm_config_audit=false npm_config_fund=false
	for i in $(seq 1 "$run"); do
		rm -rf node_modules && npm ci >/dev/null || return 1
		for j in 1 2 3; do echo "// $i $j" >>src/m$j.ts && npm run build >/dev/null || return 1; done
	done
}
npm_labels() {
	label source web/src
	for d in node_modules out dist; do label build-output "web/$d"; done
}

for run in 1 2 3; do
	for w in rust kernel vm db sqlite edit npm; do capture $w; done
done
metric dataset_kib "$(du -sk "$out" | cut -f1)"
finish
