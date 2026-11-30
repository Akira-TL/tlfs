// SPDX-License-Identifier: GPL-2.0
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/highmem.h>
#include <linux/pagemap.h>
#include <linux/quotaops.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/writeback.h>
#include <linux/zstd.h>

#include "tlfs.h"

#define PACK_LEVEL 3
#define UNIT_BYTES (TLFS_ZUNIT_BLOCKS * TLFS_BLOCK_SIZE)

struct piece {
	u64 first, count, bnr;
};

struct pack_io {
	struct work_struct work;
	struct inode *inode;
	u64 first, count;
	struct tlfs_ext x;
	struct piece pieces[TLFS_ZUNIT_BLOCKS];
	unsigned int npieces, nfolios;
	struct folio *folios[TLFS_ZUNIT_BLOCKS];
	atomic_t pending;
	int error;
	void *buf;
};

struct pack_wb {
	struct inode *inode;
	struct writeback_control *wbc;
	struct pack_io *io;
	zstd_cctx *cctx;
	void *ws, *zbuf;
	zstd_parameters params;
};

void tlfs_bio_add_buf(struct bio *bio, void *buf, size_t len)
{
	if (is_vmalloc_addr(buf))
		bio_add_vmalloc(bio, buf, len);
	else
		bio_add_virt_nofail(bio, buf, len);
}

static int register_io(struct tlfs_op *op, struct pack_io *io)
{
	struct inode *inode = io->inode;
	struct tlfs_fs *fs = op->fs;
	unsigned int i;
	int err = 0;

	op->changed = true;
	if (tlfs_packed(&io->x)) {
		tlfs_csum_buf(fs, io->buf, io->x.bytenr, io->x.disk);
		tlfs_claim(fs, io->x.bytenr, io->x.disk);
		err = tlfs_set_ext(op, inode, io->first, io->first + io->count, &io->x);
	}
	for (i = 0; i < io->npieces; i++) {
		struct piece *p = &io->pieces[i];

		tlfs_csum_buf(fs, io->buf + (p->first - io->first) * TLFS_BLOCK_SIZE, p->bnr, p->count);
		tlfs_claim(fs, p->bnr, p->count);
		if (!err)
			err = tlfs_set_range(op, inode, p->first, p->first + p->count, p->bnr, tlfs_stamp(inode, 0));
	}
	atomic64_inc(&TLFS_I(inode)->map_seq);
	TLFS_I(inode)->disk_size = max_t(u64, TLFS_I(inode)->disk_size,
					  min_t(u64, i_size_read(inode), (io->first + io->count) << TLFS_BLOCK_SHIFT));
	return err ?: tlfs_op_write_inode(op, inode, false);
}

static void release_io(struct tlfs_fs *fs, struct pack_io *io)
{
	unsigned int i;

	if (tlfs_packed(&io->x))
		tlfs_unreserve(fs, io->x.bytenr, io->x.disk);
	for (i = 0; i < io->npieces; i++)
		tlfs_unreserve(fs, io->pieces[i].bnr, io->pieces[i].count);
}

static void io_done(struct work_struct *work)
{
	struct pack_io *io = container_of(work, struct pack_io, work);
	struct inode *inode = io->inode;
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	struct tlfs_op op;
	unsigned int i;

	tlfs_unpend(inode, io->first, io->first + io->count);
	if (!io->error)
		io->error = tlfs_op_begin_shared(TLFS_BR(inode), &op, NULL, NULL);
	if (!io->error) {
		tlfs_op_hold(&op, inode, NULL);
		io->error = register_io(&op, io);
		tlfs_op_unhold(&op);
		io->error = tlfs_op_end(&op, io->error);
	} else {
		release_io(fs, io);
	}
	if (io->error)
		mapping_set_error(inode->i_mapping, io->error);
	for (i = 0; i < io->nfolios; i++)
		folio_end_writeback(io->folios[i]);
	kvfree(io->buf);
	kfree(io);
}

static void io_put(struct pack_io *io)
{
	if (atomic_dec_and_test(&io->pending))
		queue_work(TLFS_FS(io->inode->i_sb)->endio_wq, &io->work);
}

static void io_end_bio(struct bio *bio)
{
	struct pack_io *io = bio->bi_private;

	if (bio->bi_status)
		cmpxchg(&io->error, 0, blk_status_to_errno(bio->bi_status));
	bio_put(bio);
	io_put(io);
}

static void submit(struct pack_wb *w, u64 bnr, void *buf, size_t len)
{
	struct bio *bio = bio_alloc(w->inode->i_sb->s_bdev, DIV_ROUND_UP(len, PAGE_SIZE),
				    REQ_OP_WRITE | wbc_to_write_flags(w->wbc), GFP_NOFS);

	bio->bi_iter.bi_sector = bnr << (TLFS_BLOCK_SHIFT - SECTOR_SHIFT);
	bio->bi_private = w->io;
	bio->bi_end_io = io_end_bio;
	wbc_init_bio(w->wbc, bio);
	if (is_vmalloc_addr(buf))
		flush_kernel_vmap_range(buf, len);
	tlfs_bio_add_buf(bio, buf, len);
	atomic_inc(&w->io->pending);
	submit_bio(bio);
}

static unsigned int squeeze(struct pack_wb *w, struct pack_io *io)
{
	size_t len = io->count * TLFS_BLOCK_SIZE, room = len - TLFS_BLOCK_SIZE, got;

	if (!IS_ENABLED(CONFIG_ZSTD_COMPRESS) || io->count < 2 || !w->cctx)
		return 0;
	got = zstd_compress_cctx(w->cctx, w->zbuf + TLFS_UNIT_HEADER, room - TLFS_UNIT_HEADER, io->buf, len,
				 &w->params);
	if (zstd_is_error(got))
		return 0;
	put_unaligned_le32(got, w->zbuf);
	memset(w->zbuf + TLFS_UNIT_HEADER + got, 0, room - TLFS_UNIT_HEADER - got);
	return DIV_ROUND_UP(TLFS_UNIT_HEADER + got, TLFS_BLOCK_SIZE);
}

static bool place_packed(struct pack_wb *w, struct pack_io *io, unsigned int disk)
{
	struct tlfs_fs *fs = TLFS_FS(w->inode->i_sb);
	u64 start, got;

	if (!disk || tlfs_reserve(fs, tlfs_data_goal(w->inode), disk, &start, &got))
		return false;
	if (got < disk) {
		tlfs_unreserve(fs, start, got);
		return false;
	}
	tlfs_data_placed(w->inode, start + got);
	memcpy(io->buf, w->zbuf, (size_t)disk * TLFS_BLOCK_SIZE);
	io->x = (struct tlfs_ext){ .first = io->first, .count = io->count, .bytenr = start, .disk = disk,
				   .ram = io->count, .algo = TLFS_COMPRESS_ZSTD,
				   .flags = tlfs_stamp(w->inode, TLFS_EXTENT_COMPRESSED) };
	if (tlfs_set_feature(fs, &fs->super.feature_incompat, TLFS_FEATURE_INCOMPAT_COMPRESSED))
		WRITE_ONCE(fs->packed, true);
	submit(w, start, io->buf, (size_t)disk * TLFS_BLOCK_SIZE);
	return true;
}

static int place_plain(struct pack_wb *w, struct pack_io *io)
{
	struct tlfs_fs *fs = TLFS_FS(w->inode->i_sb);
	u64 b = io->first;

	while (b < io->first + io->count) {
		struct piece *p = &io->pieces[io->npieces];
		int err = tlfs_reserve(fs, tlfs_data_goal(w->inode), io->first + io->count - b, &p->bnr, &p->count);

		if (err)
			return err;
		tlfs_data_placed(w->inode, p->bnr + p->count);
		p->first = b;
		io->npieces++;
		submit(w, p->bnr, io->buf + (b - io->first) * TLFS_BLOCK_SIZE, p->count * TLFS_BLOCK_SIZE);
		b += p->count;
	}
	return 0;
}

static int flush(struct pack_wb *w)
{
	struct pack_io *io = w->io;
	int err = 0;

	if (!io)
		return 0;
	if (!place_packed(w, io, squeeze(w, io)))
		err = place_plain(w, io);
	if (err)
		cmpxchg(&io->error, 0, err);
	w->io = NULL;
	io_put(io);
	return err;
}

static int start_io(struct pack_wb *w, u64 first)
{
	struct pack_io *io = kzalloc(sizeof(*io), GFP_NOFS);

	if (io)
		io->buf = kvmalloc(UNIT_BYTES, GFP_NOFS);
	if (!io || !io->buf) {
		kfree(io);
		return -ENOMEM;
	}
	INIT_WORK(&io->work, io_done);
	io->inode = w->inode;
	io->first = first;
	atomic_set(&io->pending, 1);
	w->io = io;
	return 0;
}

static int add_folio(struct pack_wb *w, struct folio *folio, loff_t isize)
{
	u64 first = folio_pos(folio) >> TLFS_BLOCK_SHIFT, n = folio_size(folio) >> TLFS_BLOCK_SHIFT;
	size_t keep = min_t(loff_t, folio_size(folio), isize - folio_pos(folio));
	struct pack_io *io = w->io;
	void *dst;
	int err;

	if (io && (first != io->first + io->count || first / TLFS_ZUNIT_BLOCKS != io->first / TLFS_ZUNIT_BLOCKS)) {
		err = flush(w);
		if (err)
			return err;
	}
	if (!w->io) {
		err = start_io(w, first);
		if (err)
			return err;
	}
	io = w->io;
	dst = io->buf + io->count * TLFS_BLOCK_SIZE;
	memcpy_from_folio(dst, folio, 0, keep);
	memset(dst + keep, 0, folio_size(folio) - keep);
	folio_start_writeback(folio);
	io->folios[io->nfolios++] = folio;
	io->count += n;
	return 0;
}

static void setup(struct pack_wb *w)
{
	size_t room;

	if (!IS_ENABLED(CONFIG_ZSTD_COMPRESS))
		return;
	w->params = zstd_get_params(PACK_LEVEL, UNIT_BYTES);
	room = zstd_cctx_workspace_bound(&w->params.cParams);
	w->ws = kvmalloc(room, GFP_NOFS);
	w->zbuf = kvmalloc(UNIT_BYTES, GFP_NOFS);
	if (w->ws && w->zbuf)
		w->cctx = zstd_init_cctx(w->ws, room);
}

int tlfs_pack_writepages(struct address_space *mapping, struct writeback_control *wbc)
{
	struct pack_wb w = { .inode = mapping->host, .wbc = wbc };
	struct folio *folio = NULL;
	int err = 0;

	setup(&w);
	while ((folio = writeback_iter(mapping, wbc, folio, &err))) {
		loff_t isize = i_size_read(w.inode);

		if (folio_pos(folio) >= isize) {
			folio_unlock(folio);
			continue;
		}
		err = add_folio(&w, folio, isize);
		if (err)
			folio_redirty_for_writepage(wbc, folio);
		folio_unlock(folio);
	}
	err = flush(&w) ?: err;
	kvfree(w.zbuf);
	kvfree(w.ws);
	return err;
}

bool tlfs_packing(struct inode *inode)
{
	return IS_ENABLED(CONFIG_ZSTD_COMPRESS) && i_size_read(inode) > TLFS_BLOCK_SIZE && tlfs_compress_set(inode);
}
