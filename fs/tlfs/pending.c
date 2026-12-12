// SPDX-License-Identifier: GPL-2.0
#include <linux/rbtree.h>
#include <linux/slab.h>

#include "tlfs.h"

#define PENDING_BATCH 256
#define DROP_BYTES (sizeof(struct tlfs_item) + sizeof(struct tlfs_dirent))

struct pending_dir {
	struct xarray entries;
	struct xarray dropped;
	struct xarray changes;
	struct rb_root graves;
	u64 drop_from;
	u64 drop_to;
};

struct pending_grave {
	struct rb_node node;
	u64 hash;
	bool on_tree;
	u16 len;
	u8 data[];
};

struct pending_item {
	u16 len;
	u8 data[];
};

static void forget_if_empty(struct tlfs_branch *br, u64 dir, struct pending_dir *pd)
{
	if (!xa_empty(&pd->entries) || !xa_empty(&pd->dropped) || !xa_empty(&pd->changes) ||
	    !RB_EMPTY_ROOT(&pd->graves) || pd->drop_from < pd->drop_to)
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
	pd->graves = RB_ROOT;
	if (xa_is_err(xa_store(&br->dir_pending, dir, pd, GFP_NOFS))) {
		kfree(pd);
		return NULL;
	}
	tlfs_defer_leaf(br->fs);
	return pd;
}

static int account(struct tlfs_op *op, u64 dir, struct pending_dir *pd, int err, long bytes)
{
	if (err) {
		forget_if_empty(op->br, dir, pd);
		return err;
	}
	op->changed = true;
	tlfs_defer(op->fs, bytes);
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
	return account(op, dir, pd, err, sizeof(struct tlfs_item) + len);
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

static void release(struct xarray *xa, u64 index)
{
	void *e = xa_erase(xa, index);

	if (!xa_is_value(e))
		kfree(e);
}

int tlfs_dir_delay_change(struct tlfs_op *op, u64 dir, u64 change, const void *c, u16 len, u64 trim)
{
	struct pending_dir *pd;
	int err;

	mutex_lock(&op->br->pending_lock);
	pd = pending_of(op->br, dir);
	err = pd ? hold(op, dir, pd, &pd->changes, change, c, len) : -ENOMEM;
	if (!err && trim && xa_load(&pd->changes, trim)) {
		release(&pd->changes, trim);
	} else if (!err && trim) {
		if (pd->drop_from == pd->drop_to)
			pd->drop_from = trim;
		pd->drop_to = trim + 1;
		tlfs_defer(op->fs, DROP_BYTES);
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
		release(&pd->entries, seq);
		forget_if_empty(op->br, dir, pd);
	} else {
		pd = pending_of(op->br, dir);
		err = pd ? xa_err(xa_store(&pd->dropped, seq, xa_mk_value(1), GFP_NOFS)) : -ENOMEM;
		if (pd)
			err = account(op, dir, pd, err, DROP_BYTES);
	}
	mutex_unlock(&op->br->pending_lock);
	return err;
}

static struct pending_grave *grave_from(struct pending_dir *pd, u64 hash)
{
	struct rb_node *n = pd ? pd->graves.rb_node : NULL;
	struct pending_grave *best = NULL;

	while (n) {
		struct pending_grave *g = rb_entry(n, struct pending_grave, node);

		if (g->hash >= hash) {
			best = g;
			n = n->rb_left;
		} else {
			n = n->rb_right;
		}
	}
	return best;
}

static struct pending_grave *grave_at(struct pending_dir *pd, u64 hash)
{
	struct pending_grave *g = grave_from(pd, hash);

	return g && g->hash == hash ? g : NULL;
}

static void unlink_grave(struct pending_dir *pd, struct pending_grave *g)
{
	rb_erase(&g->node, &pd->graves);
	kfree(g);
}

static int place_grave(struct pending_dir *pd, struct pending_grave *g)
{
	struct rb_node **p = &pd->graves.rb_node, *parent = NULL;

	while (*p) {
		struct pending_grave *at = rb_entry(*p, struct pending_grave, node);

		parent = *p;
		if (g->hash == at->hash) {
			rb_replace_node(&at->node, &g->node, &pd->graves);
			kfree(at);
			return 0;
		}
		p = g->hash < at->hash ? &(*p)->rb_left : &(*p)->rb_right;
	}
	rb_link_node(&g->node, parent, p);
	rb_insert_color(&g->node, &pd->graves);
	return 0;
}

int tlfs_grave_pending(struct tlfs_branch *br, u64 dir, u64 from, bool live, u64 *at, void *out, u16 room,
		       u16 *size)
{
	struct pending_grave *g;
	int ret = -ENOENT;

	mutex_lock(&br->pending_lock);
	g = grave_from(xa_load(&br->dir_pending, dir), from);
	while (g && live && !g->len)
		g = rb_entry_safe(rb_next(&g->node), struct pending_grave, node);
	if (g) {
		*at = g->hash;
		*size = g->len;
		if (out)
			memcpy(out, g->data, min(g->len, room));
		ret = g->len ? 1 : 0;
	}
	mutex_unlock(&br->pending_lock);
	return ret;
}

int tlfs_grave_delay(struct tlfs_op *op, u64 dir, u64 hash, const void *data, u16 len, bool on_tree)
{
	struct pending_grave *g = kmalloc(struct_size(g, data, len), GFP_NOFS), *old;
	struct pending_dir *pd;
	int err = 0;

	if (!g)
		return -ENOMEM;
	mutex_lock(&op->br->pending_lock);
	pd = pending_of(op->br, dir);
	old = grave_at(pd, hash);
	g->hash = hash;
	g->on_tree = old ? old->on_tree : on_tree;
	g->len = len;
	memcpy(g->data, data, len);
	if (!pd) {
		err = -ENOMEM;
	} else if (!len && !g->on_tree) {
		if (old)
			unlink_grave(pd, old);
		kfree(g);
		g = NULL;
		forget_if_empty(op->br, dir, pd);
	} else {
		place_grave(pd, g);
		g = NULL;
		err = account(op, dir, pd, 0, sizeof(struct tlfs_item) + len);
	}
	mutex_unlock(&op->br->pending_lock);
	kfree(g);
	return err;
}

static int flush_graves(struct tlfs_op *op, u64 dir, struct pending_dir *pd, struct tlfs_batch_item *batch)
{
	int err = 0;

	while (!err && !RB_EMPTY_ROOT(&pd->graves)) {
		struct rb_node *n = rb_first(&pd->graves);
		unsigned int i, k = 0;

		for (; n && k < PENDING_BATCH; n = rb_next(n), k++) {
			struct pending_grave *g = rb_entry(n, struct pending_grave, node);

			batch[k] = (struct tlfs_batch_item){ .key = { dir, TLFS_GRAVE_KEY, g->hash }, .remove = !g->len,
							     .data = g->data, .size = g->len };
		}
		err = tlfs_op_batch(op, batch, k);
		for (i = 0; !err && i < k; i++)
			unlink_grave(pd, rb_entry(rb_first(&pd->graves), struct pending_grave, node));
	}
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
			release(xa, batch[i].key.offset);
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
		err = tlfs_tree_range_at(&tlfs_node_ops, op->fs, &op->br->tree.root, &after, &end, collect_drop, &d);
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
	      flush_graves(op, dir, pd, batch) ?: flush_items(op, dir, &pd->changes, TLFS_DIRLOG_KEY, batch) ?:
	      flush_drops(op, dir, pd, batch);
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
	err = tlfs_op_begin(TLFS_BR(dir), &op, TLFS_RSV_FORCE | 8);
	return err ?: tlfs_op_end(&op, tlfs_op_flush_dir_index(&op, dir->i_ino));
}

static void free_items(struct xarray *xa)
{
	struct pending_item *e;
	unsigned long index;

	xa_for_each(xa, index, e)
		if (!xa_is_value(e))
			kfree(e);
	xa_destroy(xa);
}

static void free_dir(struct pending_dir *pd)
{
	struct pending_grave *g, *next;

	rbtree_postorder_for_each_entry_safe(g, next, &pd->graves, node)
		kfree(g);
	free_items(&pd->entries);
	free_items(&pd->dropped);
	free_items(&pd->changes);
	kfree(pd);
}

void tlfs_dir_forget(struct tlfs_branch *br, u64 dir)
{
	struct pending_dir *pd;

	mutex_lock(&br->pending_lock);
	pd = xa_erase(&br->dir_pending, dir);
	if (pd)
		free_dir(pd);
	mutex_unlock(&br->pending_lock);
}

void tlfs_dir_pending_free(struct tlfs_branch *br)
{
	struct pending_dir *pd;
	unsigned long dir;

	xa_for_each(&br->dir_pending, dir, pd)
		free_dir(pd);
	xa_destroy(&br->dir_pending);
}
