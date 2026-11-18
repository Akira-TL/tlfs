// SPDX-License-Identifier: GPL-2.0
#include "tlfs.h"

static int tlfs_readdir(struct file *file, struct dir_context *ctx)
{
	dir_emit_dots(file, ctx);
	return 0;
}

static struct dentry *tlfs_lookup(struct inode *dir, struct dentry *dentry, unsigned int flags)
{
	if (dentry->d_name.len > TLFS_NAME_LEN)
		return ERR_PTR(-ENAMETOOLONG);
	return d_splice_alias(NULL, dentry);
}

const struct inode_operations tlfs_dir_inode_operations = {
	.lookup = tlfs_lookup,
	.setattr = tlfs_setattr,
};

const struct file_operations tlfs_dir_operations = {
	.llseek = generic_file_llseek,
	.read = generic_read_dir,
	.iterate_shared = tlfs_readdir,
};
