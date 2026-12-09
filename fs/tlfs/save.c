// SPDX-License-Identifier: GPL-2.0
#include <linux/rcupdate.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#include "tlfs.h"

#define TLFS_GRAVE_BATCH 16

struct tlfs_moved {
	struct list_head link;
	unsigned long when;
	u64 dir;
	u64 ino;
	unsigned int len;
	char name[];
};

static bool moved_match(const struct tlfs_moved *m, u64 dir, const struct qstr *name)
{
	return m->dir == dir && m->len == name->len && !memcmp(m->name, name->name, name->len);
}

static void moved_drop(struct tlfs_fs *fs, struct tlfs_moved *m)
{
	list_del(&m->link);
	fs->nmoved--;
	kfree(m);
}

static void moved_expire(struct tlfs_fs *fs)
{
	struct tlfs_moved *m, *next;

	list_for_each_entry_safe(m, next, &fs->moved, link)
		if (time_after(jiffies, m->when + TLFS_SAVE_WINDOW) || fs->nmoved > TLFS_MOVED_MAX)
			moved_drop(fs, m);
}

void tlfs_moved_note(struct tlfs_fs *fs, u64 dir, const struct qstr *name, u64 ino)
{
	struct tlfs_moved *m = kmalloc(struct_size(m, name, name->len), GFP_NOFS);

	if (!m)
		return;
	*m = (struct tlfs_moved){ .when = jiffies, .dir = dir, .ino = ino, .len = name->len };
	memcpy(m->name, name->name, name->len);
	spin_lock(&fs->moved_lock);
	list_add_tail(&m->link, &fs->moved);
	fs->nmoved++;
	moved_expire(fs);
	spin_unlock(&fs->moved_lock);
}

u64 tlfs_moved_take(struct tlfs_fs *fs, u64 dir, const struct qstr *name)
{
	struct tlfs_moved *m;
	u64 ino = 0;

	spin_lock(&fs->moved_lock);
	moved_expire(fs);
	list_for_each_entry_reverse(m, &fs->moved, link) {
		if (moved_match(m, dir, name)) {
			ino = m->ino;
			moved_drop(fs, m);
			break;
		}
	}
	spin_unlock(&fs->moved_lock);
	return ino;
}

void tlfs_moved_free(struct tlfs_fs *fs)
{
	struct tlfs_moved *m, *next;

	list_for_each_entry_safe(m, next, &fs->moved, link)
		moved_drop(fs, m);
}

#define GRAVE_ROOM (sizeof(struct tlfs_grave) + TLFS_NAME_LEN)

struct grave_walk {
	u64 from;
	bool end;
};

static u64 grave_hash(const struct qstr *name)
{
	return tlfs_name_hash(name->name, name->len);
}

static bool pending_grave(struct tlfs_op *op, struct inode *dir, u64 hash, u8 *buf, u16 *size, int *live)
{
	u64 at;

	*live = tlfs_grave_pending(op->br, dir->i_ino, hash, false, &at, buf, GRAVE_ROOM, size);
	return *live >= 0 && at == hash;
}

static int lookup_grave(struct tlfs_op *op, struct inode *dir, u64 hash, u8 *buf, u16 *size, bool *on_tree)
{
	struct tlfs_key key = { dir->i_ino, TLFS_GRAVE_KEY, hash };
	int live, err;

	*on_tree = false;
	if (pending_grave(op, dir, hash, buf, size, &live))
		return live ? 0 : -ENOENT;
	err = tlfs_op_lookup(op, &key, buf, GRAVE_ROOM, size);
	*on_tree = !err;
	return err;
}

static int walk_graves(struct tlfs_op *op, struct inode *dir, struct grave_walk *w, u64 *hash, u8 *buf, u16 *size)
{
	struct tlfs_key after, key;
	u8 tmp[GRAVE_ROOM];
	u16 tsize, psize, seen;
	u64 at = 0;
	int live, err, p;

	if (w->end)
		return 0;
	p = tlfs_grave_pending(op->br, dir->i_ino, w->from, true, &at, buf, GRAVE_ROOM, &psize);
	after = w->from ? (struct tlfs_key){ dir->i_ino, TLFS_GRAVE_KEY, w->from - 1 } :
			  (struct tlfs_key){ dir->i_ino, TLFS_GRAVE_KEY - 1, ~0ULL };
	for (;;) {
		err = tlfs_op_next(op, &after, &key, tmp, sizeof(tmp), &tsize);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) &&
				       (key.objectid != dir->i_ino || key.type != TLFS_GRAVE_KEY))) {
			err = -ENOENT;
			break;
		}
		if (err)
			return err;
		if (p == 1 && key.offset > at)
			break;
		if (!pending_grave(op, dir, key.offset, NULL, &seen, &live))
			break;
		after = key;
	}
	if (!err && (p != 1 || key.offset < at)) {
		memcpy(buf, tmp, tsize);
		*size = tsize;
		*hash = key.offset;
	} else if (p == 1) {
		*size = psize;
		*hash = at;
	} else {
		return err == -ENOENT ? 0 : err;
	}
	w->end = *hash == U64_MAX;
	w->from = *hash + 1;
	return 1;
}

static int read_grave(struct tlfs_op *op, struct inode *dir, const struct qstr *name, u64 *ino, bool *on_tree)
{
	u8 buf[GRAVE_ROOM];
	struct tlfs_grave *g = (struct tlfs_grave *)buf;
	u16 size;
	int err = lookup_grave(op, dir, grave_hash(name), buf, &size, on_tree);

	*ino = 0;
	if (err)
		return err == -ENOENT ? 0 : err;
	if (size < sizeof(*g) || size != sizeof(*g) + le16_to_cpu(g->name_len))
		return -EUCLEAN;
	if (le16_to_cpu(g->name_len) == name->len && !memcmp(g + 1, name->name, name->len))
		*ino = le64_to_cpu(g->ino);
	return 0;
}

static int read_retired(struct tlfs_op *op, u64 ino, struct tlfs_inode_item *it)
{
	struct tlfs_key key = { ino, TLFS_INODE_KEY, 0 };
	u16 size;
	int err = tlfs_op_lookup(op, &key, it, sizeof(*it), &size);

	if (err)
		return err;
	if (size != sizeof(*it))
		return -EUCLEAN;
	if (!(le64_to_cpu(it->state) & TLFS_INODE_RETIRED) || tlfs_orphaned(op->br, op, ino))
		return -ENOENT;
	return 0;
}

static int release_retired(struct tlfs_op *op, struct super_block *sb, u64 ino)
{
	struct tlfs_inode_item it;
	int err;

	if (tlfs_in_memory(op->br, ino))
		return 0;
	err = read_retired(op, ino, &it);
	if (err)
		return err == -ENOENT ? 0 : err;
	return tlfs_op_delete_inode(op, ino, le64_to_cpu(it.lineage), true);
}

static int release_batch(struct tlfs_op *op, struct inode *dir, struct grave_walk *w)
{
	u8 buf[GRAVE_ROOM];
	u16 size;
	u64 hash;
	int n, err;

	for (n = 0; n < TLFS_GRAVE_BATCH; n++) {
		err = walk_graves(op, dir, w, &hash, buf, &size);
		if (err <= 0)
			return err;
		if (size >= sizeof(struct tlfs_grave))
			err = release_retired(op, dir->i_sb, le64_to_cpu(((struct tlfs_grave *)buf)->ino));
		if (err)
			return err;
	}
	return 1;
}

int tlfs_release_graves(struct inode *dir)
{
	struct grave_walk w = { 0 };
	struct tlfs_op op;
	int more;

	do {
		more = tlfs_op_begin_shared(TLFS_BR(dir), &op, dir, NULL);
		if (more)
			return more;
		more = release_batch(&op, dir, &w);
		more = tlfs_op_end(&op, min(more, 0)) ?: more;
	} while (more > 0);
	return more;
}

static bool worth_keeping(struct tlfs_op *op, struct inode *inode)
{
	u64 blocks = inode->i_blocks >> (TLFS_BLOCK_SHIFT - 9);

	return S_ISREG(inode->i_mode) && TLFS_I(inode)->versions && !tlfs_op_no_history(op, inode) &&
	       blocks <= op->fs->history_limit / 10;
}

int tlfs_op_bury(struct tlfs_op *op, struct inode *dir, const struct qstr *name, struct inode *inode)
{
	u8 buf[GRAVE_ROOM];
	struct tlfs_grave *g = (struct tlfs_grave *)buf;
	bool on_tree = false;
	u64 old = 0;
	int err;

	if (inode->i_nlink || !worth_keeping(op, inode))
		return 0;
	err = test_and_clear_bit(TLFS_NO_GRAVES, &TLFS_I(dir)->state) ? 0 :
									   read_grave(op, dir, name, &old, &on_tree);
	if (!err && old && old != inode->i_ino)
		err = release_retired(op, dir->i_sb, old);
	if (err)
		return err;
	memset(g, 0, sizeof(*g));
	g->ino = cpu_to_le64(inode->i_ino);
	g->name_len = cpu_to_le16(name->len);
	memcpy(g + 1, name->name, name->len);
	err = tlfs_grave_delay(op, dir->i_ino, grave_hash(name), buf, sizeof(*g) + name->len, on_tree);
	if (err)
		return err;
	TLFS_I(inode)->retired = true;
	return tlfs_op_write_inode(op, inode, false);
}

static int extent_blocks(struct tlfs_op *op, u64 ino, u64 *blocks)
{
	struct tlfs_key after = { ino, TLFS_EXTENT_KEY - 1, ~0ULL }, key;
	struct tlfs_zextent ext;
	u16 size;
	int err;

	*blocks = 0;
	for (;;) {
		err = tlfs_op_next(op, &after, &key, &ext, sizeof(ext), &size);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) &&
				       (key.objectid != ino || key.type != TLFS_EXTENT_KEY)))
			return 0;
		if (err)
			return err;
		after = key;
		if (ext.ext.bytenr)
			*blocks += le64_to_cpu(ext.ext.blocks);
	}
}

int tlfs_retire(struct inode *inode)
{
	struct tlfs_op op;
	u64 blocks = 0;
	int err = tlfs_op_begin_shared(TLFS_BR(inode), &op, inode, NULL);

	if (err)
		return err;
	if (!tlfs_orphaned(op.br, &op, inode->i_ino))
		return tlfs_op_end(&op, 0);
	err = extent_blocks(&op, inode->i_ino, &blocks);
	if (!err)
		err = tlfs_op_drop_orphan(&op, inode->i_ino);
	if (!err)
		tlfs_br_add(op.br, &op.br->history_blocks, blocks);
	err = tlfs_op_end(&op, err);
	if (!err)
		tlfs_history_check(op.fs);
	return err;
}

static int drop_graves_of(struct tlfs_op *op, struct inode *dir, u64 ino)
{
	struct grave_walk w = { 0 };
	u8 buf[GRAVE_ROOM];
	bool on_tree;
	u16 size;
	u64 hash;
	int err;

	while ((err = walk_graves(op, dir, &w, &hash, buf, &size)) > 0) {
		if (size < sizeof(struct tlfs_grave) || le64_to_cpu(((struct tlfs_grave *)buf)->ino) != ino)
			continue;
		err = lookup_grave(op, dir, hash, buf, &size, &on_tree) ?:
		      tlfs_grave_delay(op, dir->i_ino, hash, NULL, 0, on_tree);
		if (err)
			return err;
	}
	return err;
}

int tlfs_op_unretire(struct tlfs_op *op, struct inode *dir, const struct qstr *name, struct inode *inode)
{
	u64 blocks = 0;
	int err;

	if (!TLFS_I(inode)->retired)
		return 0;
	err = drop_graves_of(op, dir, inode->i_ino);
	if (!err && !tlfs_orphaned(op->br, op, inode->i_ino)) {
		err = extent_blocks(op, inode->i_ino, &blocks);
		tlfs_br_add(op->br, &op->br->history_blocks, -blocks);
	}
	if (!err)
		TLFS_I(inode)->retired = false;
	return err;
}

int tlfs_op_inherit_grave(struct tlfs_op *op, struct inode *dir, const struct qstr *name, struct inode *inode)
{
	struct tlfs_inode_item it;
	struct tlfs_heir h;
	bool on_tree;
	u64 ino;
	int err;

	if (test_bit(TLFS_NO_GRAVES, &TLFS_I(dir)->state))
		return 0;
	err = read_grave(op, dir, name, &ino, &on_tree);
	if (err || !ino || tlfs_in_memory(TLFS_BR(dir), ino))
		return err;
	err = tlfs_grave_delay(op, dir->i_ino, grave_hash(name), NULL, 0, on_tree);
	if (!err)
		err = read_retired(op, ino, &it);
	if (err)
		return err == -ENOENT ? 0 : err;
	h = (struct tlfs_heir){ ino, le64_to_cpu(it.lineage), le64_to_cpu(it.versions), le64_to_cpu(it.history) };
	err = tlfs_op_take_lineage(op, &h, inode);
	if (!err)
		err = tlfs_op_delete_inode(op, ino, h.lineage == TLFS_I(inode)->lineage ? 0 : h.lineage, true);
	return err;
}

bool tlfs_fresh(struct inode *inode)
{
	struct timespec64 now, born = TLFS_I(inode)->btime;

	ktime_get_real_ts64(&now);
	return S_ISREG(inode->i_mode) && inode->i_nlink == 1 && now.tv_sec - born.tv_sec <= TLFS_SAVE_WINDOW / HZ;
}
