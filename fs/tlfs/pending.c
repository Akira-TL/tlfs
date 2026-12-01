// SPDX-License-Identifier: GPL-2.0
#include <linux/slab.h>

#include "tlfs.h"

#define PENDING_BATCH 256
#define PENDING_MAX 8192

struct pending_dir {
	struct xarray entries;
	struct xarray dropped;
	struct xarray changes;
	u64 drop_from;
	u64 drop_to;
};

struct pending_item {
	u16 len;
	u8 data[];
};

static void forget_if_empty(struct tlfs_branch *br, u64 dir, struct pending_dir *pd)
{
	if (!xa_empty(&pd->entries) || !xa_empty(&pd->dropped) || !xa_empty(&pd->changes) ||
	    pd->drop_from < pd->drop_to)
		return;
	xa_erase(&br->dir_pending, dir);
	kfree(pd);
}

static struct pending_dir *pending_of(struct tlfs_branch *br, u64 dir)
{
	struct pending_dir *pd = xa_load(&br->dir_pending, dir);

	if (pd)
		return pd;
	pd = kzalloc(sizeof(*pd), GFP_NOFS);
	if (!pd)
		return NULL;
	xa_init(&pd->entries);
	xa_init(&pd->dropped);
	xa_init(&pd->changes);
	if (xa_is_err(xa_store(&br->dir_pending, dir, pd, GFP_NOFS))) {
		kfree(pd);
		return NULL;
	}
	return pd;
}

static int account(struct tlfs_op *op, u64 dir, struct pending_dir *pd, int err)
{
	if (err) {
		forget_if_empty(op->br, dir, pd);
		return err;
	}
	op->changed = true;
	if (++op->br->npending >= PENDING_MAX)
		mod_delayed_work(system_wq, &op->fs->commit_work, 0);
	return 0;
}

static int hold(struct tlfs_op *op, u64 dir, struct pending_dir *pd, struct xarray *xa, u64 index, const void *data,
		u16 len)
{
	struct pending_item *e = kmalloc(struct_size(e, data, len), GFP_NOFS);
	int err = e ? xa_err(xa_store(xa, index, e, GFP_NOFS)) : -ENOMEM;

	if (err) {
		kfree(e);
	} else {
		e->len = len;
		memcpy(e->data, data, len);
	}
	return account(op, dir, pd, err);
}

int tlfs_dir_delay_index(struct tlfs_op *op, u64 dir, u64 seq, const u8 *dirent, u16 len)
{
	struct pending_dir *pd;
	int err;

	mutex_lock(&op->br->pending_lock);
	pd = pending_of(op->br, dir);
	err = pd ? hold(op, dir, pd, &pd->entries, seq, dirent, len) : -ENOMEM;
	mutex_unlock(&op->br->pending_lock);
	return err;
}

static void release(struct tlfs_branch *br, struct xarray *xa, u64 index)
{
	void *e = xa_erase(xa, index);

	if (!xa_is_value(e))
		kfree(e);
	br->npending--;
}

int tlfs_dir_delay_change(struct tlfs_op *op, u64 dir, u64 change, const void *c, u16 len, u64 trim)
{
	struct pending_dir *pd;
	int err;

	mutex_lock(&op->br->pending_lock);
	pd = pending_of(op->br, dir);
	err = pd ? hold(op, dir, pd, &pd->changes, change, c, len) : -ENOMEM;
	if (!err && trim && xa_load(&pd->changes, trim)) {
		release(op->br, &pd->changes, trim);
	} else if (!err && trim) {
		if (pd->drop_from == pd->drop_to)
			pd->drop_from = trim;
		pd->drop_to = trim + 1;
	}
	mutex_unlock(&op->br->pending_lock);
	return err;
}

int tlfs_dir_drop_index(struct tlfs_op *op, u64 dir, u64 seq)
{
	struct pending_dir *pd;
	int err = 0;

	mutex_lock(&op->br->pending_lock);
	pd = xa_load(&op->br->dir_pending, dir);
	if (pd && xa_load(&pd->entries, seq)) {
		release(op->br, &pd->entries, seq);
		forget_if_empty(op->br, dir, pd);
	} else {
		pd = pending_of(op->br, dir);
		err = pd ? xa_err(xa_store(&pd->dropped, seq, xa_mk_value(1), GFP_NOFS)) : -ENOMEM;
		err = pd ? account(op, dir, pd, err) : err;
	}
	mutex_unlock(&op->br->pending_lock);
	return err;
}

static int flush_items(struct tlfs_op *op, u64 dir, struct xarray *xa, u8 type, struct tlfs_batch_item *batch)
{
	int err = 0;

	while (!err && !xa_empty(xa)) {
		struct pending_item *e;
		unsigned long index;
		unsigned int n = 0, i;

		xa_for_each(xa, index, e) {
			batch[n] = (struct tlfs_batch_item){ .key = { dir, type, index }, .remove = xa_is_value(e) };
			if (!xa_is_value(e)) {
				batch[n].data = e->data;
				batch[n].size = e->len;
			}
			if (++n == PENDING_BATCH)
				break;
		}
		err = tlfs_op_batch(op, batch, n);
		for (i = 0; !err && i < n; i++)
			release(op->br, xa, batch[i].key.offset);
	}
	return err;
}

struct drops {
	struct tlfs_batch_item *batch;
	unsigned int n;
};

static int collect_drop(void *arg, const struct tlfs_key *key, const void *data, u16 size)
{
	struct drops *d = arg;

	d->batch[d->n++] = (struct tlfs_batch_item){ .key = *key, .remove = true };
	return d->n == PENDING_BATCH;
}

static int flush_drops(struct tlfs_op *op, u64 dir, struct pending_dir *pd, struct tlfs_batch_item *batch)
{
	struct tlfs_key after, end = { dir, TLFS_DIRLOG_KEY, pd->drop_to };
	struct drops d = { batch };
	int err = 0;

	while (!err && pd->drop_from < pd->drop_to) {
		after = (struct tlfs_key){ dir, TLFS_DIRLOG_KEY, pd->drop_from - 1 };
		d.n = 0;
		err = tlfs_tree_range_at(&tlfs_bh_ops, op->fs, &op->br->tree.root, &after, &end, collect_drop, &d);
		if (err == -ENOENT)
			err = 0;
		if (!err && d.n)
			err = tlfs_op_batch(op, batch, d.n);
		if (!err)
			pd->drop_from = d.n == PENDING_BATCH ? batch[d.n - 1].key.offset + 1 : pd->drop_to;
	}
	return err;
}

static int flush_dir(struct tlfs_op *op, u64 dir, struct tlfs_batch_item *batch)
{
	struct pending_dir *pd = xa_load(&op->br->dir_pending, dir);
	int err;

	if (!pd)
		return 0;
	err = flush_items(op, dir, &pd->entries, TLFS_DIRINDEX_KEY, batch) ?:
	      flush_items(op, dir, &pd->dropped, TLFS_DIRINDEX_KEY, batch) ?:
	      flush_items(op, dir, &pd->changes, TLFS_DIRLOG_KEY, batch) ?: flush_drops(op, dir, pd, batch);
	forget_if_empty(op->br, dir, pd);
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

static void free_items(struct tlfs_branch *br, struct xarray *xa)
{
	struct pending_item *e;
	unsigned long index;

	xa_for_each(xa, index, e) {
		if (!xa_is_value(e))
			kfree(e);
		br->npending--;
	}
	xa_destroy(xa);
}

static void free_dir(struct tlfs_branch *br, struct pending_dir *pd)
{
	free_items(br, &pd->entries);
	free_items(br, &pd->dropped);
	free_items(br, &pd->changes);
	kfree(pd);
}

void tlfs_dir_forget(struct tlfs_branch *br, u64 dir)
{
	struct pending_dir *pd;

	mutex_lock(&br->pending_lock);
	pd = xa_erase(&br->dir_pending, dir);
	if (pd)
		free_dir(br, pd);
	mutex_unlock(&br->pending_lock);
}

void tlfs_dir_pending_free(struct tlfs_branch *br)
{
	struct pending_dir *pd;
	unsigned long dir;

	xa_for_each(&br->dir_pending, dir, pd)
		free_dir(br, pd);
	xa_destroy(&br->dir_pending);
}
