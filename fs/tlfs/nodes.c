// SPDX-License-Identifier: GPL-2.0
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/highmem.h>
#include <linux/refcount.h>
#include <linux/shrinker.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>

#include "tlfs.h"

struct node_lock {
	struct rw_semaphore sem;
	refcount_t users;
	struct rcu_head rcu;
};

static struct lock_class_key node_lock_keys[TLFS_MAX_LEVEL];

static struct node_lock *node_lock_get(struct tlfs_fs *fs, u64 bnr, unsigned int level)
{
	struct xarray *table = &fs->node_locks[level];

	for (;;) {
		struct node_lock *l, *n, *old;

		rcu_read_lock();
		l = xa_load(table, bnr);
		if (l && refcount_inc_not_zero(&l->users)) {
			rcu_read_unlock();
			return l;
		}
		rcu_read_unlock();
		n = kmalloc(sizeof(*n), GFP_NOFS | __GFP_NOFAIL);
		init_rwsem(&n->sem);
		lockdep_set_class(&n->sem, &node_lock_keys[level]);
		refcount_set(&n->users, 2);
		old = xa_cmpxchg(table, bnr, l, n, GFP_NOFS | __GFP_NOFAIL);
		if (old == l)
			return n;
		kfree(n);
	}
}

static void node_lock(void *ctx, u64 bnr, unsigned int level, enum tlfs_lock_mode mode)
{
	struct node_lock *l = node_lock_get(ctx, bnr, level);

	if (mode == TLFS_LOCK_READ)
		down_read(&l->sem);
	else if (mode == TLFS_LOCK_WRITE)
		down_write(&l->sem);
	else
		down_write_nested(&l->sem, SINGLE_DEPTH_NESTING);
}

static void node_unlock(void *ctx, u64 bnr, unsigned int level, enum tlfs_lock_mode mode)
{
	struct tlfs_fs *fs = ctx;
	struct node_lock *l = xa_load(&fs->node_locks[level], bnr);

	if (mode == TLFS_LOCK_READ)
		up_read(&l->sem);
	else
		up_write(&l->sem);
	refcount_dec(&l->users);
}

const struct tlfs_lock_ops tlfs_node_lock_ops = { .lock = node_lock, .unlock = node_unlock };

void tlfs_node_locks_init(struct tlfs_fs *fs)
{
	unsigned int level;

	for (level = 0; level < TLFS_MAX_LEVEL; level++)
		xa_init(&fs->node_locks[level]);
}

void tlfs_node_locks_trim(struct tlfs_fs *fs)
{
	struct node_lock *l;
	unsigned int level;
	unsigned long bnr;

	for (level = 0; level < TLFS_MAX_LEVEL; level++)
		xa_for_each(&fs->node_locks[level], bnr, l)
			if (refcount_dec_if_one(&l->users)) {
				xa_cmpxchg(&fs->node_locks[level], bnr, l, NULL, 0);
				kfree_rcu(l, rcu);
			}
}

void tlfs_node_locks_free(struct tlfs_fs *fs)
{
	unsigned int level;

	tlfs_node_locks_trim(fs);
	for (level = 0; level < TLFS_MAX_LEVEL; level++)
		xa_destroy(&fs->node_locks[level]);
}

enum { NODE_UPTODATE, NODE_LOADING, NODE_REFERENCED };

#define NODE_DEAD (-1)

struct tlfs_node {
	u64 bnr;
	void *data;
	atomic_t refs;
	unsigned long flags;
	struct list_head lru;
	struct rcu_head rcu;
};

static void *alloc_data(void)
{
	struct folio *folio = folio_alloc(GFP_NOFS | __GFP_NORETRY | __GFP_NOWARN, get_order(TLFS_NODE_SIZE));

	return folio ? folio_address(folio) : __vmalloc(TLFS_NODE_SIZE, GFP_NOFS);
}

static void free_data(void *data)
{
	if (is_vmalloc_addr(data))
		vfree(data);
	else
		folio_put(virt_to_folio(data));
}

static struct bio *node_bio(struct tlfs_fs *fs, void *buf, u64 at, blk_opf_t op)
{
	struct bio *bio = bio_alloc(fs->sb->s_bdev, bio_add_max_vecs(buf, TLFS_NODE_SIZE), op | REQ_META, GFP_NOFS);

	bio->bi_iter.bi_sector = at << (TLFS_BLOCK_SHIFT - SECTOR_SHIFT);
	if (is_vmalloc_addr(buf))
		bio_add_vmalloc(bio, buf, TLFS_NODE_SIZE);
	else
		bio_add_virt_nofail(bio, buf, TLFS_NODE_SIZE);
	return bio;
}

static void read_done(void *buf)
{
	if (is_vmalloc_addr(buf))
		invalidate_kernel_vmap_range(buf, TLFS_NODE_SIZE);
}

int tlfs_node_io(struct tlfs_fs *fs, void *buf, u64 at, blk_opf_t op)
{
	struct bio *bio = node_bio(fs, buf, at, op);
	int err = submit_bio_wait(bio);

	bio_put(bio);
	if (!err && !op_is_write(op))
		read_done(buf);
	return err;
}

static void mark_uptodate(struct tlfs_node *n)
{
	smp_mb__before_atomic();
	set_bit(NODE_UPTODATE, &n->flags);
}

static bool read_copy(struct tlfs_fs *fs, struct tlfs_node *n)
{
	unsigned int copy;

	for (copy = 1; copy < tlfs_node_copies(fs); copy++) {
		if (tlfs_node_io(fs, n->data, n->bnr + copy * TLFS_NODE_SPAN, REQ_OP_READ) ||
		    tlfs_node_read_problem(n->data, n->bnr))
			continue;
		if (sb_rdonly(fs->sb) || READ_ONCE(fs->shutdown) || tlfs_node_io(fs, n->data, n->bnr, REQ_OP_WRITE))
			tlfs_err(fs->sb, "block %llu: cannot rewrite it from its copy", n->bnr);
		else
			atomic64_inc(&fs->node_fixes);
		return true;
	}
	return false;
}

static int load(struct tlfs_fs *fs, struct tlfs_node *n)
{
	bool unreadable = tlfs_node_io(fs, n->data, n->bnr, REQ_OP_READ);
	const char *problem = unreadable ? "unreadable" : tlfs_node_read_problem(n->data, n->bnr);

	if (problem && read_copy(fs, n)) {
		tlfs_err(fs->sb, "block %llu: %s, repaired from its copy", n->bnr, problem);
		problem = NULL;
	}
	if (problem) {
		tlfs_err(fs->sb, "block %llu: %s", n->bnr, problem);
		return unreadable ? -EIO : -EUCLEAN;
	}
	mark_uptodate(n);
	return 0;
}

static struct tlfs_node *lookup(struct tlfs_fs *fs, u64 bnr)
{
	struct tlfs_node *n;

	rcu_read_lock();
	n = xa_load(&fs->nodes, bnr);
	if (n && !atomic_inc_unless_negative(&n->refs))
		n = NULL;
	rcu_read_unlock();
	return n;
}

static struct tlfs_node *find_or_create(struct tlfs_fs *fs, u64 bnr)
{
	struct tlfs_node *n, *old;

	for (;;) {
		n = lookup(fs, bnr);
		if (n)
			return n;
		n = kzalloc(sizeof(*n), GFP_NOFS);
		if (n)
			n->data = alloc_data();
		if (!n || !n->data) {
			kfree(n);
			return ERR_PTR(-ENOMEM);
		}
		n->bnr = bnr;
		atomic_set(&n->refs, 1);
		INIT_LIST_HEAD(&n->lru);
		old = xa_cmpxchg(&fs->nodes, bnr, NULL, n, GFP_NOFS);
		if (!old) {
			list_lru_add_obj(&fs->node_lru, &n->lru);
			return n;
		}
		free_data(n->data);
		kfree(n);
		if (xa_is_err(old))
			return ERR_PTR(xa_err(old));
		cond_resched();
	}
}

static int make_ready(struct tlfs_fs *fs, struct tlfs_node *n)
{
	int err = 0;

	if (test_bit_acquire(NODE_UPTODATE, &n->flags))
		return 0;
	wait_on_bit_lock(&n->flags, NODE_LOADING, TASK_UNINTERRUPTIBLE);
	if (!test_bit(NODE_UPTODATE, &n->flags))
		err = load(fs, n);
	clear_and_wake_up_bit(NODE_LOADING, &n->flags);
	return err;
}

int tlfs_node_read(struct tlfs_fs *fs, u64 bnr, void **data, void **handle)
{
	struct tlfs_node *n;
	int err;

	if (bnr < fs->data_start || bnr > fs->total_blocks - fs->node_blocks) {
		tlfs_err(fs->sb, "tree pointer to block %llu outside the data area", bnr);
		return -EUCLEAN;
	}
	n = find_or_create(fs, bnr);
	if (IS_ERR(n))
		return PTR_ERR(n);
	err = make_ready(fs, n);
	if (err) {
		tlfs_node_put(n);
		return err;
	}
	set_bit(NODE_REFERENCED, &n->flags);
	*data = n->data;
	*handle = n;
	return 0;
}

int tlfs_node_new(struct tlfs_fs *fs, u64 bnr, void **data, void **handle)
{
	struct tlfs_node *n = find_or_create(fs, bnr);

	if (IS_ERR(n))
		return PTR_ERR(n);
	wait_on_bit_lock(&n->flags, NODE_LOADING, TASK_UNINTERRUPTIBLE);
	memset(n->data, 0, TLFS_NODE_SIZE);
	mark_uptodate(n);
	clear_and_wake_up_bit(NODE_LOADING, &n->flags);
	*data = n->data;
	*handle = n;
	return 0;
}

void tlfs_node_hold(void *handle)
{
	atomic_inc(&((struct tlfs_node *)handle)->refs);
}

void tlfs_node_put(void *handle)
{
	atomic_dec(&((struct tlfs_node *)handle)->refs);
}

u64 tlfs_node_bnr(void *handle)
{
	return ((struct tlfs_node *)handle)->bnr;
}

static int view_get(void *ctx, u64 bnr, const void **data, void **handle)
{
	return tlfs_node_read(ctx, bnr, (void **)data, handle);
}

static void view_put(void *ctx, void *handle)
{
	tlfs_node_put(handle);
}

static void readahead_end(struct bio *bio)
{
	struct tlfs_node *n = bio->bi_private;

	if (!bio->bi_status) {
		read_done(n->data);
		if (!tlfs_node_read_problem(n->data, n->bnr))
			mark_uptodate(n);
	}
	clear_and_wake_up_bit(NODE_LOADING, &n->flags);
	tlfs_node_put(n);
	bio_put(bio);
}

static void node_readahead(void *ctx, u64 bnr)
{
	struct tlfs_fs *fs = ctx;
	struct tlfs_node *n;
	struct bio *bio;

	if (bnr < fs->data_start || bnr > fs->total_blocks - fs->node_blocks)
		return;
	n = find_or_create(fs, bnr);
	if (IS_ERR(n))
		return;
	if (test_bit_acquire(NODE_UPTODATE, &n->flags) || test_and_set_bit_lock(NODE_LOADING, &n->flags)) {
		tlfs_node_put(n);
		return;
	}
	if (test_bit(NODE_UPTODATE, &n->flags)) {
		clear_and_wake_up_bit(NODE_LOADING, &n->flags);
		tlfs_node_put(n);
		return;
	}
	bio = node_bio(fs, n->data, bnr, REQ_OP_READ | REQ_RAHEAD);
	bio->bi_private = n;
	bio->bi_end_io = readahead_end;
	submit_bio(bio);
}

static bool node_cached(void *ctx, u64 bnr)
{
	struct tlfs_node *n;
	bool cached;

	rcu_read_lock();
	n = xa_load(&((struct tlfs_fs *)ctx)->nodes, bnr);
	cached = n && test_bit(NODE_UPTODATE, &n->flags);
	rcu_read_unlock();
	return cached;
}

const struct tlfs_block_ops tlfs_node_ops = {
	.get = view_get, .put = view_put, .readahead = node_readahead, .cached = node_cached,
	.locks = &tlfs_node_lock_ops,
};

struct node_writes {
	atomic_t pending;
	blk_status_t status;
	struct completion done;
};

static void write_end(struct bio *bio)
{
	struct node_writes *nw = bio->bi_private;

	if (bio->bi_status)
		WRITE_ONCE(nw->status, bio->bi_status);
	if (atomic_dec_and_test(&nw->pending))
		complete(&nw->done);
	bio_put(bio);
}

int tlfs_nodes_write(struct tlfs_fs *fs, struct xarray *nodes)
{
	struct node_writes nw = { .pending = ATOMIC_INIT(1), .status = BLK_STS_OK };
	struct tlfs_node *n;
	struct blk_plug plug;
	unsigned long bnr;
	unsigned int copy;

	init_completion(&nw.done);
	blk_start_plug(&plug);
	xa_for_each(nodes, bnr, n) {
		tlfs_node_seal(n->data);
		for (copy = 0; copy < tlfs_node_copies(fs); copy++) {
			struct bio *bio = node_bio(fs, n->data, bnr + copy * TLFS_NODE_SPAN, REQ_OP_WRITE);

			bio->bi_private = &nw;
			bio->bi_end_io = write_end;
			atomic_inc(&nw.pending);
			submit_bio(bio);
		}
	}
	blk_finish_plug(&plug);
	if (!atomic_dec_and_test(&nw.pending))
		wait_for_completion(&nw.done);
	return blk_status_to_errno(READ_ONCE(nw.status));
}

struct shrink {
	struct tlfs_fs *fs;
	struct list_head dispose;
};

static enum lru_status isolate(struct list_head *item, struct list_lru_one *list, void *arg)
{
	struct tlfs_node *n = container_of(item, struct tlfs_node, lru);
	struct shrink *sh = arg;

	if (atomic_read(&n->refs) || test_and_clear_bit(NODE_REFERENCED, &n->flags) ||
	    atomic_cmpxchg(&n->refs, 0, NODE_DEAD))
		return LRU_ROTATE;
	xa_cmpxchg(&sh->fs->nodes, n->bnr, n, NULL, 0);
	list_lru_isolate_move(list, item, &sh->dispose);
	return LRU_REMOVED;
}

static unsigned long count_nodes(struct shrinker *shrinker, struct shrink_control *sc)
{
	return list_lru_shrink_count(&((struct tlfs_fs *)shrinker->private_data)->node_lru, sc);
}

static unsigned long scan_nodes(struct shrinker *shrinker, struct shrink_control *sc)
{
	struct shrink sh = { .fs = shrinker->private_data, .dispose = LIST_HEAD_INIT(sh.dispose) };
	unsigned long freed = list_lru_shrink_walk(&sh.fs->node_lru, sc, isolate, &sh);
	struct tlfs_node *n, *next;

	list_for_each_entry_safe(n, next, &sh.dispose, lru) {
		free_data(n->data);
		kfree_rcu(n, rcu);
	}
	return freed;
}

int tlfs_nodes_init(struct tlfs_fs *fs)
{
	struct shrinker *shrinker;
	int err;

	xa_init(&fs->nodes);
	err = list_lru_init(&fs->node_lru);
	if (err)
		return err;
	shrinker = shrinker_alloc(0, "tlfs-nodes:%s", fs->sb->s_id);
	if (!shrinker) {
		list_lru_destroy(&fs->node_lru);
		return -ENOMEM;
	}
	shrinker->count_objects = count_nodes;
	shrinker->scan_objects = scan_nodes;
	shrinker->private_data = fs;
	fs->node_shrinker = shrinker;
	shrinker_register(shrinker);
	return 0;
}

void tlfs_nodes_exit(struct tlfs_fs *fs)
{
	struct tlfs_node *n;
	unsigned long bnr;

	if (!fs->node_shrinker)
		return;
	shrinker_free(fs->node_shrinker);
	fs->node_shrinker = NULL;
	xa_for_each(&fs->nodes, bnr, n) {
		free_data(n->data);
		kfree(n);
	}
	xa_destroy(&fs->nodes);
	list_lru_destroy(&fs->node_lru);
}
