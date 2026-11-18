/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _FS_TLFS_H
#define _FS_TLFS_H

#include <linux/buffer_head.h>
#include <linux/fs.h>

#include "core/core.h"

struct tlfs_fs {
	struct super_block *sb;
	u64 generation;
	u64 total_blocks;
	u64 free_blocks;
	u64 root_tree;
	u8 root_level;
	u64 main_root;
	u8 main_level;
};

struct tlfs_inode {
	struct inode vfs;
	u64 parent;
	u64 dir_seq;
};

static inline struct tlfs_fs *TLFS_FS(struct super_block *sb)
{
	return sb->s_fs_info;
}

static inline struct tlfs_inode *TLFS_I(struct inode *inode)
{
	return container_of(inode, struct tlfs_inode, vfs);
}

#define tlfs_err(sb, fmt, ...) pr_err("tlfs (%s): " fmt "\n", (sb)->s_id, ##__VA_ARGS__)

extern const struct tlfs_block_ops tlfs_bh_ops;
extern const struct inode_operations tlfs_dir_inode_operations;
extern const struct file_operations tlfs_dir_operations;

struct inode *tlfs_iget(struct super_block *sb, u64 ino);
struct inode *tlfs_alloc_inode(struct super_block *sb);
void tlfs_free_inode(struct inode *inode);
int tlfs_inode_cache_init(void);
void tlfs_inode_cache_exit(void);

#endif
