/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _FS_TLFS_H
#define _FS_TLFS_H

#include <linux/buffer_head.h>
#include <linux/fs.h>
#include <linux/mutex.h>
#include <linux/rwsem.h>
#include <linux/workqueue.h>
#include <linux/xarray.h>

#include "core/core.h"

#define TLFS_COMMIT_SECS 5

enum { BH_TlfsChecked = BH_PrivateStart };
BUFFER_FNS(TlfsChecked, tlfs_checked)

struct tlfs_tree {
	struct rw_semaphore lock;
	struct tlfs_root root;
	bool moved;
};

struct tlfs_fs {
	struct super_block *sb;
	struct tlfs_super super;

	struct rw_semaphore commit_lock;
	u64 committed;
	u64 generation;
	bool changed;
	int error;
	struct delayed_work commit_work;

	struct tlfs_tree roots;
	struct tlfs_tree main;

	struct mutex alloc_lock;
	u64 total_blocks;
	u64 free_blocks;
	u64 rc_pages;
	u64 data_start;
	u64 next_ino;
	u64 alloc_hint;
	u32 *rc;
	u8 *rc_slot;
	unsigned long *rc_dirty;
	unsigned long *fresh;
	unsigned long *pinned;

	struct xarray dirty;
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
extern const struct tlfs_tx_ops tlfs_tx_ops;
extern const struct inode_operations tlfs_dir_inode_operations;
extern const struct file_operations tlfs_dir_operations;

int tlfs_tx_load(struct tlfs_fs *fs);
void tlfs_tx_free(struct tlfs_fs *fs);
int tlfs_tx_begin(struct tlfs_fs *fs);
void tlfs_tx_end(struct tlfs_fs *fs);
int tlfs_commit(struct tlfs_fs *fs);
void tlfs_commit_work(struct work_struct *work);
void tlfs_abort(struct tlfs_fs *fs, int err);

struct inode *tlfs_iget(struct super_block *sb, u64 ino);
int tlfs_write_inode_item(struct inode *inode);
int tlfs_setattr(struct mnt_idmap *idmap, struct dentry *dentry, struct iattr *attr);
struct inode *tlfs_alloc_inode(struct super_block *sb);
void tlfs_free_inode(struct inode *inode);
int tlfs_inode_cache_init(void);
void tlfs_inode_cache_exit(void);

#endif
