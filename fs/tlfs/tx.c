// SPDX-License-Identifier: GPL-2.0
#include <linux/blkdev.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>

#include <linux/backing-dev.h>

#include "tlfs.h"

static struct buffer_head *read_checked(struct tlfs_fs *fs, u64 bnr, int *err)
{
	struct buffer_head *bh = xa_load(&fs->dirty, bnr);

	if (bh) {
		get_bh(bh);
		return bh;
	}
	bh = sb_bread(fs->sb, bnr);
	if (!bh) {
		*err = -EIO;
		return NULL;
	}
	if (!buffer_tlfs_checked(bh)) {
		if (!tlfs_block_csum_ok(bh->b_data)) {
			tlfs_err(fs->sb, "block %llu: bad checksum", bnr);
			brelse(bh);
			*err = -EUCLEAN;
			return NULL;
		}
		set_buffer_tlfs_checked(bh);
	}
	return bh;
}

static int bh_get(void *ctx, u64 bnr, const void **data, void **handle)
{
	struct tlfs_fs *fs = ctx;
	struct buffer_head *bh;
	int err = 0;

	if (bnr < fs->data_start || bnr >= fs->total_blocks) {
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

const struct tlfs_block_ops tlfs_bh_ops = { .get = bh_get, .put = bh_put };

static void rc_touch(struct tlfs_fs *fs, u64 bnr)
{
	set_bit(bnr / TLFS_RC_PER_PAGE, fs->rc_dirty);
}

static int tx_get(void *ctx, u64 bnr, void **data, void **handle)
{
	return bh_get(ctx, bnr, (const void **)data, handle);
}

static int tx_alloc(void *ctx, u64 *bnr, void **data, void **handle)
{
	struct tlfs_fs *fs = ctx;
	struct buffer_head *bh;
	u64 i, b = 0;
	bool found = false;

	mutex_lock(&fs->alloc_lock);
	for (i = 0; i < fs->total_blocks - fs->data_start; i++) {
		b = fs->data_start + (fs->alloc_hint - fs->data_start + i) % (fs->total_blocks - fs->data_start);
		if (!fs->rc[b] && !test_bit(b, fs->pinned) && !test_bit(b, fs->reserved)) {
			found = true;
			break;
		}
	}
	if (found) {
		fs->rc[b] = 1;
		set_bit(b, fs->fresh);
		rc_touch(fs, b);
		fs->free_blocks--;
		fs->alloc_hint = b + 1;
	}
	mutex_unlock(&fs->alloc_lock);
	if (!found)
		return -ENOSPC;
	bh = sb_getblk(fs->sb, b);
	if (!bh)
		return -ENOMEM;
	lock_buffer(bh);
	memset(bh->b_data, 0, TLFS_BLOCK_SIZE);
	set_buffer_uptodate(bh);
	set_buffer_tlfs_checked(bh);
	unlock_buffer(bh);
	*bnr = b;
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
	struct tlfs_fs *fs = ctx;

	return test_bit(bnr, fs->fresh);
}

static int tx_refcount(void *ctx, u64 bnr, u32 *count)
{
	struct tlfs_fs *fs = ctx;

	*count = READ_ONCE(fs->rc[bnr]);
	return 0;
}

static void forget_dirty(struct tlfs_fs *fs, u64 bnr)
{
	struct buffer_head *bh = xa_erase(&fs->dirty, bnr);

	if (bh) {
		clear_buffer_dirty(bh);
		brelse(bh);
	}
}

int tlfs_ref_range(struct tlfs_fs *fs, u64 bnr, u64 count, int delta)
{
	u64 b;
	int err = 0;

	mutex_lock(&fs->alloc_lock);
	for (b = bnr; b < bnr + count; b++) {
		if (b < fs->data_start || b >= fs->total_blocks || (delta < 0 && !fs->rc[b])) {
			tlfs_err(fs->sb, "reference count of block %llu out of range", b);
			err = -EUCLEAN;
			break;
		}
		if (delta > 0 && !fs->rc[b] && !test_and_clear_bit(b, fs->pinned) &&
		    !test_and_clear_bit(b, fs->reserved))
			fs->free_blocks--;
		fs->rc[b] += delta;
		rc_touch(fs, b);
		if (fs->rc[b])
			continue;
		if (test_and_clear_bit(b, fs->fresh) && !test_bit(b, fs->logged)) {
			fs->free_blocks++;
			mutex_unlock(&fs->alloc_lock);
			forget_dirty(fs, b);
			mutex_lock(&fs->alloc_lock);
		} else {
			set_bit(b, fs->pinned);
		}
	}
	mutex_unlock(&fs->alloc_lock);
	if (err)
		tlfs_abort(fs, err);
	return err;
}

static int tx_ref(void *ctx, u64 bnr, int delta)
{
	return tlfs_ref_range(ctx, bnr, 1, delta);
}

static int tx_item_refs(void *ctx, const struct tlfs_key *key, const void *data, u16 size, int delta)
{
	const struct tlfs_extent *ext = data;

	if (key->type != TLFS_EXTENT_KEY)
		return 0;
	if (size < sizeof(*ext))
		return -EUCLEAN;
	if (!le64_to_cpu(ext->bytenr))
		return 0;
	return tlfs_ref_range(ctx, le64_to_cpu(ext->bytenr), le64_to_cpu(ext->blocks), delta);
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
};

void tlfs_abort(struct tlfs_fs *fs, int err)
{
	if (fs->error)
		return;
	fs->error = err;
	tlfs_err(fs->sb, "transaction aborted (%d); remount to continue from the last commit", err);
}

struct intent {
	struct tlfs_intent_range *ranges;
	u32 n;
	bool all;
};

static int read_intent(struct tlfs_fs *fs, struct intent *in)
{
	u64 i;

	memset(in, 0, sizeof(*in));
	for (i = 0; i < TLFS_INTENT_BLOCKS; i++) {
		struct buffer_head *bh = sb_bread(fs->sb, TLFS_INTENT(fs->rc_pages) + i);
		const struct tlfs_intent *rec;
		struct tlfs_intent_range *more;
		u32 n;

		if (!bh)
			return -EIO;
		rec = (const struct tlfs_intent *)bh->b_data;
		if (!tlfs_intent_valid(rec, fs->fsid, fs->committed + 1)) {
			brelse(bh);
			continue;
		}
		in->all |= le32_to_cpu(rec->flags) & TLFS_INTENT_ALL;
		n = le32_to_cpu(rec->nranges);
		more = krealloc(in->ranges, (in->n + n) * sizeof(*more), GFP_KERNEL);
		if (!more && n) {
			brelse(bh);
			return -ENOMEM;
		}
		in->ranges = more;
		memcpy(in->ranges + in->n, rec->range, n * sizeof(*more));
		in->n += n;
		brelse(bh);
	}
	if (in->n || in->all)
		fs->generation = max(fs->generation, fs->committed + 2);
	return 0;
}

static struct buffer_head *intent_block(struct tlfs_fs *fs, unsigned int i)
{
	struct buffer_head *bh = sb_getblk(fs->sb, TLFS_INTENT(fs->rc_pages) + i);

	if (bh)
		memset(bh->b_data, 0, TLFS_BLOCK_SIZE);
	return bh;
}

static int write_intent(struct tlfs_fs *fs)
{
	struct buffer_head *bhs[TLFS_INTENT_BLOCKS];
	unsigned long p = 0, end;
	unsigned int b = 1, i;
	bool all = false;
	int err = 0;

	bhs[0] = intent_block(fs, 0);
	if (!bhs[0])
		return -ENOMEM;
	while ((p = find_next_bit(fs->rc_dirty, fs->rc_pages, p)) < fs->rc_pages) {
		struct tlfs_intent *rec = (struct tlfs_intent *)bhs[b - 1]->b_data;
		u32 n = le32_to_cpu(rec->nranges);

		if (n == TLFS_INTENT_RANGES) {
			if (b == TLFS_INTENT_BLOCKS) {
				all = true;
				break;
			}
			bhs[b] = intent_block(fs, b);
			if (!bhs[b]) {
				err = -ENOMEM;
				goto out;
			}
			rec = (struct tlfs_intent *)bhs[b++]->b_data;
			n = 0;
		}
		end = find_next_zero_bit(fs->rc_dirty, fs->rc_pages, p);
		rec->range[n].first = cpu_to_le64(p);
		rec->range[n].count = cpu_to_le64(end - p);
		rec->nranges = cpu_to_le32(n + 1);
		p = end;
	}
	for (i = 0; i < b; i++) {
		struct tlfs_intent *rec = (struct tlfs_intent *)bhs[i]->b_data;

		rec->magic = cpu_to_le32(TLFS_INTENT_MAGIC);
		rec->generation = cpu_to_le64(fs->generation);
		rec->fsid = cpu_to_le64(fs->fsid);
		rec->index = cpu_to_le32(i);
		rec->flags = cpu_to_le32(all ? TLFS_INTENT_ALL : 0);
		tlfs_block_seal(rec);
		set_buffer_uptodate(bhs[i]);
	}
	err = tlfs_write_bhs(bhs, b);
	if (!err)
		err = blkdev_issue_flush(fs->sb->s_bdev);
out:
	for (i = 0; i < b; i++)
		brelse(bhs[i]);
	return err;
}

static int load_page(struct tlfs_fs *fs, u64 p, const struct intent *in)
{
	struct buffer_head *s0 = sb_bread(fs->sb, TLFS_RC_START + 2 * p);
	struct buffer_head *s1 = sb_bread(fs->sb, TLFS_RC_START + 2 * p + 1);
	bool suspect = in->all || tlfs_ranges_have(in->ranges, in->n, p);
	u64 i, first = p * TLFS_RC_PER_PAGE;
	bool rewrite = false;
	int best = -EIO;

	if (s0 && s1)
		best = tlfs_rc_choose(s0->b_data, s1->b_data, p, fs->fsid, fs->committed, suspect, fs->committed + 1,
				      &rewrite);
	if (rewrite)
		set_bit(p, fs->rc_dirty);
	if (best >= 0 && best != TLFS_RC_EMPTY) {
		const struct tlfs_rc_page *page = (const struct tlfs_rc_page *)(best ? s1 : s0)->b_data;

		for (i = 0; i < TLFS_RC_PER_PAGE && first + i < fs->total_blocks; i++)
			fs->rc[first + i] = le32_to_cpu(page->count[i]);
	}
	fs->rc_slot[p] = best == 0 ? 0 : 1;
	brelse(s0);
	brelse(s1);
	if (best < 0)
		tlfs_err(fs->sb, "refcount page %llu has no valid copy (%d)", p, best);
	return best < 0 ? best : 0;
}

int tlfs_tx_load(struct tlfs_fs *fs)
{
	u64 p, b, longs = BITS_TO_LONGS(fs->total_blocks);
	struct intent in;
	int err;

	fs->rc = kvcalloc(fs->total_blocks, sizeof(u32), GFP_KERNEL);
	fs->rc_slot = kvcalloc(fs->rc_pages, 1, GFP_KERNEL);
	fs->rc_dirty = kvcalloc(BITS_TO_LONGS(fs->rc_pages), sizeof(long), GFP_KERNEL);
	fs->fresh = kvcalloc(longs, sizeof(long), GFP_KERNEL);
	fs->pinned = kvcalloc(longs, sizeof(long), GFP_KERNEL);
	fs->reserved = kvcalloc(longs, sizeof(long), GFP_KERNEL);
	fs->logged = kvcalloc(longs, sizeof(long), GFP_KERNEL);
	if (!fs->rc || !fs->rc_slot || !fs->rc_dirty || !fs->fresh || !fs->pinned || !fs->reserved ||
	    !fs->logged)
		return -ENOMEM;
	err = read_intent(fs, &in);
	for (p = 0; !err && p < fs->rc_pages; p++)
		err = load_page(fs, p, &in);
	kfree(in.ranges);
	if (err)
		return err;
	fs->free_blocks = 0;
	for (b = fs->data_start; b < fs->total_blocks; b++)
		fs->free_blocks += !fs->rc[b];
	if (fs->free_blocks != le64_to_cpu(fs->super.free_blocks))
		tlfs_err(fs->sb, "superblock counts %llu free blocks, refcounts say %llu",
			 le64_to_cpu(fs->super.free_blocks), fs->free_blocks);
	fs->alloc_hint = fs->data_start;
	fs->reserve_blocks = min(max_t(u64, 256, fs->total_blocks / 64), fs->total_blocks / 2);
	return 0;
}

void tlfs_tx_free(struct tlfs_fs *fs)
{
	struct buffer_head *bh;
	unsigned long index;

	xa_for_each(&fs->dirty, index, bh)
		brelse(bh);
	xa_destroy(&fs->dirty);
	kvfree(fs->rc);
	kvfree(fs->rc_slot);
	kvfree(fs->rc_dirty);
	kvfree(fs->fresh);
	kvfree(fs->pinned);
	kvfree(fs->reserved);
	kvfree(fs->logged);
	tlfs_log_free(fs);
}

int tlfs_tx_begin(struct tlfs_fs *fs)
{
	down_read(&fs->commit_lock);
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

void tlfs_tx_end(struct tlfs_fs *fs)
{
	up_read(&fs->commit_lock);
}

static int save_main(struct tlfs_fs *fs)
{
	struct tlfs_key key = { TLFS_MAIN_BRANCH, TLFS_BRANCH_KEY, 0 };
	struct tlfs_branch_item branch;
	u16 size;
	int err;

	if (!fs->main.moved)
		return 0;
	err = tlfs_tree_lookup(&tlfs_bh_ops, fs, fs->roots.root.bnr, fs->roots.root.level, &key, &branch,
			       sizeof(branch), &size);
	if (err)
		return err;
	branch.root = cpu_to_le64(fs->main.root.bnr);
	branch.level = fs->main.root.level;
	err = tlfs_tree_put(&tlfs_tx_ops, fs, fs->generation, &fs->roots.root, &key, &branch, sizeof(branch),
			    true);
	if (!err)
		fs->main.moved = false;
	return err;
}

int tlfs_write_bhs(struct buffer_head **bhs, unsigned int n)
{
	unsigned int i;
	int err = 0;

	for (i = 0; i < n; i++) {
		mark_buffer_dirty(bhs[i]);
		write_dirty_buffer(bhs[i], 0);
	}
	for (i = 0; i < n; i++) {
		wait_on_buffer(bhs[i]);
		if (!buffer_uptodate(bhs[i]))
			err = -EIO;
	}
	return err;
}

static int write_nodes(struct tlfs_fs *fs)
{
	struct buffer_head *bh, *batch[64];
	unsigned long index;
	unsigned int n = 0;
	int err = 0;

	xa_for_each(&fs->dirty, index, bh) {
		lock_buffer(bh);
		tlfs_block_seal(bh->b_data);
		unlock_buffer(bh);
		batch[n++] = bh;
		if (n == ARRAY_SIZE(batch)) {
			err = err ?: tlfs_write_bhs(batch, n);
			n = 0;
		}
	}
	return err ?: tlfs_write_bhs(batch, n);
}

static int write_refcounts(struct tlfs_fs *fs)
{
	u64 p;
	int err = 0;

	for_each_set_bit(p, fs->rc_dirty, fs->rc_pages) {
		struct buffer_head *bh = sb_getblk(fs->sb, TLFS_RC_START + 2 * p + !fs->rc_slot[p]);
		struct tlfs_rc_page *page;
		u64 i, first = p * TLFS_RC_PER_PAGE;

		if (!bh)
			return -ENOMEM;
		lock_buffer(bh);
		page = (struct tlfs_rc_page *)bh->b_data;
		memset(page, 0, TLFS_BLOCK_SIZE);
		page->magic = cpu_to_le32(TLFS_RC_MAGIC);
		page->generation = cpu_to_le64(fs->generation);
		page->index = cpu_to_le64(p);
		page->fsid = cpu_to_le64(fs->fsid);
		for (i = 0; i < TLFS_RC_PER_PAGE && first + i < fs->total_blocks; i++)
			page->count[i] = cpu_to_le32(fs->rc[first + i]);
		tlfs_block_seal(page);
		set_buffer_uptodate(bh);
		unlock_buffer(bh);
		err = err ?: tlfs_write_bhs(&bh, 1);
		brelse(bh);
	}
	return err;
}

static int write_super(struct tlfs_fs *fs)
{
	struct buffer_head *bh = sb_getblk(fs->sb, TLFS_SB_FIRST + fs->generation % TLFS_SB_SLOTS);
	struct tlfs_super *sb;
	int err;

	if (!bh)
		return -ENOMEM;
	sb = (struct tlfs_super *)bh->b_data;
	memset(sb, 0, TLFS_BLOCK_SIZE);
	*sb = fs->super;
	sb->generation = cpu_to_le64(fs->generation);
	sb->root_tree = cpu_to_le64(fs->roots.root.bnr);
	sb->root_level = fs->roots.root.level;
	sb->next_ino = cpu_to_le64(fs->next_ino);
	sb->inode_count = cpu_to_le64(fs->inode_count);
	sb->free_blocks = cpu_to_le64(fs->free_blocks + bitmap_weight(fs->pinned, fs->total_blocks) +
				       bitmap_weight(fs->reserved, fs->total_blocks));
	tlfs_block_seal(sb);
	set_buffer_uptodate(bh);
	mark_buffer_dirty(bh);
	err = __sync_dirty_buffer(bh, REQ_SYNC | REQ_PREFLUSH | REQ_FUA);
	if (!err)
		fs->super = *sb;
	brelse(bh);
	return err;
}

static void discard_freed(struct tlfs_fs *fs)
{
	unsigned long start = 0, end;

	while ((start = find_next_bit(fs->pinned, fs->total_blocks, start)) < fs->total_blocks) {
		end = find_next_zero_bit(fs->pinned, fs->total_blocks, start);
		blkdev_issue_discard(fs->sb->s_bdev, (sector_t)start << (TLFS_BLOCK_SHIFT - SECTOR_SHIFT),
				     (sector_t)(end - start) << (TLFS_BLOCK_SHIFT - SECTOR_SHIFT), GFP_NOFS);
		start = end;
	}
}

static void finish_commit(struct tlfs_fs *fs)
{
	struct buffer_head *bh;
	unsigned long index;
	u64 p;

	tlfs_log_release(fs);
	if (fs->discard)
		discard_freed(fs);
	xa_for_each(&fs->dirty, index, bh) {
		xa_erase(&fs->dirty, index);
		brelse(bh);
	}
	mutex_lock(&fs->alloc_lock);
	for_each_set_bit(p, fs->rc_dirty, fs->rc_pages)
		fs->rc_slot[p] = !fs->rc_slot[p];
	bitmap_zero(fs->rc_dirty, fs->rc_pages);
	bitmap_zero(fs->fresh, fs->total_blocks);
	fs->free_blocks += bitmap_weight(fs->pinned, fs->total_blocks);
	bitmap_zero(fs->pinned, fs->total_blocks);
	mutex_unlock(&fs->alloc_lock);
	fs->committed = fs->generation;
	fs->generation++;
	fs->changed = false;
}

int tlfs_commit(struct tlfs_fs *fs)
{
	int err;

	down_write(&fs->commit_lock);
	if (READ_ONCE(fs->shutdown)) {
		up_write(&fs->commit_lock);
		return -EIO;
	}
	if (fs->error) {
		up_write(&fs->commit_lock);
		return -EROFS;
	}
	if (!fs->changed || READ_ONCE(fs->frozen)) {
		up_write(&fs->commit_lock);
		return 0;
	}
	err = save_main(fs);
	if (!err)
		err = sync_blockdev(fs->sb->s_bdev);
	if (!err)
		err = write_nodes(fs);
	if (!err)
		err = write_intent(fs);
	if (!err)
		err = write_refcounts(fs);
	if (!err)
		err = blkdev_issue_flush(fs->sb->s_bdev);
	if (!err)
		err = write_super(fs);
	if (err)
		tlfs_abort(fs, err);
	else
		finish_commit(fs);
	up_write(&fs->commit_lock);
	return err;
}

void tlfs_commit_work(struct work_struct *work)
{
	struct tlfs_fs *fs = container_of(to_delayed_work(work), struct tlfs_fs, commit_work);

	tlfs_commit(fs);
	if (!fs->error && !READ_ONCE(fs->shutdown) && !READ_ONCE(fs->frozen) && !sb_rdonly(fs->sb))
		schedule_delayed_work(&fs->commit_work, fs->commit_secs * HZ);
}

static bool usable(struct tlfs_fs *fs, u64 b)
{
	return !fs->rc[b] && !test_bit(b, fs->pinned) && !test_bit(b, fs->reserved);
}

int tlfs_reserve(struct tlfs_fs *fs, u64 want, u64 *start, u64 *got)
{
	u64 span = fs->total_blocks - fs->data_start, i, b = 0, n = 0;

	mutex_lock(&fs->alloc_lock);
	for (i = 0; i < span; i++) {
		b = fs->data_start + (fs->alloc_hint - fs->data_start + i) % span;
		if (usable(fs, b))
			break;
	}
	if (i < span)
		for (n = 0; n < want && b + n < fs->total_blocks && usable(fs, b + n); n++)
			set_bit(b + n, fs->reserved);
	if (n) {
		fs->free_blocks -= n;
		fs->alloc_hint = b + n;
	}
	mutex_unlock(&fs->alloc_lock);
	*start = b;
	*got = n;
	return n ? 0 : -ENOSPC;
}

void tlfs_unreserve(struct tlfs_fs *fs, u64 start, u64 count)
{
	u64 b;

	mutex_lock(&fs->alloc_lock);
	for (b = start; b < start + count; b++)
		if (test_and_clear_bit(b, fs->reserved))
			fs->free_blocks++;
	mutex_unlock(&fs->alloc_lock);
}

void tlfs_claim(struct tlfs_fs *fs, u64 start, u64 count)
{
	u64 b;

	mutex_lock(&fs->alloc_lock);
	for (b = start; b < start + count; b++) {
		clear_bit(b, fs->reserved);
		fs->rc[b] = 1;
		set_bit(b, fs->fresh);
		rc_touch(fs, b);
	}
	mutex_unlock(&fs->alloc_lock);
}

s64 tlfs_avail_blocks(struct tlfs_fs *fs)
{
	s64 dirty = wb_stat_sum(&fs->sb->s_bdi->wb, WB_RECLAIMABLE);

	return (s64)READ_ONCE(fs->free_blocks) - dirty - (s64)fs->reserve_blocks;
}

int tlfs_reserve_range(struct tlfs_fs *fs, u64 start, u64 count)
{
	u64 b;

	if (start < fs->data_start || start + count > fs->total_blocks || start + count < start)
		return -EUCLEAN;
	mutex_lock(&fs->alloc_lock);
	for (b = start; b < start + count; b++) {
		if (fs->rc[b] || test_bit(b, fs->pinned) || test_and_set_bit(b, fs->reserved))
			continue;
		fs->free_blocks--;
	}
	mutex_unlock(&fs->alloc_lock);
	return 0;
}
