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
echo 393216 >$tr/buffer_size_kb

label() { [ -e "$mnt/$2" ] && echo "$(stat -c %i "$mnt/$2") $1" >>"$out/$w.labels"; }
mark() { echo "$*" >$tr/trace_marker; }
lost() { cat $tr/per_cpu/cpu*/stats | awk '/^overrun/ { n += $2 } /^dropped/ { n += $3 } END { print n + 0 }'; }

capture() {
	w=$1-$2
	echo "$w" | grep -Eq "${TLFS_CAPTURE_ONLY:-.}" || return
	fresh_tlfs -o inplace,noautopolicy && chmod 777 "$mnt" || { bad "$w: mount"; return; }
	echo "$(stat -c %i "$mnt") root" >"$out/$w.labels"
	if ! (cd "$mnt" && "$1_prepare") >"/tmp/$w.log" 2>&1; then
		bad "$w: prepare"
		cd / && umount "$mnt"
		return
	fi
	(cd "$mnt" && find . -type f) | sort >"/tmp/$w.before"
	python3 - "$mnt" <<'PY' | gzip -1 >"$out/$w.tree.gz"
import os, sys
for top, dirs, files in os.walk(sys.argv[1]):
    parent = os.lstat(top).st_ino
    for name in dirs + files:
        print(os.lstat(os.path.join(top, name)).st_ino, parent)
PY
	sync && sleep "$AGE"
	echo >$tr/trace
	if [ -n "$AUTO" ]; then
		echo 1 >"/sys/fs/tlfs/$(basename "$dev")/auto_policy" && echo 1 >$tr/events/tlfs/tlfs_auto_apply/enable
	fi
	echo 1 >$tr/events/tlfs/tlfs_activity/enable
	local start=$(date +%s)
	(cd "$mnt" && "$1_work") >>"/tmp/$w.log" 2>&1 || cp "/tmp/$w.log" "$out/$w.failed.log"
	same "$w workload" "$([ -e "$out/$w.failed.log" ] && echo 1 || echo 0)" 0
	echo 0 >$tr/events/tlfs/tlfs_activity/enable
	echo 0 >$tr/events/tlfs/tlfs_auto_apply/enable
	metric "${w}_seconds" "$(($(date +%s) - start))"
	same "$w: no events lost" "$(lost)" 0
	sed -nE -e "s/^.* ([0-9]+\.[0-9]+): tlfs_activity: /\1 /p" \
		-e "s/^.* ([0-9]+\.[0-9]+): tracing_mark_write: /\1 MARK /p" \
		-e "s/^.* ([0-9]+\.[0-9]+): tlfs_auto_apply: /\1 AUTO /p" $tr/trace | gzip -1 >"$out/$w.trace.gz"
	mkdir -p "$out/diag" && (cd "$mnt" && find . -printf '%i %P\n') | gzip -1 >"$out/diag/$w.names.gz"
	metric "${w}_events" "$(zcat "$out/$w.trace.gz" | wc -l)"
	"$1_labels"
	pg "pg_ctl -D $mnt/pg -w stop" >/dev/null 2>&1
	cd / && umount "$mnt"
}

pick() {
	shift "$((run - 1))"
	echo "$1"
}

rust_prepare() { tar xzf "/opt/src/$(case $proj in rg) echo ripgrep ;; *) echo "$proj" ;; esac).tar.gz"; }
rust_work() {
	local jobs=$(pick 2 8 4) rounds=$(pick 3 6 4)
	cd "$proj" && mark build && cargo build --offline -j"$jobs" || return 1
	for i in $(seq 1 "$rounds"); do
		local main=$(ls src/main.rs crates/core/main.rs 2>/dev/null | head -1)
		mark "rebuild $i" && echo "// $i" >>"$main" && cargo build --offline -j"$jobs" ||
			return 1
	done
}
rust_labels() { label source "$proj"; label build-output "$proj/target"; }

kernel_prepare() { tar xzf /opt/src/linux.tar.gz; }
kernel_work() { cd ackernel && make O=../build tinyconfig && make O=../build -j"$(pick 2 8 4)"; }
kernel_labels() { label source ackernel; label build-output build; }

zstd_prepare() { tar xzf /opt/src/zstd.tar.gz && mv zstd-* zstd; }
zstd_work() {
	mark cmake && cmake -S zstd/build/cmake -B zb >/dev/null && mark make && make -C zb -j"$(pick 2 8 4)" || return 1
	for i in 1 2 3; do
		mark "rebuild $i" && touch zstd/lib/common/xxhash.c && make -C zb -j"$(pick 2 8 4)" || return 1
	done
}
zstd_labels() { label source zstd; label build-output zb; }

gitmake_prepare() { tar xzf /opt/src/git.tar.gz && mv git-* git; }
gitmake_work() {
	local opts="NO_CURL=1 NO_OPENSSL=1 NO_GETTEXT=1 NO_TCLTK=1 NO_EXPAT=1 NO_PERL=1 NO_PYTHON=1"
	cd git && make -j"$(pick 2 8 4)" $opts git || return 1
	for i in 1 2; do touch builtin/add.c && make -j"$(pick 2 8 4)" $opts git || return 1; done
}
gitmake_labels() {
	label source git
	(cd "$mnt" && find git -type f) | sed 's|^|./|' | sort | comm -13 "/tmp/$w.before" - | while read -r f; do
		label build-output "${f#./}"
	done
}

npm_prepare() { tar xzf /opt/src/npm-cache.tar.gz && mv npm-cache .npm && tar xzf "/opt/src/$proj.tar.gz"; }
npm_work() {
	export npm_config_cache=$mnt/.npm npm_config_offline=true npm_config_audit=false npm_config_fund=false
	cd "$proj" || return 1
	for i in $(seq 1 "$run"); do
		label build-output "$proj/node_modules"
		rm -rf node_modules && npm ci >/dev/null || return 1
		for j in 1 2 3; do echo "// $i $j" >>"$(ls src/*.ts | head -1)" && npm run build >/dev/null || return 1; done
	done
}
npm_labels() {
	label source "$proj"
	for d in node_modules out dist; do label build-output "$proj/$d"; done
}

vm_prepare() { :; }
vm_work() {
	fio --name=vm --directory=. --ioengine=psync --rw=randwrite --bs="$(pick 4k 16k 64k)" --size="$(pick 1G 2G 4G)" \
		--runtime="$(pick 15 40 40)" --time_based
}
vm_labels() { label vm-image vm.0.0; }

db_prepare() { :; }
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
sqlite_prepare() { :; }
sqlite_work() {
	local rows=$(pick 100000 200000 400000)
	mkdir d && sqlite_insert d/wal.db wal "$rows" && sqlite_insert d/del.db delete "$((rows / 2))"
}
sqlite_labels() { label database d; }

format_all() {
	python3 - "$@" <<'PY'
import os, sys
for name in sys.argv[1:]:
    with open(name) as f:
        text = f.read()
    with open(name + ".fmt", "w") as f:
        f.write("/* formatted */\n" + text)
    os.replace(name + ".fmt", name)
PY
}

save() {
	case $(($1 % 6)) in
	0) sed -i "1s/^/\/* $1 *\/\n/" "$2" ;;
	1) cp "$2" ".$2.swp" && { echo "/* $1 */"; cat ".$2.swp"; } >"$2" && rm ".$2.swp" ;;
	2) { echo "/* $1 */"; cat "$2"; } >"$2.tmp" && mv "$2" "$2~" && mv "$2.tmp" "$2" && rm "$2~" ;;
	3) { echo "/* $1 */"; cat "$2"; } >/tmp/edit && cat /tmp/edit >"$2" ;;
	4) cp "$2" "$2~" && ln -sf "user@host.1" ".#$2" && { echo "/* $1 */"; cat "$2~"; } >"$2" && rm ".#$2" ;;
	esac
}
edit_prepare() {
	case $proj in
	git) tar xzf /opt/src/git.tar.gz && mv git-* git ;;
	rg) tar xzf /opt/src/ripgrep.tar.gz && rm -rf rg/vendor rg/.cargo && mv rg git ;;
	esac
	cd git && git init -q && git add -A && git commit -qm base
}
edit_work() {
	local rounds=$(pick 12 24 18) files=$(pick 10 30 20)
	cd git || return 1
	for r in $(seq 1 "$rounds"); do
		local names=$(git ls-files "*.c" "*.rs" | head -"$files")
		mark "save $r"
		if [ $((r % 6)) -eq 5 ]; then
			format_all $names || return 1
		else
			for f in $names; do (cd "$(dirname "$f")" && save "$r" "$(basename "$f")") || return 1; done
		fi
		mark "add $r" && git add -A && mark "commit $r" && git commit -qm "r$r" && mark "committed $r" || return 1
		[ $((r % 5)) -ne 0 ] || { mark "checkout $r" && git checkout -q HEAD~3 && git checkout -q - && mark "back $r"; } ||
			return 1
	done
}
edit_labels() { label source git; }

gitops_prepare() {
	tar xzf /opt/src/ripgrep.tar.gz && rm -rf rg/vendor rg/.cargo && mv rg origin &&
		(cd origin && git init -q && git add -A && git commit -qm base)
}
gitops_work() {
	mark clone && git clone -q origin clone && cd clone || return 1
	for r in $(seq 1 8); do
		mark "save $r" && for f in $(git ls-files "*.rs" | head -15); do sed -i "1s/^/\/\/ $r\n/" "$f"; done
		mark "commit $r" && git commit -qam "r$r" || return 1
	done
	mark gc && git gc -q && mark repack && git repack -adq && mark push && git push -q origin HEAD:side &&
		cd ../origin && mark "origin gc" && git gc -q
}
gitops_labels() { label source origin; label source clone; }

clonemake_prepare() {
	tar xzf /opt/src/git.tar.gz && mv git-* origin && (cd origin && git init -q && git add -A && git commit -qm base)
}
clonemake_work() {
	local opts="NO_CURL=1 NO_OPENSSL=1 NO_GETTEXT=1 NO_TCLTK=1 NO_EXPAT=1 NO_PERL=1 NO_PYTHON=1"
	mark clone && git clone -q origin src && find src -type f | sort >"/tmp/$w.cloned" || return 1
	sleep "$(pick 0 2 10)"
	cd src && mark make && make -j4 $opts git && touch builtin/add.c && mark rebuild && make -j4 $opts git
}
clonemake_labels() {
	label source origin
	label source src
	(cd "$mnt" && find src -type f) | sort | comm -13 "/tmp/$w.cloned" - | while read -r f; do
		label build-output "$f"
	done
}

AGE=${TLFS_CAPTURE_AGE:-30}
AUTO=${TLFS_CAPTURE_AUTO:-}
for run in 1 2; do
	for proj in rg fd; do capture rust "$proj-$run"; done
	for w in kernel zstd gitmake; do proj=$w capture "$w" "$run"; done
	for proj in web app; do capture npm "$proj-$run"; done
	for proj in git rg; do capture edit "$proj-$run"; done
	proj=gitops capture gitops "$run"
done
for run in 1 2 3; do proj=clonemake capture clonemake "$run"; done
for run in 1 2 3; do
	for w in vm db sqlite; do AGE=0 capture "$w" "$run"; done
done
metric dataset_kib "$(du -sk "$out" | cut -f1)"
finish
