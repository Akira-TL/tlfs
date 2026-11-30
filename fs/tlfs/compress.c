// SPDX-License-Identifier: GPL-2.0
#include <linux/bio.h>
#include <linux/highmem.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/vmalloc.h>
#include <linux/zstd.h>

#include "tlfs.h"

int tlfs_disk_check(struct tlfs_fs *fs, u64 bnr, unsigned int n, const u8 *buf)
{
	u64 *sums = tlfs_csum_fetch(fs, bnr, n);
	unsigned int i;
	int err = PTR_ERR_OR_ZERO(sums);

	for (i = 0; !err && sums && i < n; i++) {
		if (!tlfs_csum_ok(sums[i], buf + (size_t)i * TLFS_BLOCK_SIZE)) {
			tlfs_err(fs->sb, "data checksum mismatch at block %llu", bnr + i);
			err = -EIO;
		}
	}
	if (!IS_ERR(sums))
		kvfree(sums);
	return err;
}

static int read_disk(struct tlfs_fs *fs, u64 bnr, unsigned int n, u8 *buf)
{
	size_t len = (size_t)n * TLFS_BLOCK_SIZE;
	struct bio *bio = bio_alloc(fs->sb->s_bdev, DIV_ROUND_UP(len, PAGE_SIZE), REQ_OP_READ, GFP_NOFS);
	int err;

	bio->bi_iter.bi_sector = bnr << (TLFS_BLOCK_SHIFT - SECTOR_SHIFT);
	tlfs_bio_add_buf(bio, buf, len);
	err = submit_bio_wait(bio);
	bio_put(bio);
	if (is_vmalloc_addr(buf))
		invalidate_kernel_vmap_range(buf, len);
	return err ?: tlfs_disk_check(fs, bnr, n, buf);
}

struct tlfs_zws {
	struct list_head link;
	void *ctx;
	u8 *buf;
	u8 mem[];
};

static size_t zws_room(bool pack)
{
	zstd_parameters p;

	if (!pack || !IS_ENABLED(CONFIG_ZSTD_COMPRESS))
		return IS_ENABLED(CONFIG_ZSTD_DECOMPRESS) ? zstd_dctx_workspace_bound() : 0;
	p = zstd_get_params(TLFS_PACK_LEVEL, TLFS_ZUNIT_BYTES);
	return zstd_cctx_workspace_bound(&p.cParams);
}

static void *zws_ctx(bool pack, void *mem, size_t room)
{
	if (pack)
		return IS_ENABLED(CONFIG_ZSTD_COMPRESS) ? zstd_init_cctx(mem, room) : NULL;
	return IS_ENABLED(CONFIG_ZSTD_DECOMPRESS) ? zstd_init_dctx(mem, room) : NULL;
}

static struct tlfs_zws *zws_get(struct tlfs_fs *fs, bool pack)
{
	struct tlfs_zpool *pool = &fs->zpool[pack];
	struct tlfs_zws *ws;
	size_t room;

	spin_lock(&pool->lock);
	ws = list_first_entry_or_null(&pool->idle, struct tlfs_zws, link);
	if (ws) {
		list_del(&ws->link);
		pool->n--;
	}
	spin_unlock(&pool->lock);
	if (ws)
		return ws;
	room = zws_room(pack);
	ws = kvzalloc(struct_size(ws, mem, room), GFP_NOFS);
	if (ws && pack)
		ws->buf = kvmalloc(TLFS_ZUNIT_BYTES, GFP_NOFS);
	if (ws && (ws->buf || !pack))
		ws->ctx = zws_ctx(pack, ws->mem, room);
	if (!ws || !ws->ctx) {
		if (ws)
			kvfree(ws->buf);
		kvfree(ws);
		return NULL;
	}
	return ws;
}

static void zws_free(struct tlfs_zws *ws)
{
	kvfree(ws->buf);
	kvfree(ws);
}

static void zws_put(struct tlfs_fs *fs, bool pack, struct tlfs_zws *ws)
{
	struct tlfs_zpool *pool = &fs->zpool[pack];

	spin_lock(&pool->lock);
	if (pool->n < num_online_cpus()) {
		list_add(&ws->link, &pool->idle);
		pool->n++;
		ws = NULL;
	}
	spin_unlock(&pool->lock);
	if (ws)
		zws_free(ws);
}

void tlfs_zpool_init(struct tlfs_fs *fs)
{
	int i;

	for (i = 0; i < 2; i++) {
		spin_lock_init(&fs->zpool[i].lock);
		INIT_LIST_HEAD(&fs->zpool[i].idle);
	}
}

void tlfs_zpool_free(struct tlfs_fs *fs)
{
	struct tlfs_zws *ws, *next;
	int i;

	for (i = 0; i < 2; i++)
		list_for_each_entry_safe(ws, next, &fs->zpool[i].idle, link)
			zws_free(ws);
}

unsigned int tlfs_unit_pack(struct tlfs_fs *fs, const void *src, unsigned int blocks, void *dst)
{
	size_t len = (size_t)blocks * TLFS_BLOCK_SIZE, room = len - max_t(size_t, TLFS_BLOCK_SIZE, len / 8), got;
	zstd_parameters params;
	struct tlfs_zws *ws;
	unsigned int disk = 0;

	if (!IS_ENABLED(CONFIG_ZSTD_COMPRESS) || blocks < 2)
		return 0;
	params = zstd_get_params(TLFS_PACK_LEVEL, len);
	ws = zws_get(fs, true);
	if (!ws)
		return 0;
	got = zstd_compress_cctx(ws->ctx, ws->buf + TLFS_UNIT_HEADER, room - TLFS_UNIT_HEADER, src, len, &params);
	if (!zstd_is_error(got)) {
		put_unaligned_le32(got, ws->buf);
		disk = DIV_ROUND_UP(TLFS_UNIT_HEADER + got, TLFS_BLOCK_SIZE);
		memset(ws->buf + TLFS_UNIT_HEADER + got, 0, (size_t)disk * TLFS_BLOCK_SIZE - TLFS_UNIT_HEADER - got);
		memcpy(dst, ws->buf, (size_t)disk * TLFS_BLOCK_SIZE);
	}
	zws_put(fs, true, ws);
	return disk;
}

int tlfs_unit_decode(struct tlfs_fs *fs, const struct tlfs_ext *x, const u8 *disk, void *ram)
{
	size_t room = (size_t)x->disk * TLFS_BLOCK_SIZE - TLFS_UNIT_HEADER, want = (size_t)x->ram * TLFS_BLOCK_SIZE;
	size_t len = get_unaligned_le32(disk), got = 0;
	struct tlfs_zws *ws;

	if (!IS_ENABLED(CONFIG_ZSTD_DECOMPRESS))
		return -EOPNOTSUPP;
	ws = zws_get(fs, false);
	if (!ws)
		return -ENOMEM;
	if (len && len <= room)
		got = zstd_decompress_dctx(ws->ctx, ram, want, disk + TLFS_UNIT_HEADER, len);
	zws_put(fs, false, ws);
	if (!len || len > room || zstd_is_error(got) || got != want) {
		tlfs_err(fs->sb, "compressed unit at block %llu: cannot decompress", x->bytenr);
		return -EIO;
	}
	return 0;
}

int tlfs_ext_read(struct tlfs_fs *fs, const struct tlfs_ext *x, u64 block, unsigned int n, void *out)
{
	u8 *disk, *ram;
	int err;

	if (!tlfs_packed(x))
		return read_disk(fs, x->bytenr + block - x->first, n, out);
	disk = kvmalloc((size_t)x->disk * TLFS_BLOCK_SIZE, GFP_NOFS);
	ram = kvmalloc((size_t)x->ram * TLFS_BLOCK_SIZE, GFP_NOFS);
	err = disk && ram ? read_disk(fs, x->bytenr, x->disk, disk) : -ENOMEM;
	if (!err)
		err = tlfs_unit_decode(fs, x, disk, ram);
	if (!err)
		memcpy(out, ram + (size_t)(x->skip + block - x->first) * TLFS_BLOCK_SIZE, (size_t)n * TLFS_BLOCK_SIZE);
	kvfree(ram);
	kvfree(disk);
	return err;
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
