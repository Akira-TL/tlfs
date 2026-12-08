/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _TLFS_CORE_BEHAVE_H
#define _TLFS_CORE_BEHAVE_H

#include "compat.h"

enum tlfs_write_kind { TLFS_WRITE_APPEND, TLFS_WRITE_SEQUENTIAL, TLFS_WRITE_TAIL, TLFS_WRITE_OVERWRITE,
		       TLFS_WRITE_EXTEND, TLFS_WRITE_KINDS };
enum tlfs_child_kind { TLFS_CHILD_FILE, TLFS_CHILD_DIR, TLFS_CHILD_KINDS };
enum tlfs_rename_kind { TLFS_RENAME_IN, TLFS_RENAME_OUT, TLFS_RENAME_WITHIN, TLFS_RENAME_KINDS };

#define TLFS_SIZE_BUCKETS 7
#define TLFS_JUMP_BUCKETS 6
#define TLFS_GAP_BUCKETS 5
#define TLFS_AGE_BUCKETS 5
#define TLFS_GONE_SIZE_BUCKETS 4
#define TLFS_WINDOW_SHIFT 24
#define TLFS_BURST 32
#define TLFS_SHAPE_LATE 1
#define TLFS_SHAPE_REWRITE 2

struct tlfs_file_behave {
	u64 last_start;
	u64 last_end;
	u64 last_ns;
	u32 nonappend;
	u8 told;
	u16 kinds[TLFS_WRITE_KINDS];
	u16 sizes[TLFS_SIZE_BUCKETS];
	u16 jumps[TLFS_JUMP_BUCKETS];
	u16 gaps[TLFS_GAP_BUCKETS];
	u16 fsyncs;
	u16 truncates;
	u16 window_moves;
};

struct tlfs_rules {
	u64 last_end;
	u64 since_ns;
	u32 seen;
	u32 hits;
};

struct tlfs_dir_behave {
	u64 last_ns;
	s32 net;
	u16 grew;
	u16 made[TLFS_CHILD_KINDS];
	u16 gone[TLFS_CHILD_KINDS];
	u16 ages[TLFS_AGE_BUCKETS];
	u16 gone_sizes[TLFS_GONE_SIZE_BUCKETS];
	u16 renames[TLFS_RENAME_KINDS];
	u16 gaps[TLFS_GAP_BUCKETS];
	u16 late;
	u16 rewritten;
	u16 churning;
};

unsigned int tlfs_bucket(u64 v, const u64 *edges, unsigned int n);
enum tlfs_write_kind tlfs_write_kind(const struct tlfs_file_behave *b, u64 pos, u64 len, u64 size);
unsigned int tlfs_file_write(struct tlfs_file_behave *b, u64 now_ns, u64 pos, u64 len, u64 size, u64 age_ns);
void tlfs_file_fsync(struct tlfs_file_behave *b, u64 now_ns);
void tlfs_file_truncate(struct tlfs_file_behave *b, u64 now_ns);
void tlfs_file_tick(struct tlfs_file_behave *b);
bool tlfs_dir_made(struct tlfs_dir_behave *b, u64 now_ns, enum tlfs_child_kind kind);
bool tlfs_dir_gone(struct tlfs_dir_behave *b, u64 now_ns, enum tlfs_child_kind kind, u64 age_ns, u64 size);
void tlfs_dir_shapes(struct tlfs_dir_behave *b, unsigned int shapes);
void tlfs_dir_renamed(struct tlfs_dir_behave *b, u64 now_ns, enum tlfs_rename_kind kind);
void tlfs_dir_tick(struct tlfs_dir_behave *b);
bool tlfs_rule_scattered(struct tlfs_rules *r, u64 pos, u64 len, u64 size);
bool tlfs_rule_random(struct tlfs_rules *r, u64 now_ns, u64 size);
bool tlfs_rule_created(struct tlfs_rules *r);
void tlfs_rule_removed(struct tlfs_rules *r, u64 age_ns, u64 size);

#endif
