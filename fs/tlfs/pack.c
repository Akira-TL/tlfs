// SPDX-License-Identifier: GPL-2.0
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/highmem.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include <linux/writeback.h>

#include "tlfs.h"

struct piece {
	u64 first, count, bnr;
};

struct pack_io {
	struct work_struct pack;
	struct list_head link;
	struct inode *inode;
	blk_opf_t opf;
	u64 first, count;
	bool plain;
	struct tlfs_ext x;
	struct piece pieces[TLFS_WRITE_CHUNK];
	unsigned int npieces, nfolios;
	struct folio *folios[TLFS_WRITE_CHUNK];
	atomic_t pending;
	int error;
	void *buf, *out;
};

struct pack_wb {
	struct inode *inode;
	struct writeback_control *wbc;
	struct pack_io *io;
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
		tlfs_csum_buf(fs, io->out, io->x.bytenr, io->x.disk);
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

#define DONE_BATCH 64

static void finish_io(struct pack_io *io, int err)
{
	unsigned int i;

	if (err)
		mapping_set_error(io->inode->i_mapping, err);
	for (i = 0; i < io->nfolios; i++)
		folio_end_writeback(io->folios[i]);
	kvfree(io->out);
	kvfree(io->buf);
	kvfree(io);
}

static void finish_batch(struct tlfs_branch *br, struct list_head *batch)
{
	struct pack_io *io, *next;
	struct tlfs_op op;
	int start = tlfs_op_begin_shared(br, &op, TLFS_RSV_FORCE | 8, NULL, NULL), err = start;

	list_for_each_entry(io, batch, link) {
		tlfs_unpend(io->inode, io->first, io->first + io->count);
		if (!io->error && !err) {
			tlfs_op_hold(&op, io->inode, NULL);
			err = register_io(&op, io);
			tlfs_op_unhold(&op);
			tlfs_op_yield(&op);
			io->error = err;
		} else {
			release_io(br->fs, io);
		}
	}
	if (!start)
		err = tlfs_op_end(&op, err);
	list_for_each_entry_safe(io, next, batch, link)
		finish_io(io, io->error ?: err);
}

static void done_work(struct work_struct *work)
{
	struct tlfs_fs *fs = container_of(work, struct tlfs_fs, pack_done_work);
	LIST_HEAD(list);

	spin_lock_irq(&fs->pack_lock);
	list_splice_init(&fs->pack_done, &list);
	spin_unlock_irq(&fs->pack_lock);
	while (!list_empty(&list)) {
		struct tlfs_branch *br = TLFS_BR(list_first_entry(&list, struct pack_io, link)->inode);
		LIST_HEAD(batch);
		unsigned int n = 0;

		while (!list_empty(&list) && n++ < DONE_BATCH &&
		       TLFS_BR(list_first_entry(&list, struct pack_io, link)->inode) == br)
			list_move_tail(list.next, &batch);
		finish_batch(br, &batch);
	}
}

static void io_put(struct pack_io *io)
{
	struct tlfs_fs *fs = TLFS_FS(io->inode->i_sb);
	unsigned long flags;

	if (!atomic_dec_and_test(&io->pending))
		return;
	spin_lock_irqsave(&fs->pack_lock, flags);
	list_add_tail(&io->link, &fs->pack_done);
	spin_unlock_irqrestore(&fs->pack_lock, flags);
	queue_work(fs->endio_wq, &fs->pack_done_work);
}

static void io_end_bio(struct bio *bio)
{
	struct pack_io *io = bio->bi_private;

	if (bio->bi_status)
		cmpxchg(&io->error, 0, blk_status_to_errno(bio->bi_status));
	bio_put(bio);
	io_put(io);
}

static void submit(struct pack_io *io, u64 bnr, void *buf, size_t len)
{
	struct bio *bio = bio_alloc(io->inode->i_sb->s_bdev, DIV_ROUND_UP(len, PAGE_SIZE), io->opf, GFP_NOFS);

	bio->bi_iter.bi_sector = bnr << (TLFS_BLOCK_SHIFT - SECTOR_SHIFT);
	bio->bi_private = io;
	bio->bi_end_io = io_end_bio;
	if (is_vmalloc_addr(buf))
		flush_kernel_vmap_range(buf, len);
	tlfs_bio_add_buf(bio, buf, len);
	atomic_inc(&io->pending);
	submit_bio(bio);
}

static int reserve(struct pack_io *io)
{
	struct inode *inode = io->inode;
	u64 b = io->first, end = io->first + io->count;

	while (b < end) {
		struct piece *p = &io->pieces[io->npieces];
		int err = tlfs_reserve(TLFS_FS(inode->i_sb), tlfs_data_goal(inode), end - b, &p->bnr, &p->count);

		if (err)
			return err;
		tlfs_data_placed(inode, p->bnr + p->count);
		p->first = b;
		io->npieces++;
		b += p->count;
	}
	return 0;
}

static bool try_pack(struct pack_io *io)
{
	struct inode *inode = io->inode;
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	u64 start = io->pieces[0].bnr, room = io->pieces[0].count;
	unsigned int disk = 0, i;

	if (io->count > 1)
		io->out = kvmalloc((io->count - 1) * TLFS_BLOCK_SIZE, GFP_NOFS);
	if (io->out)
		disk = tlfs_unit_pack(fs, io->buf, io->count, io->out);
	if (!disk && io->out && io->count == TLFS_ZUNIT_BLOCKS)
		set_bit(TLFS_NO_PACK, &TLFS_I(inode)->state);
	if (!disk || disk > room)
		return false;
	tlfs_unreserve(fs, start + disk, room - disk);
	for (i = 1; i < io->npieces; i++)
		tlfs_unreserve(fs, io->pieces[i].bnr, io->pieces[i].count);
	io->npieces = 0;
	io->x = (struct tlfs_ext){ .first = io->first, .count = io->count, .bytenr = start, .disk = disk,
				   .ram = io->count, .algo = TLFS_COMPRESS_ZSTD,
				   .flags = tlfs_stamp(inode, TLFS_EXTENT_COMPRESSED) };
	if (tlfs_set_feature(fs, &fs->super.feature_incompat, TLFS_FEATURE_INCOMPAT_COMPRESSED))
		WRITE_ONCE(fs->packed, true);
	submit(io, start, io->out, (size_t)disk * TLFS_BLOCK_SIZE);
	return true;
}

static void pack_unit(struct pack_io *io)
{
	unsigned int i;

	if (io->plain || !try_pack(io))
		for (i = 0; i < io->npieces; i++)
			submit(io, io->pieces[i].bnr, io->buf + (io->pieces[i].first - io->first) * TLFS_BLOCK_SIZE,
			       io->pieces[i].count * TLFS_BLOCK_SIZE);
	io_put(io);
}

static void pack_work(struct work_struct *work)
{
	struct pack_io *io = container_of(work, struct pack_io, pack);
	struct tlfs_fs *fs = TLFS_FS(io->inode->i_sb);

	pack_unit(io);
	atomic_dec(&fs->packing);
	wake_up_var(&fs->packing);
}

static void flush(struct pack_wb *w)
{
	struct pack_io *io = w->io;
	struct tlfs_fs *fs;
	int err;

	if (!io)
		return;
	fs = TLFS_FS(io->inode->i_sb);
	w->io = NULL;
	io->opf = REQ_OP_WRITE | wbc_to_write_flags(w->wbc);
	err = reserve(io);
	if (err) {
		io->error = err;
		io_put(io);
	} else if (io->plain) {
		pack_unit(io);
	} else {
		wait_var_event(&fs->packing, atomic_read(&fs->packing) < 2 * num_online_cpus());
		atomic_inc(&fs->packing);
		queue_work(fs->pack_wq, &io->pack);
	}
}

static int start_io(struct pack_wb *w, u64 first)
{
	bool plain = test_bit(TLFS_NO_PACK, &TLFS_I(w->inode)->state);
	struct pack_io *io = kvzalloc(sizeof(*io), GFP_NOFS);

	if (io)
		io->buf = kvmalloc((plain ? TLFS_WRITE_CHUNK : TLFS_ZUNIT_BLOCKS) * TLFS_BLOCK_SIZE, GFP_NOFS);
	if (!io || !io->buf) {
		kvfree(io);
		return -ENOMEM;
	}
	io->plain = plain;
	INIT_WORK(&io->pack, pack_work);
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

	if (io && (first != io->first + io->count ||
		   (io->plain ? io->count + n > TLFS_WRITE_CHUNK :
				first / TLFS_ZUNIT_BLOCKS != io->first / TLFS_ZUNIT_BLOCKS)))
		flush(w);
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

int tlfs_pack_writepages(struct address_space *mapping, struct writeback_control *wbc)
{
	struct pack_wb w = { .inode = mapping->host, .wbc = wbc };
	struct folio *folio = NULL;
	int err = 0;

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
	flush(&w);
	return err;
}

bool tlfs_packing(struct inode *inode)
{
	return IS_ENABLED(CONFIG_ZSTD_COMPRESS) && i_size_read(inode) > TLFS_BLOCK_SIZE &&
	       !test_bit(TLFS_NO_PACK, &TLFS_I(inode)->state) && !test_bit(TLFS_PREALLOCATED, &TLFS_I(inode)->state) &&
	       tlfs_compress_set(inode);
}

int tlfs_pack_init(struct tlfs_fs *fs)
{
	tlfs_zpool_init(fs);
	atomic_set(&fs->packing, 0);
	spin_lock_init(&fs->pack_lock);
	INIT_LIST_HEAD(&fs->pack_done);
	INIT_WORK(&fs->pack_done_work, done_work);
	fs->pack_wq = alloc_workqueue("tlfs-pack", WQ_MEM_RECLAIM | WQ_UNBOUND, 0);
	return fs->pack_wq ? 0 : -ENOMEM;
}

void tlfs_pack_exit(struct tlfs_fs *fs)
{
	if (!fs->pack_wq)
		return;
	destroy_workqueue(fs->pack_wq);
	tlfs_zpool_free(fs);
}
