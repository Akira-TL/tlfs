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

static struct tlfs_key grave_key(struct inode *dir, const struct qstr *name)
{
	return (struct tlfs_key){ dir->i_ino, TLFS_GRAVE_KEY, tlfs_name_hash(name->name, name->len) };
}

static int read_grave(struct tlfs_op *op, struct inode *dir, const struct qstr *name, u64 *ino)
{
	struct tlfs_key key = grave_key(dir, name);
	u8 buf[sizeof(struct tlfs_grave) + TLFS_NAME_LEN];
	struct tlfs_grave *g = (struct tlfs_grave *)buf;
	u16 size;
	int err = tlfs_op_lookup(op, &key, buf, sizeof(buf), &size);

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

static int release_batch(struct tlfs_op *op, struct inode *dir, struct tlfs_key *after)
{
	u8 buf[sizeof(struct tlfs_grave) + TLFS_NAME_LEN];
	struct tlfs_key key;
	u16 size;
	int n, err;

	for (n = 0; n < TLFS_GRAVE_BATCH; n++) {
		err = tlfs_op_next(op, after, &key, buf, sizeof(buf), &size);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) &&
				       (key.objectid != dir->i_ino || key.type != TLFS_GRAVE_KEY)))
			return 0;
		if (err)
			return err;
		*after = key;
		err = tlfs_op_delete(op, &key);
		if (!err && size >= sizeof(struct tlfs_grave))
			err = release_retired(op, dir->i_sb, le64_to_cpu(((struct tlfs_grave *)buf)->ino));
		if (err)
			return err;
	}
	return 1;
}

int tlfs_release_graves(struct inode *dir)
{
	struct tlfs_key after = { dir->i_ino, TLFS_GRAVE_KEY - 1, ~0ULL };
	struct tlfs_op op;
	int more;

	do {
		more = tlfs_op_begin_shared(TLFS_BR(dir), &op, dir, NULL);
		if (more)
			return more;
		more = release_batch(&op, dir, &after);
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
	struct tlfs_key key = grave_key(dir, name);
	u8 buf[sizeof(struct tlfs_grave) + TLFS_NAME_LEN];
	struct tlfs_grave *g = (struct tlfs_grave *)buf;
	u64 old = 0;
	int err;

	if (inode->i_nlink || !worth_keeping(op, inode))
		return 0;
	err = test_and_clear_bit(TLFS_NO_GRAVES, &TLFS_I(dir)->state) ? 0 : read_grave(op, dir, name, &old);
	if (!err && old && old != inode->i_ino)
		err = release_retired(op, dir->i_sb, old);
	if (err)
		return err;
	memset(g, 0, sizeof(*g));
	g->ino = cpu_to_le64(inode->i_ino);
	g->name_len = cpu_to_le16(name->len);
	memcpy(g + 1, name->name, name->len);
	err = tlfs_op_put(op, &key, buf, sizeof(*g) + name->len, true);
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
	struct tlfs_key after = { dir->i_ino, TLFS_GRAVE_KEY - 1, ~0ULL }, key;
	u8 buf[sizeof(struct tlfs_grave) + TLFS_NAME_LEN];
	u16 size;
	int err;

	for (;;) {
		err = tlfs_op_next(op, &after, &key, buf, sizeof(buf), &size);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) &&
				       (key.objectid != dir->i_ino || key.type != TLFS_GRAVE_KEY)))
			return 0;
		if (err)
			return err;
		after = key;
		if (size >= sizeof(struct tlfs_grave) && le64_to_cpu(((struct tlfs_grave *)buf)->ino) == ino) {
			err = tlfs_op_delete(op, &key);
			if (err)
				return err;
		}
	}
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
	struct tlfs_key key = grave_key(dir, name);
	struct tlfs_inode_item it;
	struct tlfs_heir h;
	u64 ino;
	int err;

	if (test_bit(TLFS_NO_GRAVES, &TLFS_I(dir)->state))
		return 0;
	err = read_grave(op, dir, name, &ino);
	if (err || !ino || tlfs_in_memory(TLFS_BR(dir), ino))
		return err;
	err = tlfs_op_delete(op, &key);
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
