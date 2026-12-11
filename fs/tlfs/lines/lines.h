/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _FS_TLFS_LINES_H
#define _FS_TLFS_LINES_H

#include <tlfs/ioctl.h>

#include "tlfs.h"

#define LINE_ROOM (TLFS_LINE_MAX * TLFS_LINE_PARTS)
#define EDIT_RUNS (TLFS_LINES_FILE_MAX / TLFS_BLOCK_SIZE + 1)
#define TLFS_LINE_CACHE (64ULL << 20)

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
	u64 trims;
	u64 from;
	u32 *given;
	u64 *out_rec;
	u32 *out_id;
	bool text;
	bool prev;
	bool gap;
};

struct tlfs_line_snap {
	refcount_t ref;
	struct tlfs_fs *fs;
	u64 lineage;
	u64 version;
	u64 bytes;
	struct tlfs_order o;
	struct tlfs_text t;
};

struct tlfs_conflict_rec {
	u8 kind;
	u32 base_start;
	u32 base_count;
	u32 before;
	u32 after;
	u32 *ids;
	u64 *hashes;
	u32 nlines;
	char *ours;
	u32 ours_len;
	char *theirs;
	u32 theirs_len;
	u64 id;
};

struct tlfs_edit_job {
	struct file *file;
	struct inode *inode;
	struct tlfs_edit_file req;
	struct tlfs_edit_range *ranges;
	char *text;
	u32 *ids;
	struct tlfs_plan p;
	struct tlfs_line_snap *snap;
	u64 run_start[EDIT_RUNS];
	u64 run_count[EDIT_RUNS];
	u32 nruns;
	u64 version;
	u64 base;
	u64 undo_lo;
	u64 undo_hi;
	struct tlfs_conflict_rec *conflicts;
	u32 nconflicts;
	bool loaded;
	bool inl;
};

void tlfs_free_order(struct tlfs_order *o);
void tlfs_free_text(struct tlfs_text *t);
int tlfs_text_split(struct tlfs_text *t);
void tlfs_free_plan(struct tlfs_plan *p);
int tlfs_line_diff(const struct tlfs_order *o, const struct tlfs_text *t, struct tlfs_hunk **list, u32 *count);
int tlfs_line_diff_range(const u64 *a, u32 as, u32 ae, const u64 *b, u32 bs, u32 be, struct tlfs_hunk **list,
			 u32 *count, u32 *cap);
int tlfs_line_state_read(struct tlfs_branch *br, struct tlfs_op *op, u64 lineage, struct tlfs_line_state *st);
int tlfs_line_state_put(struct tlfs_op *op, u64 lineage, const struct tlfs_line_state *st);
int tlfs_op_store_plan(struct tlfs_op *op, u64 lineage, u64 v, struct tlfs_plan *p, struct tlfs_line_state *st);
int tlfs_op_set_lines_flag(struct tlfs_op *op, u64 lineage, u64 version, u64 first_rec);
int tlfs_op_drop_old_history(struct tlfs_op *op, u64 lineage, u64 upto);
int tlfs_cmp_u64(const void *a, const void *b);
int tlfs_cmp_u32(const void *a, const void *b);
u32 *tlfs_sorted_ids(const struct tlfs_order *o);
bool tlfs_has_id(const u32 *sorted, u32 n, u32 id);
s32 *tlfs_map_ids(const struct tlfs_order *from, const struct tlfs_order *to);
int tlfs_load_order(struct tlfs_branch *br, struct tlfs_op *op, u64 lineage, u64 version, struct tlfs_order *o);
int tlfs_read_line(struct tlfs_branch *br, struct tlfs_op *op, u64 lineage, u64 rec, char *out, u32 *len,
		   u32 *line_id);
int tlfs_fill_lines(struct tlfs_branch *br, struct tlfs_op *op, u64 lineage, struct tlfs_order *o);
int tlfs_fill_text(struct tlfs_branch *br, u64 lineage, struct tlfs_order *o, struct tlfs_text *t, u64 room);
int tlfs_snap_get(struct inode *inode, u64 lineage, u64 version, u64 size, struct tlfs_line_snap **out);
void tlfs_snap_put(struct tlfs_line_snap *s);
int tlfs_snap_order(const struct tlfs_line_snap *s, struct tlfs_order *o);
void tlfs_snap_plan(struct inode *inode, u64 lineage, u64 version, struct tlfs_plan *p);
int tlfs_content_prepare(struct inode *inode, char *content, u64 size, u64 target, struct tlfs_edit_job **out);
int tlfs_op_apply_content(struct tlfs_op *op, struct tlfs_edit_job *job);
void tlfs_content_done(struct tlfs_edit_job *job);
int tlfs_revert_dir(struct file *file, u32 by, u64 target, const struct tlfs_point *at, struct tlfs_revert_arg *arg);
char *tlfs_assemble_lines(struct tlfs_branch *br, u64 lineage, u64 version, u64 size);
int tlfs_add_hunk(struct tlfs_hunk **list, u32 *n, u32 *cap, struct tlfs_hunk h);
int tlfs_merge(struct tlfs_branch *br, u64 lineage, struct tlfs_edit_job *f, struct tlfs_order *base,
	       struct tlfs_order *cur);
void tlfs_free_conflicts(struct tlfs_edit_job *f);
int tlfs_op_put_conflicts(struct tlfs_op *op, u64 lineage, struct tlfs_edit_job *f, u64 group);
int tlfs_op_resolve_touched(struct tlfs_op *op, struct inode *inode, u64 lineage, u64 version, u64 base);
int tlfs_op_reopen_conflicts(struct tlfs_op *op, struct inode *inode, u64 lineage, u64 lo, u64 hi);
int tlfs_read_conflict(struct tlfs_branch *br, struct tlfs_op *op, u64 lineage, u64 id, u8 **out, u64 *size);
int tlfs_op_set_conflict(struct tlfs_op *op, u64 lineage, u64 id, u8 state, u64 resolver);
int tlfs_conflict_area(const struct tlfs_conflict *h, const struct tlfs_order *o, u32 *start, u32 *count);

#endif
