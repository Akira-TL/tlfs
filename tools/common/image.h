/* SPDX-License-Identifier: GPL-2.0 */
#ifndef TLFS_TOOLS_IMAGE_H
#define TLFS_TOOLS_IMAGE_H

#include "disk.h"

struct image {
	int fd;
	struct tlfs_super sb;
	u64 total;
	u64 data_start;
	unsigned int node_blocks;
	u64 generation;
	u64 fsid;
	u32 *rc;
	u8 *rc_slot;
	struct tlfs_rc_map rc_map;
	bool *fresh;
	bool *pinned;
	u8 **dirty;
	struct tlfs_root roots;
	struct tlfs_root main;
};

extern const struct tlfs_tx_ops image_tx_ops;
extern const struct tlfs_block_ops image_block_ops;

int image_open(struct image *img, const char *path, bool load_refcounts);
int image_commit(struct image *img);
void image_close(struct image *img);

#endif
