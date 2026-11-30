// SPDX-License-Identifier: GPL-2.0
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/highmem.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>

#include "tlfs.h"

#define BATCH 64

struct batch {
	struct inode *inode;
	atomic_t refs;
	unsigned int n;
	unsigned long bad;
	struct folio *folios[BATCH];
	atomic_t pending[BATCH];
};

struct disk_read {
	struct batch *b;
	u64 bnr;
	u64 *sums;
	struct bio *bio;
};

struct target {
	u8 i;
	u32 off;
	u64 block;
};

struct unit_read {
	struct work_struct work;
	struct batch *b;
	struct tlfs_ext x;
	u8 *disk;
	int err;
	unsigned int n;
	struct target t[TLFS_ZUNIT_BLOCKS];
};

struct reader {
	struct inode *inode;
	struct batch *b;
	struct disk_read *d;
	int last;
	u64 next;
	struct unit_read *u;
};

static void batch_put(struct batch *b)
{
	if (atomic_dec_and_test(&b->refs))
		kfree(b);
}

static void folio_done(struct batch *b, unsigned int i, bool ok)
{
	if (!ok)
		set_bit(i, &b->bad);
	if (atomic_dec_and_test(&b->pending[i]))
		folio_end_read(b->folios[i], !test_bit(i, &b->bad));
}

static int index_of(const struct batch *b, const struct folio *folio)
{
	unsigned int i;

	for (i = b->n; i-- > 0;)
		if (b->folios[i] == folio)
			return i;
	return -1;
}

static void disk_end(struct bio *bio)
{
	struct disk_read *d = bio->bi_private;
	struct tlfs_fs *fs = TLFS_FS(d->b->inode->i_sb);
	struct folio *last = NULL;
	struct folio_iter fi;
	u64 k = 0;

	bio_for_each_folio_all(fi, bio) {
		bool ok = !bio->bi_status && !tlfs_csum_check(fs, d->sums, fi.folio, fi.offset, fi.length, d->bnr + k, k);

		if (!ok)
			set_bit(index_of(d->b, fi.folio), &d->b->bad);
		if (fi.folio != last)
			folio_done(d->b, index_of(d->b, fi.folio), true);
		last = fi.folio;
		k += fi.length >> TLFS_BLOCK_SHIFT;
	}
	kvfree(d->sums);
	bio_put(bio);
	batch_put(d->b);
	kfree(d);
}

static void submit_plain(struct reader *r)
{
	struct disk_read *d = r->d;
	u64 *sums;

	if (!d)
		return;
	r->d = NULL;
	sums = tlfs_csum_fetch(TLFS_FS(r->inode->i_sb), d->bnr, d->bio->bi_iter.bi_size >> TLFS_BLOCK_SHIFT);
	if (IS_ERR(sums)) {
		d->bio->bi_status = errno_to_blk_status(PTR_ERR(sums));
		bio_endio(d->bio);
		return;
	}
	d->sums = sums;
	submit_bio(d->bio);
}

static bool add_plain(struct reader *r, unsigned int i, size_t off, u64 bnr)
{
	struct folio *folio = r->b->folios[i];

	if (r->d && (bnr != r->next || !bio_add_folio(r->d->bio, folio, TLFS_BLOCK_SIZE, off)))
		submit_plain(r);
	if (!r->d) {
		struct disk_read *d = kzalloc(sizeof(*d), GFP_NOFS);

		if (!d)
			return false;
		d->b = r->b;
		d->bnr = bnr;
		d->bio = bio_alloc(r->inode->i_sb->s_bdev, BATCH, REQ_OP_READ, GFP_NOFS);
		d->bio->bi_iter.bi_sector = bnr << (TLFS_BLOCK_SHIFT - SECTOR_SHIFT);
		d->bio->bi_private = d;
		d->bio->bi_end_io = disk_end;
		bio_add_folio_nofail(d->bio, folio, TLFS_BLOCK_SIZE, off);
		atomic_inc(&r->b->refs);
		r->d = d;
		r->last = -1;
	}
	if (r->last != i)
		atomic_inc(&r->b->pending[i]);
	r->last = i;
	r->next = bnr + 1;
	return true;
}

static void unit_work(struct work_struct *work)
{
	struct unit_read *u = container_of(work, struct unit_read, work);
	struct tlfs_fs *fs = TLFS_FS(u->b->inode->i_sb);
	size_t len = (size_t)u->x.disk * TLFS_BLOCK_SIZE;
	u8 *ram = u->err ? NULL : kvmalloc((size_t)u->x.ram * TLFS_BLOCK_SIZE, GFP_NOFS);
	int err = u->err ?: ram ? 0 : -ENOMEM;
	unsigned int k;

	if (is_vmalloc_addr(u->disk))
		invalidate_kernel_vmap_range(u->disk, len);
	if (!err)
		err = tlfs_disk_check(fs, u->x.bytenr, u->x.disk, u->disk) ?: tlfs_unit_decode(fs, &u->x, u->disk, ram);
	for (k = 0; k < u->n; k++) {
		const struct target *t = &u->t[k];

		if (!err)
			memcpy_to_folio(u->b->folios[t->i], t->off,
					ram + (size_t)(u->x.skip + t->block - u->x.first) * TLFS_BLOCK_SIZE, TLFS_BLOCK_SIZE);
		folio_done(u->b, t->i, !err);
	}
	kvfree(ram);
	kvfree(u->disk);
	batch_put(u->b);
	kfree(u);
}

static void unit_end(struct bio *bio)
{
	struct unit_read *u = bio->bi_private;

	u->err = blk_status_to_errno(bio->bi_status);
	bio_put(bio);
	queue_work(TLFS_FS(u->b->inode->i_sb)->pack_wq, &u->work);
}

static void submit_unit(struct reader *r)
{
	struct unit_read *u = r->u;
	size_t len;
	struct bio *bio;

	if (!u)
		return;
	r->u = NULL;
	len = (size_t)u->x.disk * TLFS_BLOCK_SIZE;
	bio = bio_alloc(r->inode->i_sb->s_bdev, DIV_ROUND_UP(len, PAGE_SIZE), REQ_OP_READ, GFP_NOFS);
	bio->bi_iter.bi_sector = u->x.bytenr << (TLFS_BLOCK_SHIFT - SECTOR_SHIFT);
	bio->bi_private = u;
	bio->bi_end_io = unit_end;
	tlfs_bio_add_buf(bio, u->disk, len);
	submit_bio(bio);
}

static bool add_unit(struct reader *r, unsigned int i, size_t off, const struct tlfs_ext *x, u64 block)
{
	struct unit_read *u = r->u;

	if (u && (u->x.bytenr != x->bytenr || u->n == TLFS_ZUNIT_BLOCKS))
		submit_unit(r);
	if (!r->u) {
		u = kzalloc(sizeof(*u), GFP_NOFS);
		if (u)
			u->disk = kvmalloc((size_t)x->disk * TLFS_BLOCK_SIZE, GFP_NOFS);
		if (!u || !u->disk) {
			kfree(u);
			return false;
		}
		INIT_WORK(&u->work, unit_work);
		u->b = r->b;
		u->x = *x;
		atomic_inc(&r->b->refs);
		r->u = u;
	}
	r->u->t[r->u->n++] = (struct target){ .i = i, .off = off, .block = block };
	atomic_inc(&r->b->pending[i]);
	return true;
}

static bool read_block(struct reader *r, unsigned int i, size_t off)
{
	struct folio *folio = r->b->folios[i];
	u64 block = (folio_pos(folio) + off) >> TLFS_BLOCK_SHIFT;
	struct tlfs_ext x;
	int err = tlfs_file_extent(r->inode, block, &x);

	if (err && err != -ENOENT)
		return false;
	if (err || x.first > block || (x.flags & TLFS_EXTENT_UNWRITTEN)) {
		folio_zero_range(folio, off, TLFS_BLOCK_SIZE);
		return true;
	}
	if (tlfs_packed(&x))
		return add_unit(r, i, off, &x, block);
	return add_plain(r, i, off, x.bytenr + block - x.first);
}

static void end_batch(struct reader *r)
{
	if (!r->b)
		return;
	submit_plain(r);
	submit_unit(r);
	batch_put(r->b);
	r->b = NULL;
}

static void read_one(struct reader *r, struct folio *folio)
{
	unsigned int i;
	size_t off;
	bool ok = true;

	if (r->b && r->b->n == BATCH)
		end_batch(r);
	if (!r->b) {
		r->b = kzalloc(sizeof(*r->b), GFP_NOFS);
		if (!r->b) {
			folio_end_read(folio, false);
			return;
		}
		r->b->inode = r->inode;
		atomic_set(&r->b->refs, 1);
	}
	i = r->b->n++;
	r->b->folios[i] = folio;
	atomic_set(&r->b->pending[i], 1);
	for (off = 0; off < folio_size(folio); off += TLFS_BLOCK_SIZE)
		ok = read_block(r, i, off) && ok;
	folio_done(r->b, i, ok);
}

void tlfs_packed_read_folio(struct folio *folio)
{
	struct reader r = { .inode = folio->mapping->host };

	read_one(&r, folio);
	end_batch(&r);
}

void tlfs_packed_readahead(struct readahead_control *rac)
{
	struct reader r = { .inode = rac->mapping->host };
	struct folio *folio;

	while ((folio = readahead_folio(rac)))
		read_one(&r, folio);
	end_batch(&r);
}
