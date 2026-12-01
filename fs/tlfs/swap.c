// SPDX-License-Identifier: GPL-2.0
#include <linux/iomap.h>
#include <linux/pagemap.h>
#include <linux/slab.h>
#include <linux/swap.h>

#include "tlfs.h"

static u64 *own_objects(struct inode *inode, unsigned int *n)
{
	struct tlfs_inode *ti = TLFS_I(inode);
	u64 v, versions = ti->lineage ? READ_ONCE(ti->versions) : 0;
	u64 *objs = kvmalloc_array(versions + 1, sizeof(*objs), GFP_KERNEL);

	if (!objs)
		return ERR_PTR(-ENOMEM);
	objs[0] = inode->i_ino;
	*n = 1;
	for (v = 1; v <= versions; v++) {
		struct tlfs_version_item it;

		if (!tlfs_lookup_version(TLFS_BR(inode), ti->lineage, v, &it) && it.history)
			objs[(*n)++] = le64_to_cpu(it.history);
	}
	return objs;
}

static int shared_elsewhere(struct inode *inode, const u64 *objs, unsigned int nobjs)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	u64 b = 0, end = DIV_ROUND_UP(i_size_read(inode), TLFS_BLOCK_SIZE);
	int err = 0;

	while (!err && b < end) {
		struct tlfs_ext x;
		u64 phys, left;

		err = tlfs_file_extent(inode, b, &x);
		if (err == -ENOENT)
			return 0;
		if (err)
			break;
		if (x.first > b) {
			b = x.first;
			continue;
		}
		phys = x.bytenr + b - x.first;
		left = min(x.first + x.count, end) - b;
		b += left;
		while (!err && left) {
			bool shared;
			u64 run = tlfs_shared_run(fs, phys, left, &shared);

			if (shared)
				err = tlfs_held_only_by(fs, TLFS_BR(inode), phys, run, objs, nobjs);
			phys += run;
			left -= run;
		}
	}
	return err;
}

static int own_blocks(struct inode *inode)
{
	unsigned int n;
	u64 *objs = own_objects(inode, &n);
	int err = PTR_ERR_OR_ZERO(objs);

	if (!err)
		err = shared_elsewhere(inode, objs, n);
	if (!IS_ERR(objs))
		kvfree(objs);
	if (err == -EBUSY || err == -EOPNOTSUPP) {
		tlfs_err(inode->i_sb, "swap file %llu: shares blocks with another file or branch", (u64)inode->i_ino);
		return -EINVAL;
	}
	return err ?: iomap_file_unshare(inode, 0, i_size_read(inode), &tlfs_iomap_ops, &tlfs_write_ops) ?:
		      filemap_write_and_wait(inode->i_mapping);
}

int tlfs_swap_activate(struct swap_info_struct *sis, struct file *file, sector_t *span)
{
	struct inode *inode = file_inode(file);
	int err;

	if (tlfs_tier(inode) == TLFS_POLICY_FULL || tlfs_compress_set(inode) ||
	    tlfs_packed_in(inode, 0, DIV_ROUND_UP(i_size_read(inode), TLFS_BLOCK_SIZE))) {
		tlfs_err(inode->i_sb, "swap file %llu: needs chattr +C and no compression", (u64)inode->i_ino);
		return -EINVAL;
	}
	err = filemap_write_and_wait(inode->i_mapping) ?: tlfs_commit(TLFS_FS(inode->i_sb)) ?: own_blocks(inode);
	return err ?: iomap_swapfile_activate(sis, file, span, &tlfs_iomap_ops);
}
