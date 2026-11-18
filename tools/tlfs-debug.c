// SPDX-License-Identifier: GPL-2.0
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "disk.h"

static int stale_refcount(int fd, u64 page)
{
	u8 block[TLFS_BLOCK_SIZE], sb[TLFS_BLOCK_SIZE];
	u64 generation = 0, best_gen = 0;
	int best = -1;

	for (int slot = 0; slot < TLFS_SB_SLOTS; slot++)
		if (!read_block(fd, TLFS_SB_FIRST + slot, sb) && !tlfs_super_problem((struct tlfs_super *)sb) &&
		    le64_to_cpu(((struct tlfs_super *)sb)->generation) > generation)
			generation = le64_to_cpu(((struct tlfs_super *)sb)->generation);
	for (int slot = 0; slot < 2; slot++) {
		struct tlfs_rc_page *p = (struct tlfs_rc_page *)block;
		u64 gen;

		if (read_block(fd, TLFS_RC_START + 2 * page + slot, block) || !tlfs_block_csum_ok(block) ||
		    le32_to_cpu(p->magic) != TLFS_RC_MAGIC)
			continue;
		gen = le64_to_cpu(p->generation);
		if (gen <= generation && (best < 0 || gen > best_gen)) {
			best = slot;
			best_gen = gen;
		}
	}
	if (!generation || best < 0)
		return 1;
	memset(block, 0, sizeof(block));
	((struct tlfs_rc_page *)block)->magic = cpu_to_le32(TLFS_RC_MAGIC);
	((struct tlfs_rc_page *)block)->generation = cpu_to_le64(generation + 1);
	((struct tlfs_rc_page *)block)->index = cpu_to_le64(page);
	tlfs_block_seal(block);
	return write_block(fd, TLFS_RC_START + 2 * page + !best, block) ? 1 : 0;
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
