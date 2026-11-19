// SPDX-License-Identifier: GPL-2.0
#include <linux/exportfs.h>

#include "tlfs.h"

static struct inode *get_inode(struct super_block *sb, u64 ino, u32 generation)
{
	struct inode *inode;

	if (ino < TLFS_ROOT_INO)
		return ERR_PTR(-ESTALE);
	inode = tlfs_iget(sb, ino);
	if (IS_ERR(inode))
		return PTR_ERR(inode) == -ENOENT ? ERR_PTR(-ESTALE) : inode;
	if (generation && inode->i_generation != generation) {
		iput(inode);
		return ERR_PTR(-ESTALE);
	}
	return inode;
}

static struct dentry *tlfs_fh_to_dentry(struct super_block *sb, struct fid *fid, int len, int type)
{
	return generic_fh_to_dentry(sb, fid, len, type, get_inode);
}

static struct dentry *tlfs_fh_to_parent(struct super_block *sb, struct fid *fid, int len, int type)
{
	return generic_fh_to_parent(sb, fid, len, type, get_inode);
}

static struct dentry *tlfs_get_parent(struct dentry *child)
{
	struct inode *dir = d_inode(child);

	return d_obtain_alias(tlfs_iget(dir->i_sb, TLFS_I(dir)->parent));
}

const struct export_operations tlfs_export_ops = {
	.encode_fh = generic_encode_ino32_fh,
	.fh_to_dentry = tlfs_fh_to_dentry,
	.fh_to_parent = tlfs_fh_to_parent,
	.get_parent = tlfs_get_parent,
};
