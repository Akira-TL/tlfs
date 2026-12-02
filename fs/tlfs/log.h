/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _TLFS_LOG_H
#define _TLFS_LOG_H

#include "tlfs.h"

struct log_stamp {
	u64 oid;
	long stamp;
};

struct log_writer {
	struct tlfs_branch *br;
	u8 **blocks;
	unsigned int n;
	unsigned int cap;
	struct buffer_head **bhs;
	unsigned int sent;
	struct inode **held;
	unsigned int nheld;
	void **ops;
	unsigned int nops;
	struct log_stamp *stamps;
	unsigned int nstamps;
	unsigned int cap_stamps;
	int err;
};

void *tlfs_log_add(struct log_writer *w, u16 type, u64 ino, u16 payload);
int tlfs_log_extents(struct tlfs_fs *fs, struct log_writer *w, u64 ino, u64 first, u64 end);
int tlfs_csum_log(struct tlfs_fs *fs, struct log_writer *w, u64 ino, u64 bnr, u64 count);
int tlfs_csum_replay(struct tlfs_fs *fs, const struct tlfs_log_record *rec);
void tlfs_csum_logged(struct tlfs_fs *fs, const struct tlfs_log_record *rec);
int tlfs_log_inode_state(struct tlfs_fs *fs, struct log_writer *w, struct inode *inode);
int tlfs_namelog_write(struct tlfs_fs *fs, struct log_writer *w, struct inode *inode);
void tlfs_namelog_logged(struct log_writer *w);
struct namelog_replay {
	struct xarray ops;
	struct xarray inodes;
};

int tlfs_namelog_apply(struct tlfs_op *op, const struct tlfs_log_record *rec, struct namelog_replay *r);
int tlfs_namelog_settle(struct tlfs_op *op, struct namelog_replay *r);

#endif
