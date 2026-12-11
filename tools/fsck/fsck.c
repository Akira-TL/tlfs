// SPDX-License-Identifier: GPL-2.0
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <tlfs/ioctl.h>

#include "disk.h"
#include "repair.h"

#define AMBIGUOUS_MAX 4

struct ambiguous {
	u64 bnr;
	u8 chosen[TLFS_NODE_SIZE];
	u8 other[TLFS_NODE_SIZE];
};

struct checker {
	int fd;
	struct tlfs_super sb;
	u64 total;
	u64 data_start;
	u64 generation;
	struct space sp;
	unsigned int problems;
	bool check_data;
	bool repair;
	unsigned int fixed;
	unsigned int node_blocks;
	bool backrefs_on;
	bool acl_marked;
	bool log_pending;
	struct ambiguous *amb;
	unsigned int namb;
	bool amb_overflow;
	struct backrefs backrefs;
	struct branch_counts *counts;
	struct fixes fixes;
	u64 branch;
	bool pruned;
	size_t ncounts;
	size_t cap_counts;
};

static void report(struct checker *c, u64 bnr, const char *what)
{
	printf("block %llu: %s\n", (unsigned long long)bnr, what);
	c->problems++;
}

static int pick_super(struct checker *c)
{
	u8 block[TLFS_BLOCK_SIZE];
	int found = 0;

	for (u64 slot = 0; slot < TLFS_SB_SLOTS; slot++) {
		const struct tlfs_super *sb = (const struct tlfs_super *)block;
		const char *problem;

		if (read_block(c->fd, TLFS_SB_FIRST + slot, block))
			continue;
		problem = tlfs_super_problem(sb);
		if (problem) {
			if (le32_to_cpu(sb->magic) == TLFS_SUPER_MAGIC)
				report(c, TLFS_SB_FIRST + slot, problem);
			continue;
		}
		if (!found || le64_to_cpu(sb->generation) > le64_to_cpu(c->sb.generation)) {
			memcpy(&c->sb, block, sizeof(c->sb));
			found = 1;
		}
	}
	return found ? 0 : -ENOENT;
}

static void leaf_refs(struct checker *c, u64 bnr, const void *block)
{
	for (unsigned int i = 0; i < tlfs_node_nritems(block); i++) {
		struct tlfs_key key;
		const void *data;
		u64 first, count, shift;
		u16 size;
		int r;

		tlfs_node_key(block, i, &key);
		if (key.type != TLFS_EXTENT_KEY)
			continue;
		data = tlfs_item_data(block, i, &size);
		r = tlfs_extent_disk(&key, data, size, &first, &count, &shift);
		if (r < 0) {
			report(c, bnr, "extent item has the wrong size");
			continue;
		}
		if (r)
			continue;
		if (first < c->data_start || first + count > c->total || first + count < first) {
			report(c, bnr, "extent outside the data area");
			continue;
		}
		space_add(&c->sp, first, count);
		if (c->backrefs_on)
			backrefs_expect(&c->backrefs, key.objectid, first + shift, first, count);
	}
}

static const char *node_copy_problem(struct checker *c, u64 at, u64 bnr, int level, u8 *block)
{
	if (read_node(c->fd, at, block))
		return "unreadable";
	if (!tlfs_node_csum_ok(block))
		return "bad checksum";
	return tlfs_node_problem(block, bnr, level);
}

static bool dirent_doubtful(const void *data, u16 size, u64 hash)
{
	const struct tlfs_dirent *de;
	const char *name;
	u16 pos = 0;
	int more;

	while ((more = tlfs_dirent_next(data, size, &pos, &de, &name)) == 1)
		if (tlfs_name_hash(name, le16_to_cpu(de->name_len)) != hash)
			return true;
	return more < 0;
}

static unsigned int doubtful(const struct checker *c, const u8 *block)
{
	unsigned int n = 0;

	for (unsigned int i = 0; i < tlfs_node_nritems(block); i++) {
		struct tlfs_key key;
		const void *x;
		u64 first, count, shift;
		u16 size;

		if (tlfs_node_level(block)) {
			u64 child = tlfs_node_child(block, i);

			n += child < c->data_start || child >= c->total;
			continue;
		}
		tlfs_node_key(block, i, &key);
		x = tlfs_item_data(block, i, &size);
		if (key.type == TLFS_INODE_KEY)
			n += size != sizeof(struct tlfs_inode_item);
		else if (key.type == TLFS_DIRENT_KEY)
			n += dirent_doubtful(x, size, key.offset);
		else if (key.type == TLFS_EXTENT_KEY)
			n += tlfs_extent_problem(&key, x, size) ||
			     (!tlfs_extent_disk(&key, x, size, &first, &count, &shift) && first + count > c->total);
	}
	return n;
}

static void rewrite_copy(struct checker *c, u64 at, const u8 *block)
{
	if (!c->repair)
		return;
	if (write_node(c->fd, at, block)) {
		printf("block %llu: cannot rewrite it\n", (unsigned long long)at);
		return;
	}
	printf("block %llu: rewritten from the other copy\n", (unsigned long long)at);
	c->fixed++;
}

static void remember(struct checker *c, u64 bnr, const u8 *chosen, const u8 *other)
{
	if (!c->repair)
		return;
	if (!c->amb)
		c->amb = fsck_must(calloc(AMBIGUOUS_MAX, sizeof(*c->amb)));
	if (c->namb == AMBIGUOUS_MAX) {
		c->amb_overflow = true;
		return;
	}
	c->amb[c->namb].bnr = bnr;
	memcpy(c->amb[c->namb].chosen, chosen, TLFS_NODE_SIZE);
	memcpy(c->amb[c->namb].other, other, TLFS_NODE_SIZE);
	c->namb++;
}

static const char *read_tree_node(struct checker *c, u64 bnr, int level, u8 *block)
{
	const char *problem = node_copy_problem(c, bnr, bnr, level, block), *other;
	u64 at = bnr + TLFS_NODE_SPAN, bad;
	u8 copy[TLFS_NODE_SIZE];

	if (c->node_blocks == TLFS_NODE_SPAN)
		return problem;
	other = node_copy_problem(c, at, bnr, level, copy);
	if ((problem && other) || (!problem && !other && !memcmp(block, copy, sizeof(copy))))
		return problem;
	if (!problem && !other) {
		report(c, at, "copy differs from its node");
		bad = doubtful(c, copy) < doubtful(c, block) ? bnr : at;
		remember(c, bnr, bad == bnr ? copy : block, bad == bnr ? block : copy);
	} else {
		report(c, problem ? bnr : at, problem ?: other);
		bad = problem ? bnr : at;
	}
	if (bad == bnr)
		memcpy(block, copy, sizeof(copy));
	rewrite_copy(c, bad, block);
	return NULL;
}

static void prune(struct checker *c, u64 bnr, u8 *block, unsigned int slot)
{
	u64 child = tlfs_node_child(block, slot);

	tlfs_node_remove_ptr(block, slot);
	tlfs_node_seal(block);
	for (u64 at = bnr; at < bnr + c->node_blocks; at += TLFS_NODE_SPAN)
		if (write_node(c->fd, at, block))
			return report(c, at, "cannot rewrite it");
	printf("block %llu: removed the pointer to block %llu, lost in every copy\n", (unsigned long long)bnr,
	       (unsigned long long)child);
	c->fixed++;
	c->pruned = true;
}

static bool walk(struct checker *c, u64 bnr, int level, const struct tlfs_key *lo, const struct tlfs_key *hi,
		 void (*leaf)(struct checker *, u64, const void *))
{
	u8 *block;
	const char *problem;
	unsigned int n;
	bool ok = false;

	if (bnr < c->data_start || bnr > c->total - c->node_blocks) {
		report(c, bnr, "pointer outside the data area");
		return false;
	}
	space_add(&c->sp, bnr, c->node_blocks);
	if (!space_first_visit(&c->sp, bnr))
		return true;
	block = fsck_must(malloc(TLFS_NODE_SIZE));
	problem = read_tree_node(c, bnr, level, block);
	if (problem) {
		report(c, bnr, problem);
		goto out;
	}
	ok = true;
	n = tlfs_node_nritems(block);
	for (unsigned int i = 0; i < n; i++) {
		struct tlfs_key k;

		tlfs_node_key(block, i, &k);
		if ((lo && tlfs_key_cmp(lo, &k) > 0) || (hi && tlfs_key_cmp(&k, hi) >= 0)) {
			report(c, bnr, "key outside the range its parent gives");
			break;
		}
	}
	if (tlfs_node_level(block)) {
		for (unsigned int i = 0; i < n; i++) {
			struct tlfs_key k, next;

			tlfs_node_key(block, i, &k);
			if (i + 1 < n)
				tlfs_node_key(block, i + 1, &next);
			if (!walk(c, tlfs_node_child(block, i), (int)tlfs_node_level(block) - 1, i ? &k : lo,
				  i + 1 < n ? &next : hi, leaf) &&
			    c->repair && n > 1) {
				prune(c, bnr, block, i--);
				n--;
			}
		}
	} else {
		leaf_refs(c, bnr, block);
		if (leaf)
			leaf(c, bnr, block);
	}
out:
	free(block);
	return ok;
}

struct ns_inode {
	u64 ino;
	u32 mode;
	u32 nlink;
	u64 parent;
	u64 size;
	u64 dir_seq;
	u32 refs;
	u32 subdirs;
	u32 files;
	u32 files_seen;
	u64 names;
	u64 max_index;
	u64 inline_bytes;
	bool inline_born;
	bool inlined;
	bool block0;
	u64 blocks;
	u64 extent_blocks;
	u64 extent_end;
	u64 written_end;
	u64 written_blocks;
	u64 written_flags;
	bool orphan;
	bool retired;
	bool system;
	bool acl_mark;
	bool acl_item;
	u64 versions;
	u64 history;
	u64 lineage;
	u64 changes;
	u64 last_change;
};

struct ns_lineage {
	u64 oid;
	u64 owner;
	bool head;
	u64 seen_versions;
	u64 last_history;
	u64 born;
	u64 first_seq;
	u64 first_version;
	u64 held;
};

struct ns_snap {
	u64 id;
	u64 seq;
	u16 len;
	char name[TLFS_SNAP_NAME];
};

struct ns_grave {
	u64 dir;
	u64 ino;
};

struct ns_entry {
	u64 dir;
	u64 ino;
	u64 index;
	u8 type;
	u16 len;
	char name[TLFS_NAME_LEN];
};

struct vref {
	u64 seq;
	u64 ino;
	u64 version;
};

struct ns {
	struct checker *c;
	struct ns_inode *inodes;
	size_t ninodes, cap_inodes;
	struct ns_entry *by_hash, *by_index;
	u64 *orphans;
	size_t norphans, cap_orphans;
	u64 *histories;
	size_t nhistories, cap_histories;
	u64 *loose;
	size_t nloose, cap_loose;
	struct vref *vrefs, *irefs;
	size_t nvrefs, cap_vrefs, nirefs, cap_irefs;
	struct ns_lineage *lineages;
	size_t nlineages, cap_lineages;
	struct ns_grave *graves;
	size_t ngraves, cap_graves;
	struct ns_snap *snaps;
	size_t nsnaps, cap_snaps;
	u64 history_sum;
	u64 line_sum;
	size_t nhash, cap_hash, nindex, cap_index;
};

static void report_ino(struct checker *c, u64 ino, const char *what)
{
	printf("inode %llu: %s\n", (unsigned long long)ino, what);
	c->problems++;
}

static void plan(struct checker *c, struct fix f)
{
	if (c->repair && c->branch == TLFS_MAIN_BRANCH)
		fixes_add(&c->fixes, &f);
}

static void plan_history_drop(struct checker *c, u64 seq)
{
	plan(c, (struct fix){ .kind = FIX_DELETE_KEY, .key = { TLFS_HISTORY_OBJECTID, TLFS_HISTORY_KEY, seq } });
}

static void plan_drop(struct checker *c, u64 objectid)
{
	plan(c, (struct fix){ .kind = FIX_DROP_OBJECT, .key = { objectid, 0, 0 } });
}

static void *grow(void *array, size_t *cap, size_t n, size_t each)
{
	if (n < *cap)
		return array;
	*cap = *cap ? *cap * 2 : 64;
	return fsck_must(realloc(array, *cap * each));
}

static struct ns_inode *find_inode(struct ns *ns, u64 ino)
{
	size_t lo = 0, hi = ns->ninodes;

	while (lo < hi) {
		size_t mid = (lo + hi) / 2;

		if (ns->inodes[mid].ino == ino)
			return &ns->inodes[mid];
		if (ns->inodes[mid].ino < ino)
			lo = mid + 1;
		else
			hi = mid;
	}
	return NULL;
}

static void add_inode(struct ns *ns, u64 ino, const u8 *data, u16 size)
{
	const struct tlfs_inode_item *it = (const struct tlfs_inode_item *)data;
	struct ns_inode *n;

	if (size != sizeof(*it)) {
		report_ino(ns->c, ino, "inode item has the wrong size");
		return;
	}
	ns->inodes = grow(ns->inodes, &ns->cap_inodes, ns->ninodes, sizeof(*n));
	n = &ns->inodes[ns->ninodes++];
	memset(n, 0, sizeof(*n));
	n->ino = ino;
	n->mode = le32_to_cpu(it->mode);
	n->nlink = le32_to_cpu(it->nlink);
	n->files = le32_to_cpu(it->files);
	n->parent = le64_to_cpu(it->parent);
	n->size = le64_to_cpu(it->size);
	if (n->size > INT64_MAX)
		report_ino(ns->c, ino, "inode size is beyond the largest file size");
	n->dir_seq = le64_to_cpu(it->dir_seq);
	n->blocks = le64_to_cpu(it->blocks);
	n->versions = le64_to_cpu(it->versions);
	n->history = le64_to_cpu(it->history);
	n->lineage = le64_to_cpu(it->lineage);
	n->retired = le64_to_cpu(it->state) & TLFS_INODE_RETIRED;
	n->system = le64_to_cpu(it->state) & TLFS_INODE_SYSTEM;
	n->inlined = le64_to_cpu(it->state) & TLFS_INODE_INLINE;
	n->acl_mark = le64_to_cpu(it->state) & TLFS_INODE_ACL;
	n->changes = le64_to_cpu(it->changes);
	if ((le64_to_cpu(it->policy) &
	     ~(u64)(TLFS_POLICY_TIER | TLFS_POLICY_LOCAL | TLFS_POLICY_AUTO | TLFS_POLICY_PINNED |
		    TLFS_POLICY_FORCE | TLFS_POLICY_FORCE_ALL | TLFS_POLICY_IN_PLACE_BIT | TLFS_POLICY_COMPRESS_BIT |
		    (0xffULL << TLFS_POLICY_REASON_SHIFT))) ||
	    (le64_to_cpu(it->policy) & TLFS_POLICY_TIER) > TLFS_POLICY_VOLATILE)
		report_ino(ns->c, ino, "unknown policy");
}

static struct ns_entry *add_entry(struct ns_entry **array, size_t *n, size_t *cap, u64 dir,
				  const struct tlfs_dirent *de, const char *name)
{
	struct ns_entry *e;

	*array = grow(*array, cap, *n, sizeof(**array));
	e = &(*array)[(*n)++];
	e->dir = dir;
	e->ino = le64_to_cpu(de->ino);
	e->index = le64_to_cpu(de->index);
	e->type = de->type;
	e->len = le16_to_cpu(de->name_len);
	memcpy(e->name, name, e->len);
	return e;
}

static void add_hash_item(struct ns *ns, const struct tlfs_key *key, const u8 *data, u16 size)
{
	const struct tlfs_dirent *de;
	const char *name;
	u16 pos = 0;
	int ret;

	while ((ret = tlfs_dirent_next(data, size, &pos, &de, &name)) == 1) {
		if (tlfs_name_hash(name, le16_to_cpu(de->name_len)) != key->offset)
			report_ino(ns->c, key->objectid, "directory entry stored under the wrong name hash");
		add_entry(&ns->by_hash, &ns->nhash, &ns->cap_hash, key->objectid, de, name);
	}
	if (ret < 0 || !size)
		report_ino(ns->c, key->objectid, "damaged directory entry item");
}

static void add_index_item(struct ns *ns, const struct tlfs_key *key, const u8 *data, u16 size)
{
	const struct tlfs_dirent *de;
	const char *name;
	u16 pos = 0;

	if (tlfs_dirent_next(data, size, &pos, &de, &name) != 1 || pos != size) {
		report_ino(ns->c, key->objectid, "damaged directory index item");
		return;
	}
	if (le64_to_cpu(de->index) != key->offset)
		report_ino(ns->c, key->objectid, "directory index item disagrees with its key");
	add_entry(&ns->by_index, &ns->nindex, &ns->cap_index, key->objectid, de, name);
}

static void verify_data(struct checker *c, u64 bnr, u64 count, u64 flags)
{
	u8 block[TLFS_BLOCK_SIZE];

	if (!c->check_data || (flags & TLFS_EXTENT_UNWRITTEN) || bnr < c->data_start || bnr >= c->total ||
	    count > c->total - bnr)
		return;
	for (u64 b = bnr; b < bnr + count; b++) {
		struct tlfs_key key = { TLFS_CSUM_OBJECTID, TLFS_CSUM_KEY, b & ~(u64)(TLFS_CSUM_PER_ITEM - 1) };
		unsigned int slot = b & (TLFS_CSUM_PER_ITEM - 1);
		struct tlfs_csum_item it;
		uint16_t size;

		if (tlfs_tree_lookup(&file_block_ops, &c->fd, le64_to_cpu(c->sb.root_tree), c->sb.root_level, &key, &it,
				     sizeof(it), &size) ||
		    size != sizeof(it) || !(le64_to_cpu(it.present) & (1ULL << slot)))
			continue;
		if (pread(c->fd, block, sizeof(block), (off_t)b * TLFS_BLOCK_SIZE) != sizeof(block))
			report(c, b, "cannot read data block");
		else if (crc32c(~0U, block, sizeof(block)) != le32_to_cpu(it.crc[slot]))
			report(c, b, "data checksum mismatch");
	}
}

static void add_extent(struct ns *ns, const struct tlfs_key *key, const u8 *data, u16 size)
{
	const struct tlfs_extent *ext = (const struct tlfs_extent *)data;
	struct ns_inode *n = &ns->inodes[ns->ninodes - 1];
	const char *problem = tlfs_extent_problem(key, data, size);
	u64 count, disk, dcount, shift;

	if (problem) {
		report_ino(ns->c, key->objectid, problem);
		return;
	}
	count = le64_to_cpu(ext->blocks);
	if (key->offset + 1 - count < n->extent_end)
		report_ino(ns->c, key->objectid, "overlapping extents");
	tlfs_extent_disk(key, data, size, &disk, &dcount, &shift);
	verify_data(ns->c, disk, dcount, le64_to_cpu(ext->flags));
	if (key->offset + 1 == count)
		n->block0 = true;
	n->extent_end = key->offset + 1;
	if (!(le64_to_cpu(ext->flags) & TLFS_EXTENT_UNWRITTEN)) {
		n->written_end = key->offset + 1;
		n->written_blocks = count;
		n->written_flags = le64_to_cpu(ext->flags);
	}
	n->extent_blocks += count;
}

static bool inline_item_ok(const struct tlfs_key *key, u16 size)
{
	if (key->offset == TLFS_INLINE_BORN)
		return size == sizeof(__le64);
	return size && size <= TLFS_INLINE_CHUNK && key->offset < TLFS_INLINE_MAX / TLFS_INLINE_CHUNK;
}

static void add_inline(struct ns *ns, const struct tlfs_key *key, u16 size)
{
	struct ns_inode *n = &ns->inodes[ns->ninodes - 1];

	if ((n->mode & S_IFMT) == S_IFREG && !inline_item_ok(key, size))
		report_ino(ns->c, key->objectid, "inline data item is malformed");
	else if (key->offset == TLFS_INLINE_BORN)
		n->inline_born = true;
	else
		n->inline_bytes += size;
}

static struct ns_lineage *lineage_of(struct ns *ns, u64 oid)
{
	struct ns_lineage *l;

	if (ns->nlineages && ns->lineages[ns->nlineages - 1].oid == oid)
		return &ns->lineages[ns->nlineages - 1];
	ns->lineages = grow(ns->lineages, &ns->cap_lineages, ns->nlineages, sizeof(*l));
	l = &ns->lineages[ns->nlineages++];
	memset(l, 0, sizeof(*l));
	l->oid = oid;
	return l;
}

static void add_version(struct ns *ns, const struct tlfs_key *key, const u8 *data, u16 size)
{
	const struct tlfs_version_item *v = (const struct tlfs_version_item *)data;
	struct ns_lineage *l = lineage_of(ns, key->objectid);

	if (size != sizeof(*v)) {
		report_ino(ns->c, key->objectid, "version item has the wrong size");
		return;
	}
	if (!l->seen_versions) {
		l->first_seq = le64_to_cpu(v->seq);
		l->first_version = key->offset;
	}
	if (l->seen_versions && key->offset != l->seen_versions + 1)
		report_ino(ns->c, key->objectid, "version numbers are not consecutive");
	l->seen_versions = key->offset;
	l->last_history = le64_to_cpu(v->history);
	if (l->last_history) {
		ns->histories = grow(ns->histories, &ns->cap_histories, ns->nhistories, sizeof(u64));
		ns->histories[ns->nhistories++] = l->last_history;
	}
	ns->vrefs = grow(ns->vrefs, &ns->cap_vrefs, ns->nvrefs, sizeof(struct vref));
	ns->vrefs[ns->nvrefs++] = (struct vref){ le64_to_cpu(v->seq), key->objectid, key->offset };
}

static bool stray_inode_item(struct ns *ns, const struct tlfs_key *key)
{
	bool second = ns->ninodes && ns->inodes[ns->ninodes - 1].ino == key->objectid;

	report_ino(ns->c, key->objectid, second ? "second inode item at a wrong key offset" :
						"inode item at a wrong key offset");
	plan(ns->c, (struct fix){ .kind = second ? FIX_DELETE_KEY : FIX_REKEY, .key = *key });
	return second;
}

static void add_head(struct ns *ns, const struct tlfs_key *key, const u8 *data, u16 size)
{
	const struct tlfs_lineage_item *li = (const struct tlfs_lineage_item *)data;
	struct ns_lineage *l = lineage_of(ns, key->objectid);

	if (size != sizeof(*li) || key->offset) {
		report_ino(ns->c, key->objectid, "lineage item is malformed");
		return;
	}
	l->head = true;
	l->owner = le64_to_cpu(li->owner);
	l->born = le64_to_cpu(li->born);
}

static u64 nonzero(u64 v)
{
	return v ? v : ~0ULL;
}

static void hold_versions(struct ns_lineage *l, const struct tlfs_key *key, const u8 *data, u16 size)
{
	const struct tlfs_conflict *c = (const struct tlfs_conflict *)data;
	u64 low;

	if ((key->offset & 0xff) || size < sizeof(*c) || c->state != TLFS_CONFLICT_OPEN)
		return;
	low = nonzero(le64_to_cpu(c->base));
	if (nonzero(le64_to_cpu(c->theirs)) < low)
		low = nonzero(le64_to_cpu(c->theirs));
	if (nonzero(le64_to_cpu(c->ours)) < low)
		low = nonzero(le64_to_cpu(c->ours));
	if (low != ~0ULL && (!l->held || low < l->held))
		l->held = low;
}

static void add_snapshot(struct ns *ns, const struct tlfs_key *key, const u8 *data, u16 size)
{
	const struct tlfs_snapshot *s = (const struct tlfs_snapshot *)data;
	u16 len = size >= sizeof(*s) ? le16_to_cpu(s->name_len) : 0;
	struct ns_snap *e;

	if (size < sizeof(*s) || size != sizeof(*s) + len || !len || len > TLFS_SNAP_NAME) {
		report(ns->c, 0, "snapshot item is malformed");
		return;
	}
	if (key->offset >= le64_to_cpu(ns->c->sb.next_snapshot))
		report(ns->c, TLFS_SB_FIRST, "snapshot number not below the superblock counter");
	if (le64_to_cpu(s->seq) > le64_to_cpu(ns->c->sb.next_seq))
		report(ns->c, TLFS_SB_FIRST, "snapshot taken after the superblock sequence counter");
	for (size_t i = 0; i < ns->nsnaps; i++)
		if (ns->snaps[i].len == len && !memcmp(ns->snaps[i].name, s + 1, len))
			report(ns->c, 0, "two snapshots share a name");
	ns->snaps = grow(ns->snaps, &ns->cap_snaps, ns->nsnaps, sizeof(*ns->snaps));
	e = &ns->snaps[ns->nsnaps++];
	*e = (struct ns_snap){ key->offset, le64_to_cpu(s->seq), len, { 0 } };
	memcpy(e->name, s + 1, len);
}

static void add_dirlog(struct ns *ns, const struct tlfs_key *key, const u8 *data, u16 size)
{
	const struct tlfs_dir_change *c = (const struct tlfs_dir_change *)data;
	struct ns_inode *n = &ns->inodes[ns->ninodes - 1];

	if (size < sizeof(*c) || size != sizeof(*c) + le16_to_cpu(c->len1) + le16_to_cpu(c->len2) ||
	    c->op < TLFS_DIR_ADD || c->op > TLFS_DIR_MOVE_IN || !le16_to_cpu(c->len1) ||
	    le16_to_cpu(c->len1) > TLFS_NAME_LEN || le16_to_cpu(c->len2) > TLFS_NAME_LEN ||
	    (c->op == TLFS_DIR_RENAME || c->op == TLFS_DIR_EXCHANGE) != (le16_to_cpu(c->len2) != 0)) {
		report_ino(ns->c, key->objectid, "directory change record is malformed");
		return;
	}
	if ((n->mode & S_IFMT) != S_IFDIR)
		report_ino(ns->c, key->objectid, "directory change record on something that is not a directory");
	if (key->offset <= n->last_change || key->offset > n->changes)
		report_ino(ns->c, key->objectid, "directory change numbers out of order or past the counter");
	n->last_change = key->offset;
}

static void add_line_item(struct ns *ns, const struct tlfs_key *key, const u8 *data, u16 size)
{
	const struct tlfs_line_rec *r = (const struct tlfs_line_rec *)data;
	bool bad = false;

	lineage_of(ns, key->objectid);
	ns->line_sum += size;
	if (key->type == TLFS_LINE_KEY)
		bad = size < sizeof(*r) || size != sizeof(*r) + le16_to_cpu(r->len) ||
		      le16_to_cpu(r->len) > TLFS_LINE_MAX || (r->flags & ~TLFS_LINE_CONT);
	else if (key->type == TLFS_LINEVER_KEY)
		bad = size < sizeof(struct tlfs_linever);
	else
		bad = size != sizeof(struct tlfs_line_state) || key->offset;
	if (bad)
		report_ino(ns->c, key->objectid, "line record item is malformed");
}

static void check_xattr(struct ns *ns, const struct tlfs_key *key, const u8 *data, u16 size)
{
	const struct tlfs_xattr *x = (const struct tlfs_xattr *)data;
	bool ok = (key->offset & 0xff) ? size && size <= TLFS_XATTR_PART :
		  size >= sizeof(*x) && size == sizeof(*x) + x->name_len && x->name_len && x->index &&
			  x->index <= TLFS_XATTR_SECURITY && le32_to_cpu(x->value_len) <= 65536;

	if (!ok)
		report_ino(ns->c, key->objectid, "extended attribute item is malformed");
}

static void check_acl(struct ns *ns, const struct tlfs_key *key, const u8 *data, u16 size)
{
	const struct tlfs_acl *acl = (const struct tlfs_acl *)data;
	const struct tlfs_ace *e = (const struct tlfs_ace *)(acl + 1);
	bool ok = !key->offset && size >= sizeof(*acl) && le16_to_cpu(acl->count) <= TLFS_ACL_MAX &&
		  size == sizeof(*acl) + le16_to_cpu(acl->count) * sizeof(*e) && acl->level <= TLFS_LEVEL_SYSTEM;
	u16 i;

	for (i = 0; ok && i < le16_to_cpu(acl->count); i++)
		ok = e[i].kind && e[i].kind <= TLFS_ACE_EVERYONE && !(e[i].flags & ~TLFS_ACE_INHERIT);
	if (!ok)
		report_ino(ns->c, key->objectid, "access control item is malformed");
	ns->inodes[ns->ninodes - 1].acl_item = true;
}

static void add_grave(struct ns *ns, const struct tlfs_key *key, const u8 *data, u16 size)
{
	const struct tlfs_grave *g = (const struct tlfs_grave *)data;

	if (size < sizeof(*g) || size != sizeof(*g) + le16_to_cpu(g->name_len) || !le16_to_cpu(g->name_len) ||
	    le16_to_cpu(g->name_len) > TLFS_NAME_LEN ||
	    tlfs_name_hash((const char *)(g + 1), le16_to_cpu(g->name_len)) != key->offset) {
		report_ino(ns->c, key->objectid, "grave item is malformed");
		return;
	}
	ns->graves = grow(ns->graves, &ns->cap_graves, ns->ngraves, sizeof(struct ns_grave));
	ns->graves[ns->ngraves++] = (struct ns_grave){ key->objectid, le64_to_cpu(g->ino) };
}

static void remember_loose(struct ns *ns, u64 oid)
{
	if (ns->nloose && ns->loose[ns->nloose - 1] == oid)
		return;
	ns->loose = grow(ns->loose, &ns->cap_loose, ns->nloose, sizeof(u64));
	ns->loose[ns->nloose++] = oid;
}

static void add_loose(struct ns *ns, const struct tlfs_key *key, const u8 *data, u16 size)
{
	const struct tlfs_extent *ext = (const struct tlfs_extent *)data;

	if (key->type == TLFS_INLINE_KEY && inline_item_ok(key, size)) {
		remember_loose(ns, key->objectid);
		return;
	}
	u64 disk, dcount, shift;

	if (key->type != TLFS_EXTENT_KEY || tlfs_extent_problem(key, data, size)) {
		report_ino(ns->c, key->objectid, "item without an inode");
		plan_drop(ns->c, key->objectid);
		return;
	}
	ns->history_sum += le64_to_cpu(ext->blocks);
	tlfs_extent_disk(key, data, size, &disk, &dcount, &shift);
	verify_data(ns->c, disk, dcount, le64_to_cpu(ext->flags));
	remember_loose(ns, key->objectid);
}

static void add_index(struct ns *ns, const struct tlfs_key *key, const u8 *data, u16 size)
{
	const struct tlfs_history_item *hi = (const struct tlfs_history_item *)data;

	if (size != sizeof(*hi)) {
		report(ns->c, 0, "history index item has the wrong size");
		return;
	}
	ns->irefs = grow(ns->irefs, &ns->cap_irefs, ns->nirefs, sizeof(struct vref));
	ns->irefs[ns->nirefs++] = (struct vref){ key->offset, le64_to_cpu(hi->lineage), le64_to_cpu(hi->version) };
}

static int by_seq(const void *a, const void *b)
{
	const struct vref *x = a, *y = b;

	return x->seq < y->seq ? -1 : x->seq > y->seq;
}

struct counts {
	u64 inodes;
	u64 history;
	u64 lines;
};

static bool dropping(const struct checker *c, u64 objectid)
{
	for (size_t i = 0; i < c->fixes.n; i++)
		if (c->fixes.f[i].kind == FIX_DROP_OBJECT && c->fixes.f[i].key.objectid == objectid)
			return true;
	return false;
}

static void plan_history_index(struct ns *ns)
{
	for (size_t i = 0; i < ns->nirefs; i++)
		plan_history_drop(ns->c, ns->irefs[i].seq);
	for (size_t i = 0; i < ns->nvrefs; i++)
		if (!dropping(ns->c, ns->vrefs[i].ino))
			plan(ns->c, (struct fix){ .kind = FIX_PUT_HISTORY,
						  .key = { TLFS_HISTORY_OBJECTID, TLFS_HISTORY_KEY, ns->vrefs[i].seq },
						  .ino = ns->vrefs[i].ino, .index = ns->vrefs[i].version });
}

static void check_index(struct ns *ns, const struct counts *want)
{
	const struct tlfs_super *sb = &ns->c->sb;
	char what[96];

	bool rebuild = ns->nvrefs != ns->nirefs;

	sort_items(ns->vrefs, ns->nvrefs, sizeof(struct vref), by_seq);
	if (rebuild)
		report(ns->c, 0, "history index and version items disagree in number");
	for (size_t i = 0; i < ns->nvrefs && i < ns->nirefs; i++) {
		const struct vref *v = &ns->vrefs[i], *x = &ns->irefs[i];

		if (v->seq != x->seq || v->ino != x->ino || v->version != x->version) {
			report_ino(ns->c, v->ino, "version is missing from the history index");
			rebuild = true;
			break;
		}
	}
	if (rebuild)
		plan_history_index(ns);
	if (ns->nvrefs && ns->vrefs[ns->nvrefs - 1].seq >= le64_to_cpu(sb->next_seq))
		report(ns->c, TLFS_SB_FIRST, "version sequence number not below the superblock counter");
	if (ns->line_sum != want->lines) {
		snprintf(what, sizeof(what), "branch counts %llu line byte(s), found %llu",
			 (unsigned long long)want->lines, (unsigned long long)ns->line_sum);
		report(ns->c, TLFS_SB_FIRST, what);
	}
	if (ns->history_sum != want->history) {
		snprintf(what, sizeof(what), "branch counts %llu history block(s), found %llu",
			 (unsigned long long)want->history, (unsigned long long)ns->history_sum);
		report(ns->c, TLFS_SB_FIRST, what);
	}
}

static int by_u64(const void *a, const void *b)
{
	u64 x = *(const u64 *)a, y = *(const u64 *)b;

	return x < y ? -1 : x > y;
}

static void check_histories(struct ns *ns)
{
	sort_items(ns->histories, ns->nhistories, sizeof(u64), by_u64);
	for (size_t i = 1; i < ns->nhistories; i++)
		if (ns->histories[i] == ns->histories[i - 1])
			report_ino(ns->c, ns->histories[i], "history object shared by two versions");
	for (size_t i = 0; i < ns->nloose; i++)
		if (!find_item(&ns->loose[i], ns->histories, ns->nhistories, sizeof(u64), by_u64) ||
		    find_inode(ns, ns->loose[i])) {
			report_ino(ns->c, ns->loose[i], "item without an inode");
			plan_drop(ns->c, ns->loose[i]);
		}
}

struct collector {
	struct ns *ns;
	u64 last_ino;
};

static int collect_item(void *arg, const struct tlfs_key *at, const void *raw, u16 size)
{
	struct collector *col = arg;
	struct ns *ns = col->ns;
	const struct tlfs_key key = *at;
	const u8 *data = raw;

	if (key.objectid == TLFS_HISTORY_OBJECTID && key.type == TLFS_HISTORY_KEY) {
		add_index(ns, &key, data, size);
		return 0;
	}
	if (key.objectid == TLFS_SNAP_OBJECTID && key.type == TLFS_SNAP_KEY) {
		add_snapshot(ns, &key, data, size);
		return 0;
	}
	if (key.objectid == TLFS_ORPHAN_OBJECTID && key.type == TLFS_ORPHAN_KEY) {
		ns->orphans = grow(ns->orphans, &ns->cap_orphans, ns->norphans, sizeof(u64));
		ns->orphans[ns->norphans++] = key.offset;
		return 0;
	}
	if (key.type == TLFS_VERSION_KEY) {
		add_version(ns, &key, data, size);
		return 0;
	}
	if (key.type == TLFS_LINEAGE_KEY) {
		add_head(ns, &key, data, size);
		return 0;
	}
	if (key.type == TLFS_CONFLICT_KEY) {
		hold_versions(lineage_of(ns, key.objectid), &key, data, size);
		if (!size || size > TLFS_CONFLICT_PART ||
		    (!(key.offset & 0xff) && (size < sizeof(struct tlfs_conflict) ||
					       !data[0] || data[0] > TLFS_CONFLICT_RESOLVED)))
			report_ino(ns->c, key.objectid, "conflict record is malformed");
		return 0;
	}
	if (key.type == TLFS_LINE_KEY || key.type == TLFS_LINEVER_KEY || key.type == TLFS_LINESTATE_KEY) {
		add_line_item(ns, &key, data, size);
		return 0;
	}
	if (key.type == TLFS_INODE_KEY) {
		if (key.offset && stray_inode_item(ns, &key))
			return 0;
		add_inode(ns, key.objectid, data, size);
		col->last_ino = key.objectid;
	} else if (key.objectid != col->last_ino && key.objectid >= TLFS_ROOT_INO) {
		add_loose(ns, &key, data, size);
		return 0;
	}
	if (key.type == TLFS_DIRENT_KEY)
		add_hash_item(ns, &key, data, size);
	else if (key.type == TLFS_DIRINDEX_KEY)
		add_index_item(ns, &key, data, size);
	else if (key.type == TLFS_EXTENT_KEY && ns->ninodes && ns->inodes[ns->ninodes - 1].ino == key.objectid)
		add_extent(ns, &key, data, size);
	else if (key.type == TLFS_XATTR_KEY && ns->ninodes && ns->inodes[ns->ninodes - 1].ino == key.objectid)
		check_xattr(ns, &key, data, size);
	else if (key.type == TLFS_ACL_KEY && ns->ninodes && ns->inodes[ns->ninodes - 1].ino == key.objectid)
		check_acl(ns, &key, data, size);
	else if (key.type == TLFS_CRYPT_KEY && ns->ninodes && ns->inodes[ns->ninodes - 1].ino == key.objectid &&
		 (key.offset || !size || size > TLFS_CRYPT_CONTEXT_MAX))
		report_ino(ns->c, key.objectid, "encryption context item is malformed");
	else if ((key.type == TLFS_VERITY_KEY || key.type == TLFS_VERITY_DESC_KEY) && ns->ninodes &&
		 ns->inodes[ns->ninodes - 1].ino == key.objectid &&
		 (!size || size > TLFS_INLINE_CHUNK || key.offset % TLFS_INLINE_CHUNK))
		report_ino(ns->c, key.objectid, "verity item is malformed");
	else if (key.type == TLFS_GRAVE_KEY)
		add_grave(ns, &key, data, size);
	else if (key.type == TLFS_DIRLOG_KEY && ns->ninodes && ns->inodes[ns->ninodes - 1].ino == key.objectid)
		add_dirlog(ns, &key, data, size);
	else if (key.type == TLFS_INLINE_KEY && ns->ninodes && ns->inodes[ns->ninodes - 1].ino == key.objectid)
		add_inline(ns, &key, size);
	return 0;
}

static void collect(struct ns *ns, u64 root, unsigned int level)
{
	struct tlfs_key after = { 0, 0, 0 };
	struct collector col = { ns, 0 };

	if (tlfs_tree_scan(&file_block_ops, &ns->c->fd, root, level, &after, collect_item, &col) != -ENOENT)
		report(ns->c, root, "cannot iterate the branch tree");
}

static int by_dir_index(const void *a, const void *b)
{
	const struct ns_entry *x = a, *y = b;

	if (x->dir != y->dir)
		return x->dir < y->dir ? -1 : 1;
	return x->index < y->index ? -1 : x->index > y->index;
}

static bool same_entry(const struct ns_entry *a, const struct ns_entry *b)
{
	return a->dir == b->dir && a->index == b->index && a->ino == b->ino && a->type == b->type &&
	       a->len == b->len && !memcmp(a->name, b->name, a->len);
}

static void plan_directory(struct checker *c, const struct ns_inode *n)
{
	u64 seq = n->dir_seq > n->max_index ? n->dir_seq : n->max_index + 1;

	plan(c, (struct fix){ .kind = FIX_INODE, .ino = n->ino, .nlink = 2 + n->subdirs, .size = n->names,
			      .dir_seq = seq, .files = n->files_seen });
}

static void plan_entry(struct checker *c, enum fix_kind kind, const struct ns_entry *e)
{
	struct fix f = { .kind = kind, .key = { e->dir, 0, 0 }, .len = e->len, .ino = e->ino, .index = e->index,
			 .type = e->type };

	memcpy(f.name, e->name, e->len);
	plan(c, f);
}

static void plan_index_drop(struct checker *c, const struct ns_entry *e)
{
	plan(c, (struct fix){ .kind = FIX_DELETE_KEY, .key = { e->dir, TLFS_DIRINDEX_KEY, e->index } });
}

static void match_entries(struct ns *ns)
{
	size_t i = 0, j = 0;

	sort_items(ns->by_hash, ns->nhash, sizeof(*ns->by_hash), by_dir_index);
	sort_items(ns->by_index, ns->nindex, sizeof(*ns->by_index), by_dir_index);
	while (i < ns->nhash || j < ns->nindex) {
		int cmp = i == ns->nhash ? 1 : j == ns->nindex ? -1 : by_dir_index(&ns->by_hash[i], &ns->by_index[j]);

		if (cmp < 0) {
			report_ino(ns->c, ns->by_hash[i].dir, "directory entry without an index item");
			plan_entry(ns->c, FIX_PUT_INDEX, &ns->by_hash[i++]);
		} else if (cmp > 0) {
			report_ino(ns->c, ns->by_index[j].dir, "directory index item without an entry");
			plan_index_drop(ns->c, &ns->by_index[j++]);
		} else {
			if (!same_entry(&ns->by_hash[i], &ns->by_index[j])) {
				report_ino(ns->c, ns->by_hash[i].dir, "directory entry and index item disagree");
				plan_entry(ns->c, FIX_PUT_INDEX, &ns->by_hash[i]);
			}
			i++;
			j++;
		}
	}
}

static void count_references(struct ns *ns)
{
	for (size_t i = 0; i < ns->nhash; i++) {
		const struct ns_entry *e = &ns->by_hash[i];
		struct ns_inode *dir = find_inode(ns, e->dir), *target = find_inode(ns, e->ino);

		if (!dir || (dir->mode & S_IFMT) != S_IFDIR) {
			report_ino(ns->c, e->dir, "directory entries in something that is not a directory");
			continue;
		}
		dir->names += e->len;
		if (e->index > dir->max_index)
			dir->max_index = e->index;
		if (!target) {
			report_ino(ns->c, e->dir, "directory entry points to a missing inode");
			plan_entry(ns->c, FIX_REMOVE_NAME, e);
			continue;
		}
		if (e->type != ((target->mode & S_IFMT) >> 12))
			report_ino(ns->c, e->ino, "directory entry type disagrees with the inode");
		target->refs++;
		if ((target->mode & S_IFMT) != S_IFDIR)
			dir->files_seen++;
		if ((target->mode & S_IFMT) == S_IFDIR) {
			dir->subdirs++;
			if (target->parent != e->dir)
				report_ino(ns->c, e->ino, "parent does not match the directory holding it");
		}
	}
}

static void mark_orphans(struct ns *ns)
{
	for (size_t i = 0; i < ns->norphans; i++) {
		struct ns_inode *n = find_inode(ns, ns->orphans[i]);

		if (!n)
			report_ino(ns->c, ns->orphans[i], "orphan record for a missing inode");
		else if (n->nlink)
			report_ino(ns->c, n->ino, "orphan record for a linked inode");
		else
			n->orphan = true;
	}
}

static void check_inline(struct ns *ns, const struct ns_inode *n)
{
	if (n->inlined != n->inline_born || (!n->inlined && n->inline_bytes)) {
		report_ino(ns->c, n->ino, "inline data disagrees with the inode state");
		plan(ns->c, (struct fix){ .kind = FIX_DROP_INLINE, .ino = n->ino });
		return;
	}
	if (n->inlined && (n->inline_bytes > n->size || n->size > TLFS_INLINE_MAX)) {
		report_ino(ns->c, n->ino, "inline data length disagrees with the file size");
		plan(ns->c, (struct fix){ .kind = FIX_INLINE_SIZE, .ino = n->ino, .size = n->inline_bytes });
		return;
	}
	if (n->inlined && n->block0)
		report_ino(ns->c, n->ino, "inline file also maps its first block");
}

static void check_acl_mark(struct ns *ns, const struct ns_inode *n)
{
	if (!ns->c->acl_marked || n->acl_mark == n->acl_item)
		return;
	report_ino(ns->c, n->ino, "access control mark disagrees with the access control item");
	plan(ns->c, (struct fix){ .kind = FIX_ACL_MARK, .ino = n->ino, .size = n->acl_item });
}

static void check_inodes(struct ns *ns)
{
	char what[96];

	for (size_t i = 0; i < ns->ninodes; i++) {
		const struct ns_inode *n = &ns->inodes[i];
		bool root = n->ino == TLFS_ROOT_INO;

		check_acl_mark(ns, n);
		if (n->blocks != n->extent_blocks)
			report_ino(ns->c, n->ino, "block count disagrees with its extents");
		if (n->extent_blocks && (n->mode & S_IFMT) != S_IFREG)
			report_ino(ns->c, n->ino, "extents on something that is not a regular file");
		if (n->written_end > (n->size + TLFS_BLOCK_SIZE - 1) / TLFS_BLOCK_SIZE) {
			char detail[192];

			snprintf(detail, sizeof(detail), "written extent beyond the end of the file (size %llu, blocks %llu-%llu, "
				 "born %llu, versions %llu, links %u)", (unsigned long long)n->size,
				 (unsigned long long)(n->written_end - n->written_blocks),
				 (unsigned long long)n->written_end - 1,
				 (unsigned long long)(n->written_flags >> TLFS_EXTENT_BORN_SHIFT),
				 (unsigned long long)n->versions, n->nlink);
			report_ino(ns->c, n->ino, detail);
		}
		if (n->retired && (n->nlink || (n->mode & S_IFMT) != S_IFREG || !n->versions))
			report_ino(ns->c, n->ino, "kept deleted file is linked, not a regular file or has no versions");
		if (n->retired && !n->orphan)
			ns->history_sum += n->extent_blocks;
		if (!n->nlink) {
			if (!n->orphan && !n->retired) {
				report_ino(ns->c, n->ino, "unlinked inode without an orphan record");
				plan(ns->c, (struct fix){ .kind = FIX_ORPHAN, .ino = n->ino });
			}
			if (n->refs)
				report_ino(ns->c, n->ino, "unlinked inode still has directory entries");
			continue;
		}
		if ((n->mode & S_IFMT) == S_IFDIR) {
			if (n->nlink != 2 + n->subdirs || n->size != n->names || n->dir_seq <= n->max_index ||
			    n->files != n->files_seen)
				plan_directory(ns->c, n);
			if (n->files != n->files_seen) {
				snprintf(what, sizeof(what), "entry count %u, expected %u", n->files, n->files_seen);
				report_ino(ns->c, n->ino, what);
			}
			if (n->nlink != 2 + n->subdirs) {
				snprintf(what, sizeof(what), "link count %u, expected %u", n->nlink, 2 + n->subdirs);
				report_ino(ns->c, n->ino, what);
			}
			if (n->refs != (root ? 0 : 1))
				report_ino(ns->c, n->ino, "directory is not referenced exactly once");
			if (root && n->parent != n->ino)
				report_ino(ns->c, n->ino, "root directory parent is not itself");
			if (n->size != n->names)
				report_ino(ns->c, n->ino, "directory size disagrees with its entries");
			if (n->dir_seq <= n->max_index || n->dir_seq < 2)
				report_ino(ns->c, n->ino, "directory sequence number would reuse an index");
			continue;
		}
		if (n->system) {
			if (n->refs || n->nlink != 1 || (n->mode & S_IFMT) != S_IFREG)
				report_ino(ns->c, n->ino, "system inode is linked or not a regular file");
		} else if (!n->refs) {
			report_ino(ns->c, n->ino, "isolated inode");
			plan(ns->c, (struct fix){ .kind = FIX_ORPHAN, .ino = n->ino });
		} else if (n->nlink != n->refs) {
			plan(ns->c, (struct fix){ .kind = FIX_NLINK, .ino = n->ino, .nlink = n->refs });
			snprintf(what, sizeof(what), "link count %u, referenced %u times", n->nlink, n->refs);
			report_ino(ns->c, n->ino, what);
		}
		if ((n->mode & S_IFMT) == S_IFLNK && n->inline_bytes != n->size)
			report_ino(ns->c, n->ino, "symbolic link target length disagrees with its size");
		if ((n->mode & S_IFMT) == S_IFREG)
			check_inline(ns, n);
	}
}

static void report_count(struct checker *c, u64 ino, const char *fmt, u64 a, u64 b)
{
	char what[96];

	snprintf(what, sizeof(what), fmt, (unsigned long long)a, (unsigned long long)b);
	report_ino(c, ino, what);
}

static int by_oid(const void *a, const void *b)
{
	u64 x = *(const u64 *)a, y = ((const struct ns_lineage *)b)->oid;

	return x < y ? -1 : x > y;
}

static void plan_lineage(struct ns *ns, u64 oid)
{
	plan_drop(ns->c, oid);
	for (size_t i = 0; i < ns->nirefs; i++)
		if (ns->irefs[i].ino == oid)
			plan_history_drop(ns->c, ns->irefs[i].seq);
}

static void check_lineages(struct ns *ns)
{
	for (size_t i = 0; i < ns->nlineages; i++) {
		const struct ns_lineage *l = &ns->lineages[i];
		const struct ns_inode *n = l->head ? find_inode(ns, l->owner) : NULL;

		if (!n || n->lineage != l->oid) {
			report_ino(ns->c, l->oid, "versions without a file that owns them");
			plan_lineage(ns, l->oid);
		} else if (l->seen_versions != n->versions || (n->versions && l->last_history != n->history)) {
			if (l->seen_versions != n->versions)
				report_count(ns->c, n->ino, "version count %llu, version items end at %llu", n->versions,
					     l->seen_versions);
			else
				report_ino(ns->c, n->ino, "latest history object disagrees with the last version");
			plan(ns->c, (struct fix){ .kind = FIX_VERSIONS, .ino = n->ino, .size = l->seen_versions,
						  .index = l->seen_versions ? l->last_history : 0 });
		}
		if (find_inode(ns, l->oid))
			report_ino(ns->c, l->oid, "lineage shares its number with an inode");
	}
	for (size_t i = 0; i < ns->ninodes; i++) {
		const struct ns_inode *n = &ns->inodes[i];
		const struct ns_lineage *l = n->lineage ? find_item(&n->lineage, ns->lineages, ns->nlineages,
								    sizeof(*ns->lineages), by_oid) : NULL;

		if (n->lineage ? !l : n->versions) {
			report_ino(ns->c, n->ino, "versions recorded without their lineage");
			plan(ns->c, (struct fix){ .kind = FIX_FORGET_HISTORY, .ino = n->ino });
		}
		else if (l && l->head && l->owner != n->ino)
			report_ino(ns->c, n->ino, "claims a lineage owned by another file");
	}
	for (size_t i = 0; i < ns->ngraves; i++) {
		const struct ns_inode *n = find_inode(ns, ns->graves[i].ino);

		if (n && !n->retired)
			report_ino(ns->c, ns->graves[i].dir, "grave points to a file that is not kept");
	}
}

static void check_snapshots(struct ns *ns)
{
	char what[96];

	for (size_t i = 0; i < ns->nlineages; i++)
		if (ns->lineages[i].held && ns->lineages[i].head &&
		    (!ns->lineages[i].seen_versions || ns->lineages[i].held < ns->lineages[i].first_version))
			report_ino(ns->c, ns->lineages[i].oid, "version used by an open conflict was removed");

	for (size_t s = 0; s < ns->nsnaps; s++)
		for (size_t i = 0; i < ns->nlineages; i++) {
			const struct ns_lineage *l = &ns->lineages[i];

			if (!l->born || l->born >= ns->snaps[s].seq ||
			    (l->seen_versions && l->first_seq < ns->snaps[s].seq))
				continue;
			snprintf(what, sizeof(what), "version seen by snapshot %llu was removed",
				 (unsigned long long)ns->snaps[s].id);
			report_ino(ns->c, l->oid, what);
		}
}

static void check_namespace(struct checker *c, u64 branch, u64 root, unsigned int level, const struct counts *want)
{
	struct ns ns = { .c = c };

	c->branch = branch;

	collect(&ns, root, level);
	if (ns.ninodes != want->inodes) {
		char what[96];

		snprintf(what, sizeof(what), "branch counts %llu inode(s), found %zu", (unsigned long long)want->inodes,
			 ns.ninodes);
		report(c, TLFS_SB_FIRST, what);
	}
	if (!find_inode(&ns, TLFS_ROOT_INO))
		report_ino(c, TLFS_ROOT_INO, "root directory missing");
	match_entries(&ns);
	count_references(&ns);
	mark_orphans(&ns);
	check_inodes(&ns);
	check_lineages(&ns);
	check_snapshots(&ns);
	check_histories(&ns);
	check_index(&ns, want);
	if (ns.ninodes != want->inodes || ns.history_sum != want->history || ns.line_sum != want->lines) {
		c->counts = grow(c->counts, &c->cap_counts, c->ncounts, sizeof(*c->counts));
		c->counts[c->ncounts++] = (struct branch_counts){ branch, ns.ninodes, ns.history_sum, ns.line_sum };
	}
	free(ns.vrefs);
	free(ns.irefs);
	free(ns.lineages);
	free(ns.graves);
	free(ns.snaps);
	free(ns.histories);
	free(ns.loose);
	free(ns.inodes);
	free(ns.by_hash);
	free(ns.by_index);
	free(ns.orphans);
}

static void branch_leaf(struct checker *c, u64 bnr, const void *block)
{
	for (unsigned int i = 0; i < tlfs_node_nritems(block); i++) {
		struct tlfs_key key;
		const struct tlfs_branch_item *branch;
		struct counts want;
		u16 size;

		tlfs_node_key(block, i, &key);
		if (key.type == TLFS_CSUM_KEY) {
			tlfs_item_data(block, i, &size);
			if (key.objectid != TLFS_CSUM_OBJECTID || size != sizeof(struct tlfs_csum_item) ||
			    key.offset % TLFS_CSUM_PER_ITEM)
				report(c, bnr, "malformed checksum item");
			continue;
		}
		if (key.type != TLFS_BRANCH_KEY)
			continue;
		branch = tlfs_item_data(block, i, &size);
		if (size < sizeof(*branch)) {
			report(c, bnr, "short branch item");
			continue;
		}
		walk(c, le64_to_cpu(branch->root), branch->level, NULL, NULL, NULL);
		if (branch->base_root)
			walk(c, le64_to_cpu(branch->base_root), branch->base_level, NULL, NULL, NULL);
		if (key.objectid >= le64_to_cpu(c->sb.next_branch))
			report(c, bnr, "branch number not below the superblock counter");
		if (key.objectid == TLFS_MAIN_BRANCH)
			want = (struct counts){ le64_to_cpu(c->sb.inode_count), le64_to_cpu(c->sb.history_blocks),
						le64_to_cpu(c->sb.line_bytes) };
		else
			want = (struct counts){ le64_to_cpu(branch->inode_count), le64_to_cpu(branch->history_blocks),
						le64_to_cpu(branch->line_bytes) };
		check_namespace(c, key.objectid, le64_to_cpu(branch->root), branch->level, &want);
	}
}

static void report_cb(void *ctx, u64 bnr, const char *what)
{
	report(ctx, bnr, what);
}

static void check_csum_owners(struct checker *c)
{
	struct tlfs_key after = { TLFS_CSUM_OBJECTID, TLFS_CSUM_KEY - 1, ~0ULL }, key;
	struct tlfs_csum_item it;
	uint16_t size;
	u32 count;

	while (!tlfs_tree_next(&file_block_ops, &c->fd, le64_to_cpu(c->sb.root_tree), c->sb.root_level, &after, &key,
			       &it, sizeof(it), &size) &&
	       key.objectid == TLFS_CSUM_OBJECTID && key.type == TLFS_CSUM_KEY) {
		after = key;
		for (unsigned int i = 0; i < TLFS_CSUM_PER_ITEM; i++)
			if ((le64_to_cpu(it.present) & (1ULL << i)) && !space_stored(&c->sp, key.offset + i, &count) &&
			    !count)
				report(c, key.offset + i, "checksum for a free block");
	}
}

static void check_lines_max(struct checker *c)
{
	u64 n = le64_to_cpu(c->sb.lines_max);

	if (n && (n < TLFS_LINES_FILE_MIN || n > TLFS_LINES_FILE_MAX))
		report(c, TLFS_SB_FIRST, "line record size limit out of range");
}

static void compare_refcounts(struct checker *c)
{
	u64 free_blocks = space_compare(&c->sp, report_cb, c);
	char what[96];

	if (free_blocks != le64_to_cpu(c->sb.free_blocks)) {
		snprintf(what, sizeof(what), "superblock counts %llu free block(s), found %llu",
			 (unsigned long long)le64_to_cpu(c->sb.free_blocks), (unsigned long long)free_blocks);
		report(c, TLFS_SB_FIRST, what);
	}
	if (c->sp.nsuspect || c->sp.all_suspect)
		printf("unfinished commit %llu: %s refcount page(s) to be rewritten\n",
		       (unsigned long long)c->generation + 1, c->sp.all_suspect ? "all" : "some");
}

static bool record_ok(u16 type, const void *payload, u16 len)
{
	switch (type) {
	case TLFS_LOG_INODE:
		return len == sizeof(struct tlfs_inode_item);
	case TLFS_LOG_DROP_EXTENTS:
		return true;
	case TLFS_LOG_DROP_RANGE:
		return len == sizeof(struct tlfs_log_range);
	case TLFS_LOG_EXTENTS:
		return len % sizeof(struct tlfs_log_extent) == 0;
	case TLFS_LOG_VERSION:
		return len == sizeof(struct tlfs_log_version);
	case TLFS_LOG_DROP_ITEMS:
		return len == sizeof(struct tlfs_log_drop_items);
	case TLFS_LOG_ITEM:
		return len >= sizeof(struct tlfs_log_item) && len - sizeof(struct tlfs_log_item) <= TLFS_MAX_ITEM;
	case TLFS_LOG_CSUM:
		return len >= sizeof(struct tlfs_log_csum) &&
		       (len - sizeof(struct tlfs_log_csum)) % sizeof(__le32) == 0;
	case TLFS_LOG_INLINE:
		return !len || (len >= sizeof(__le64) && len - sizeof(__le64) <= TLFS_INLINE_MAX);
	case TLFS_LOG_DIR_OP:
		return len >= sizeof(struct tlfs_log_dir_op) &&
		       len - sizeof(struct tlfs_log_dir_op) == le16_to_cpu(((const struct tlfs_log_dir_op *)payload)->len);
	default:
		return false;
	}
}

static bool log_records_ok(const u8 *block, unsigned int *records)
{
	u32 used = le32_to_cpu(((const struct tlfs_log_block *)block)->used);
	u32 pos = sizeof(struct tlfs_log_block);

	if (used < pos || used > TLFS_BLOCK_SIZE)
		return false;
	while (pos < used) {
		const struct tlfs_log_record *rec = (const struct tlfs_log_record *)(block + pos);
		u16 type, len;

		if (used - pos < sizeof(*rec))
			return false;
		type = le16_to_cpu(rec->type);
		len = le16_to_cpu(rec->len);
		if (used - pos - sizeof(*rec) < len || !record_ok(type, rec + 1, len))
			return false;
		pos += sizeof(*rec) + len;
		(*records)++;
	}
	return true;
}

struct log_anchor {
	u64 seq;
	u64 head;
};

static unsigned int read_anchors(struct checker *c, struct log_anchor *found)
{
	u8 block[TLFS_BLOCK_SIZE];
	const struct tlfs_log_anchor *a = (const struct tlfs_log_anchor *)block;
	u64 anchor = TLFS_LOG_ANCHOR(le64_to_cpu(c->sb.rc_pages));
	unsigned int n = 0;

	for (u64 slot = 0; slot < TLFS_LOG_ANCHORS; slot++) {
		if (read_block(c->fd, anchor + slot, block) || le32_to_cpu(a->magic) != TLFS_ANCHOR_MAGIC ||
		    !tlfs_block_csum_ok(block) || le64_to_cpu(a->committed) != c->generation)
			continue;
		found[n].seq = le64_to_cpu(a->seq);
		found[n++].head = le64_to_cpu(a->head);
	}
	if (n > 1 && found[1].seq > found[0].seq) {
		struct log_anchor t = found[0];

		found[0] = found[1];
		found[1] = t;
	}
	return n;
}

static u64 bad_log_block(struct checker *c, const struct log_anchor *a, u64 *blocks, unsigned int *records)
{
	u8 block[TLFS_BLOCK_SIZE];
	const struct tlfs_log_block *lb = (const struct tlfs_log_block *)block;

	*blocks = 0;
	*records = 0;
	for (u64 bnr = a->head; bnr; bnr = le64_to_cpu(lb->prev), (*blocks)++)
		if (bnr < c->data_start || bnr >= c->total || *blocks >= c->total || read_block(c->fd, bnr, block) ||
		    le32_to_cpu(lb->magic) != TLFS_LOG_MAGIC || !tlfs_block_csum_ok(block) ||
		    le64_to_cpu(lb->bytenr) != bnr || le64_to_cpu(lb->committed) != c->generation ||
		    le64_to_cpu(lb->seq) > a->seq || !log_records_ok(block, records))
			return bnr;
	return 0;
}

static void check_log(struct checker *c)
{
	struct log_anchor anchors[TLFS_LOG_ANCHORS];
	unsigned int n = read_anchors(c, anchors), i, records;
	u64 blocks, first_bad = 0;
	u8 block[TLFS_BLOCK_SIZE];
	const struct tlfs_log_block *lb = (const struct tlfs_log_block *)block;
	u32 count = 0;

	for (i = 0; i < n; i++) {
		u64 bad = bad_log_block(c, &anchors[i], &blocks, &records);

		if (!bad)
			break;
		first_bad = first_bad ?: bad;
	}
	if (!n)
		return;
	if (i == n) {
		report(c, first_bad, "damaged log block");
		return;
	}
	if (i)
		printf("log of anchor %llu is incomplete, mount replays anchor %llu\n",
		       (unsigned long long)anchors[0].seq, (unsigned long long)anchors[i].seq);
	for (u64 bnr = anchors[i].head; bnr; bnr = le64_to_cpu(lb->prev)) {
		read_block(c->fd, bnr, block);
		if (space_referenced(&c->sp, bnr) || space_stored(&c->sp, bnr, &count) || count)
			report(c, bnr, "log block is also in use");
	}
	printf("pending log: %llu block(s), %u record(s)\n", (unsigned long long)blocks, records);
	c->log_pending = blocks;
}

static int check(struct checker *c, const char *path)
{
	c->fd = open_device(path, c->repair ? O_RDWR : O_RDONLY);
	if (c->fd < 0) {
		perror(path);
		return FSCK_ERROR;
	}
	if (pick_super(c)) {
		printf("no valid superblock\n");
		return FSCK_ERROR;
	}
	if (tlfs_unknown_incompat(&c->sb) || tlfs_unknown_ro_compat(&c->sb)) {
		printf("unknown features: incompatible 0x%llx, read-only compatible 0x%llx; cannot check this volume\n",
		       (unsigned long long)tlfs_unknown_incompat(&c->sb),
		       (unsigned long long)tlfs_unknown_ro_compat(&c->sb));
		return FSCK_ERROR;
	}
	if (tlfs_unknown_compat(&c->sb))
		printf("unknown compatible features 0x%llx, checked as far as known\n",
		       (unsigned long long)tlfs_unknown_compat(&c->sb));
	c->total = le64_to_cpu(c->sb.total_blocks);
	c->generation = le64_to_cpu(c->sb.generation);
	c->data_start = TLFS_DATA_START(le64_to_cpu(c->sb.rc_pages));
	c->node_blocks = TLFS_NODE_BLOCKS(le64_to_cpu(c->sb.feature_incompat));
	c->backrefs_on = le64_to_cpu(c->sb.feature_ro_compat) & TLFS_FEATURE_RO_COMPAT_BACKREFS;
	c->acl_marked = le64_to_cpu(c->sb.feature_ro_compat) & TLFS_FEATURE_RO_COMPAT_ACL_MARK;
	check_lines_max(c);
	if (space_init(&c->sp, c->fd, &c->sb))
		report(c, le64_to_cpu(c->sb.rc_ext), "refcount regions damaged, checked the base table only");
	walk(c, le64_to_cpu(c->sb.root_tree), c->sb.root_level, NULL, NULL, branch_leaf);
	if (c->check_data)
		check_csum_owners(c);
	if (c->backrefs_on)
		backrefs_check(&c->backrefs, c->fd, &c->sb, report_cb, c);
	compare_refcounts(c);
	check_log(c);
	printf("history: %llu block(s), %llu line byte(s)\n", (unsigned long long)le64_to_cpu(c->sb.history_blocks),
	       (unsigned long long)le64_to_cpu(c->sb.line_bytes));
	printf("%s: %u problem(s), %u repaired, generation %llu\n", path, c->problems, c->fixed,
	       (unsigned long long)c->generation);
	if (c->fixed)
		fsync(c->fd);
	return 0;
}

static void finish(struct checker *c)
{
	space_free(&c->sp);
	backrefs_free(&c->backrefs);
	free(c->counts);
	free(c->amb);
	free(c->fixes.f);
	if (c->fd >= 0)
		close(c->fd);
}

static void release_device(struct checker *c)
{
	close(c->fd);
	c->fd = -1;
}

static bool rebuild(struct checker *c, const char *path)
{
	if (!c->repair || c->problems == c->fixed)
		return false;
	if (c->log_pending) {
		printf("mount the volume once to replay the pending log, then repair again\n");
		return false;
	}
	release_device(c);
	return !repair_derived(path, &c->sp, &c->backrefs, c->counts, c->ncounts);
}

static unsigned int quiet_problems(const char *path, bool check_data)
{
	struct checker t = { .fd = -1, .check_data = check_data };
	int saved, null = open("/dev/null", O_WRONLY);
	unsigned int n;

	fflush(stdout);
	saved = dup(1);
	dup2(null, 1);
	n = check(&t, path) ? ~0U : t.problems;
	fflush(stdout);
	dup2(saved, 1);
	close(saved);
	close(null);
	finish(&t);
	return n;
}

static void use_copies(struct checker *c, unsigned int mask)
{
	for (unsigned int i = 0; i < c->namb; i++) {
		const u8 *block = mask >> i & 1 ? c->amb[i].other : c->amb[i].chosen;

		write_node(c->fd, c->amb[i].bnr, block);
		write_node(c->fd, c->amb[i].bnr + TLFS_NODE_SPAN, block);
	}
	fsync(c->fd);
}

static bool settle_ambiguous(struct checker *c, const char *path)
{
	unsigned int best = 0, least;

	if (!c->repair || c->problems == c->fixed || !c->namb || c->amb_overflow)
		return false;
	least = quiet_problems(path, c->check_data);
	for (unsigned int mask = 1; mask < 1U << c->namb; mask++) {
		unsigned int n;

		use_copies(c, mask);
		n = quiet_problems(path, c->check_data);
		if (n < least) {
			least = n;
			best = mask;
		}
	}
	use_copies(c, best);
	if (best)
		printf("kept the other copy of %d node(s), which leaves fewer problems\n", __builtin_popcount(best));
	return best;
}

int main(int argc, char **argv)
{
	struct checker c = { .fd = -1 };
	const char *path = NULL;
	int devices = 0, rc;

	for (int i = 1; i < argc; i++) {
		if (argv[i][0] != '-') {
			path = argv[i];
			devices++;
		} else if (!strcmp(argv[i], "-c")) {
			c.check_data = true;
		} else if (!strcmp(argv[i], "-y")) {
			c.repair = true;
		}
	}
	if (devices != 1) {
		fprintf(stderr, "usage: fsck.tlfs [-n] [-f] [-c] [-y] <device>\n");
		return FSCK_USAGE;
	}
	unsigned int done = 0;

	rc = check(&c, path);
	if (!rc && settle_ambiguous(&c, path)) {
		done = c.fixed;
		finish(&c);
		c = (struct checker){ .fd = -1, .check_data = c.check_data, .repair = true, .fixed = done };
		printf("checking again with the kept copies\n");
		rc = check(&c, path);
	}
	for (int round = 0; !rc && c.repair && c.problems > c.fixed - done && (c.fixes.n || c.pruned) &&
			    !c.log_pending && round < 3;
	     round++) {
		done = c.fixed + c.fixes.n;
		release_device(&c);
		if (c.fixes.n && repair_namespace(path, &c.fixes))
			break;
		finish(&c);
		c = (struct checker){ .fd = -1, .check_data = c.check_data, .repair = true, .fixed = done };
		printf("checking again after the namespace repairs\n");
		rc = check(&c, path);
	}
	if (!rc && rebuild(&c, path)) {
		struct checker again = { .fd = -1, .check_data = c.check_data };

		finish(&c);
		printf("checking again after the repair\n");
		rc = check(&again, path);
		finish(&again);
		return rc ?: again.problems ? FSCK_UNCORRECTED : FSCK_CORRECTED;
	}
	finish(&c);
	return rc ?: !c.problems ? FSCK_CLEAN : c.fixed < c.problems ? FSCK_UNCORRECTED : FSCK_CORRECTED;
}
