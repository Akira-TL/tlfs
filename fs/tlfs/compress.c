// SPDX-License-Identifier: GPL-2.0
#include <linux/buffer_head.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/zstd.h>

#include "tlfs.h"

static int read_disk(struct tlfs_fs *fs, u64 bnr, unsigned int n, u8 *buf)
{
	u64 *sums = tlfs_csum_fetch(fs, bnr, n);
	int err = PTR_ERR_OR_ZERO(sums);
	unsigned int i;

	for (i = 0; !err && i < n; i++) {
		struct buffer_head *bh = sb_bread(fs->sb, bnr + i);

		if (!bh) {
			err = -EIO;
			break;
		}
		memcpy(buf + (size_t)i * TLFS_BLOCK_SIZE, bh->b_data, TLFS_BLOCK_SIZE);
		brelse(bh);
		if (sums && !tlfs_csum_ok(sums[i], buf + (size_t)i * TLFS_BLOCK_SIZE)) {
			tlfs_err(fs->sb, "data checksum mismatch at block %llu", bnr + i);
			err = -EIO;
		}
	}
	if (!IS_ERR_OR_NULL(sums))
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

int tlfs_unit_read(struct tlfs_fs *fs, const struct tlfs_ext *x, void *ram)
{
	if (!IS_ENABLED(CONFIG_ZSTD_DECOMPRESS))
		return -EOPNOTSUPP;
	return unit_read(fs, x, ram);
}

int tlfs_ext_read_block(struct tlfs_fs *fs, const struct tlfs_ext *x, u64 block, void *out)
{
	u8 *ram;
	int err;

	if (!tlfs_packed(x))
		return read_disk(fs, x->bytenr + block - x->first, 1, out);
	ram = kvmalloc((size_t)x->ram * TLFS_BLOCK_SIZE, GFP_NOFS);
	err = ram ? tlfs_unit_read(fs, x, ram) : -ENOMEM;
	if (!err)
		memcpy(out, ram + (size_t)(x->skip + block - x->first) * TLFS_BLOCK_SIZE, TLFS_BLOCK_SIZE);
	kvfree(ram);
	return err;
}
