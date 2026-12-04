// SPDX-License-Identifier: GPL-2.0
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/pagemap.h>
#include <linux/refcount.h>
#include <linux/slab.h>

#include "tlfs.h"

#if !IS_ENABLED(CONFIG_TRANSPARENT_HUGEPAGE)
#error "tlfs keeps its 16 KiB tree nodes in large page cache folios, which need CONFIG_TRANSPARENT_HUGEPAGE"
#endif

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

static pgoff_t node_index(u64 bnr)
{
	return (bnr << TLFS_BLOCK_SHIFT) >> PAGE_SHIFT;
}

static struct bio *node_bio(struct tlfs_fs *fs, struct folio *folio, u64 at, blk_opf_t op)
{
	struct bio *bio = bio_alloc(fs->sb->s_bdev, 1, op | REQ_META, GFP_NOFS);

	bio->bi_iter.bi_sector = at << (TLFS_BLOCK_SHIFT - SECTOR_SHIFT);
	bio_add_folio_nofail(bio, folio, TLFS_NODE_SIZE, 0);
	return bio;
}

int tlfs_node_io(struct tlfs_fs *fs, struct folio *folio, u64 at, blk_opf_t op)
{
	struct bio *bio = node_bio(fs, folio, at, op);
	int err = submit_bio_wait(bio);

	bio_put(bio);
	return err;
}

static bool read_copy(struct tlfs_fs *fs, struct folio *folio, u64 bnr)
{
	void *data = folio_address(folio);
	unsigned int copy;

	for (copy = 1; copy < tlfs_node_copies(fs); copy++) {
		if (tlfs_node_io(fs, folio, bnr + copy * TLFS_NODE_SPAN, REQ_OP_READ) || tlfs_node_read_problem(data, bnr))
			continue;
		if (sb_rdonly(fs->sb) || READ_ONCE(fs->shutdown) || tlfs_node_io(fs, folio, bnr, REQ_OP_WRITE))
			tlfs_err(fs->sb, "block %llu: cannot rewrite it from its copy", bnr);
		else
			atomic64_inc(&fs->node_fixes);
		return true;
	}
	return false;
}

static int load(struct tlfs_fs *fs, struct folio *folio, u64 bnr)
{
	bool unreadable = tlfs_node_io(fs, folio, bnr, REQ_OP_READ);
	const char *problem = unreadable ? "unreadable" : tlfs_node_read_problem(folio_address(folio), bnr);

	if (problem && read_copy(fs, folio, bnr)) {
		tlfs_err(fs->sb, "block %llu: %s, repaired from its copy", bnr, problem);
		problem = NULL;
	}
	if (problem) {
		tlfs_err(fs->sb, "block %llu: %s", bnr, problem);
		return unreadable ? -EIO : -EUCLEAN;
	}
	folio_mark_uptodate(folio);
	return 0;
}

static struct folio *node_get(struct tlfs_fs *fs, u64 bnr)
{
	struct address_space *mapping = fs->meta->i_mapping;
	struct folio *folio = filemap_get_folio(mapping, node_index(bnr));
	int err;

	if (!IS_ERR(folio)) {
		if (folio_test_uptodate(folio))
			return folio;
		folio_put(folio);
	}
	folio = __filemap_get_folio(mapping, node_index(bnr), FGP_LOCK | FGP_CREAT, GFP_NOFS);
	if (IS_ERR(folio))
		return folio;
	err = folio_test_uptodate(folio) ? 0 : load(fs, folio, bnr);
	folio_unlock(folio);
	if (err) {
		folio_put(folio);
		return ERR_PTR(err);
	}
	return folio;
}

int tlfs_node_read(struct tlfs_fs *fs, u64 bnr, void **data, void **handle)
{
	struct folio *folio;

	if (bnr < fs->data_start || bnr > fs->total_blocks - fs->node_blocks) {
		tlfs_err(fs->sb, "tree pointer to block %llu outside the data area", bnr);
		return -EUCLEAN;
	}
	folio = node_get(fs, bnr);
	if (IS_ERR(folio))
		return PTR_ERR(folio);
	*data = folio_address(folio);
	*handle = folio;
	return 0;
}

int tlfs_node_new(struct tlfs_fs *fs, u64 bnr, void **data, void **handle)
{
	struct folio *folio = __filemap_get_folio(fs->meta->i_mapping, node_index(bnr), FGP_LOCK | FGP_CREAT,
						  GFP_NOFS);

	if (IS_ERR(folio))
		return PTR_ERR(folio);
	memset(folio_address(folio), 0, TLFS_NODE_SIZE);
	folio_mark_uptodate(folio);
	folio_unlock(folio);
	*data = folio_address(folio);
	*handle = folio;
	return 0;
}

void tlfs_node_put(void *handle)
{
	folio_put(handle);
}

u64 tlfs_node_bnr(void *handle)
{
	return folio_pos(handle) >> TLFS_BLOCK_SHIFT;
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
	struct folio *folio = bio_first_folio_all(bio);

	if (!bio->bi_status && !tlfs_node_read_problem(folio_address(folio), folio_pos(folio) >> TLFS_BLOCK_SHIFT))
		folio_mark_uptodate(folio);
	folio_unlock(folio);
	bio_put(bio);
}

static void node_readahead(void *ctx, u64 bnr)
{
	struct tlfs_fs *fs = ctx;
	struct folio *folio;
	struct bio *bio;

	if (bnr < fs->data_start || bnr > fs->total_blocks - fs->node_blocks)
		return;
	folio = __filemap_get_folio(fs->meta->i_mapping, node_index(bnr), FGP_LOCK | FGP_CREAT | FGP_NOWAIT,
				    GFP_NOFS);
	if (IS_ERR(folio))
		return;
	if (folio_test_uptodate(folio)) {
		folio_unlock(folio);
	} else {
		bio = node_bio(fs, folio, bnr, REQ_OP_READ | REQ_RAHEAD);
		bio->bi_end_io = readahead_end;
		submit_bio(bio);
	}
	folio_put(folio);
}

static bool node_cached(void *ctx, u64 bnr)
{
	struct folio *folio = filemap_get_folio(((struct tlfs_fs *)ctx)->meta->i_mapping, node_index(bnr));
	bool cached = !IS_ERR(folio) && folio_test_uptodate(folio);

	if (!IS_ERR(folio))
		folio_put(folio);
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
	struct blk_plug plug;
	struct folio *folio;
	unsigned long bnr;
	unsigned int copy;

	init_completion(&nw.done);
	blk_start_plug(&plug);
	xa_for_each(nodes, bnr, folio) {
		folio_lock(folio);
		tlfs_node_seal(folio_address(folio));
		folio_unlock(folio);
		for (copy = 0; copy < tlfs_node_copies(fs); copy++) {
			struct bio *bio = node_bio(fs, folio, bnr + copy * TLFS_NODE_SPAN, REQ_OP_WRITE);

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

static const struct address_space_operations meta_aops = {};

int tlfs_nodes_init(struct tlfs_fs *fs)
{
	struct inode *inode = new_inode(fs->sb);

	BUILD_BUG_ON(PAGE_SIZE > TLFS_NODE_SIZE);
	if (!inode)
		return -ENOMEM;
	inode->i_size = OFFSET_MAX;
	inode->i_mapping->a_ops = &meta_aops;
	mapping_set_gfp_mask(inode->i_mapping, GFP_NOFS);
	mapping_set_folio_min_order(inode->i_mapping, TLFS_NODE_SHIFT - PAGE_SHIFT);
	fs->meta = inode;
	if (mapping_min_folio_order(inode->i_mapping) == TLFS_NODE_SHIFT - PAGE_SHIFT)
		return 0;
	tlfs_err(fs->sb, "the page cache cannot hold 16 KiB tree nodes in one folio");
	return -EINVAL;
}

void tlfs_nodes_exit(struct tlfs_fs *fs)
{
	iput(fs->meta);
	fs->meta = NULL;
}
