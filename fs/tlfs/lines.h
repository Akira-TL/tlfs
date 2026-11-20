/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _FS_TLFS_LINES_H
#define _FS_TLFS_LINES_H

#include <tlfs/ioctl.h>

#include "tlfs.h"

#define LINE_ROOM (TLFS_LINE_MAX * TLFS_LINE_PARTS)
#define EDIT_RUNS (TLFS_LINES_FILE_MAX / TLFS_BLOCK_SIZE + 1)

struct tlfs_text {
	char *buf;
	u64 len;
	u32 n;
	u32 *start;
	u32 *size;
	u64 *hash;
	u8 flags;
};

struct tlfs_order {
	u32 n;
	u32 cap;
	u64 *rec;
	u32 *line_id;
	u64 *hash;
	u8 flags;
};

struct tlfs_hunk {
	u32 old_pos;
	u32 del;
	u32 new_pos;
	u32 ins;
};

struct tlfs_plan {
	struct tlfs_text t;
	struct tlfs_order o;
	struct tlfs_hunk *hunks;
	u32 nhunks;
	bool text;
	bool prev;
};

struct tlfs_edit_job {
	struct file *file;
	struct inode *inode;
	struct tlfs_edit_file req;
	struct tlfs_edit_range *ranges;
	char *text;
	struct tlfs_plan p;
	u64 run_start[EDIT_RUNS];
	u64 run_count[EDIT_RUNS];
	u32 nruns;
	u64 version;
};

void tlfs_free_order(struct tlfs_order *o);
int tlfs_load_order(struct tlfs_fs *fs, struct tlfs_op *op, u64 lineage, u64 version, struct tlfs_order *o);
int tlfs_read_line(struct tlfs_fs *fs, struct tlfs_op *op, u64 lineage, u64 rec, char *out, u32 *len,
		   u32 *line_id);
int tlfs_fill_lines(struct tlfs_fs *fs, u64 lineage, struct tlfs_order *o);
int tlfs_add_hunk(struct tlfs_hunk **list, u32 *n, u32 *cap, struct tlfs_hunk h);

#endif
