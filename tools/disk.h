/* SPDX-License-Identifier: GPL-2.0 */
#ifndef TLFS_TOOLS_DISK_H
#define TLFS_TOOLS_DISK_H

#include "../fs/tlfs/core/core.h"

struct leaf_builder {
	u8 block[TLFS_BLOCK_SIZE];
	unsigned int nritems;
	unsigned int data_start;
};

void leaf_init(struct leaf_builder *b, u64 bytenr, u64 generation, u64 owner);
int leaf_add(struct leaf_builder *b, const struct tlfs_key *key, const void *data, u16 size);
void leaf_finish(struct leaf_builder *b);

int read_block(int fd, u64 nr, void *buf);
int write_block(int fd, u64 nr, const void *buf);

extern const struct tlfs_block_ops file_block_ops;

#endif
