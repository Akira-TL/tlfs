// SPDX-License-Identifier: GPL-2.0
#include <linux/blkdev.h>
#include <linux/fs_context.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/statfs.h>

#include "tlfs.h"

static int bh_get(void *ctx, u64 bnr, const void **data, void **handle)
{
	struct super_block *sb = ctx;
	struct buffer_head *bh;

	if (bnr >= TLFS_FS(sb)->total_blocks)
		return -EUCLEAN;
	bh = sb_bread(sb, bnr);
	if (!bh)
		return -EIO;
	if (!tlfs_block_csum_ok(bh->b_data)) {
		brelse(bh);
		return -EUCLEAN;
	}
	*data = bh->b_data;
	*handle = bh;
	return 0;
}

static void bh_put(void *ctx, void *handle)
{
	brelse(handle);
}

const struct tlfs_block_ops tlfs_bh_ops = { .get = bh_get, .put = bh_put };

static int read_super(struct super_block *sb, struct tlfs_fs *fs)
{
	struct tlfs_super best;
	bool found = false;
	unsigned int slot;

	for (slot = 0; slot < TLFS_SB_SLOTS; slot++) {
		struct buffer_head *bh = sb_bread(sb, TLFS_SB_FIRST + slot);
		const struct tlfs_super *disk;
		const char *problem;

		if (!bh)
			continue;
		disk = (const struct tlfs_super *)bh->b_data;
		problem = tlfs_super_problem(disk);
		if (problem && le32_to_cpu(disk->magic) == TLFS_SUPER_MAGIC)
			tlfs_err(sb, "superblock slot %u: %s", slot, problem);
		if (!problem && (!found || le64_to_cpu(disk->generation) > le64_to_cpu(best.generation))) {
			memcpy(&best, disk, sizeof(best));
			found = true;
		}
		brelse(bh);
	}
	if (!found) {
		tlfs_err(sb, "no valid superblock");
		return -EINVAL;
	}
	fs->generation = le64_to_cpu(best.generation);
	fs->total_blocks = le64_to_cpu(best.total_blocks);
	fs->free_blocks = le64_to_cpu(best.free_blocks);
	fs->root_tree = le64_to_cpu(best.root_tree);
	fs->root_level = best.root_level;
	if (fs->total_blocks > sb_bdev_nr_blocks(sb)) {
		tlfs_err(sb, "file system is larger than the device");
		return -EINVAL;
	}
	return 0;
}

static int find_main_branch(struct super_block *sb, struct tlfs_fs *fs)
{
	struct tlfs_key key = { TLFS_MAIN_BRANCH, TLFS_BRANCH_KEY, 0 };
	struct tlfs_branch_item branch;
	u16 size;
	int err;

	err = tlfs_tree_lookup(&tlfs_bh_ops, sb, fs->root_tree, fs->root_level, &key, &branch,
			       sizeof(branch), &size);
	if (!err && size != sizeof(branch))
		err = -EUCLEAN;
	if (err) {
		tlfs_err(sb, "root tree at block %llu: cannot read the main branch (%d)", fs->root_tree, err);
		return err == -ENOENT ? -EUCLEAN : err;
	}
	fs->main_root = le64_to_cpu(branch.root);
	fs->main_level = branch.level;
	return 0;
}

static int tlfs_statfs(struct dentry *dentry, struct kstatfs *buf)
{
	struct super_block *sb = dentry->d_sb;
	struct tlfs_fs *fs = TLFS_FS(sb);

	buf->f_type = TLFS_SUPER_MAGIC;
	buf->f_bsize = TLFS_BLOCK_SIZE;
	buf->f_blocks = fs->total_blocks;
	buf->f_bfree = fs->free_blocks;
	buf->f_bavail = fs->free_blocks;
	buf->f_namelen = TLFS_NAME_LEN;
	buf->f_fsid = u64_to_fsid(huge_encode_dev(sb->s_bdev->bd_dev));
	return 0;
}

static void tlfs_put_super(struct super_block *sb)
{
	kfree(sb->s_fs_info);
	sb->s_fs_info = NULL;
}

static const struct super_operations tlfs_super_ops = {
	.alloc_inode = tlfs_alloc_inode,
	.free_inode = tlfs_free_inode,
	.statfs = tlfs_statfs,
	.put_super = tlfs_put_super,
};

static int tlfs_fill_super(struct super_block *sb, struct fs_context *fc)
{
	struct tlfs_fs *fs;
	struct inode *root;
	int err;

	if (!sb_set_blocksize(sb, TLFS_BLOCK_SIZE)) {
		tlfs_err(sb, "device does not support %u-byte blocks", TLFS_BLOCK_SIZE);
		return -EINVAL;
	}
	fs = kzalloc(sizeof(*fs), GFP_KERNEL);
	if (!fs)
		return -ENOMEM;
	fs->sb = sb;
	sb->s_fs_info = fs;
	sb->s_magic = TLFS_SUPER_MAGIC;
	sb->s_op = &tlfs_super_ops;
	sb->s_maxbytes = MAX_LFS_FILESIZE;
	sb->s_time_gran = 1;
	sb->s_flags |= SB_RDONLY;
	err = read_super(sb, fs);
	if (!err)
		err = find_main_branch(sb, fs);
	if (err)
		return err;
	root = tlfs_iget(sb, TLFS_ROOT_INO);
	if (IS_ERR(root))
		return PTR_ERR(root);
	sb->s_root = d_make_root(root);
	return sb->s_root ? 0 : -ENOMEM;
}

static int tlfs_get_tree(struct fs_context *fc)
{
	return get_tree_bdev(fc, tlfs_fill_super);
}

static const struct fs_context_operations tlfs_context_ops = {
	.get_tree = tlfs_get_tree,
};

static int tlfs_init_fs_context(struct fs_context *fc)
{
	fc->ops = &tlfs_context_ops;
	return 0;
}

static struct file_system_type tlfs_fs_type = {
	.owner = THIS_MODULE,
	.name = "tlfs",
	.init_fs_context = tlfs_init_fs_context,
	.kill_sb = kill_block_super,
	.fs_flags = FS_REQUIRES_DEV,
};
MODULE_ALIAS_FS("tlfs");

static int __init tlfs_init(void)
{
	int err = tlfs_inode_cache_init();

	if (err)
		return err;
	err = register_filesystem(&tlfs_fs_type);
	if (err)
		tlfs_inode_cache_exit();
	return err;
}

static void __exit tlfs_exit(void)
{
	unregister_filesystem(&tlfs_fs_type);
	tlfs_inode_cache_exit();
}

module_init(tlfs_init);
module_exit(tlfs_exit);
MODULE_DESCRIPTION("tlfs: a file system with per-file versions, line management and system worktrees");
MODULE_LICENSE("GPL");
