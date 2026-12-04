/* SPDX-License-Identifier: GPL-2.0 */
#ifndef TLFS_TOOLS_DISK_H
#define TLFS_TOOLS_DISK_H

#include <stdlib.h>

#include "../fs/tlfs/core/core.h"

struct leaf_builder {
	u8 block[TLFS_NODE_SIZE];
	unsigned int nritems;
	unsigned int data_start;
};

void leaf_init(struct leaf_builder *b, u64 bytenr, u64 generation, u64 owner);
int leaf_add(struct leaf_builder *b, const struct tlfs_key *key, const void *data, u16 size);
void leaf_finish(struct leaf_builder *b);

static inline void sort_items(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *))
{
	if (n)
		qsort(base, n, size, cmp);
}

static inline void *find_item(const void *key, const void *base, size_t n, size_t size,
			      int (*cmp)(const void *, const void *))
{
	return n ? bsearch(key, base, n, size, cmp) : NULL;
}

int open_device(const char *path, int flags);
int read_block(int fd, u64 nr, void *buf);
int read_node(int fd, u64 nr, void *buf);
int write_node(int fd, u64 nr, const void *buf);
int write_block(int fd, u64 nr, const void *buf);
int read_raw(void *ctx, u64 nr, void *buf);

extern const struct tlfs_block_ops file_block_ops;

#endif
