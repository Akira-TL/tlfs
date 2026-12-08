. /opt/tlfs/common.sh
read -r cfg </opt/tlfs/args
name=dev${cfg:+-$cfg}
files="diff.c refs.c object.c commit.c builtin/add.c"
plus_minus() { grep -E '^[+-]' | grep -vE '^(\+\+\+|---)'; }
case $cfg in
'') fresh_tlfs -o noautopolicy ;;
auto) fresh_tlfs -o autopolicy,inplace ;;
*) false ;;
esac || { bad "mount $cfg"; finish; exit; }
cd "$mnt" && tar xzf /opt/src/git.tar.gz && mv git-2.47.1 src && cd src || { bad "unpacking git"; finish; exit; }
metric git_import_seconds "$(timed sh -c 'git init -q && git add -A && git commit -qm base')"
check "git fsck after the import" git fsck --full
sed -i "1a // first edit" README.md
check "diff right after a save" tlfs diff README.md
git checkout -q README.md
lines_used() { tlfs df "$mnt" | awk '/lines/ { print $5 }'; }
start=$(date +%s.%N)
prev=-1
while [ "$(lines_used)" != "$prev" ]; do
	prev=$(lines_used)
	sleep 3
done
metric line_conversion_backlog_seconds "$(echo "$start $(date +%s.%N)" | awk '{ printf "%.0f", $2 - $1 - 3 }')"
metric line_records_kib "$(lines_used)"

start=$(date +%s.%N)
for i in $(seq 1 20); do
	for f in $files; do sed -i "1a // round $i" "$f"; done
	git commit -qam "round $i" || bad "commit of round $i"
done
metric edit_commit_rounds_seconds "$(echo "$start $(date +%s.%N)" | awk '{ printf "%.2f", $2 - $1 }')"
for f in $files; do same "versions of $f" "$(tlfs log "$f" | wc -l)" 21; done
sleep 3
same "tlfs diff matches git diff" "$(tlfs diff -v 20 -v 21 diff.c | plus_minus)" \
	"$(git diff HEAD~1 -- diff.c | plus_minus)"
same "blame of the newest line" "$(tlfs blame diff.c | sed -n 2p | awk '{ print $1 }')" v21
same "blame of an older line" "$(tlfs blame diff.c | sed -n 3p | awk '{ print $1 }')" v20
same "blame of an untouched line" "$(tlfs blame diff.c | sed -n 1p | awk '{ print $1 }')" v1

git checkout -qb feature && sed -i '30s/.*/feature side/' refs.c && git commit -qam feature || bad "feature branch"
git checkout -q main && sed -i '30s/.*/main side/' refs.c && git commit -qam main || bad "main change"
git merge -q feature >/dev/null 2>&1 && bad "the conflicting merge succeeded"
same "conflict markers" "$(grep -c '^<<<<<<<\|^>>>>>>>' refs.c)" 2
git checkout --ours refs.c && git add refs.c && git commit -qm merged || bad "resolving the git merge"
same "content after resolving" "$(sed -n 30p refs.c)" "main side"
git checkout -qb topic HEAD~5 && sed -i '40s/.*/topic change/' object.c && git commit -qam topic &&
	git rebase -q main >/dev/null 2>&1 || bad "rebase"
same "content after rebase" "$(grep -c '^topic change$' object.c)" 1
git checkout -q main
metric git_gc_seconds "$(timed git gc -q)"
check "git fsck after branches, merge, rebase and gc" git fsck --full
drop
metric git_status_cold_seconds "$(timed git status --porcelain)"

cd "$mnt" && tlfs worktree add src wt >/dev/null 2>&1 || bad "adding a worktree"
sed -i '10s/.*/worktree edit/' wt/diff.c && echo new >wt/NEWFILE && rm wt/README.md &&
	sed -i '20s/.*/worktree side/' wt/commit.c || bad "worktree edits"
sed -i '300s/.*/source edit/' src/diff.c && sed -i '20s/.*/source side/' src/commit.c || bad "source edits"
merged=$(tlfs worktree merge wt src 2>&1)
case "$merged" in *"conflicts 1"*) ok "worktree merge reports one conflict" ;; *) bad "worktree merge: $merged" ;; esac
same "worktree line merged" "$(sed -n 10p src/diff.c)" "worktree edit"
same "source line kept" "$(sed -n 300p src/diff.c)" "source edit"
same "new file merged" "$(cat src/NEWFILE 2>/dev/null)" new
same "removed file merged" "$([ -e src/README.md ] && echo present || echo gone)" gone
id=$(tlfs conflicts src/commit.c | awk '/^conflict/ && $3 == "open" { print $2; exit }')
[ -n "$id" ] && tlfs resolve "$id" ours src/commit.c >/dev/null || bad "resolving the worktree conflict"
same "conflict resolved to the worktree side" "$(sed -n 20p src/commit.c)" "worktree side"
same "git sees the merged changes" "$(git -C src status --porcelain | wc -l)" 4
check "removing the worktree" tlfs worktree remove --delete-branch wt

tlfs snapshot create before src >/dev/null || bad "snapshot"
rm src/Makefile && sed -i 1d src/refs.c || bad "changes after the snapshot"
check "reverting to the snapshot" tlfs revert -s before src
same "files back after the revert" "$(git -C src status --porcelain -- Makefile refs.c | wc -l)" 0
tlfs snapshot delete before src >/dev/null
if [ "$cfg" = auto ]; then
	same "no directory switched automatically" "$(tlfs policy --auto "$mnt" | grep -c gate-dir)" 0
	metric auto_files "$(tlfs policy --auto "$mnt" | wc -l)"
fi
tlfs df "$mnt" | sed "s/^/metric $name df /"
tlfs gc -k 0 "$mnt" >/dev/null && tlfs gc -a "$mnt" >/dev/null || bad "collecting history"
same "versions after collecting all history" "$(tlfs log src/diff.c | wc -l)" 1

cd / && umount "$mnt" && check "fsck after the workflow" fsck.tlfs "$dev"
mount -t tlfs "$dev" "$mnt" && check "git fsck after a remount" git -C "$mnt/src" fsck --full
finish
