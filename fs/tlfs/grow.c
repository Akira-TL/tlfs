// SPDX-License-Identifier: GPL-2.0
#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/capability.h>
#include <linux/uaccess.h>

#include <tlfs/ioctl.h>

#include "tlfs.h"

static int write_region(struct tlfs_fs *fs, u64 at, u64 first, u64 pages)
{
	u64 b;

	for (b = at; b < at + TLFS_REGION_BLOCKS(pages); b++) {
		struct buffer_head *bh = sb_getblk(fs->sb, b);

		if (!bh)
			return -ENOMEM;
		lock_buffer(bh);
		memset(bh->b_data, 0, TLFS_BLOCK_SIZE);
		if (b == at) {
			struct tlfs_rc_region *r = (struct tlfs_rc_region *)bh->b_data;

			r->magic = cpu_to_le32(TLFS_REGION_MAGIC);
			r->fsid = cpu_to_le64(fs->fsid);
			r->first_page = cpu_to_le64(first);
			r->pages = cpu_to_le64(pages);
			r->prev = fs->super.rc_ext;
			tlfs_block_seal(r);
		}
		set_buffer_uptodate(bh);
		unlock_buffer(bh);
		mark_buffer_dirty(bh);
		brelse(bh);
		cond_resched();
	}
	return sync_blockdev(fs->sb->s_bdev);
}

static int grow(struct tlfs_fs *fs, u64 blocks)
{
	u64 old = fs->total_blocks, device = bdev_nr_bytes(fs->sb->s_bdev) >> TLFS_BLOCK_SHIFT, pages, at;
	struct buffer_head *bh;
	int err;

	if (blocks < old || blocks > device)
		return -EINVAL;
	if (blocks == old)
		return 0;
	pages = TLFS_RC_PAGES(blocks) - fs->rc_map.pages;
	at = pages ? old : 0;
	if (pages && at + TLFS_REGION_BLOCKS(pages) >= blocks)
		return -EINVAL;
	bh = sb_bread(fs->sb, blocks - 1);
	if (!bh)
		return -EIO;
	brelse(bh);
	err = pages ? write_region(fs, at, fs->rc_map.pages, pages) : 0;
	if (!err)
		err = tlfs_tx_begin(fs);
	if (err)
		return err;
	err = tlfs_space_grow(fs, blocks, at, pages);
	if (!err) {
		fs->super.total_blocks = cpu_to_le64(blocks);
		if (pages) {
			fs->super.rc_ext = cpu_to_le64(at);
			tlfs_set_feature(fs, &fs->super.feature_incompat, TLFS_FEATURE_INCOMPAT_GROWN);
		}
		fs->changed = true;
	}
	tlfs_tx_end(fs);
	return err ?: tlfs_commit(fs);
}

long tlfs_resize_ioctl(struct file *file, void __user *uarg)
{
	struct tlfs_fs *fs = TLFS_FS(file_inode(file)->i_sb);
	struct tlfs_resize_arg arg;
	int err;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	err = mnt_want_write_file(file);
	if (err)
		return err;
	mutex_lock(&fs->grow_lock);
	err = grow(fs, arg.blocks ?: bdev_nr_bytes(fs->sb->s_bdev) >> TLFS_BLOCK_SHIFT);
	arg.blocks = fs->total_blocks;
	mutex_unlock(&fs->grow_lock);
	mnt_drop_write_file(file);
	if (!err && copy_to_user(uarg, &arg, sizeof(arg)))
		err = -EFAULT;
	return err;
}
