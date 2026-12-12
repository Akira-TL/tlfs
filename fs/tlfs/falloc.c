// SPDX-License-Identifier: GPL-2.0
#include <linux/iomap.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include <linux/falloc.h>
#include <linux/fiemap.h>

#include <linux/quotaops.h>

#include "tlfs.h"

#define SUPPORTED (FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE | FALLOC_FL_ZERO_RANGE | \
		   FALLOC_FL_COLLAPSE_RANGE | FALLOC_FL_INSERT_RANGE)

static int count_holes(struct tlfs_op *op, struct inode *inode, u64 first, u64 end, u64 *holes)
{
	struct tlfs_ext x;
	u64 cur = first;
	int err;

	*holes = 0;
	while (cur < end) {
		err = tlfs_find_extent(op->br, op, inode->i_ino, cur, &x);
		if (err && err != -ENOENT)
			return err;
		if (err || x.first >= end) {
			*holes += end - cur;
			break;
		}
		if (x.first > cur)
			*holes += x.first - cur;
		cur = x.first + x.count;
	}
	return 0;
}

static int fill_hole(struct tlfs_op *op, struct inode *inode, u64 first, u64 end)
{
	while (first < end) {
		u64 start, got;
		int err = tlfs_reserve(op->fs, tlfs_data_goal(inode), end - first, &start, &got);

		if (err)
			return err;
		tlfs_data_placed(inode, start + got);
		tlfs_claim(op->fs, start, got);
		err = tlfs_put_extent(op, inode->i_ino, first, got, start, tlfs_stamp(inode, TLFS_EXTENT_UNWRITTEN));
		if (err)
			return err;
		dquot_alloc_space_nofail(inode, got << TLFS_BLOCK_SHIFT);
		first += got;
	}
	return 0;
}

static int allocate(struct inode *inode, u64 first, u64 end, bool retry)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	struct tlfs_ext x;
	struct tlfs_op op;
	u64 cur = first, holes;
	int err = tlfs_op_begin(TLFS_BR(inode), &op, TLFS_RSV_ITEMS(4));

	if (err)
		return err;
	err = count_holes(&op, inode, first, end, &holes);
	if (!err && holes && dquot_reserve_block(inode, holes)) {
		tlfs_op_end(&op, 0);
		return -EDQUOT;
	}
	if (!err && holes)
		dquot_release_reservation_block(inode, holes);
	if (!err && (s64)holes > tlfs_avail_blocks(fs) + (s64)op.rsv) {
		tlfs_op_end(&op, 0);
		if (retry && tlfs_avail_after_commit(fs, holes) >= (s64)holes)
			return allocate(inode, first, end, false);
		return -ENOSPC;
	}
	while (!err && cur < end) {
		err = tlfs_find_extent(op.br, &op, inode->i_ino, cur, &x);
		if (err && err != -ENOENT)
			break;
		op.changed = true;
		if (err || x.first >= end) {
			err = fill_hole(&op, inode, cur, end);
			break;
		}
		if (x.first > cur)
			err = fill_hole(&op, inode, cur, x.first);
		cur = x.first + x.count;
	}
	if (!err && op.changed)
		err = tlfs_op_write_inode(&op, inode, false);
	return tlfs_op_end(&op, err);
}

static int write_size(struct inode *inode, loff_t size, bool shrink)
{
	struct tlfs_op op;
	loff_t old;
	int err = shrink ? 0 : filemap_write_and_wait_range(inode->i_mapping, TLFS_I(inode)->disk_size, size - 1);

	if (!err)
		err = tlfs_op_begin(TLFS_BR(inode), &op, TLFS_RSV_ITEMS(1));
	if (err)
		return err;
	old = i_size_read(inode);
	i_size_write(inode, size);
	if (!shrink)
		pagecache_isize_extended(inode, old, size);
	TLFS_I(inode)->disk_size = size;
	inode_set_mtime_to_ts(inode, inode_set_ctime_current(inode));
	return tlfs_op_end(&op, tlfs_op_write_inode(&op, inode, false));
}

static int prealloc(struct inode *inode, loff_t offset, loff_t len, bool keep)
{
	loff_t end = offset + len;
	int err = 0;

	if (!keep && end > i_size_read(inode))
		err = tlfs_zero_eof(inode, i_size_read(inode), end);
	if (!err)
		err = allocate(inode, offset >> TLFS_BLOCK_SHIFT, DIV_ROUND_UP(end, TLFS_BLOCK_SIZE), true);
	if (!err && !keep && end > i_size_read(inode))
		err = write_size(inode, end, false);
	return err;
}

static int drop_blocks(struct inode *inode, u64 first, u64 end)
{
	struct tlfs_op op;
	int err;

	if (first >= end)
		return 0;
	err = tlfs_op_begin(TLFS_BR(inode), &op, TLFS_RSV_DELETE | 4);
	if (err)
		return err;
	op.changed = true;
	tlfs_unpend(inode, first, end);
	err = tlfs_set_range(&op, inode, first, end, 0, 0);
	inode_set_mtime_to_ts(inode, inode_set_ctime_current(inode));
	if (!err)
		err = tlfs_op_write_inode(&op, inode, false);
	return tlfs_op_end(&op, err);
}

static int punch(struct inode *inode, loff_t offset, loff_t len)
{
	loff_t end = offset + len, head = round_up(offset, TLFS_BLOCK_SIZE), tail = round_down(end, TLFS_BLOCK_SIZE);
	loff_t size = i_size_read(inode);
	int err = 0;

	if (head > end)
		head = end;
	if (offset < min(head, size))
		err = iomap_zero_range(inode, offset, min(head, size) - offset, NULL, &tlfs_iomap_ops, &tlfs_write_ops,
				       NULL);
	if (!err && tail >= head && tail < min(end, size))
		err = iomap_zero_range(inode, tail, min(end, size) - tail, NULL, &tlfs_iomap_ops, &tlfs_write_ops,
				       NULL);
	if (err || tail <= head)
		return err;
	err = filemap_write_and_wait_range(inode->i_mapping, head, tail - 1);
	if (err)
		return err;
	truncate_pagecache_range(inode, head, tail - 1);
	return drop_blocks(inode, head >> TLFS_BLOCK_SHIFT, tail >> TLFS_BLOCK_SHIFT);
}

static int zero(struct inode *inode, loff_t offset, loff_t len, bool keep)
{
	int err = punch(inode, offset, len);

	return err ? err : prealloc(inode, offset, len, keep);
}

static u64 moved_flags(struct inode *inode, u64 flags)
{
	return tlfs_kept(inode, flags) ? tlfs_stamp(inode, flags) : flags;
}

static int move_extent(struct tlfs_op *op, struct inode *inode, struct tlfs_ext *x, u64 first)
{
	u64 end = x->first + x->count;
	int err = tlfs_keep_old(op, inode, x, x->first, end);

	if (!err)
		err = tlfs_op_take(op, &x->key);
	if (!err)
		err = tlfs_put_moved(op, inode->i_ino, x, x->first, end, first, moved_flags(inode, x->flags));
	return err;
}

static int flush_from(struct inode *inode, loff_t offset)
{
	loff_t from = min_t(loff_t, offset, TLFS_I(inode)->disk_size);
	int err = filemap_write_and_wait_range(inode->i_mapping, from, LLONG_MAX);

	if (!err)
		truncate_pagecache(inode, offset);
	return err;
}

static int collapse(struct inode *inode, loff_t offset, loff_t len)
{
	u64 first = offset >> TLFS_BLOCK_SHIFT, n = len >> TLFS_BLOCK_SHIFT, cur = first + n;
	struct tlfs_ext x;
	struct tlfs_op op;
	int err;

	if ((offset | len) & (TLFS_BLOCK_SIZE - 1) || offset + len >= i_size_read(inode))
		return -EINVAL;
	err = flush_from(inode, offset);
	if (!err)
		err = drop_blocks(inode, first, first + n);
	if (!err)
		err = tlfs_op_begin(TLFS_BR(inode), &op, TLFS_RSV_DELETE | 8);
	if (err)
		return err;
	op.changed = true;
	while (!(err = tlfs_find_extent(op.br, &op, inode->i_ino, cur, &x))) {
		cur = x.first + x.count;
		err = move_extent(&op, inode, &x, x.first - n);
		if (err)
			break;
	}
	if (err == -ENOENT)
		err = 0;
	if (!err) {
		i_size_write(inode, i_size_read(inode) - len);
		TLFS_I(inode)->disk_size = i_size_read(inode);
		inode_set_mtime_to_ts(inode, inode_set_ctime_current(inode));
		err = tlfs_op_write_inode(&op, inode, false);
	}
	return tlfs_op_end(&op, err);
}

static int collect_from(struct tlfs_op *op, struct inode *inode, u64 first, struct tlfs_ext **out, size_t *count)
{
	struct tlfs_ext *list = NULL, x;
	size_t n = 0, cap = 0;
	u64 cur = first;
	int err;

	while (!(err = tlfs_find_extent(op->br, op, inode->i_ino, cur, &x))) {
		if (n == cap) {
			struct tlfs_ext *more = kvrealloc(list, (cap = cap ? cap * 2 : 64) * sizeof(*list), GFP_NOFS);

			if (!more) {
				err = -ENOMEM;
				break;
			}
			list = more;
		}
		list[n++] = x;
		cur = x.first + x.count;
	}
	if (err != -ENOENT) {
		kvfree(list);
		return err;
	}
	*out = list;
	*count = n;
	return 0;
}

static int split_at(struct tlfs_op *op, struct inode *inode, struct tlfs_ext *x, u64 at, u64 shift)
{
	u64 end = x->first + x->count;
	int err = tlfs_keep_old(op, inode, x, at, end);

	if (!err)
		err = tlfs_op_take(op, &x->key);
	if (!err && tlfs_packed(x))
		err = tlfs_ext_hold(op->fs, x, at, end, 1);
	if (!err)
		err = tlfs_put_piece(op, inode->i_ino, x, x->first, at);
	if (!err)
		err = tlfs_put_moved(op, inode->i_ino, x, at, end, at + shift, moved_flags(inode, x->flags));
	return err;
}

static int insert(struct inode *inode, loff_t offset, loff_t len)
{
	u64 first = offset >> TLFS_BLOCK_SHIFT, n = len >> TLFS_BLOCK_SHIFT;
	struct tlfs_ext *list = NULL;
	struct tlfs_op op;
	size_t count = 0, i;
	int err;

	if ((offset | len) & (TLFS_BLOCK_SIZE - 1) || offset >= i_size_read(inode))
		return -EINVAL;
	if (len > inode->i_sb->s_maxbytes - i_size_read(inode))
		return -EFBIG;
	err = flush_from(inode, offset);
	if (!err)
		err = tlfs_op_begin(TLFS_BR(inode), &op, TLFS_RSV_ITEMS(8));
	if (err)
		return err;
	op.changed = true;
	err = collect_from(&op, inode, first, &list, &count);
	for (i = count; !err && i > 0; i--) {
		struct tlfs_ext *x = &list[i - 1];

		if (x->first < first)
			err = split_at(&op, inode, x, first, n);
		else
			err = move_extent(&op, inode, x, x->first + n);
	}
	kvfree(list);
	if (!err) {
		loff_t old = i_size_read(inode);

		i_size_write(inode, old + len);
		TLFS_I(inode)->disk_size = old + len;
		pagecache_isize_extended(inode, old, old + len);
		inode_set_mtime_to_ts(inode, inode_set_ctime_current(inode));
		err = tlfs_op_write_inode(&op, inode, false);
	}
	return tlfs_op_end(&op, err);
}

long tlfs_fallocate(struct file *file, int mode, loff_t offset, loff_t len)
{
	struct inode *inode = file_inode(file);
	bool keep = mode & FALLOC_FL_KEEP_SIZE;
	long err;

	if (mode & ~SUPPORTED)
		return -EOPNOTSUPP;
	if (!S_ISREG(inode->i_mode))
		return -ENODEV;
	inode_lock(inode);
	tlfs_seal_settle(inode);
	inode_dio_wait(inode);
	err = file_modified(file);
	if (!err && !keep && offset + len > i_size_read(inode))
		err = inode_newsize_ok(inode, offset + len);
	if (!err)
		err = tlfs_unline(inode);
	if (err)
		goto out;
	filemap_invalidate_lock(inode->i_mapping);
	switch (mode & ~FALLOC_FL_KEEP_SIZE) {
	case 0:
		set_bit(TLFS_PREALLOCATED, &TLFS_I(inode)->state);
		err = prealloc(inode, offset, len, keep);
		break;
	case FALLOC_FL_PUNCH_HOLE:
		err = keep ? punch(inode, offset, len) : -EOPNOTSUPP;
		break;
	case FALLOC_FL_ZERO_RANGE:
		err = zero(inode, offset, len, keep);
		break;
	case FALLOC_FL_COLLAPSE_RANGE:
		err = collapse(inode, offset, len);
		break;
	case FALLOC_FL_INSERT_RANGE:
		err = insert(inode, offset, len);
		break;
	default:
		err = -EOPNOTSUPP;
	}
	if (!err)
		tlfs_mark_unsealed(inode);
	filemap_invalidate_unlock(inode->i_mapping);
out:
	inode_unlock(inode);
	return err;
}

loff_t tlfs_llseek(struct file *file, loff_t offset, int whence)
{
	struct inode *inode = file_inode(file);

	if (whence != SEEK_HOLE && whence != SEEK_DATA)
		return generic_file_llseek(file, offset, whence);
	inode_lock_shared(inode);
	offset = whence == SEEK_HOLE ? iomap_seek_hole(inode, offset, &tlfs_iomap_ops) :
				       iomap_seek_data(inode, offset, &tlfs_iomap_ops);
	inode_unlock_shared(inode);
	return offset < 0 ? offset : vfs_setpos(file, offset, inode->i_sb->s_maxbytes);
}

static int to_fiemap(struct fiemap_extent_info *fi, const struct iomap *m, u32 flags)
{
	if (m->type == IOMAP_HOLE)
		return 0;
	if (m->type == IOMAP_DELALLOC)
		flags |= FIEMAP_EXTENT_DELALLOC | FIEMAP_EXTENT_UNKNOWN;
	if (m->type == IOMAP_UNWRITTEN)
		flags |= FIEMAP_EXTENT_UNWRITTEN;
	if (m->type == IOMAP_INLINE)
		flags |= FIEMAP_EXTENT_DATA_INLINE;
	if (m->flags & IOMAP_F_SHARED)
		flags |= FIEMAP_EXTENT_SHARED;
	if (m->flags & IOMAP_F_PRIVATE)
		flags |= FIEMAP_EXTENT_ENCODED;
	return fiemap_fill_next_extent(fi, m->offset, m->addr != IOMAP_NULL_ADDR ? m->addr : 0, m->length, flags);
}

int tlfs_fiemap(struct inode *inode, struct fiemap_extent_info *fi, u64 start, u64 len)
{
	struct iomap prev = { .type = IOMAP_HOLE };
	int ret = fiemap_prep(inode, fi, start, &len, 0);
	u64 pos = start, end = start + len;

	if (ret)
		return ret;
	inode_lock_shared(inode);
	while (!ret && pos < end) {
		struct iomap m = { 0 }, src = { 0 };

		ret = tlfs_iomap_ops.iomap_begin(inode, pos, end - pos, IOMAP_REPORT, &m, &src);
		if (ret)
			break;
		if (m.type != IOMAP_HOLE) {
			ret = to_fiemap(fi, &prev, 0);
			prev = m;
		}
		tlfs_iomap_ops.iomap_end(inode, pos, end - pos, 0, IOMAP_REPORT, &m);
		pos = m.offset + m.length;
	}
	if (ret >= 0)
		ret = to_fiemap(fi, &prev, FIEMAP_EXTENT_LAST);
	inode_unlock_shared(inode);
	return min(ret, 0);
}
