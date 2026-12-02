// SPDX-License-Identifier: GPL-2.0
#include <linux/blkdev.h>
#include <linux/slab.h>
#include <linux/refcount.h>

#include "tlfs.h"
#include "trace.h"

static int node_io(struct tlfs_fs *fs, struct buffer_head *bh, u64 at, blk_opf_t op)
{
	struct bio_vec bv;
	struct bio bio;
	int err;

	bio_init(&bio, fs->sb->s_bdev, &bv, 1, op);
	bio.bi_iter.bi_sector = at << (TLFS_BLOCK_SHIFT - SECTOR_SHIFT);
	__bio_add_page(&bio, bh->b_page, bh->b_size, bh_offset(bh));
	err = submit_bio_wait(&bio);
	bio_uninit(&bio);
	return err;
}

static bool read_copy(struct tlfs_fs *fs, struct buffer_head *bh, u64 bnr)
{
	if (fs->node_blocks < 2 || node_io(fs, bh, bnr + 1, REQ_OP_READ | REQ_META) ||
	    tlfs_node_read_problem(bh->b_data, bnr))
		return false;
	set_buffer_uptodate(bh);
	if (sb_rdonly(fs->sb) || READ_ONCE(fs->shutdown) || node_io(fs, bh, bnr, REQ_OP_WRITE | REQ_META))
		tlfs_err(fs->sb, "block %llu: cannot rewrite it from its copy", bnr);
	else
		atomic64_inc(&fs->node_fixes);
	return true;
}

static const char *check_node(struct tlfs_fs *fs, struct buffer_head *bh, u64 bnr)
{
	const char *problem = NULL;

	lock_buffer(bh);
	if (!buffer_tlfs_checked(bh)) {
		problem = buffer_uptodate(bh) ? tlfs_node_read_problem(bh->b_data, bnr) : "unreadable";
		if (problem && read_copy(fs, bh, bnr)) {
			tlfs_err(fs->sb, "block %llu: %s, repaired from its copy", bnr, problem);
			problem = NULL;
		}
		if (!problem)
			set_buffer_tlfs_checked(bh);
	}
	unlock_buffer(bh);
	return problem;
}

static struct buffer_head *read_checked(struct tlfs_fs *fs, u64 bnr, int *err)
{
	struct buffer_head *bh = xa_load(&fs->dirty, bnr);
	const char *problem;

	if (bh) {
		get_bh(bh);
		return bh;
	}
	bh = sb_bread(fs->sb, bnr) ?: (fs->node_blocks > 1 ? sb_getblk(fs->sb, bnr) : NULL);
	if (!bh) {
		*err = -EIO;
		return NULL;
	}
	problem = buffer_tlfs_checked(bh) ? NULL : check_node(fs, bh, bnr);
	if (problem) {
		tlfs_err(fs->sb, "block %llu: %s", bnr, problem);
		brelse(bh);
		*err = -EUCLEAN;
		return NULL;
	}
	return bh;
}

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

static const struct tlfs_lock_ops node_lock_ops = { .lock = node_lock, .unlock = node_unlock };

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

static int bh_get(void *ctx, u64 bnr, const void **data, void **handle)
{
	struct tlfs_fs *fs = ctx;
	struct buffer_head *bh;
	int err = 0;

	if (bnr < fs->data_start || bnr > fs->total_blocks - fs->node_blocks) {
		tlfs_err(fs->sb, "tree pointer to block %llu outside the data area", bnr);
		return -EUCLEAN;
	}
	bh = read_checked(fs, bnr, &err);
	if (!bh)
		return err;
	*data = bh->b_data;
	*handle = bh;
	return 0;
}

static void bh_put(void *ctx, void *handle)
{
	brelse(handle);
}

static void node_readahead(void *ctx, u64 bnr)
{
	struct tlfs_fs *fs = ctx;

	if (bnr >= fs->data_start && bnr < fs->total_blocks)
		sb_breadahead(fs->sb, bnr);
}

static bool node_cached(void *ctx, u64 bnr)
{
	struct buffer_head *bh = sb_find_get_block(((struct tlfs_fs *)ctx)->sb, bnr);
	bool cached = bh && buffer_uptodate(bh);

	brelse(bh);
	return cached;
}

const struct tlfs_block_ops tlfs_bh_ops = {
	.get = bh_get, .put = bh_put, .readahead = node_readahead, .cached = node_cached, .locks = &node_lock_ops,
};

static int tx_get(void *ctx, u64 bnr, void **data, void **handle)
{
	return bh_get(ctx, bnr, (const void **)data, handle);
}

static int tx_alloc(void *ctx, u64 *bnr, void **data, void **handle)
{
	struct tlfs_fs *fs = ctx;
	struct buffer_head *bh;
	int err = tlfs_space_alloc(fs, bnr);

	if (err)
		return err;
	bh = sb_getblk(fs->sb, *bnr);
	if (!bh)
		return -ENOMEM;
	lock_buffer(bh);
	memset(bh->b_data, 0, TLFS_BLOCK_SIZE);
	set_buffer_uptodate(bh);
	set_buffer_tlfs_checked(bh);
	unlock_buffer(bh);
	*data = bh->b_data;
	*handle = bh;
	return 0;
}

static void tx_put(void *ctx, void *handle)
{
	brelse(handle);
}

static void tx_dirty(void *ctx, void *handle)
{
	struct tlfs_fs *fs = ctx;
	struct buffer_head *bh = handle;

	if (!xa_load(&fs->dirty, bh->b_blocknr)) {
		get_bh(bh);
		if (xa_err(xa_store(&fs->dirty, bh->b_blocknr, bh, GFP_NOFS))) {
			brelse(bh);
			tlfs_abort(fs, -ENOMEM);
		}
	}
	fs->changed = true;
}

static bool tx_fresh(void *ctx, u64 bnr)
{
	return tlfs_is_fresh(ctx, bnr);
}

static int tx_refcount(void *ctx, u64 bnr, u32 *count)
{
	return tlfs_refcount(ctx, bnr, count);
}

void tlfs_forget_dirty(struct tlfs_fs *fs, u64 bnr)
{
	struct buffer_head *bh = xa_erase(&fs->dirty, bnr);

	if (bh) {
		clear_buffer_dirty(bh);
		brelse(bh);
	}
}

static int tx_ref(void *ctx, u64 bnr, int delta)
{
	return tlfs_ref_node(ctx, bnr, delta);
}

static int tx_backref(void *ctx, const struct tlfs_key *key, const void *data, u16 size, int delta)
{
	return tlfs_backref_note(ctx, key, data, size, delta);
}

static int tx_item_refs(void *ctx, const struct tlfs_key *key, const void *data, u16 size, int delta)
{
	u64 bnr, n, shift;
	int err;

	if (key->type != TLFS_EXTENT_KEY)
		return 0;
	err = tlfs_extent_disk(key, data, size, &bnr, &n, &shift);
	return err ? min(err, 0) : tlfs_ref_range(ctx, bnr, n, delta);
}

const struct tlfs_tx_ops tlfs_tx_ops = {
	.get = tx_get,
	.alloc = tx_alloc,
	.put = tx_put,
	.dirty = tx_dirty,
	.fresh = tx_fresh,
	.refcount = tx_refcount,
	.ref = tx_ref,
	.item_refs = tx_item_refs,
	.backref = tx_backref,
	.locks = &node_lock_ops,
};

void tlfs_abort(struct tlfs_fs *fs, int err)
{
	if (fs->error)
		return;
	fs->error = err;
	tlfs_err(fs->sb, "transaction aborted (%d); remount to continue from the last commit", err);
}

int tlfs_tx_load(struct tlfs_fs *fs)
{
	return tlfs_space_load(fs);
}

void tlfs_tx_free(struct tlfs_fs *fs)
{
	struct buffer_head *bh;
	unsigned long index;

	xa_for_each(&fs->dirty, index, bh)
		brelse(bh);
	xa_destroy(&fs->dirty);
	tlfs_space_free(fs);
	tlfs_log_free(fs);
}

int tlfs_tx_begin(struct tlfs_fs *fs)
{
	if (!READ_ONCE(fs->merging) && (tlfs_space_tight(fs) || tlfs_defer_full(fs)))
		tlfs_commit(fs);
	if (!down_read_trylock(&fs->commit_lock)) {
		u64 start = TLFS_TRACE_START(tlfs_tx_wait);

		down_read(&fs->commit_lock);
		trace_tlfs_tx_wait(fs->sb->s_dev, start);
	}
	if (READ_ONCE(fs->shutdown)) {
		up_read(&fs->commit_lock);
		return -EIO;
	}
	if (fs->error) {
		up_read(&fs->commit_lock);
		return -EROFS;
	}
	return 0;
}

int tlfs_tx_begin_settled(struct tlfs_fs *fs)
{
	int err;

	for (;;) {
		wait_event(fs->writeout_wait, !READ_ONCE(fs->writing));
		err = tlfs_tx_begin(fs);
		if (err || !READ_ONCE(fs->writing))
			return err;
		tlfs_tx_end(fs);
	}
}

void tlfs_tx_end(struct tlfs_fs *fs)
{
	up_read(&fs->commit_lock);
}

void tlfs_submit_bhs(struct buffer_head **bhs, unsigned int n)
{
	unsigned int i;
	struct blk_plug plug;

	blk_start_plug(&plug);
	for (i = 0; i < n; i++) {
		mark_buffer_dirty(bhs[i]);
		write_dirty_buffer(bhs[i], REQ_META);
	}
	blk_finish_plug(&plug);
}

int tlfs_wait_bhs(struct buffer_head **bhs, unsigned int n)
{
	unsigned int i;
	int err = 0;

	for (i = 0; i < n; i++) {
		wait_on_buffer(bhs[i]);
		if (!buffer_uptodate(bhs[i]))
			err = -EIO;
	}
	return err;
}

int tlfs_write_bhs(struct buffer_head **bhs, unsigned int n)
{
	tlfs_submit_bhs(bhs, n);
	return tlfs_wait_bhs(bhs, n);
}

static int freeze_nodes(struct tlfs_fs *fs, struct tlfs_writeout *w)
{
	struct buffer_head *bh;
	unsigned long index;

	xa_for_each(&fs->dirty, index, bh) {
		set_buffer_tlfs_checked(bh);
		xa_erase(&fs->dirty, index);
		if (xa_err(xa_store(&w->nodes, index, bh, GFP_NOFS))) {
			brelse(bh);
			return -ENOMEM;
		}
	}
	return 0;
}

static struct buffer_head *copy_of(struct tlfs_fs *fs, struct buffer_head *bh)
{
	struct buffer_head *copy = sb_getblk(fs->sb, bh->b_blocknr + 1);

	if (copy) {
		lock_buffer(copy);
		memcpy(copy->b_data, bh->b_data, TLFS_BLOCK_SIZE);
		set_buffer_uptodate(copy);
		unlock_buffer(copy);
	}
	return copy;
}

static int write_nodes(struct tlfs_fs *fs, struct tlfs_writeout *w)
{
	struct buffer_head *bh, *copy;
	struct blk_plug plug;
	struct xarray copies;
	unsigned long index;
	int err = 0;

	xa_init(&copies);
	blk_start_plug(&plug);
	xa_for_each(&w->nodes, index, bh) {
		lock_buffer(bh);
		tlfs_block_seal(bh->b_data);
		unlock_buffer(bh);
		tlfs_submit_bhs(&bh, 1);
		if (fs->node_blocks < 2)
			continue;
		copy = copy_of(fs, bh);
		if (!copy || xa_err(xa_store(&copies, index, copy, GFP_NOFS))) {
			brelse(copy);
			err = -ENOMEM;
			continue;
		}
		tlfs_submit_bhs(&copy, 1);
	}
	blk_finish_plug(&plug);
	xa_for_each(&w->nodes, index, bh)
		err = tlfs_wait_bhs(&bh, 1) ?: err;
	xa_for_each(&copies, index, copy) {
		err = tlfs_wait_bhs(&copy, 1) ?: err;
		brelse(copy);
	}
	xa_destroy(&copies);
	return err;
}

static int prepare_super(struct tlfs_fs *fs, struct tlfs_writeout *w)
{
	struct tlfs_super *sb;
	unsigned int i;

	w->super = sb_getblk(fs->sb, TLFS_SB_FIRST + w->generation % TLFS_SB_SLOTS);
	if (!w->super)
		return -ENOMEM;
	lock_buffer(w->super);
	sb = (struct tlfs_super *)w->super->b_data;
	memset(sb, 0, TLFS_BLOCK_SIZE);
	*sb = fs->super;
	sb->generation = cpu_to_le64(w->generation);
	sb->root_tree = cpu_to_le64(fs->roots.root.bnr);
	sb->root_level = fs->roots.root.level;
	sb->next_ino = cpu_to_le64(fs->next_ino);
	sb->inode_count = cpu_to_le64(fs->main.inode_count);
	sb->history_blocks = cpu_to_le64(fs->main.history_blocks);
	sb->line_bytes = cpu_to_le64(fs->main.line_bytes);
	sb->next_group = cpu_to_le64(fs->next_group);
	sb->next_conflict = cpu_to_le64(fs->next_conflict);
	sb->next_snapshot = cpu_to_le64(fs->next_snapshot);
	sb->next_branch = cpu_to_le64(fs->next_branch);
	sb->keep_versions = cpu_to_le64(fs->keep_versions);
	for (i = 0; i < MAXQUOTAS; i++)
		sb->quota_ino[i] = cpu_to_le64(fs->quota_ino[i]);
	sb->next_seq = cpu_to_le64(fs->next_seq);
	sb->free_blocks = cpu_to_le64(tlfs_space_disk_free(fs));
	tlfs_block_seal(sb);
	set_buffer_uptodate(w->super);
	unlock_buffer(w->super);
	return 0;
}

static void release_writeout(struct tlfs_writeout *w)
{
	struct buffer_head *bh;
	unsigned long index;
	unsigned int i;

	xa_for_each(&w->nodes, index, bh)
		brelse(bh);
	xa_destroy(&w->nodes);
	for (i = 0; i < w->nintent; i++)
		brelse(w->intent[i]);
	for (i = 0; i < w->npages; i++)
		brelse(w->pages[i]);
	kfree(w->pages);
	brelse(w->super);
}

bool tlfs_wait_merge(struct tlfs_fs *fs)
{
	struct task_struct *owner = READ_ONCE(fs->merging);

	if (owner == current)
		return false;
	if (owner)
		wait_event(fs->merge_wait, !READ_ONCE(fs->merging));
	return true;
}

static int freeze(struct tlfs_fs *fs, struct tlfs_writeout *w)
{
	int err;

	for (;;) {
		if (!tlfs_wait_merge(fs))
			return 0;
		down_write(&fs->commit_lock);
		if (!READ_ONCE(fs->merging))
			break;
		up_write(&fs->commit_lock);
	}
	if (READ_ONCE(fs->shutdown) || fs->error || !fs->changed || READ_ONCE(fs->frozen)) {
		err = READ_ONCE(fs->shutdown) ? -EIO : fs->error ? -EROFS : 0;
		up_write(&fs->commit_lock);
		return err;
	}
	w->generation = fs->generation;
	err = tlfs_flush_all_delayed(fs) ?: tlfs_branches_save(fs) ?: tlfs_csum_save(fs) ?: tlfs_backref_save(fs);
	if (!err)
		err = freeze_nodes(fs, w) ?: prepare_super(fs, w) ?: tlfs_space_freeze(fs, w);
	tlfs_log_new_tx(fs);
	fs->generation++;
	fs->changed = false;
	atomic_long_set(&fs->deferred, 0);
	WRITE_ONCE(fs->writing, true);
	tlfs_node_locks_trim(fs);
	up_write(&fs->commit_lock);
	return err ?: 1;
}

static int write_out(struct tlfs_fs *fs, struct tlfs_writeout *w)
{
	int err = sync_blockdev(fs->sb->s_bdev);

	if (!err)
		err = write_nodes(fs, w);
	if (!err)
		err = tlfs_space_write(fs, w);
	if (!err)
		err = blkdev_issue_flush(fs->sb->s_bdev);
	if (!err) {
		mark_buffer_dirty(w->super);
		err = __sync_dirty_buffer(w->super, REQ_SYNC | REQ_PREFLUSH | REQ_FUA | REQ_META);
	}
	return err;
}

static void finish_writeout(struct tlfs_fs *fs, struct tlfs_writeout *w, int err)
{
	if (err) {
		tlfs_abort(fs, err);
	} else {
		tlfs_log_release(fs);
		tlfs_space_retire(fs);
		fs->super = *(struct tlfs_super *)w->super->b_data;
		fs->committed = w->generation;
	}
	release_writeout(w);
	WRITE_ONCE(fs->writing, false);
	wake_up_all(&fs->writeout_wait);
}

static int commit(struct tlfs_fs *fs)
{
	struct tlfs_writeout w = { 0 };
	int err;

	xa_init(&w.nodes);
	mutex_lock(&fs->commit_mutex);
	err = freeze(fs, &w);
	if (err > 0)
		err = write_out(fs, &w);
	if (READ_ONCE(fs->writing))
		finish_writeout(fs, &w, err);
	else
		release_writeout(&w);
	mutex_unlock(&fs->commit_mutex);
	return err;
}

int tlfs_commit(struct tlfs_fs *fs)
{
	u64 start = TLFS_TRACE_START(tlfs_commit);
	int err = commit(fs);

	trace_tlfs_commit(fs->sb->s_dev, fs->generation, err, start);
	return err;
}

void tlfs_commit_work(struct work_struct *work)
{
	struct tlfs_fs *fs = container_of(to_delayed_work(work), struct tlfs_fs, commit_work);

	tlfs_commit(fs);
	if (!fs->error && !READ_ONCE(fs->shutdown) && !READ_ONCE(fs->frozen) && !sb_rdonly(fs->sb))
		schedule_delayed_work(&fs->commit_work, fs->commit_secs * HZ);
}
