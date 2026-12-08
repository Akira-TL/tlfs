/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _TLFS_CORE_GATE_H
#define _TLFS_CORE_GATE_H

#include "compat.h"

#define TLFS_GATE_GRACE 10
#define TLFS_GATE_GRACE_FILES 3
#define TLFS_GATE_IN_PLACE 8
#define TLFS_GATE_DIR_PROOF 2

enum tlfs_gate_verdict { TLFS_GATE_KEEP, TLFS_GATE_NO_HISTORY, TLFS_GATE_IN_PLACE_FILE };
enum tlfs_gate_item { TLFS_GATE_FILE, TLFS_GATE_SUBDIR, TLFS_GATE_ITEMS };

struct tlfs_gate_ring {
	u16 n[TLFS_GATE_GRACE];
	u32 young;
};

struct tlfs_gate_dir {
	u64 alloc_sec;
	u64 now_sec;
	u32 stuck;
	u32 proof;
	u32 tree_proof;
	u32 switched;
	struct tlfs_gate_ring ring[TLFS_GATE_ITEMS];
};

enum tlfs_gate_verdict tlfs_gate_file(u32 nonappend);
void tlfs_gate_dir_init(struct tlfs_gate_dir *d, u64 now_ns, u32 old_items);
void tlfs_gate_roll(struct tlfs_gate_dir *d, u64 now_ns);
void tlfs_gate_add(struct tlfs_gate_dir *d, enum tlfs_gate_item kind, u64 born_ns, u64 now_ns, int delta);
bool tlfs_gate_ready(struct tlfs_gate_dir *d, u64 now_ns);

#endif
