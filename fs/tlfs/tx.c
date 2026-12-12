// SPDX-License-Identifier: GPL-2.0
#include <linux/blkdev.h>
#include <linux/slab.h>

#include "tlfs.h"
#include "trace.h"

static int tx_get(void *ctx, u64 bnr, void **data, void **handle)
{
	return tlfs_node_read(ctx, bnr, data, handle);
}

static int tx_alloc(void *ctx, u64 *bnr, void **data, void **handle)
{
	struct tlfs_fs *fs = ctx;

	return tlfs_space_alloc(fs, bnr) ?: tlfs_node_new(fs, *bnr, data, handle);
}

static void tx_put(void *ctx, void *handle)
{
	tlfs_node_put(handle);
}

static void tx_dirty(void *ctx, void *handle)
{
	struct tlfs_fs *fs = ctx;
	u64 bnr = tlfs_node_bnr(handle);

	if (!xa_load(&fs->dirty, bnr)) {
		tlfs_node_hold(handle);
		if (xa_err(xa_store(&fs->dirty, bnr, handle, GFP_NOFS))) {
			tlfs_node_put(handle);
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
	struct folio *folio = xa_erase(&fs->dirty, bnr);

	if (folio)
		tlfs_node_put(folio);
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
	.locks = &tlfs_node_lock_ops,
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
	struct folio *folio;
	unsigned long index;

	xa_for_each(&fs->dirty, index, folio)
		tlfs_node_put(folio);
	xa_destroy(&fs->dirty);
	tlfs_space_free(fs);
	tlfs_log_free(fs);
}

int tlfs_tx_begin(struct tlfs_fs *fs)
{
	if (!READ_ONCE(fs->merging) && (tlfs_space_tight(fs) || tlfs_debt_full(fs, 2)))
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
	struct folio *folio;
	unsigned long index;

	xa_for_each(&fs->dirty, index, folio) {
		xa_erase(&fs->dirty, index);
		if (xa_err(xa_store(&w->nodes, index, folio, GFP_NOFS))) {
			tlfs_node_put(folio);
			return -ENOMEM;
		}
	}
	return 0;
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
	struct folio *folio;
	unsigned long index;
	unsigned int i;

	xa_for_each(&w->nodes, index, folio)
		tlfs_node_put(folio);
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
	if (READ_ONCE(fs->shutdown) || fs->error || (!fs->changed && !atomic64_read(&fs->debt)) || READ_ONCE(fs->frozen)) {
		err = READ_ONCE(fs->shutdown) ? -EIO : fs->error ? -EROFS : 0;
		up_write(&fs->commit_lock);
		return err;
	}
	w->generation = fs->generation;
	tlfs_debt_freeze(fs);
	err = tlfs_flush_all_delayed(fs) ?: tlfs_branches_save(fs) ?: tlfs_csum_save(fs) ?: tlfs_backref_save(fs);
	tlfs_debt_settle(fs);
	if (!err)
		err = freeze_nodes(fs, w) ?: prepare_super(fs, w) ?: tlfs_space_freeze(fs, w);
	tlfs_log_new_tx(fs);
	fs->generation++;
	fs->changed = false;
	WRITE_ONCE(fs->writing, true);
	tlfs_node_locks_trim(fs);
	up_write(&fs->commit_lock);
	return err ?: 1;
}

static int write_out(struct tlfs_fs *fs, struct tlfs_writeout *w)
{
	int err = sync_blockdev(fs->sb->s_bdev);

	if (!err)
		err = tlfs_nodes_write(fs, &w->nodes);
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
	err = freeze(fs, &w);
	if (err > 0)
		err = write_out(fs, &w);
	if (READ_ONCE(fs->writing))
		finish_writeout(fs, &w, err);
	else
		release_writeout(&w);
	return err;
}

int tlfs_commit(struct tlfs_fs *fs)
{
	u64 target = READ_ONCE(fs->generation), start = TLFS_TRACE_START(tlfs_commit);
	int err = 0;

	mutex_lock(&fs->commit_mutex);
	if (READ_ONCE(fs->committed) < target) {
		err = commit(fs);
		trace_tlfs_commit(fs->sb->s_dev, fs->generation, err, start);
	}
	mutex_unlock(&fs->commit_mutex);
	return err;
}

void tlfs_commit_work(struct work_struct *work)
{
	struct tlfs_fs *fs = container_of(to_delayed_work(work), struct tlfs_fs, commit_work);

	tlfs_commit(fs);
	if (!fs->error && !READ_ONCE(fs->shutdown) && !READ_ONCE(fs->frozen) && !sb_rdonly(fs->sb))
		schedule_delayed_work(&fs->commit_work, fs->commit_secs * HZ);
}
