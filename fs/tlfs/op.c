// SPDX-License-Identifier: GPL-2.0
#include <linux/slab.h>

#include "tlfs.h"
#include "trace.h"

static int map_put(struct tlfs_extmap *m, const struct tlfs_ext *x)
{
	struct tlfs_ext *v = kmemdup(x, sizeof(*x), GFP_NOFS);
	int err;

	if (!v)
		return -ENOMEM;
	err = mtree_insert_range(&m->tree, x->first, x->first + x->count - 1, v, GFP_NOFS);
	if (err)
		kfree(v);
	return err;
}

static void map_empty(struct tlfs_extmap *m)
{
	unsigned long index = 0;
	struct tlfs_ext *v;

	m->loaded = false;
	while ((v = mt_find(&m->tree, &index, ULONG_MAX)))
		kfree(mtree_erase(&m->tree, index - 1));
}

static void map_drop(struct tlfs_branch *br, u64 ino, struct tlfs_extmap *m)
{
	xa_erase(&br->maps, ino);
	map_empty(m);
}

static struct tlfs_extmap *map_pin(struct tlfs_branch *br, u64 ino)
{
	struct tlfs_extmap *m;

	xa_lock(&br->maps);
	m = xa_load(&br->maps, ino);
	if (m)
		atomic_inc(&m->pins);
	xa_unlock(&br->maps);
	return m;
}

static void map_unpin(struct tlfs_extmap *m)
{
	if (atomic_dec_and_test(&m->pins))
		wake_up_var(&m->pins);
}

static void map_mirror(struct tlfs_op *op, const struct tlfs_key *key, const void *data, u16 size)
{
	struct tlfs_extmap *m = key->type == TLFS_EXTENT_KEY ? map_pin(op->br, key->objectid) : NULL;
	struct tlfs_ext x;

	tlfs_log_note_extent(op->br, key);
	if (!m)
		return;
	if (list_empty(&m->op_link)) {
		mutex_lock_nest_lock(&m->lock, &op->br->tree.lock);
		list_add(&m->op_link, &op->maps);
	} else {
		map_unpin(m);
	}
	kfree(mtree_erase(&m->tree, key->offset));
	if (data && (tlfs_ext_decode(key, data, size, &x) || map_put(m, &x)))
		map_drop(op->br, key->objectid, m);
}

void tlfs_op_publish(struct tlfs_op *op)
{
	struct tlfs_extmap *m, *next;

	list_for_each_entry_safe(m, next, &op->maps, op_link) {
		list_del_init(&m->op_link);
		mutex_unlock(&m->lock);
		map_unpin(m);
	}
}

struct map_load {
	struct tlfs_extmap *m;
	u64 ino;
};

static int load_extent(void *arg, const struct tlfs_key *key, const void *data, u16 size)
{
	struct map_load *l = arg;
	struct tlfs_ext x;

	if (key->objectid != l->ino || key->type != TLFS_EXTENT_KEY)
		return 1;
	return tlfs_ext_decode(key, data, size, &x) ?: map_put(l->m, &x);
}

void tlfs_file_lock(struct inode *inode)
{
	down_read(&TLFS_BR(inode)->tree.lock);
	mutex_lock(&TLFS_I(inode)->obj_lock);
}

void tlfs_file_unlock(struct inode *inode)
{
	mutex_unlock(&TLFS_I(inode)->obj_lock);
	up_read(&TLFS_BR(inode)->tree.lock);
}

static int map_load(struct tlfs_branch *br, struct inode *inode)
{
	struct tlfs_extmap *m = &TLFS_I(inode)->map;
	struct tlfs_key after = { inode->i_ino, TLFS_EXTENT_KEY - 1, ~0ULL };
	struct map_load l = { m, inode->i_ino };
	int err = 0;

	mutex_lock(&m->lock);
	if (!m->loaded) {
		err = tlfs_tree_scan_at(&tlfs_node_ops, br->fs, &br->tree.root, &after, 0, load_extent,
				     &l);
		if (err == -ENOENT)
			err = 0;
		if (!err)
			err = xa_err(xa_store(&br->maps, inode->i_ino, m, GFP_NOFS));
		if (err)
			map_empty(m);
		else
			m->loaded = true;
	}
	mutex_unlock(&m->lock);
	return err;
}

static int map_find(struct tlfs_extmap *m, u64 block, struct tlfs_ext *x)
{
	MA_STATE(mas, &m->tree, block, block);
	struct tlfs_ext *v = NULL;
	int err = -EAGAIN;

	mutex_lock(&m->lock);
	rcu_read_lock();
	if (m->loaded) {
		v = mas_find(&mas, ULONG_MAX);
		err = v ? 0 : -ENOENT;
	}
	if (v)
		*x = *v;
	rcu_read_unlock();
	mutex_unlock(&m->lock);
	return err;
}

int tlfs_file_extent(struct inode *inode, u64 block, struct tlfs_ext *x)
{
	struct tlfs_branch *br = TLFS_BR(inode);
	struct tlfs_extmap *m = &TLFS_I(inode)->map;
	int err;

	if (tlfs_bare(br, inode->i_ino, TLFS_LACKS_EXTENTS))
		return -ENOENT;
	err = map_find(m, block, x);
	if (err != -EAGAIN)
		return err;
	if (READ_ONCE(br->fs->shutdown))
		return -EIO;
	tlfs_file_lock(inode);
	err = map_load(br, inode) ?: map_find(m, block, x);
	if (err == -EAGAIN || (err && err != -ENOENT))
		err = tlfs_find_extent(br, NULL, inode->i_ino, block, x);
	tlfs_file_unlock(inode);
	return err;
}

void tlfs_extmap_forget(struct inode *inode)
{
	struct tlfs_branch *br = TLFS_BR(inode);
	struct tlfs_extmap *m = &TLFS_I(inode)->map;

	if (br)
		xa_cmpxchg(&br->maps, inode->i_ino, m, NULL, 0);
	wait_var_event(&m->pins, !atomic_read(&m->pins));
	map_empty(m);
	mtree_destroy(&m->tree);
}

static void enter(struct tlfs_branch *br, struct tlfs_op *op, bool shared)
{
	if (!(shared ? down_read_trylock(&br->tree.lock) : down_write_trylock(&br->tree.lock))) {
		u64 start = TLFS_TRACE_START(tlfs_tree_wait);

		if (shared)
			down_read(&br->tree.lock);
		else
			down_write(&br->tree.lock);
		trace_tlfs_tree_wait(br->fs->sb->s_dev, br->id, shared, start);
	}
	op->fs = br->fs;
	op->br = br;
	op->before = READ_ONCE(br->tree.root.bnr);
	op->changed = false;
	op->shared = shared;
	op->held = op->pair;
	op->nheld = 0;
	INIT_LIST_HEAD(&op->maps);
}

void tlfs_op_enter(struct tlfs_branch *br, struct tlfs_op *op)
{
	enter(br, op, false);
	op->rsv = 0;
	op->outer = current->journal_info;
}

static void hold_one(struct tlfs_op *op, struct inode *inode)
{
	if (!inode || (op->nheld && op->held[0] == inode))
		return;
	mutex_lock_nested(&TLFS_I(inode)->obj_lock, op->nheld);
	op->held[op->nheld++] = inode;
}

void tlfs_op_hold(struct tlfs_op *op, struct inode *a, struct inode *b)
{
	if (a && b && a->i_ino > b->i_ino)
		swap(a, b);
	hold_one(op, a ?: b);
	hold_one(op, a ? b : NULL);
}

void tlfs_op_unhold(struct tlfs_op *op)
{
	while (op->nheld)
		mutex_unlock(&TLFS_I(op->held[--op->nheld])->obj_lock);
}

int tlfs_op_leave(struct tlfs_op *op, int err)
{
	tlfs_op_unhold(op);
	if (READ_ONCE(op->br->tree.root.bnr) != op->before)
		WRITE_ONCE(op->br->tree.moved, true);
	tlfs_op_publish(op);
	if (err && op->changed)
		tlfs_abort(op->fs, err);
	if (op->shared)
		up_read(&op->br->tree.lock);
	else
		up_write(&op->br->tree.lock);
	return err;
}

void tlfs_op_yield(struct tlfs_op *op)
{
	bool shared;

	tlfs_op_publish(op);
	if (!rwsem_is_contended(&op->br->tree.lock))
		return;
	shared = op->shared;
	tlfs_op_leave(op, 0);
	cond_resched();
	enter(op->br, op, shared);
}

static int start(struct tlfs_branch *br, struct tlfs_op *op, u32 rsv, bool shared)
{
	u64 blocks = 0;
	int err = READ_ONCE(br->readonly) ? -EROFS : tlfs_space_reserve(br, rsv, &blocks);

	if (!err)
		err = tlfs_tx_begin(br->fs);
	if (err) {
		if (blocks)
			tlfs_space_unreserve(br->fs, blocks);
		return err;
	}
	enter(br, op, shared);
	op->rsv = blocks;
	op->outer = current->journal_info;
	current->journal_info = op;
	return 0;
}

int tlfs_op_begin(struct tlfs_branch *br, struct tlfs_op *op, u32 rsv)
{
	return start(br, op, rsv, false);
}

int tlfs_op_begin_shared(struct tlfs_branch *br, struct tlfs_op *op, u32 rsv, struct inode *a, struct inode *b)
{
	int err = start(br, op, rsv, true);

	if (!err)
		tlfs_op_hold(op, a, b);
	return err;
}

int tlfs_op_begin_set(struct tlfs_branch *br, struct tlfs_op *op, u32 rsv, struct tlfs_lock_set *s)
{
	int err = start(br, op, rsv, true);

	if (err)
		return err;
	op->held = s->v;
	for (; op->nheld < s->n; op->nheld++)
		mutex_lock_nest_lock(&TLFS_I(s->v[op->nheld])->obj_lock, s);
	return 0;
}

int tlfs_op_end(struct tlfs_op *op, int err)
{
	struct tlfs_fs *fs = op->fs;

	current->journal_info = op->outer;
	if (op->rsv)
		tlfs_space_unreserve(fs, op->rsv);
	err = tlfs_op_leave(op, err);
	tlfs_tx_end(fs);
	return err;
}

static bool evicted_item(struct tlfs_branch *br, const struct tlfs_key *key)
{
	return key->type == TLFS_INODE_KEY && tlfs_evicted(br, key->objectid);
}

int tlfs_op_lookup(struct tlfs_op *op, const struct tlfs_key *key, void *out, u16 room, u16 *size)
{
	int err;

	if (evicted_item(op->br, key))
		return -ENOENT;
	err = tlfs_tree_lookup_at(&tlfs_node_ops, op->fs, &op->br->tree.root, key, out, room, size);

	if (!err)
		tlfs_delayed_fresh(op->br, key, out, *size);
	return err;
}

int tlfs_op_next(struct tlfs_op *op, const struct tlfs_key *after, struct tlfs_key *key, void *out, u16 room,
		 u16 *size)
{
	int err = tlfs_tree_next_at(&tlfs_node_ops, op->fs, &op->br->tree.root, after, key, out, room, size);

	if (!err)
		tlfs_delayed_fresh(op->br, key, out, *size);
	return err;
}

void tlfs_bare_mark(struct tlfs_op *op, struct inode *inode)
{
	unsigned long lacks = TLFS_LACKS_XATTRS | (S_ISREG(inode->i_mode) ? TLFS_LACKS_EXTENTS : 0);

	xa_store(&op->br->bare, inode->i_ino, xa_mk_value(lacks), GFP_NOFS);
}

bool tlfs_bare(struct tlfs_branch *br, u64 ino, unsigned long lacks)
{
	void *v = xa_load(&br->bare, ino);

	return v && (xa_to_value(v) & lacks);
}

static void bare_gains(struct tlfs_branch *br, const struct tlfs_key *key)
{
	unsigned long gained = key->type == TLFS_EXTENT_KEY ? TLFS_LACKS_EXTENTS :
			       key->type == TLFS_XATTR_KEY ? TLFS_LACKS_XATTRS : 0;
	unsigned long lacks;
	void *v;

	if (!gained || !xa_load(&br->bare, key->objectid))
		return;
	xa_lock(&br->bare);
	v = xa_load(&br->bare, key->objectid);
	lacks = v ? xa_to_value(v) & ~gained : 0;
	if (v && !lacks)
		__xa_erase(&br->bare, key->objectid);
	else if (v && lacks != xa_to_value(v))
		__xa_store(&br->bare, key->objectid, xa_mk_value(lacks), GFP_ATOMIC);
	xa_unlock(&br->bare);
}

int tlfs_op_put(struct tlfs_op *op, const struct tlfs_key *key, const void *data, u16 size, bool replace)
{
	struct tlfs_fs *fs = op->fs;
	u64 start = TLFS_TRACE_START(tlfs_tree_modify);
	int err;

	op->changed = true;
	bare_gains(op->br, key);
	err = tlfs_tree_put(&tlfs_tx_ops, fs, fs->generation, &op->br->tree.root, key, data, size, replace);
	trace_tlfs_tree_modify(fs->sb->s_dev, op->br->id, TLFS_TREE_PUT, key, err, start);
	if (!err)
		map_mirror(op, key, data, size);
	return err;
}

int tlfs_op_delete(struct tlfs_op *op, const struct tlfs_key *key)
{
	struct tlfs_fs *fs = op->fs;
	u64 start = TLFS_TRACE_START(tlfs_tree_modify);
	int err;

	op->changed = true;
	err = tlfs_tree_delete(&tlfs_tx_ops, fs, fs->generation, &op->br->tree.root, key);
	trace_tlfs_tree_modify(fs->sb->s_dev, op->br->id, TLFS_TREE_DELETE, key, err, start);
	if (!err)
		map_mirror(op, key, NULL, 0);
	return err;
}

int tlfs_op_take(struct tlfs_op *op, const struct tlfs_key *key)
{
	struct tlfs_fs *fs = op->fs;
	u64 start = TLFS_TRACE_START(tlfs_tree_modify);
	int err;

	op->changed = true;
	err = tlfs_tree_take(&tlfs_tx_ops, fs, fs->generation, &op->br->tree.root, key);
	trace_tlfs_tree_modify(fs->sb->s_dev, op->br->id, TLFS_TREE_TAKE, key, err, start);
	if (!err)
		map_mirror(op, key, NULL, 0);
	return err;
}

int tlfs_op_batch(struct tlfs_op *op, const struct tlfs_batch_item *items, unsigned int n)
{
	struct tlfs_fs *fs = op->fs;
	u64 start = TLFS_TRACE_START(tlfs_tree_modify);
	unsigned int i;
	int err;

	if (!n)
		return 0;
	op->changed = true;
	for (i = 0; i < n; i++)
		if (!items[i].remove)
			bare_gains(op->br, &items[i].key);
	err = tlfs_tree_batch(&tlfs_tx_ops, fs, fs->generation, &op->br->tree.root, items, n);
	for (i = 0; !err && i < n; i++)
		map_mirror(op, &items[i].key, items[i].remove ? NULL : items[i].data, items[i].remove ? 0 : items[i].size);
	trace_tlfs_tree_modify(fs->sb->s_dev, op->br->id, TLFS_TREE_BATCH, &items[0].key, err, start);
	return err;
}

static int br_lookup(struct tlfs_branch *br, const struct tlfs_key *key, bool near, void *out, u16 room, u16 *size)
{
	struct tlfs_fs *fs = br->fs;
	int err;

	if (READ_ONCE(fs->shutdown))
		return -EIO;
	if (evicted_item(br, key))
		return -ENOENT;
	down_read(&br->tree.lock);
	err = (near ? tlfs_tree_lookup_near_at : tlfs_tree_lookup_at)(&tlfs_node_ops, fs, &br->tree.root, key, out,
								      room, size);
	if (!err)
		tlfs_delayed_fresh(br, key, out, *size);
	up_read(&br->tree.lock);
	return err;
}

int tlfs_br_lookup(struct tlfs_branch *br, const struct tlfs_key *key, void *out, u16 room, u16 *size)
{
	return br_lookup(br, key, false, out, room, size);
}

int tlfs_br_lookup_item(struct tlfs_branch *br, const struct tlfs_key *key, void *out, u16 len)
{
	u16 size;
	int err = tlfs_br_lookup(br, key, out, len, &size);

	return !err && size != len ? -EUCLEAN : err;
}

int tlfs_op_lookup_item(struct tlfs_op *op, const struct tlfs_key *key, void *out, u16 len)
{
	u16 size;
	int err = tlfs_op_lookup(op, key, out, len, &size);

	return !err && size != len ? -EUCLEAN : err;
}

int tlfs_br_lookup_near(struct tlfs_branch *br, const struct tlfs_key *key, void *out, u16 room, u16 *size)
{
	return br_lookup(br, key, true, out, room, size);
}

int tlfs_br_next(struct tlfs_branch *br, const struct tlfs_key *after, struct tlfs_key *key, void *out, u16 room,
		 u16 *size)
{
	struct tlfs_fs *fs = br->fs;
	int err;

	if (READ_ONCE(fs->shutdown))
		return -EIO;
	down_read(&br->tree.lock);
	err = tlfs_tree_next_at(&tlfs_node_ops, fs, &br->tree.root, after, key, out, room,
			     size);
	if (!err)
		tlfs_delayed_fresh(br, key, out, *size);
	up_read(&br->tree.lock);
	return err;
}

bool tlfs_br_maps(struct tlfs_branch *br, u64 objectid, u64 block, u64 bnr)
{
	struct tlfs_key after = block ? (struct tlfs_key){ objectid, TLFS_EXTENT_KEY, block - 1 } :
					(struct tlfs_key){ objectid, TLFS_EXTENT_KEY - 1, ~0ULL }, key;
	struct tlfs_zextent x;
	u64 start, n, shift;
	u16 size;

	if (tlfs_tree_next_at(&tlfs_node_ops, br->fs, &br->tree.root, &after, &key, &x, sizeof(x),
			   &size) || key.objectid != objectid || key.type != TLFS_EXTENT_KEY)
		return false;
	return !tlfs_extent_disk(&key, &x, size, &start, &n, &shift) && start <= bnr && bnr < start + n &&
	       bnr + shift == block;
}

int tlfs_br_scan(struct tlfs_branch *br, const struct tlfs_key *after, tlfs_visit_fn visit, void *arg)
{
	struct tlfs_fs *fs = br->fs;
	int err;

	if (READ_ONCE(fs->shutdown))
		return -EIO;
	down_read(&br->tree.lock);
	err = tlfs_tree_scan_at(&tlfs_node_ops, fs, &br->tree.root, after, 0, visit, arg);
	up_read(&br->tree.lock);
	return err;
}

int tlfs_br_next_nested(struct tlfs_branch *br, const struct tlfs_key *after, struct tlfs_key *key, void *out, u16 room,
			u16 *size)
{
	struct tlfs_fs *fs = br->fs;
	int err;

	if (READ_ONCE(fs->shutdown))
		return -EIO;
	down_read_nested(&br->tree.lock, SINGLE_DEPTH_NESTING);
	err = tlfs_tree_next_at(&tlfs_node_ops, fs, &br->tree.root, after, key, out, room,
			     size);
	if (!err)
		tlfs_delayed_fresh(br, key, out, *size);
	up_read(&br->tree.lock);
	return err;
}

#define DELAYED_LEAF 8
#define DELAYED_MAX 8192
#define DELAYED_BATCH 256

int tlfs_delay_inode(struct tlfs_branch *br, struct inode *inode)
{
	struct tlfs_inode_item *it;
	int err = 0;

	mutex_lock(&br->delayed_lock);
	it = xa_load(&br->delayed, inode->i_ino);
	if (!it) {
		unsigned long first = round_down(inode->i_ino, DELAYED_LEAF);

		if (!xa_find(&br->delayed, &first, first + DELAYED_LEAF - 1, XA_PRESENT))
			tlfs_debt(br->fs, tlfs_leaf_blocks(br->fs));
		it = kmalloc(sizeof(*it), GFP_NOFS);
		err = it ? xa_err(xa_store(&br->delayed, inode->i_ino, it, GFP_NOFS)) : -ENOMEM;
		if (err) {
			kfree(it);
			goto out;
		}
		if (++br->ndelayed >= DELAYED_MAX)
			mod_delayed_work(system_wq, &br->fs->commit_work, 0);
	}
	tlfs_fill_item(it, inode);
	br->fs->changed = true;
out:
	mutex_unlock(&br->delayed_lock);
	return err;
}

void tlfs_delayed_fresh(struct tlfs_branch *br, const struct tlfs_key *key, void *out, u16 size)
{
	const struct tlfs_inode_item *it;

	if (key->type != TLFS_INODE_KEY || size != sizeof(*it))
		return;
	if (!xa_load(&br->delayed, key->objectid))
		return;
	mutex_lock(&br->delayed_lock);
	it = xa_load(&br->delayed, key->objectid);
	if (it)
		memcpy(out, it, sizeof(*it));
	mutex_unlock(&br->delayed_lock);
}

static void forget(struct tlfs_branch *br, u64 ino)
{
	struct tlfs_inode_item *it = xa_erase(&br->delayed, ino);

	if (it) {
		kfree(it);
		br->ndelayed--;
	}
}

void tlfs_delayed_forget(struct tlfs_branch *br, u64 ino)
{
	mutex_lock(&br->delayed_lock);
	forget(br, ino);
	mutex_unlock(&br->delayed_lock);
}

static int flush_batch(struct tlfs_op *op, const struct tlfs_batch_item *batch, unsigned int n)
{
	int err = tlfs_op_batch(op, batch, n);
	unsigned int i;

	for (i = 0; !err && i < n; i++)
		forget(op->br, batch[i].key.objectid);
	return err;
}

int tlfs_op_flush_delayed(struct tlfs_op *op)
{
	struct tlfs_branch *br = op->br;
	struct tlfs_inode_item *it;
	struct tlfs_batch_item *batch;
	unsigned int n = 0;
	unsigned long ino;
	int err = 0;
	void *entry;

	xa_for_each(&br->orphans, ino, entry) {
		if (xa_to_value(entry) == TLFS_ORPHAN_EVICTED)
			continue;
		err = tlfs_op_put_orphan(op, ino);
		if (err)
			return err;
		xa_erase(&br->orphans, ino);
	}
	err = tlfs_op_drop_released(op) ?: tlfs_op_delete_evicted(op) ?: tlfs_op_flush_all_dir_index(op);
	if (err)
		return err;

	batch = kmalloc_array(DELAYED_BATCH, sizeof(*batch), GFP_NOFS);
	if (!batch)
		return -ENOMEM;
	mutex_lock(&br->delayed_lock);
	xa_for_each(&br->delayed, ino, it) {
		batch[n++] = (struct tlfs_batch_item){ { ino, TLFS_INODE_KEY, 0 }, it, sizeof(*it), false };
		if (n == DELAYED_BATCH) {
			err = flush_batch(op, batch, n);
			n = 0;
			if (err)
				break;
		}
	}
	if (!err)
		err = flush_batch(op, batch, n);
	mutex_unlock(&br->delayed_lock);
	kfree(batch);
	return err;
}

int tlfs_flush_all_delayed(struct tlfs_fs *fs)
{
	struct tlfs_branch *br;
	struct tlfs_op op;
	unsigned long id;
	int err = 0;

	xa_for_each(&fs->branches, id, br) {
		if (xa_empty(&br->delayed) && xa_empty(&br->orphans) && xa_empty(&br->dir_pending) &&
		    xa_empty(&br->released))
			continue;
		tlfs_op_enter(br, &op);
		err = tlfs_op_leave(&op, tlfs_op_flush_delayed(&op));
		if (err)
			break;
	}
	return err;
}

void tlfs_delayed_free(struct tlfs_branch *br)
{
	struct tlfs_inode_item *it;
	unsigned long ino;

	xa_for_each(&br->delayed, ino, it)
		kfree(it);
	xa_destroy(&br->delayed);
	br->ndelayed = 0;
	tlfs_dir_pending_free(br);
	tlfs_namelog_reset(br);
}

