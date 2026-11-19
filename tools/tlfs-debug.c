// SPDX-License-Identifier: GPL-2.0
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "disk.h"

static int read_super(int fd, struct tlfs_super *out)
{
	u8 block[TLFS_BLOCK_SIZE];
	int found = 0;

	for (int slot = 0; slot < TLFS_SB_SLOTS; slot++) {
		const struct tlfs_super *sb = (const struct tlfs_super *)block;

		if (read_block(fd, TLFS_SB_FIRST + slot, block) || tlfs_super_problem(sb))
			continue;
		if (!found || le64_to_cpu(sb->generation) > le64_to_cpu(out->generation)) {
			memcpy(out, block, sizeof(*out));
			found = 1;
		}
	}
	return found ? 0 : -1;
}

static int write_intent(int fd, const struct tlfs_super *sb, u64 page)
{
	u8 block[TLFS_BLOCK_SIZE];
	struct tlfs_intent *in = (struct tlfs_intent *)block;

	memset(block, 0, sizeof(block));
	in->magic = cpu_to_le32(TLFS_INTENT_MAGIC);
	in->generation = cpu_to_le64(le64_to_cpu(sb->generation) + 1);
	in->fsid = cpu_to_le64(tlfs_fsid(sb));
	in->nranges = cpu_to_le32(1);
	in->range[0].first = cpu_to_le64(page);
	in->range[0].count = cpu_to_le64(1);
	tlfs_block_seal(block);
	return write_block(fd, TLFS_INTENT(le64_to_cpu(sb->rc_pages)), block);
}

static int stale_refcount(int fd, u64 page)
{
	u8 slots[2 * TLFS_BLOCK_SIZE], block[TLFS_BLOCK_SIZE];
	struct tlfs_rc_page *rp = (struct tlfs_rc_page *)block;
	struct tlfs_super sb;
	bool rewrite;
	int best;

	if (read_super(fd, &sb) || read_block(fd, TLFS_RC_START + 2 * page, slots) ||
	    read_block(fd, TLFS_RC_START + 2 * page + 1, slots + TLFS_BLOCK_SIZE))
		return 1;
	best = tlfs_rc_choose(slots, slots + TLFS_BLOCK_SIZE, page, tlfs_fsid(&sb), le64_to_cpu(sb.generation),
			      false, 0, &rewrite);
	if (best < 0)
		return 1;
	if (write_intent(fd, &sb, page))
		return 1;
	memset(block, 0, sizeof(block));
	rp->magic = cpu_to_le32(TLFS_RC_MAGIC);
	rp->generation = cpu_to_le64(le64_to_cpu(sb.generation) + 1);
	rp->index = cpu_to_le64(page);
	rp->fsid = cpu_to_le64(tlfs_fsid(&sb));
	tlfs_block_seal(block);
	return write_block(fd, TLFS_RC_START + 2 * page + (best == 0 ? 1 : 0), block) ? 1 : 0;
}

int main(int argc, char **argv)
{
	int fd;

	if (argc != 4 || strcmp(argv[1], "stale-refcount")) {
		fprintf(stderr, "usage: tlfs-debug stale-refcount <device> <page>\n");
		return 2;
	}
	fd = open(argv[2], O_RDWR);
	if (fd < 0) {
		perror(argv[2]);
		return 2;
	}
	return stale_refcount(fd, strtoull(argv[3], NULL, 0));
}
