// SPDX-License-Identifier: GPL-2.0
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../tools/disk.h"

#define MAX_TARGETS 65536

static u64 state;

static u64 rnd(void)
{
	state ^= state << 13;
	state ^= state >> 7;
	state ^= state << 17;
	return state;
}

static u64 below(u64 n)
{
	return n ? rnd() % n : 0;
}

static int pick_super(int fd, struct tlfs_super *out)
{
	u8 block[TLFS_BLOCK_SIZE];
	int found = 0;

	for (u64 slot = 1; slot <= 2; slot++) {
		const struct tlfs_super *sb = (const struct tlfs_super *)block;

		if (read_block(fd, slot, block) || !tlfs_block_csum_ok(block) || tlfs_super_problem(sb))
			continue;
		if (!found || le64_to_cpu(sb->generation) > le64_to_cpu(out->generation))
			memcpy(out, sb, sizeof(*out));
		found = 1;
	}
	return found ? 0 : -1;
}

static unsigned int collect(int fd, const struct tlfs_super *sb, u64 *targets)
{
	u64 rc_pages = le64_to_cpu(sb->rc_pages), total = le64_to_cpu(sb->total_blocks);
	u64 data = TLFS_DATA_START(rc_pages);
	u8 block[TLFS_BLOCK_SIZE];
	unsigned int n = 0;

	for (u64 b = 1; b < data && n < MAX_TARGETS; b++)
		targets[n++] = b;
	for (u64 b = data; b < total && n < MAX_TARGETS; b++) {
		const struct tlfs_node_header *h = (const struct tlfs_node_header *)block;

		if (!read_block(fd, b, block) && le32_to_cpu(h->magic) == TLFS_NODE_MAGIC && tlfs_block_csum_ok(block))
			targets[n++] = b;
	}
	return n;
}

static void mutate(u8 *block, bool reseal)
{
	unsigned int changes = 1 + below(8);

	for (unsigned int i = 0; i < changes; i++) {
		unsigned int at = 4 + below(TLFS_BLOCK_SIZE - 4);

		switch (below(4)) {
		case 0:
			block[at] ^= 1u << below(8);
			break;
		case 1:
			block[at] = rnd();
			break;
		case 2:
			block[at] = below(2) ? 0 : 0xff;
			break;
		default:
			if (at + 8 <= TLFS_BLOCK_SIZE)
				memset(block + at, 0, 8);
		}
	}
	if (reseal)
		tlfs_block_seal(block);
}

int main(int argc, char **argv)
{
	static u64 targets[MAX_TARGETS];
	u8 block[TLFS_BLOCK_SIZE];
	struct tlfs_super sb;
	unsigned int n, blocks;
	int fd;

	if (argc != 3) {
		fprintf(stderr, "usage: tlfs-fuzz <device> <seed>\n");
		return 2;
	}
	state = strtoull(argv[2], NULL, 0) * 2654435761ULL + 1;
	fd = open(argv[1], O_RDWR);
	if (fd < 0 || pick_super(fd, &sb)) {
		perror(argv[1]);
		return 2;
	}
	n = collect(fd, &sb, targets);
	blocks = 1 + below(4);
	for (unsigned int i = 0; i < blocks && n; i++) {
		u64 b = targets[below(n)];
		bool reseal = below(10) < 8;

		if (read_block(fd, b, block))
			return 1;
		mutate(block, reseal);
		if (write_block(fd, b, block))
			return 1;
		printf("tlfs-fuzz: seed %s block %llu%s\n", argv[2], (unsigned long long)b, reseal ? " resealed" : "");
	}
	fsync(fd);
	close(fd);
	return 0;
}
