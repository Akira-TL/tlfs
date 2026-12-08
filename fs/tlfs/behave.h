/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _TLFS_BEHAVE_H
#define _TLFS_BEHAVE_H

#include <linux/llist.h>
#include <linux/spinlock.h>

#include "core/behave.h"
#include "core/gate.h"

struct tlfs_behave {
	struct llist_node link;
	struct inode *inode;
	unsigned long queued;
	spinlock_t lock;
	union {
		struct {
			struct tlfs_file_behave file;
			u8 verdict;
		};
		struct {
			struct tlfs_dir_behave dir;
			struct tlfs_gate_dir gate;
			bool decided;
		};
	};
};

struct tlfs_behave *tlfs_behave_get(struct inode *inode);
void tlfs_behave_activate(struct tlfs_behave *b, bool burst);
void tlfs_gate_prepare(struct inode *dir, int files, int dirs);
void tlfs_gate_item(struct inode *dir, struct inode *child, int delta);
void tlfs_gate_written(struct file *file, struct tlfs_behave *b, bool nonappend);
struct tlfs_behave *tlfs_gate_judge(struct tlfs_behave *b, struct inode *inode);
void tlfs_gate_entry(struct inode *dir, struct inode *child, int delta);
void tlfs_gate_rename(struct inode *od, struct inode *nd, struct inode *old, struct inode *new, bool exchange);

#endif
