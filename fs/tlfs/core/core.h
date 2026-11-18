/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _TLFS_CORE_H
#define _TLFS_CORE_H

#include "compat.h"

struct tlfs_key {
	u64 objectid;
	u8 type;
	u64 offset;
};

struct tlfs_block_ops {
	int (*get)(void *ctx, u64 bnr, const void **data, void **handle);
	void (*put)(void *ctx, void *handle);
};

int tlfs_key_cmp(const struct tlfs_key *a, const struct tlfs_key *b);
void tlfs_key_to_disk(struct tlfs_disk_key *d, const struct tlfs_key *k);
void tlfs_key_from_disk(struct tlfs_key *k, const struct tlfs_disk_key *d);

u32 tlfs_block_csum(const void *block);
void tlfs_block_seal(void *block);
bool tlfs_block_csum_ok(const void *block);

const char *tlfs_super_problem(const struct tlfs_super *sb);
const char *tlfs_node_problem(const void *block, u64 bnr, int level);

unsigned int tlfs_node_nritems(const void *block);
unsigned int tlfs_node_level(const void *block);
void tlfs_node_key(const void *block, unsigned int slot, struct tlfs_key *key);
u64 tlfs_node_child(const void *block, unsigned int slot);
const void *tlfs_item_data(const void *block, unsigned int slot, u16 *size);
int tlfs_node_search(const void *block, const struct tlfs_key *key, unsigned int *slot);

int tlfs_tree_lookup(const struct tlfs_block_ops *ops, void *ctx, u64 root, unsigned int level,
		     const struct tlfs_key *key, void *out, u16 room, u16 *size);

#endif
