// SPDX-License-Identifier: GPL-2.0
#include <linux/bio.h>
#include <linux/highmem.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/vmalloc.h>
#include <linux/zstd.h>

#include "tlfs.h"

#define READ_BATCH 32

static int read_disk(struct tlfs_fs *fs, u64 bnr, unsigned int n, u8 *buf)
{
	size_t len = (size_t)n * TLFS_BLOCK_SIZE;
	u64 *sums = tlfs_csum_fetch(fs, bnr, n);
	struct bio *bio;
	unsigned int i;
	int err;

	if (IS_ERR(sums))
		return PTR_ERR(sums);
	bio = bio_alloc(fs->sb->s_bdev, DIV_ROUND_UP(len, PAGE_SIZE), REQ_OP_READ, GFP_NOFS);
	bio->bi_iter.bi_sector = bnr << (TLFS_BLOCK_SHIFT - SECTOR_SHIFT);
	tlfs_bio_add_buf(bio, buf, len);
	err = submit_bio_wait(bio);
	bio_put(bio);
	if (is_vmalloc_addr(buf))
		invalidate_kernel_vmap_range(buf, len);
	for (i = 0; !err && sums && i < n; i++) {
		if (!tlfs_csum_ok(sums[i], buf + (size_t)i * TLFS_BLOCK_SIZE)) {
			tlfs_err(fs->sb, "data checksum mismatch at block %llu", bnr + i);
			err = -EIO;
		}
	}
	kvfree(sums);
	return err;
}

static int unit_read(struct tlfs_fs *fs, const struct tlfs_ext *x, void *ram)
{
	size_t disk = (size_t)x->disk * TLFS_BLOCK_SIZE, room = zstd_dctx_workspace_bound(), got = 0, len;
	u8 *buf = kvmalloc(disk, GFP_NOFS);
	void *ws = kvmalloc(room, GFP_NOFS);
	int err = buf && ws ? read_disk(fs, x->bytenr, x->disk, buf) : -ENOMEM;

	if (!err) {
		zstd_dctx *d = zstd_init_dctx(ws, room);

		len = get_unaligned_le32(buf);
		if (d && len && len <= disk - TLFS_UNIT_HEADER)
			got = zstd_decompress_dctx(d, ram, (size_t)x->ram * TLFS_BLOCK_SIZE, buf + TLFS_UNIT_HEADER, len);
		if (!d || !len || len > disk - TLFS_UNIT_HEADER || zstd_is_error(got) ||
		    got != (size_t)x->ram * TLFS_BLOCK_SIZE) {
			tlfs_err(fs->sb, "compressed unit at block %llu: cannot decompress", x->bytenr);
			err = -EIO;
		}
	}
	kvfree(ws);
	kvfree(buf);
	return err;
}

static void *unit_load(struct tlfs_fs *fs, const struct tlfs_ext *x)
{
	void *ram;
	int err;

	if (!IS_ENABLED(CONFIG_ZSTD_DECOMPRESS))
		return ERR_PTR(-EOPNOTSUPP);
	ram = kvmalloc((size_t)x->ram * TLFS_BLOCK_SIZE, GFP_NOFS);
	err = ram ? unit_read(fs, x, ram) : -ENOMEM;
	if (err) {
		kvfree(ram);
		return ERR_PTR(err);
	}
	return ram;
}

static void *unit_block(void *ram, const struct tlfs_ext *x, u64 block)
{
	return ram + (size_t)(x->skip + block - x->first) * TLFS_BLOCK_SIZE;
}

int tlfs_ext_read_block(struct tlfs_fs *fs, const struct tlfs_ext *x, u64 block, void *out)
{
	void *ram;

	if (!tlfs_packed(x))
		return read_disk(fs, x->bytenr + block - x->first, 1, out);
	ram = unit_load(fs, x);
	if (IS_ERR(ram))
		return PTR_ERR(ram);
	memcpy(out, unit_block(ram, x, block), TLFS_BLOCK_SIZE);
	kvfree(ram);
	return 0;
}

bool tlfs_packed_in(struct inode *inode, u64 first, u64 end)
{
	struct tlfs_ext x;
	u64 b = first;

	if (!READ_ONCE(TLFS_FS(inode->i_sb)->packed))
		return false;
	while (b < end && !tlfs_file_extent(inode, b, &x) && x.first < end) {
		if (tlfs_packed(&x))
			return true;
		b = x.first + x.count;
	}
	return false;
}

struct pack_read {
	struct inode *inode;
	struct bio *bio;
	u64 next;
	struct tlfs_ext unit;
	void *ram;
	struct folio *folios[READ_BATCH];
	bool bad[READ_BATCH];
	unsigned int n;
};

static void mark_bad(struct pack_read *r, struct folio *folio)
{
	unsigned int i;

	for (i = r->n; i-- > 0;) {
		if (r->folios[i] == folio) {
			r->bad[i] = true;
			return;
		}
	}
}

static void submit(struct pack_read *r)
{
	struct tlfs_fs *fs = TLFS_FS(r->inode->i_sb);
	struct bio *bio = r->bio;
	u64 bnr, *sums;
	struct folio_iter fi;
	unsigned int k = 0;
	int err;

	if (!bio)
		return;
	r->bio = NULL;
	bnr = bio->bi_iter.bi_sector >> (TLFS_BLOCK_SHIFT - SECTOR_SHIFT);
	sums = tlfs_csum_fetch(fs, bnr, bio->bi_iter.bi_size >> TLFS_BLOCK_SHIFT);
	err = PTR_ERR_OR_ZERO(sums) ?: submit_bio_wait(bio);
	bio_for_each_folio_all(fi, bio) {
		if (err || tlfs_csum_check(fs, IS_ERR(sums) ? NULL : sums, fi.folio, fi.offset, fi.length, bnr + k, k))
			mark_bad(r, fi.folio);
		k += fi.length >> TLFS_BLOCK_SHIFT;
	}
	if (!IS_ERR(sums))
		kvfree(sums);
	bio_put(bio);
}

static void finish(struct pack_read *r)
{
	unsigned int i;

	submit(r);
	for (i = 0; i < r->n; i++)
		folio_end_read(r->folios[i], !r->bad[i]);
	r->n = 0;
}

static void add_disk(struct pack_read *r, struct folio *folio, size_t off, u64 bnr)
{
	if (r->bio && (bnr != r->next || !bio_add_folio(r->bio, folio, TLFS_BLOCK_SIZE, off)))
		submit(r);
	if (!r->bio) {
		r->bio = bio_alloc(r->inode->i_sb->s_bdev, READ_BATCH, REQ_OP_READ, GFP_NOFS);
		r->bio->bi_iter.bi_sector = bnr << (TLFS_BLOCK_SHIFT - SECTOR_SHIFT);
		bio_add_folio_nofail(r->bio, folio, TLFS_BLOCK_SIZE, off);
	}
	r->next = bnr + 1;
}

static int add_packed(struct pack_read *r, struct folio *folio, size_t off, const struct tlfs_ext *x, u64 block)
{
	if (!r->ram || r->unit.bytenr != x->bytenr) {
		kvfree(r->ram);
		r->ram = unit_load(TLFS_FS(r->inode->i_sb), x);
		if (IS_ERR(r->ram)) {
			int err = PTR_ERR(r->ram);

			r->ram = NULL;
			return err;
		}
		r->unit = *x;
	}
	memcpy_to_folio(folio, off, unit_block(r->ram, x, block), TLFS_BLOCK_SIZE);
	return 0;
}

static int read_block(struct pack_read *r, struct folio *folio, size_t off)
{
	u64 block = (folio_pos(folio) + off) >> TLFS_BLOCK_SHIFT;
	struct tlfs_ext x;
	int err = tlfs_file_extent(r->inode, block, &x);

	if (err && err != -ENOENT)
		return err;
	if (err || x.first > block || (x.flags & TLFS_EXTENT_UNWRITTEN)) {
		folio_zero_range(folio, off, TLFS_BLOCK_SIZE);
		return 0;
	}
	if (tlfs_packed(&x))
		return add_packed(r, folio, off, &x, block);
	add_disk(r, folio, off, x.bytenr + block - x.first);
	return 0;
}

static void read_one(struct pack_read *r, struct folio *folio)
{
	size_t off;

	if (r->n == READ_BATCH)
		finish(r);
	r->folios[r->n] = folio;
	r->bad[r->n] = false;
	r->n++;
	for (off = 0; off < folio_size(folio); off += TLFS_BLOCK_SIZE)
		if (read_block(r, folio, off))
			r->bad[r->n - 1] = true;
}

static void read_done(struct pack_read *r)
{
	finish(r);
	kvfree(r->ram);
}

void tlfs_packed_read_folio(struct folio *folio)
{
	struct pack_read r = { .inode = folio->mapping->host };

	read_one(&r, folio);
	read_done(&r);
}

void tlfs_packed_readahead(struct readahead_control *rac)
{
	struct pack_read r = { .inode = rac->mapping->host };
	struct folio *folio;

	while ((folio = readahead_folio(rac)))
		read_one(&r, folio);
	read_done(&r);
}
