// SPDX-License-Identifier: GPL-2.0
#include <linux/slab.h>

#include "tlfs.h"

#define PENDING_BATCH 256
#define PENDING_MAX 8192

struct pending_dir {
	struct xarray entries;
};

struct pending_dirent {
	u16 len;
	u8 data[];
};

static void forget_if_empty(struct tlfs_branch *br, u64 dir, struct pending_dir *pd)
{
	if (!xa_empty(&pd->entries))
		return;
	xa_erase(&br->dir_pending, dir);
	kfree(pd);
}

static int delay_index_locked(struct tlfs_op *op, u64 dir, u64 seq, const u8 *dirent, u16 len)
{
	struct tlfs_branch *br = op->br;
	struct pending_dir *pd = xa_load(&br->dir_pending, dir);
	struct pending_dirent *e;
	int err;

	if (!pd) {
		pd = kmalloc(sizeof(*pd), GFP_NOFS);
		if (!pd)
			return -ENOMEM;
		xa_init(&pd->entries);
		err = xa_err(xa_store(&br->dir_pending, dir, pd, GFP_NOFS));
		if (err) {
			kfree(pd);
			return err;
		}
	}
	e = kmalloc(struct_size(e, data, len), GFP_NOFS);
	err = e ? xa_err(xa_store(&pd->entries, seq, e, GFP_NOFS)) : -ENOMEM;
	if (err) {
		kfree(e);
		forget_if_empty(br, dir, pd);
		return err;
	}
	e->len = len;
	memcpy(e->data, dirent, len);
	op->changed = true;
	if (++br->npending_dirents >= PENDING_MAX)
		mod_delayed_work(system_wq, &op->fs->commit_work, 0);
	return 0;
}

int tlfs_dir_delay_index(struct tlfs_op *op, u64 dir, u64 seq, const u8 *dirent, u16 len)
{
	int err;

	mutex_lock(&op->br->pending_lock);
	err = delay_index_locked(op, dir, seq, dirent, len);
	mutex_unlock(&op->br->pending_lock);
	return err;
}

static void drop_pending(struct tlfs_branch *br, u64 dir, struct pending_dir *pd, u64 seq)
{
	kfree(xa_erase(&pd->entries, seq));
	br->npending_dirents--;
	forget_if_empty(br, dir, pd);
}

bool tlfs_dir_cancel_index(struct tlfs_op *op, u64 dir, u64 seq)
{
	struct pending_dir *pd;
	bool found;

	mutex_lock(&op->br->pending_lock);
	pd = xa_load(&op->br->dir_pending, dir);
	found = pd && xa_load(&pd->entries, seq);
	if (found)
		drop_pending(op->br, dir, pd, seq);
	mutex_unlock(&op->br->pending_lock);
	return found;
}

static int flush_dir(struct tlfs_op *op, u64 dir, struct tlfs_batch_item *batch)
{
	struct pending_dir *pd;
	int err = 0;

	while (!err && (pd = xa_load(&op->br->dir_pending, dir))) {
		struct pending_dirent *e;
		unsigned long seq;
		unsigned int n = 0, i;

		xa_for_each(&pd->entries, seq, e) {
			batch[n++] = (struct tlfs_batch_item){ { dir, TLFS_DIRINDEX_KEY, seq }, e->data, e->len, false };
			if (n == PENDING_BATCH)
				break;
		}
		err = tlfs_op_batch(op, batch, n);
		for (i = 0; !err && i < n; i++)
			drop_pending(op->br, dir, pd, batch[i].key.offset);
	}
	return err;
}

int tlfs_op_flush_dir_index(struct tlfs_op *op, u64 dir)
{
	struct tlfs_batch_item *batch;
	int err;

	if (!xa_load(&op->br->dir_pending, dir))
		return 0;
	batch = kmalloc_array(PENDING_BATCH, sizeof(*batch), GFP_NOFS);
	if (!batch)
		return -ENOMEM;
	mutex_lock(&op->br->pending_lock);
	err = flush_dir(op, dir, batch);
	mutex_unlock(&op->br->pending_lock);
	kfree(batch);
	return err;
}

int tlfs_op_flush_all_dir_index(struct tlfs_op *op)
{
	struct tlfs_batch_item *batch;
	struct pending_dir *pd;
	unsigned long dir;
	int err = 0;

	if (xa_empty(&op->br->dir_pending))
		return 0;
	batch = kmalloc_array(PENDING_BATCH, sizeof(*batch), GFP_NOFS);
	if (!batch)
		return -ENOMEM;
	mutex_lock(&op->br->pending_lock);
	xa_for_each(&op->br->dir_pending, dir, pd) {
		err = flush_dir(op, dir, batch);
		if (err)
			break;
	}
	mutex_unlock(&op->br->pending_lock);
	kfree(batch);
	return err;
}

int tlfs_dir_settle(struct inode *dir)
{
	struct tlfs_op op;
	int err;

	if (!xa_load(&TLFS_BR(dir)->dir_pending, dir->i_ino))
		return 0;
	err = tlfs_op_begin(TLFS_BR(dir), &op);
	return err ?: tlfs_op_end(&op, tlfs_op_flush_dir_index(&op, dir->i_ino));
}

void tlfs_dir_pending_free(struct tlfs_branch *br)
{
	struct pending_dirent *e;
	struct pending_dir *pd;
	unsigned long dir, seq;

	xa_for_each(&br->dir_pending, dir, pd) {
		xa_for_each(&pd->entries, seq, e)
			kfree(e);
		xa_destroy(&pd->entries);
		kfree(pd);
	}
	xa_destroy(&br->dir_pending);
	br->npending_dirents = 0;
}
