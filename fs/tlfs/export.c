// SPDX-License-Identifier: GPL-2.0
#include <linux/exportfs.h>

#include "tlfs.h"

static bool reclaimed(struct inode *inode)
{
	struct tlfs_key key = { TLFS_ORPHAN_OBJECTID, TLFS_ORPHAN_KEY, inode->i_ino };
	__le64 value;
	u16 size;

	return TLFS_I(inode)->retired &&
	       tlfs_br_lookup(TLFS_BR(inode), &key, &value, sizeof(value), &size) == -ENOENT;
}

static struct inode *get_inode(struct super_block *sb, u64 ino, u32 generation)
{
	struct inode *inode;

	if (ino < TLFS_ROOT_INO)
		return ERR_PTR(-ESTALE);
	inode = tlfs_iget(sb, ino);
	if (IS_ERR(inode))
		return PTR_ERR(inode) == -ENOENT ? ERR_PTR(-ESTALE) : inode;
	if (reclaimed(inode) || (generation && inode->i_generation != generation)) {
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

	return d_obtain_alias(tlfs_iget_br(TLFS_BR(dir), TLFS_I(dir)->parent));
}

static int tlfs_encode_fh(struct inode *inode, u32 *fh, int *len, struct inode *parent)
{
	struct tlfs_branch *main = &TLFS_FS(inode->i_sb)->main;

	if (TLFS_BR(inode) != main || (parent && TLFS_BR(parent) != main))
		return FILEID_INVALID;
	return generic_encode_ino32_fh(inode, fh, len, parent);
}

const struct export_operations tlfs_export_ops = {
	.encode_fh = tlfs_encode_fh,
	.fh_to_dentry = tlfs_fh_to_dentry,
	.fh_to_parent = tlfs_fh_to_parent,
	.get_parent = tlfs_get_parent,
};
