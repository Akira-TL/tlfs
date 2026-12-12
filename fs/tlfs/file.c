// SPDX-License-Identifier: GPL-2.0
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/blk-crypto.h>
#include <linux/fsverity.h>
#include <linux/iomap.h>
#include <linux/mm.h>
#include <linux/pagemap.h>
#include <linux/uio.h>
#include <linux/writeback.h>

#include <linux/quotaops.h>

#include "tlfs.h"
#include "trace.h"

int tlfs_ext_decode(const struct tlfs_key *key, const void *data, u16 size, struct tlfs_ext *x)
{
	const struct tlfs_zextent *z = data;
	bool packed = size == sizeof(*z);

	if (tlfs_extent_problem(key, data, size))
		return -EUCLEAN;
	x->key = *key;
	x->count = le64_to_cpu(z->ext.blocks);
	x->bytenr = le64_to_cpu(z->ext.bytenr);
	x->flags = le64_to_cpu(z->ext.flags);
	x->disk = packed ? le16_to_cpu(z->disk_blocks) : 0;
	x->ram = packed ? le16_to_cpu(z->ram_blocks) : 0;
	x->skip = packed ? le16_to_cpu(z->skip) : 0;
	x->algo = packed ? z->algo : 0;
	x->first = key->offset + 1 - x->count;
	return 0;
}

u16 tlfs_ext_encode(const struct tlfs_ext *x, struct tlfs_zextent *z)
{
	z->ext = (struct tlfs_extent){ cpu_to_le64(x->bytenr), cpu_to_le64(x->count), cpu_to_le64(x->flags) };
	if (!tlfs_packed(x))
		return sizeof(z->ext);
	z->disk_blocks = cpu_to_le16(x->disk);
	z->ram_blocks = cpu_to_le16(x->ram);
	z->skip = cpu_to_le16(x->skip);
	z->algo = x->algo;
	z->reserved = 0;
	return sizeof(*z);
}

void tlfs_ext_span(const struct tlfs_ext *x, u64 lo, u64 hi, u64 *bnr, u64 *n)
{
	*bnr = tlfs_packed(x) ? x->bytenr : x->bytenr + lo - x->first;
	*n = tlfs_packed(x) ? x->disk : hi - lo;
}

int tlfs_ext_hold(struct tlfs_fs *fs, const struct tlfs_ext *x, u64 lo, u64 hi, int delta)
{
	u64 bnr, n;

	tlfs_ext_span(x, lo, hi, &bnr, &n);
	return delta ? tlfs_ref_range(fs, bnr, n, delta) : 0;
}

int tlfs_ext_cut(struct tlfs_fs *fs, const struct tlfs_ext *x, u64 lo, u64 hi)
{
	int pieces = (x->first < lo) + (x->first + x->count > hi);

	return tlfs_ext_hold(fs, x, lo, hi, tlfs_packed(x) ? pieces - 1 : -1);
}

int tlfs_put_moved(struct tlfs_op *op, u64 ino, const struct tlfs_ext *x, u64 lo, u64 hi, u64 at, u64 flags)
{
	struct tlfs_ext p = *x;
	struct tlfs_zextent z;
	struct tlfs_key key = { ino, TLFS_EXTENT_KEY, at + hi - lo - 1 };

	if (!tlfs_packed(x))
		return tlfs_put_extent(op, ino, at, hi - lo, x->bytenr + lo - x->first, flags);
	p.skip += lo - x->first;
	p.count = hi - lo;
	p.flags = flags;
	return tlfs_op_put(op, &key, &z, tlfs_ext_encode(&p, &z), false);
}

int tlfs_put_piece(struct tlfs_op *op, u64 ino, const struct tlfs_ext *x, u64 lo, u64 hi)
{
	return tlfs_put_moved(op, ino, x, lo, hi, lo, x->flags);
}

int tlfs_find_extent(struct tlfs_branch *br, struct tlfs_op *op, u64 ino, u64 block, struct tlfs_ext *x)
{
	struct tlfs_key after = { ino, TLFS_EXTENT_KEY, block - 1 }, key;
	struct tlfs_zextent ext;
	u16 size;
	int err;

	if (tlfs_bare(br, ino, TLFS_LACKS_EXTENTS))
		return -ENOENT;
	if (!block)
		after = (struct tlfs_key){ ino, TLFS_EXTENT_KEY - 1, ~0ULL };
	if (op)
		err = tlfs_op_next(op, &after, &key, &ext, sizeof(ext), &size);
	else
		err = tlfs_tree_next_at(&tlfs_node_ops, br->fs, &br->tree.root, &after, &key, &ext, sizeof(ext), &size);
	if (err && err != -EOVERFLOW)
		return err;
	if (key.objectid != ino || key.type != TLFS_EXTENT_KEY)
		return -ENOENT;
	return err ? -EUCLEAN : tlfs_ext_decode(&key, &ext, size, x);
}

static int absorb(struct tlfs_op *op, struct tlfs_ext *x)
{
	return tlfs_op_take(op, &x->key);
}

int tlfs_put_extent(struct tlfs_op *op, u64 ino, u64 first, u64 count, u64 bytenr, u64 flags)
{
	struct tlfs_key key;
	struct tlfs_extent ext;
	struct tlfs_ext x;
	int err = first ? tlfs_find_extent(op->br, op, ino, first - 1, &x) : -ENOENT;

	if (!err && x.first + x.count == first && x.bytenr + x.count == bytenr && x.flags == flags) {
		err = absorb(op, &x);
		if (err)
			return err;
		first = x.first;
		bytenr = x.bytenr;
		count += x.count;
	} else if (err && err != -ENOENT) {
		return err;
	}
	err = tlfs_find_extent(op->br, op, ino, first + count, &x);
	if (!err && x.first == first + count && x.bytenr == bytenr + count && x.flags == flags) {
		err = absorb(op, &x);
		if (err)
			return err;
		count += x.count;
	} else if (err && err != -ENOENT) {
		return err;
	}
	key = (struct tlfs_key){ ino, TLFS_EXTENT_KEY, first + count - 1 };
	ext = (struct tlfs_extent){ cpu_to_le64(bytenr), cpu_to_le64(count), cpu_to_le64(flags) };
	return tlfs_op_put(op, &key, &ext, sizeof(ext), false);
}

int tlfs_set_ext(struct tlfs_op *op, struct inode *inode, u64 first, u64 end, const struct tlfs_ext *nx)
{
	struct tlfs_fs *fs = op->fs;
	u64 dropped = 0;
	struct tlfs_ext x;
	int err = first ? 0 : tlfs_op_clear_inline(op, inode);

	if (err)
		return err;
	atomic64_inc(&TLFS_I(inode)->map_seq);
	for (;;) {
		u64 lo, hi;

		err = tlfs_find_extent(op->br, op, inode->i_ino, first, &x);
		if (err == -ENOENT)
			break;
		if (err)
			return err;
		if (x.first >= end)
			break;
		lo = max(x.first, first);
		hi = min(x.first + x.count, end);
		err = tlfs_keep_old(op, inode, &x, lo, hi);
		if (!err)
			err = tlfs_op_take(op, &x.key);
		if (!err)
			err = tlfs_ext_cut(fs, &x, lo, hi);
		if (!err && x.first < first)
			err = tlfs_put_piece(op, inode->i_ino, &x, x.first, first);
		if (!err && x.first + x.count > end)
			err = tlfs_put_piece(op, inode->i_ino, &x, end, x.first + x.count);
		if (err)
			return err;
		dropped += hi - lo;
	}
	if (nx) {
		err = tlfs_put_piece(op, inode->i_ino, nx, first, end);
		if (err)
			return err;
		dquot_alloc_space_nofail(inode, (end - first) << TLFS_BLOCK_SHIFT);
	}
	dquot_free_space_nodirty(inode, dropped << TLFS_BLOCK_SHIFT);
	return 0;
}

int tlfs_set_range(struct tlfs_op *op, struct inode *inode, u64 first, u64 end, u64 bytenr, u64 flags)
{
	struct tlfs_ext nx = { .first = first, .count = end - first, .bytenr = bytenr, .flags = flags };

	return tlfs_set_ext(op, inode, first, end, bytenr ? &nx : NULL);
}

#define PEND_HOLE 1UL
#define PEND_CHARGED 2UL

static int pend_mark(struct xarray *xa, unsigned long index, unsigned long set, unsigned long clear,
		     unsigned long *was)
{
	void *old = xa_load(xa, index);

	for (;;) {
		unsigned long v = old ? xa_to_value(old) : 0, nv = (v | set) & ~clear;
		void *cur;

		*was = v;
		if (nv == v)
			return 0;
		cur = xa_cmpxchg(xa, index, old, nv ? xa_mk_value(nv) : NULL, GFP_NOFS);
		if (xa_is_err(cur))
			return xa_err(cur);
		if (cur == old)
			return 0;
		old = cur;
	}
}

static void lose_hole(struct inode *inode)
{
	atomic_long_dec(&TLFS_I(inode)->npending);
	dquot_release_reservation_block(inode, 1);
}

static int pend(struct inode *inode, u64 first, u64 end)
{
	struct tlfs_inode *ti = TLFS_I(inode);

	for (; first < end; first++) {
		unsigned long was;
		void *entry = xa_load(&ti->pending, first);
		int err;

		if (entry && (xa_to_value(entry) & PEND_HOLE))
			continue;
		err = dquot_reserve_block(inode, 1);
		if (err)
			return err;
		if (pend_mark(&ti->pending, first, PEND_HOLE, 0, &was) || (was & PEND_HOLE)) {
			dquot_release_reservation_block(inode, 1);
			continue;
		}
		atomic_long_inc(&ti->npending);
	}
	return 0;
}

static int charge(struct inode *inode, u64 first, u64 end)
{
	struct tlfs_inode *ti = TLFS_I(inode);
	u64 fresh = 0;
	int err = 0;

	for (; !err && first < end; first++) {
		unsigned long was;

		err = pend_mark(&ti->pending, first, PEND_CHARGED, 0, &was);
		if (!err && !(was & PEND_CHARGED))
			fresh++;
	}
	if (fresh)
		tlfs_charge(TLFS_FS(inode->i_sb), fresh);
	return err;
}

static u64 take_charge(struct inode *inode, u64 first, u64 end)
{
	struct tlfs_inode *ti = TLFS_I(inode);
	unsigned long index, was;
	u64 n = 0;
	void *entry;

	if (end <= first)
		return 0;
	xa_for_each_range(&ti->pending, index, entry, first, min_t(u64, end - 1, ULONG_MAX))
		if ((xa_to_value(entry) & PEND_CHARGED) && !pend_mark(&ti->pending, index, 0, PEND_CHARGED, &was) &&
		    (was & PEND_CHARGED))
			n++;
	return n ? tlfs_uncharge(TLFS_FS(inode->i_sb), n) : 0;
}

static void unpend_holes(struct inode *inode, u64 first, u64 end)
{
	struct tlfs_inode *ti = TLFS_I(inode);
	unsigned long index, was;
	void *entry;

	if (end <= first)
		return;
	xa_for_each_range(&ti->pending, index, entry, first, min_t(u64, end - 1, ULONG_MAX))
		if ((xa_to_value(entry) & PEND_HOLE) && !pend_mark(&ti->pending, index, 0, PEND_HOLE, &was) &&
		    (was & PEND_HOLE))
			lose_hole(inode);
}

void tlfs_unpend(struct inode *inode, u64 first, u64 end)
{
	struct tlfs_inode *ti = TLFS_I(inode);
	unsigned long index;
	u64 charged = 0;
	void *entry;

	if (end <= first)
		return;
	xa_for_each_range(&ti->pending, index, entry, first, min_t(u64, end - 1, ULONG_MAX)) {
		void *old = xa_erase(&ti->pending, index);
		unsigned long v = old ? xa_to_value(old) : 0;

		if (v & PEND_HOLE)
			lose_hole(inode);
		if (v & PEND_CHARGED)
			charged++;
	}
	if (charged)
		tlfs_space_unreserve(TLFS_FS(inode->i_sb), tlfs_uncharge(TLFS_FS(inode->i_sb), charged));
}

static void extend(struct inode *inode, struct tlfs_ext *x, u64 end)
{
	struct tlfs_ext y;

	while (!tlfs_packed(x) && x->first + x->count < end && !tlfs_file_extent(inode, x->first + x->count, &y) &&
	       !tlfs_packed(&y) && y.first == x->first + x->count && y.bytenr == x->bytenr + x->count &&
	       !((y.flags ^ x->flags) & TLFS_EXTENT_UNWRITTEN))
		x->count += y.count;
}

static bool prealloc_in_place(struct inode *inode, const struct tlfs_ext *x, u64 block, u64 *end)
{
	*end = min3(*end, block + TLFS_WRITE_CHUNK, x->first + x->count);
	return (x->flags & TLFS_EXTENT_UNWRITTEN) &&
	       tlfs_sole_owner(TLFS_FS(inode->i_sb), x->bytenr + block - x->first, *end - block);
}

static bool flush_own(struct inode *inode, unsigned int flags)
{
	if ((flags & IOMAP_FAULT) || !mapping_tagged(inode->i_mapping, PAGECACHE_TAG_DIRTY))
		return false;
	filemap_write_and_wait(inode->i_mapping);
	return true;
}

static s64 data_room(struct inode *inode, unsigned int flags)
{
	s64 avail = tlfs_avail_after_commit(TLFS_FS(inode->i_sb), 1);

	if (avail <= 0 && flush_own(inode, flags))
		avail = tlfs_avail_after_commit(TLFS_FS(inode->i_sb), 1);
	return avail;
}

static bool no_room(struct inode *inode, unsigned int flags, u64 blocks)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);

	return tlfs_charge_room(fs, blocks) && (!flush_own(inode, flags) || tlfs_charge_room(fs, blocks));
}

static int map_inline(struct inode *inode, struct iomap *iomap)
{
	void *buf = kzalloc(PAGE_SIZE, GFP_NOFS);
	int len;

	if (!buf)
		return -ENOMEM;
	iomap->validity_cookie = atomic64_read(&TLFS_I(inode)->map_seq);
	len = tlfs_inline_load(TLFS_BR(inode), NULL, inode->i_ino, buf, NULL);
	if (len < 0) {
		kfree(buf);
		return len == -ENOENT && !READ_ONCE(TLFS_I(inode)->inlined) ? -EAGAIN : len;
	}
	iomap->type = IOMAP_INLINE;
	iomap->addr = IOMAP_NULL_ADDR;
	iomap->bdev = inode->i_sb->s_bdev;
	iomap->offset = 0;
	iomap->length = TLFS_BLOCK_SIZE;
	iomap->flags = 0;
	iomap->inline_data = buf;
	return 0;
}

static int map_range(struct inode *inode, loff_t pos, loff_t length, unsigned int flags, struct iomap *iomap,
		     struct iomap *srcmap)
{
	u64 block = pos >> TLFS_BLOCK_SHIFT, end = (pos + length + TLFS_BLOCK_SIZE - 1) >> TLFS_BLOCK_SHIFT;
	bool write = flags & (IOMAP_WRITE | IOMAP_ZERO);
	struct iomap *map = write ? srcmap : iomap;
	u64 seq = atomic64_read(&TLFS_I(inode)->map_seq);
	struct tlfs_ext x;
	int err;

	if (!write && !block && READ_ONCE(TLFS_I(inode)->inlined)) {
		err = map_inline(inode, iomap);
		if (err != -EAGAIN)
			return err;
	}
	err = tlfs_file_extent(inode, block, &x);
	if (err && err != -ENOENT)
		return err;
	if ((flags & IOMAP_WRITE) && !(!err && x.first <= block && prealloc_in_place(inode, &x, block, &end))) {
		s64 avail = data_room(inode, flags);

		if (avail <= 0)
			return -ENOSPC;
		end = min3(end, block + TLFS_WRITE_CHUNK, block + (u64)avail);
	}
	if ((flags & IOMAP_WRITE) && no_room(inode, flags, end - block))
		return -ENOSPC;
	map->bdev = inode->i_sb->s_bdev;
	map->offset = (loff_t)block << TLFS_BLOCK_SHIFT;
	map->flags = 0;
	map->validity_cookie = seq;
	if (!err && x.first <= block && tlfs_packed(&x)) {
		if (flags & IOMAP_DIRECT)
			return -ENOTBLK;
		map->type = IOMAP_MAPPED;
		map->flags = IOMAP_F_PRIVATE;
		map->addr = x.bytenr << TLFS_BLOCK_SHIFT;
		end = min(end, x.first + x.count);
	} else if (!err && x.first <= block) {
		extend(inode, &x, end);
		map->type = (x.flags & TLFS_EXTENT_UNWRITTEN) ? IOMAP_UNWRITTEN : IOMAP_MAPPED;
		map->addr = (x.bytenr + block - x.first) << TLFS_BLOCK_SHIFT;
		end = min(end, x.first + x.count);
	} else {
		map->type = IOMAP_HOLE;
		map->addr = IOMAP_NULL_ADDR;
		if (!err)
			end = min(end, x.first);
	}
	map->length = (end - block) << TLFS_BLOCK_SHIFT;
	if ((flags & (IOMAP_REPORT | IOMAP_UNSHARE)) && map->type == IOMAP_MAPPED && !(map->flags & IOMAP_F_PRIVATE)) {
		bool shared;

		map->length = tlfs_shared_run(TLFS_FS(inode->i_sb), map->addr >> TLFS_BLOCK_SHIFT, end - block,
					      &shared) << TLFS_BLOCK_SHIFT;
		if (shared)
			map->flags |= IOMAP_F_SHARED;
	}
	if ((flags & IOMAP_WRITE) && map->type == IOMAP_HOLE) {
		err = pend(inode, block, end);
		if (err)
			return err;
	}
	if (write) {
		*iomap = *srcmap;
		iomap->type = IOMAP_DELALLOC;
		iomap->addr = IOMAP_NULL_ADDR;
	}
	return 0;
}

static int tlfs_iomap_begin(struct inode *inode, loff_t pos, loff_t length, unsigned int flags,
			    struct iomap *iomap, struct iomap *srcmap)
{
	bool direct_write = (flags & (IOMAP_DIRECT | IOMAP_WRITE)) == (IOMAP_DIRECT | IOMAP_WRITE);
	int err;

	if (direct_write)
		down_read(&TLFS_I(inode)->zero_sem);
	err = map_range(inode, pos, length, flags, iomap, srcmap);
	if (direct_write)
		up_read(&TLFS_I(inode)->zero_sem);
	return err;
}

static int tlfs_iomap_end(struct inode *inode, loff_t pos, loff_t length, ssize_t written, unsigned int flags,
			  struct iomap *iomap)
{
	if (iomap->type == IOMAP_INLINE)
		kfree(iomap->inline_data);
	return 0;
}

const struct iomap_ops tlfs_iomap_ops = {
	.iomap_begin = tlfs_iomap_begin,
	.iomap_end = tlfs_iomap_end,
};

#define TLFS_ENDIO_BATCH 64

static bool in_place(struct iomap_ioend *ioend)
{
	return ioend->io_flags & IOMAP_IOEND_SHARED;
}

static void release_ioend(struct tlfs_fs *fs, struct iomap_ioend *ioend)
{
	unpend_holes(ioend->io_inode, ioend->io_offset >> TLFS_BLOCK_SHIFT,
		    DIV_ROUND_UP(ioend->io_offset + ioend->io_size, TLFS_BLOCK_SIZE));
	if (!in_place(ioend))
		tlfs_unreserve(fs, ioend->io_sector >> (TLFS_BLOCK_SHIFT - SECTOR_SHIFT),
			       DIV_ROUND_UP(ioend->io_size, TLFS_BLOCK_SIZE));
}

static bool block_idle(struct inode *inode, u64 block)
{
	struct folio *folio = filemap_get_folio(inode->i_mapping, (block << TLFS_BLOCK_SHIFT) >> PAGE_SHIFT);
	bool idle = IS_ERR(folio);

	if (!idle) {
		idle = !folio_test_locked(folio) && !folio_test_dirty(folio) && !folio_test_writeback(folio);
		folio_put(folio);
	}
	return idle;
}

static unsigned long zero_ahead(struct iomap_ioend *ioend)
{
	struct inode *inode = ioend->io_inode;
	struct tlfs_inode *ti = TLFS_I(inode);
	u64 from = DIV_ROUND_UP(ioend->io_offset + ioend->io_size, TLFS_BLOCK_SIZE), end = from, b;
	u64 eof = DIV_ROUND_UP(i_size_read(inode), TLFS_BLOCK_SIZE);
	unsigned int ahead = READ_ONCE(TLFS_FS(inode->i_sb)->zeroout_blocks);
	struct tlfs_ext x = { 0 };

	if (from >= eof || !ahead || !tlfs_in_place(inode) || ti->versions)
		return 0;
	down_write(&ti->zero_sem);
	if (!atomic_read(&inode->i_dio_count) && !tlfs_file_extent(inode, from, &x) && x.first <= from &&
	    (x.flags & TLFS_EXTENT_UNWRITTEN) && !tlfs_packed(&x))
		end = min3(x.first + x.count, from + ahead, eof);
	for (b = from; b < end && block_idle(inode, b); b++)
		;
	if (b > from && (!tlfs_sole_owner(TLFS_FS(inode->i_sb), x.bytenr + from - x.first, b - from) ||
			 blkdev_issue_zeroout(inode->i_sb->s_bdev,
					      (x.bytenr + from - x.first) << (TLFS_BLOCK_SHIFT - SECTOR_SHIFT),
					      (b - from) << (TLFS_BLOCK_SHIFT - SECTOR_SHIFT), GFP_NOFS,
					      BLKDEV_ZERO_NOUNMAP)))
		b = from;
	up_write(&ti->zero_sem);
	return b - from;
}

static int mark_written(struct tlfs_op *op, struct inode *inode, u64 first, u64 end)
{
	atomic64_inc(&TLFS_I(inode)->map_seq);
	while (first < end) {
		struct tlfs_ext x;
		u64 hi, tail;
		int err = tlfs_find_extent(op->br, op, inode->i_ino, first, &x);

		if (err == -ENOENT || (!err && x.first >= end))
			return 0;
		if (err)
			return err;
		first = max(first, x.first);
		hi = min(x.first + x.count, end);
		if (!(x.flags & TLFS_EXTENT_UNWRITTEN)) {
			first = hi;
			continue;
		}
		tail = x.first + x.count - hi;
		err = tlfs_op_take(op, &x.key);
		if (!err && x.first < first)
			err = tlfs_put_extent(op, inode->i_ino, x.first, first - x.first, x.bytenr, x.flags);
		if (!err)
			err = tlfs_put_extent(op, inode->i_ino, first, hi - first, x.bytenr + first - x.first,
					      tlfs_stamp(inode, x.flags & ~(u64)TLFS_EXTENT_UNWRITTEN));
		if (!err && tail)
			err = tlfs_put_extent(op, inode->i_ino, hi, tail, x.bytenr + hi - x.first, x.flags);
		if (err)
			return err;
		first = hi;
	}
	return 0;
}

static int apply_ioend(struct tlfs_op *op, struct iomap_ioend *ioend)
{
	struct inode *inode = ioend->io_inode;
	u64 bytenr = ioend->io_sector >> (TLFS_BLOCK_SHIFT - SECTOR_SHIFT);
	u64 first = ioend->io_offset >> TLFS_BLOCK_SHIFT;
	u64 count = DIV_ROUND_UP(ioend->io_size, TLFS_BLOCK_SIZE);
	u64 keep = DIV_ROUND_UP(i_size_read(inode), TLFS_BLOCK_SIZE), written;
	int err = 0;

	unpend_holes(inode, first, first + count);
	op->changed = true;
	if (!in_place(ioend) && first + count > keep) {
		u64 cut = first >= keep ? count : first + count - keep;

		tlfs_unreserve(op->fs, bytenr + count - cut, cut);
		count -= cut;
	}
	if (count)
		tlfs_csum_written(op->fs, &ioend->io_bio, bytenr, count, !tlfs_op_in_place(op, inode));
	written = count;
	if (!in_place(ioend) && count) {
		tlfs_claim(op->fs, bytenr, count);
		if (tlfs_defrag_owns(inode, first, bytenr))
			err = tlfs_op_relocate(op, inode, first, first + count, bytenr);
		else
			err = tlfs_set_range(op, inode, first, first + count, bytenr, tlfs_stamp(inode, 0));
	} else if (count) {
		unsigned long zeroed = (unsigned long)ioend->io_private;

		if (zeroed)
			tlfs_csum_written(op->fs, &ioend->io_bio, bytenr + count, zeroed, false);
		written += zeroed;
		err = mark_written(op, inode, first, first + written);
	}
	atomic64_inc(&TLFS_I(inode)->map_seq);
	if (count)
		TLFS_I(inode)->disk_size = max_t(u64, TLFS_I(inode)->disk_size,
						  min_t(u64, i_size_read(inode), (first + written) << TLFS_BLOCK_SHIFT));
	return err ? err : tlfs_op_write_inode(op, inode, false);
}

static void finish_batch(struct tlfs_branch *br, struct list_head *batch)
{
	struct tlfs_fs *fs = br->fs;
	struct iomap_ioend *ioend, *next;
	struct tlfs_op op;
	u64 carried = 0;
	int start_err, err;

	list_for_each_entry(ioend, batch, io_list) {
		carried += (unsigned long)ioend->io_private;
		ioend->io_private = (void *)(!ioend->io_error && in_place(ioend) ? zero_ahead(ioend) : 0UL);
	}
	start_err = tlfs_op_begin_shared(br, &op, TLFS_RSV_FORCE | 1, NULL, NULL);
	if (start_err)
		tlfs_space_unreserve(fs, carried);
	else
		op.rsv += carried;
	err = start_err;
	list_for_each_entry(ioend, batch, io_list) {
		if (!ioend->io_error && !err) {
			tlfs_op_hold(&op, ioend->io_inode, NULL);
			err = apply_ioend(&op, ioend);
			tlfs_op_unhold(&op);
			tlfs_op_yield(&op);
			ioend->io_error = err;
		} else {
			release_ioend(fs, ioend);
		}
		if (err && !ioend->io_error)
			ioend->io_error = err;
	}
	if (!start_err)
		err = tlfs_op_end(&op, err);
	list_for_each_entry_safe(ioend, next, batch, io_list) {
		list_del_init(&ioend->io_list);
		iomap_finish_ioends(ioend, ioend->io_error ?: err);
	}
}

static void tlfs_endio_work(struct work_struct *work)
{
	struct tlfs_fs *fs = container_of(work, struct tlfs_fs, endio_work);
	LIST_HEAD(list);
	u64 start;

	spin_lock_irq(&fs->endio_lock);
	list_splice_init(&fs->endio_list, &list);
	spin_unlock_irq(&fs->endio_lock);
	while (!list_empty(&list)) {
		struct tlfs_branch *br = TLFS_BR(list_first_entry(&list, struct iomap_ioend, io_list)->io_inode);
		LIST_HEAD(batch);
		unsigned int n = 0, count;

		while (!list_empty(&list) && n++ < TLFS_ENDIO_BATCH &&
		       TLFS_BR(list_first_entry(&list, struct iomap_ioend, io_list)->io_inode) == br)
			list_move_tail(list.next, &batch);
		count = list_count_nodes(&batch);
		start = TLFS_TRACE_START(tlfs_endio_batch);
		finish_batch(br, &batch);
		trace_tlfs_endio_batch(fs->sb->s_dev, br->id, count, start);
	}
}

static void tlfs_end_bio(struct bio *bio)
{
	struct iomap_ioend *ioend = iomap_ioend_from_bio(bio);
	struct tlfs_fs *fs = TLFS_FS(ioend->io_inode->i_sb);
	unsigned long flags;

	ioend->io_error = blk_status_to_errno(bio->bi_status);
	spin_lock_irqsave(&fs->endio_lock, flags);
	list_add_tail(&ioend->io_list, &fs->endio_list);
	spin_unlock_irqrestore(&fs->endio_lock, flags);
	queue_work(fs->endio_wq, &fs->endio_work);
}

int tlfs_endio_init(struct tlfs_fs *fs)
{
	spin_lock_init(&fs->endio_lock);
	INIT_LIST_HEAD(&fs->endio_list);
	INIT_WORK(&fs->endio_work, tlfs_endio_work);
	fs->endio_wq = alloc_workqueue("tlfs-endio", WQ_MEM_RECLAIM | WQ_UNBOUND, 0);
	return fs->endio_wq ? 0 : -ENOMEM;
}

void tlfs_endio_exit(struct tlfs_fs *fs)
{
	if (fs->endio_wq)
		destroy_workqueue(fs->endio_wq);
}

static bool map_in_place_locked(struct inode *inode, u64 pos, struct iomap *map)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	u64 block = pos >> TLFS_BLOCK_SHIFT, n;
	struct tlfs_ext x;

	if (tlfs_file_extent(inode, block, &x) || x.first > block || tlfs_packed(&x))
		return false;
	n = min_t(u64, x.first + x.count - block, TLFS_WRITE_CHUNK);
	if (!(x.flags & TLFS_EXTENT_UNWRITTEN) &&
	    (!tlfs_in_place(inode) || tlfs_kept(inode, x.flags)))
		return false;
	if (!tlfs_sole_owner(fs, x.bytenr + block - x.first, n) ||
	    !(x.flags & TLFS_EXTENT_UNWRITTEN || tlfs_csum_absent(fs, x.bytenr + block - x.first, n)))
		return false;
	map->type = IOMAP_MAPPED;
	map->flags = IOMAP_F_SHARED;
	map->bdev = inode->i_sb->s_bdev;
	map->offset = block << TLFS_BLOCK_SHIFT;
	map->addr = (x.bytenr + block - x.first) << TLFS_BLOCK_SHIFT;
	map->length = n << TLFS_BLOCK_SHIFT;
	return true;
}

static bool map_in_place(struct inode *inode, u64 pos, struct iomap *map)
{
	bool mapped;

	down_read(&TLFS_I(inode)->zero_sem);
	mapped = map_in_place_locked(inode, pos, map);
	up_read(&TLFS_I(inode)->zero_sem);
	return mapped;
}

static bool gone(struct inode *inode)
{
	return READ_ONCE(TLFS_FS(inode->i_sb)->shutdown);
}

static bool broken(struct inode *inode)
{
	return gone(inode) || READ_ONCE(TLFS_FS(inode->i_sb)->error);
}

static ssize_t tlfs_writeback_range(struct iomap_writepage_ctx *wpc, struct folio *folio, u64 pos,
				    unsigned int len, u64 end_pos)
{
	struct iomap *map = &wpc->iomap;
	struct inode *inode = wpc->inode;
	u64 start, got;
	ssize_t added;
	int err;

	if (broken(inode))
		return -EIO;
	if (tlfs_may_inline(inode, pos, end_pos)) {
		err = tlfs_writeback_inline(inode, folio, end_pos);
		map->type = IOMAP_HOLE;
		if (err)
			return err;
		return len;
	}
	if ((map->type != IOMAP_MAPPED || pos < map->offset || pos >= map->offset + map->length) &&
	    !map_in_place(inode, pos, map) && !tlfs_defrag_map(inode, pos, map)) {
		err = tlfs_reserve(TLFS_FS(inode->i_sb), tlfs_data_goal(inode), DIV_ROUND_UP(len, TLFS_BLOCK_SIZE),
				   &start, &got);
		if (err)
			return err;
		tlfs_data_placed(inode, start + got);
		map->type = IOMAP_MAPPED;
		map->flags = 0;
		map->bdev = inode->i_sb->s_bdev;
		map->offset = pos;
		map->addr = start << TLFS_BLOCK_SHIFT;
		map->length = got << TLFS_BLOCK_SHIFT;
	}
	added = iomap_add_to_ioend(wpc, folio, pos, end_pos, len);
	if (added > 0) {
		struct iomap_ioend *ioend = wpc->wb_ctx;
		u64 held = take_charge(inode, pos >> TLFS_BLOCK_SHIFT, DIV_ROUND_UP(pos + len, TLFS_BLOCK_SIZE));

		ioend->io_private = (void *)((unsigned long)ioend->io_private + held);
	}
	return added;
}

static int tlfs_writeback_submit(struct iomap_writepage_ctx *wpc, int error)
{
	struct iomap_ioend *ioend = wpc->wb_ctx;

	ioend->io_bio.bi_end_io = tlfs_end_bio;
	if (!IS_ENCRYPTED(wpc->inode))
		return iomap_ioend_writeback_submit(wpc, error);
	if (error) {
		ioend->io_bio.bi_status = errno_to_blk_status(error);
		bio_endio(&ioend->io_bio);
		return error;
	}
	fscrypt_set_bio_crypt_ctx(&ioend->io_bio, wpc->inode, ioend->io_offset, GFP_NOFS);
	blk_crypto_submit_bio(&ioend->io_bio);
	return 0;
}

static const struct iomap_writeback_ops tlfs_writeback_ops = {
	.writeback_range = tlfs_writeback_range,
	.writeback_submit = tlfs_writeback_submit,
};

static int tlfs_writepages(struct address_space *mapping, struct writeback_control *wbc)
{
	struct iomap_writepage_ctx wpc = {
		.inode = mapping->host,
		.wbc = wbc,
		.ops = &tlfs_writeback_ops,
	};

	if (tlfs_packing(mapping->host))
		return tlfs_pack_writepages(mapping, wbc);
	return iomap_writepages(&wpc);
}

#if TLFS_NEW_IO
struct read_bio {
	struct work_struct work;
	u64 bnr;
	u64 *sums;
	unsigned int blocks;
	int fetch_err;
	atomic_t pending;
	struct bio bio;
};

#define VERIFY_ASYNC 16

static struct bio_set read_bioset;

static void finish_read(struct bio *bio)
{
	struct read_bio *rb = container_of(bio, struct read_bio, bio);
	struct inode *inode = bio_first_folio_all(bio)->mapping->host;
	u64 bnr = rb->bnr;
	struct folio_iter fi;
	int err;

	if (!bio->bi_status && IS_VERITY(inode))
		fsverity_verify_bio(fsverity_get_info(inode), bio);
	err = blk_status_to_errno(bio->bi_status) ?: rb->fetch_err;
	bio_for_each_folio_all(fi, bio) {
		int bad = err ?: tlfs_csum_check(TLFS_FS(inode->i_sb), rb->sums, fi.folio, fi.offset, fi.length, bnr,
						 bnr - rb->bnr);

		iomap_finish_folio_read(fi.folio, fi.offset, fi.length, bad);
		bnr += fi.length >> TLFS_BLOCK_SHIFT;
	}
	kvfree(rb->sums);
	bio_put(bio);
}

static void read_work(struct work_struct *work)
{
	finish_read(&container_of(work, struct read_bio, work)->bio);
}

static void read_done(struct read_bio *rb)
{
	struct bio *bio = &rb->bio;

	bool verity;

	if (!atomic_dec_and_test(&rb->pending))
		return;
	verity = IS_VERITY(bio_first_folio_all(bio)->mapping->host);
	if (bio->bi_status || rb->fetch_err || (!verity && (!rb->sums || rb->blocks < VERIFY_ASYNC))) {
		finish_read(bio);
		return;
	}
	INIT_WORK(&rb->work, read_work);
	if (verity)
		fsverity_enqueue_verify_work(&rb->work);
	else
		queue_work(system_unbound_wq, &rb->work);
}

static void read_end_io(struct bio *bio)
{
	read_done(container_of(bio, struct read_bio, bio));
}

static void submit_read(const struct iomap_iter *iter, struct iomap_read_folio_ctx *ctx)
{
	struct bio *bio = ctx->read_ctx;
	struct read_bio *rb = container_of(bio, struct read_bio, bio);
	unsigned int count = bio->bi_iter.bi_size >> TLFS_BLOCK_SHIFT;
	u64 *sums;

	rb->bnr = bio->bi_iter.bi_sector >> (TLFS_BLOCK_SHIFT - SECTOR_SHIFT);
	rb->sums = NULL;
	rb->blocks = count;
	rb->fetch_err = 0;
	atomic_set(&rb->pending, 2);
	bio->bi_end_io = read_end_io;
	ctx->read_ctx = NULL;
	blk_crypto_submit_bio(bio);
	sums = tlfs_csum_fetch(TLFS_FS(iter->inode->i_sb), rb->bnr, count);
	if (IS_ERR(sums))
		rb->fetch_err = PTR_ERR(sums);
	else
		rb->sums = sums;
	read_done(rb);
}

static int read_range(const struct iomap_iter *iter, struct iomap_read_folio_ctx *ctx, size_t len)
{
	struct bio *bio = ctx->read_ctx;
	int err;

	if (bio && IS_ENCRYPTED(iter->inode) && !fscrypt_mergeable_bio(bio, iter->inode, iter->pos)) {
		submit_read(iter, ctx);
		bio = NULL;
	}
	err = iomap_bio_read_folio_range(iter, ctx, len);
	if (!err && IS_ENCRYPTED(iter->inode) && ctx->read_ctx && ctx->read_ctx != bio)
		fscrypt_set_bio_crypt_ctx(ctx->read_ctx, iter->inode, iter->pos, GFP_NOFS);
	return err;
}

static const struct iomap_read_ops read_ops = {
	.read_folio_range = read_range,
	.submit_read = submit_read,
	.bio_set = &read_bioset,
};

static const struct iomap_read_ops *read_ops_for(struct inode *inode)
{
	bool own = IS_ENCRYPTED(inode) || IS_VERITY(inode) || TLFS_FS(inode->i_sb)->data_csum;

	return own ? &read_ops : &iomap_bio_read_ops;
}

int tlfs_read_init(void)
{
	return bioset_init(&read_bioset, BIO_POOL_SIZE, offsetof(struct read_bio, bio), BIOSET_NEED_BVECS);
}

void tlfs_read_exit(void)
{
	bioset_exit(&read_bioset);
}
#else
int tlfs_read_init(void)
{
	return 0;
}

void tlfs_read_exit(void)
{
}
#endif

static void sync_done(struct bio *bio)
{
	complete(bio->bi_private);
}

int tlfs_read_sync(struct inode *inode, struct block_device *bdev, sector_t sector, struct folio *folio,
		   size_t off, size_t len, loff_t pos)
{
	DECLARE_COMPLETION_ONSTACK(done);
	struct bio_vec bv;
	struct bio bio;
	int err;

	bio_init(&bio, bdev, &bv, 1, REQ_OP_READ);
	bio.bi_iter.bi_sector = sector;
	bio_add_folio_nofail(&bio, folio, len, off);
	if (!IS_ENCRYPTED(inode)) {
		err = submit_bio_wait(&bio);
	} else {
		fscrypt_set_bio_crypt_ctx(&bio, inode, pos, GFP_NOFS);
		bio.bi_private = &done;
		bio.bi_end_io = sync_done;
		blk_crypto_submit_bio(&bio);
		wait_for_completion_io(&done);
		err = blk_status_to_errno(bio.bi_status);
	}
	bio_uninit(&bio);
	return err;
}

static int write_read_range(const struct iomap_iter *iter, struct folio *folio, loff_t pos, size_t len)
{
	const struct iomap *src = iomap_iter_srcmap(iter);

	return tlfs_read_sync(iter->inode, src->bdev, iomap_sector(src, pos), folio, offset_in_folio(folio, pos), len,
			      pos);
}

static bool map_valid(struct inode *inode, const struct iomap *iomap)
{
	return iomap->validity_cookie == (u64)atomic64_read(&TLFS_I(inode)->map_seq);
}

static bool needs_read(const struct iomap_iter *iter, struct folio *folio, loff_t pos, unsigned int len)
{
	if (iomap_iter_srcmap(iter)->flags & IOMAP_F_PRIVATE)
		return pos != folio_pos(folio) || len < folio_size(folio);
	return !folio->index && READ_ONCE(TLFS_I(iter->inode)->inlined);
}

static struct folio *charged(struct inode *inode, struct folio *folio, loff_t pos, unsigned int len)
{
	u64 end = min_t(u64, pos + len, folio_pos(folio) + folio_size(folio));
	int err = charge(inode, pos >> TLFS_BLOCK_SHIFT, DIV_ROUND_UP(end, TLFS_BLOCK_SIZE));

	if (!err)
		return folio;
	folio_unlock(folio);
	folio_put(folio);
	return ERR_PTR(err);
}

static struct folio *get_folio(struct iomap_iter *iter, loff_t pos, unsigned int len)
{
	struct inode *inode = iter->inode;

	for (;;) {
		struct folio *folio = iomap_get_folio(iter, pos, len);

		pgoff_t index;

		if (IS_ERR(folio))
			return folio;
		if (folio_test_uptodate(folio) || !needs_read(iter, folio, pos, len))
			return charged(inode, folio, pos, len);
		index = folio->index;
		folio_unlock(folio);
		folio_put(folio);
		folio = read_mapping_folio(inode->i_mapping, index, NULL);
		if (IS_ERR(folio))
			return folio;
		folio_put(folio);
	}
}

const struct iomap_write_ops tlfs_write_ops = {
	.get_folio = get_folio,
	.iomap_valid = map_valid,
	.read_folio_range = write_read_range,
};

#if TLFS_NEW_IO
static void iomap_read(struct folio *folio)
{
	struct iomap_read_folio_ctx ctx = { .ops = read_ops_for(folio->mapping->host), .cur_folio = folio };

	iomap_read_folio(&tlfs_iomap_ops, &ctx, NULL);
}

static void iomap_ahead(struct readahead_control *rac)
{
	struct iomap_read_folio_ctx ctx = { .ops = read_ops_for(rac->mapping->host), .rac = rac };

	iomap_readahead(&tlfs_iomap_ops, &ctx, NULL);
}
#else
static void iomap_read(struct folio *folio)
{
	iomap_read_folio(folio, &tlfs_iomap_ops);
}

static void iomap_ahead(struct readahead_control *rac)
{
	iomap_readahead(rac, &tlfs_iomap_ops);
}
#endif

static bool packed_span(struct inode *inode, loff_t pos, size_t len)
{
	return tlfs_packed_in(inode, pos >> TLFS_BLOCK_SHIFT, (pos + len + TLFS_BLOCK_SIZE - 1) >> TLFS_BLOCK_SHIFT);
}

static int tlfs_read_folio(struct file *file, struct folio *folio)
{
	if (packed_span(folio->mapping->host, folio_pos(folio), folio_size(folio)))
		tlfs_packed_read_folio(folio);
	else
		iomap_read(folio);
	return 0;
}

static void tlfs_readahead(struct readahead_control *rac)
{
	if (packed_span(rac->mapping->host, readahead_pos(rac), readahead_length(rac)))
		tlfs_packed_readahead(rac);
	else
		iomap_ahead(rac);
}

const struct address_space_operations tlfs_aops = {
	.read_folio = tlfs_read_folio,
	.readahead = tlfs_readahead,
	.writepages = tlfs_writepages,
	.dirty_folio = iomap_dirty_folio,
	.release_folio = iomap_release_folio,
	.invalidate_folio = iomap_invalidate_folio,
	.migrate_folio = filemap_migrate_folio,
	.is_partially_uptodate = iomap_is_partially_uptodate,
	.error_remove_folio = generic_error_remove_folio,
	.swap_activate = tlfs_swap_activate,
};

int tlfs_zero_eof(struct inode *inode, loff_t old, loff_t upto)
{
	loff_t end = min_t(loff_t, upto, round_up(old, TLFS_BLOCK_SIZE));

	if (end <= old)
		return 0;
	return iomap_zero_range(inode, old, end - old, NULL, &tlfs_iomap_ops, &tlfs_write_ops, NULL);
}

int tlfs_truncate(struct inode *inode, loff_t size)
{
	struct tlfs_op op;
	bool shrink = size <= inode->i_size;
	u64 keep;
	int err;

	err = size > TLFS_INLINE_MAX ? tlfs_unline(inode) : 0;
	if (err)
		return err;
	if (size < inode->i_size)
		err = iomap_truncate_page(inode, size, NULL, &tlfs_iomap_ops, &tlfs_write_ops, NULL);
	else
		err = tlfs_zero_eof(inode, inode->i_size, size);
	if (!err && size > TLFS_I(inode)->disk_size)
		err = filemap_write_and_wait_range(inode->i_mapping, TLFS_I(inode)->disk_size, size - 1);
	if (err)
		return err;
	truncate_setsize(inode, size);
	if (size <= TLFS_INLINE_MAX)
		clear_bit(TLFS_NO_INLINE, &TLFS_I(inode)->state);
	tlfs_mark_unsealed(inode);
	keep = DIV_ROUND_UP(size, TLFS_BLOCK_SIZE);
	err = tlfs_op_begin(TLFS_BR(inode), &op, TLFS_RSV_DELETE | 4);
	if (err)
		return err;
	op.changed = true;
	err = shrink ? tlfs_op_trim_inline(&op, inode, size) : 0;
	if (!err && shrink)
		err = tlfs_set_range(&op, inode, keep, U64_MAX, 0, 0);
	if (shrink)
		tlfs_unpend(inode, keep, U64_MAX);
	TLFS_I(inode)->disk_size = size;
	inode_set_mtime_to_ts(inode, inode_set_ctime_current(inode));
	if (!err)
		err = tlfs_op_write_inode(&op, inode, false);
	return tlfs_op_end(&op, err);
}

static ssize_t tlfs_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	ssize_t ret;

	if (gone(inode))
		return -EIO;
	if (IS_ENCRYPTED(inode) || IS_VERITY(inode) || TLFS_FS(inode->i_sb)->data_csum ||
	    ((iocb->ki_flags & IOCB_DIRECT) && packed_span(inode, iocb->ki_pos, iov_iter_count(to))))
		iocb->ki_flags &= ~IOCB_DIRECT;
	if (!(iocb->ki_flags & IOCB_DIRECT))
		return generic_file_read_iter(iocb, to);
	if (!iov_iter_count(to))
		return 0;
	inode_lock_shared(inode);
	ret = iomap_dio_rw(iocb, to, &tlfs_iomap_ops, NULL, 0, NULL, 0);
	inode_unlock_shared(inode);
	file_accessed(iocb->ki_filp);
	return ret;
}

static ssize_t tlfs_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	struct file *file = iocb->ki_filp;
	struct inode *inode = file_inode(file);
	bool direct = iocb->ki_flags & IOCB_DIRECT;
	loff_t pos;
	ssize_t ret;

	if (broken(inode))
		return -EIO;
	inode_lock(inode);
	tlfs_seal_settle(inode);
	pos = iocb->ki_pos;
	ret = generic_write_checks(iocb, from);
	if (ret > 0) {
		int err = file_modified(file);

		tlfs_behave_write(file, iocb->ki_pos, ret);
		tlfs_defrag_written(inode, iocb->ki_pos, ret);
		if (!err && iocb->ki_pos + ret > TLFS_INLINE_MAX)
			err = tlfs_unline(inode);
		if (!err && iocb->ki_pos > i_size_read(inode))
			err = tlfs_zero_eof(inode, i_size_read(inode), iocb->ki_pos);
		pos = iocb->ki_pos;
		iocb->ki_flags &= ~IOCB_DIRECT;
		ret = err ? err : iomap_file_buffered_write(iocb, from, &tlfs_iomap_ops, &tlfs_write_ops, NULL);
	}
	if (ret > 0)
		tlfs_mark_unsealed(inode);
	inode_unlock(inode);
	if (ret > 0 && direct) {
		int err = filemap_write_and_wait_range(inode->i_mapping, pos, pos + ret - 1);

		if (err)
			return err;
		invalidate_mapping_pages(inode->i_mapping, pos >> PAGE_SHIFT, (pos + ret - 1) >> PAGE_SHIFT);
	}
	if (ret > 0)
		ret = generic_write_sync(iocb, ret);
	return ret;
}

static ssize_t tlfs_splice_read(struct file *in, loff_t *ppos, struct pipe_inode_info *pipe, size_t len,
				unsigned int flags)
{
	if (gone(file_inode(in)))
		return -EIO;
	return filemap_splice_read(in, ppos, pipe, len, flags);
}

static void charge_page(struct inode *inode, struct folio *folio)
{
	u64 end = min_t(u64, folio_pos(folio) + folio_size(folio), i_size_read(inode));

	if (end > folio_pos(folio))
		charge(inode, folio_pos(folio) >> TLFS_BLOCK_SHIFT, DIV_ROUND_UP(end, TLFS_BLOCK_SIZE));
}

static vm_fault_t tlfs_page_mkwrite(struct vm_fault *vmf)
{
	struct inode *inode = file_inode(vmf->vma->vm_file);
	vm_fault_t ret;

	if (broken(inode))
		return VM_FAULT_SIGBUS;
	sb_start_pagefault(inode->i_sb);
	tlfs_seal_settle(inode);
	tlfs_mark_unsealed(inode);
	file_update_time(vmf->vma->vm_file);
	filemap_invalidate_lock_shared(inode->i_mapping);
	ret = iomap_page_mkwrite(vmf, &tlfs_iomap_ops, NULL);
	if (ret & VM_FAULT_LOCKED)
		charge_page(inode, page_folio(vmf->page));
	filemap_invalidate_unlock_shared(inode->i_mapping);
	sb_end_pagefault(inode->i_sb);
	return ret;
}

static const struct vm_operations_struct tlfs_vm_ops = {
	.fault = filemap_fault,
	.map_pages = filemap_map_pages,
	.page_mkwrite = tlfs_page_mkwrite,
};

static int tlfs_mmap_prepare(struct vm_area_desc *desc)
{
	file_accessed(desc->file);
	desc->vm_ops = &tlfs_vm_ops;
	return 0;
}

static int tlfs_file_open(struct inode *inode, struct file *file)
{
	int err = fscrypt_file_open(inode, file) ?: fsverity_file_open(inode, file);

	if (err)
		return err;
	file->f_mode |= FMODE_CAN_ODIRECT;
	return generic_file_open(inode, file);
}

static int tlfs_file_release(struct inode *inode, struct file *file)
{
	if (file->f_mode & FMODE_WRITE)
		tlfs_seal_later(inode);
	return 0;
}

static int tlfs_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
	struct inode *inode = file_inode(file);
	int err;

	tlfs_behave_file(inode, TLFS_ACT_FSYNC, 0, datasync);
	if (tlfs_volatile(inode))
		return 0;
	err = file_write_and_wait_range(file, start, end);
	if (err)
		return err;
	if (datasync && tlfs_log_covers_data(inode))
		return blkdev_issue_flush(inode->i_sb->s_bdev);
	return sync_inode_metadata(inode, 1) ?: tlfs_log_inode(inode);
}

const struct file_operations tlfs_file_operations = {
	.llseek = tlfs_llseek,
	.read_iter = tlfs_read_iter,
	.write_iter = tlfs_write_iter,
	.mmap_prepare = tlfs_mmap_prepare,
	.open = tlfs_file_open,
	.release = tlfs_file_release,
	.fsync = tlfs_fsync,
	.fallocate = tlfs_fallocate,
	.remap_file_range = tlfs_remap_file_range,
	.unlocked_ioctl = tlfs_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.splice_read = tlfs_splice_read,
	.splice_write = iter_file_splice_write,
};
