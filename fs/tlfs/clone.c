// SPDX-License-Identifier: GPL-2.0
#include <linux/fs.h>
#include <linux/pagemap.h>
#include <linux/slab.h>

#include "tlfs.h"

#define CLONE_BATCH 256

static int collect(struct inode *src, u64 *b, u64 end, struct tlfs_ext *p, unsigned int *n)
{
	for (*n = 0; *b < end && *n < CLONE_BATCH; (*n)++) {
		struct tlfs_ext *c = &p[*n], x;
		int err = tlfs_file_extent(src, *b, &x);

		if (err && err != -ENOENT)
			return err;
		if (!err && x.first <= *b) {
			*c = x;
			if (tlfs_packed(&x))
				c->skip += *b - x.first;
			else
				c->bytenr += *b - x.first;
			c->count = min(end, x.first + x.count) - *b;
			c->flags &= TLFS_EXTENT_UNWRITTEN | TLFS_EXTENT_COMPRESSED;
		} else {
			*c = (struct tlfs_ext){ .count = (err ? end : min(end, x.first)) - *b };
		}
		c->first = *b;
		*b += c->count;
	}
	return 0;
}

static int place(struct inode *dst, const struct tlfs_ext *p, unsigned int n, u64 shift, u64 size)
{
	struct tlfs_op op;
	unsigned int i;
	int err = tlfs_op_begin(TLFS_BR(dst), &op, TLFS_RSV_ITEMS(DIV_ROUND_UP(n, TLFS_RSV_BATCH) + 2));

	if (err)
		return err;
	op.changed = true;
	for (i = 0; !err && i < n; i++) {
		struct tlfs_ext x = p[i];
		u64 end = x.first + x.count;

		x.first += shift;
		x.flags = tlfs_stamp(dst, x.flags);
		if (!x.bytenr)
			err = tlfs_set_ext(&op, dst, x.first, x.first + x.count, NULL);
		else
			err = tlfs_ext_hold(op.fs, &p[i], p[i].first, end, 1) ?:
			      tlfs_set_ext(&op, dst, x.first, x.first + x.count, &x);
	}
	if (!err) {
		if (size > i_size_read(dst))
			i_size_write(dst, size);
		TLFS_I(dst)->disk_size = max_t(u64, TLFS_I(dst)->disk_size, min_t(u64, size, i_size_read(dst)));
	}
	return tlfs_op_end(&op, err ?: tlfs_op_write_inode(&op, dst, false));
}

static int finish(struct inode *dst)
{
	struct tlfs_op op;
	int err = tlfs_op_begin(TLFS_BR(dst), &op, TLFS_RSV_ITEMS(1));

	if (err)
		return err;
	op.changed = true;
	inode_set_mtime_to_ts(dst, inode_set_ctime_current(dst));
	tlfs_mark_unsealed(dst);
	return tlfs_op_end(&op, tlfs_op_write_inode(&op, dst, false));
}

static int remap(struct inode *src, loff_t pos_in, struct inode *dst, loff_t pos_out, loff_t len, bool dedup)
{
	u64 b = pos_in >> TLFS_BLOCK_SHIFT, end = DIV_ROUND_UP(pos_in + len, TLFS_BLOCK_SIZE);
	u64 shift = (pos_out >> TLFS_BLOCK_SHIFT) - b;
	struct tlfs_ext *p = kmalloc_array(CLONE_BATCH, sizeof(*p), GFP_KERNEL);
	unsigned int n;
	int err = p ? 0 : -ENOMEM;

	if (!err && pos_out > i_size_read(dst))
		err = tlfs_zero_eof(dst, i_size_read(dst), pos_out);
	if (!err)
		truncate_inode_pages_range(dst->i_mapping, round_down(pos_out, PAGE_SIZE),
					   (pos_out + len - 1) | (PAGE_SIZE - 1));
	while (!err && b < end) {
		err = collect(src, &b, end, p, &n) ?:
		      place(dst, p, n, shift, min_t(u64, pos_out + len, (b + shift) << TLFS_BLOCK_SHIFT));
		if (!err && fatal_signal_pending(current))
			err = -EINTR;
		cond_resched();
	}
	kfree(p);
	if (!dedup && (!err || err == -EINTR)) {
		int done = finish(dst);

		err = err ?: done;
	}
	return err;
}

static void lock_remap(struct inode *src, struct inode *dst)
{
	lock_two_nondirectories(src, dst);
	filemap_invalidate_lock_two(src->i_mapping, dst->i_mapping);
}

static void share_source(struct inode *src, struct inode *dst)
{
	if (src == dst)
		return;
	downgrade_write(&src->i_mapping->invalidate_lock);
	downgrade_write(&src->i_rwsem);
}

static void unlock_remap(struct inode *src, struct inode *dst)
{
	filemap_invalidate_unlock(dst->i_mapping);
	inode_unlock(dst);
	if (src == dst)
		return;
	filemap_invalidate_unlock_shared(src->i_mapping);
	inode_unlock_shared(src);
}

static bool sync_write(struct file *file)
{
	return (file->f_flags & O_DSYNC) || IS_SYNC(file_inode(file));
}

loff_t tlfs_remap_file_range(struct file *file_in, loff_t pos_in, struct file *file_out, loff_t pos_out, loff_t len,
			     unsigned int flags)
{
	struct inode *src = file_inode(file_in), *dst = file_inode(file_out);
	bool dedup = flags & REMAP_FILE_DEDUP;
	loff_t ret;

	if (flags & ~(REMAP_FILE_DEDUP | REMAP_FILE_ADVISORY))
		return -EINVAL;
	if (IS_ENCRYPTED(src) || IS_ENCRYPTED(dst) || IS_VERITY(dst))
		return -EOPNOTSUPP;
	lock_remap(src, dst);
	tlfs_seal_settle(dst);
	ret = tlfs_unline(src) ?: tlfs_unline(dst);
	if (!ret)
		ret = generic_remap_file_range_prep(file_in, pos_in, file_out, pos_out, &len, flags);
	share_source(src, dst);
	if (!ret && len)
		ret = remap(src, pos_in, dst, pos_out, len, dedup);
	unlock_remap(src, dst);
	if (!ret && len && (sync_write(file_in) || sync_write(file_out)))
		ret = vfs_fsync_range(file_out, pos_out, pos_out + len - 1, 0);
	return ret < 0 ? ret : len;
}
