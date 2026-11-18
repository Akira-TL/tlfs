// SPDX-License-Identifier: GPL-2.0
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "disk.h"

struct checker {
	int fd;
	u64 total;
	u64 generation;
	unsigned int problems;
};

static void report(struct checker *c, u64 bnr, const char *what)
{
	printf("block %llu: %s\n", (unsigned long long)bnr, what);
	c->problems++;
}

static int pick_super(struct checker *c, struct tlfs_super *out)
{
	u8 block[TLFS_BLOCK_SIZE];
	int found = 0;

	for (u64 slot = 0; slot < TLFS_SB_SLOTS; slot++) {
		const struct tlfs_super *sb = (const struct tlfs_super *)block;
		const char *problem;

		if (read_block(c->fd, TLFS_SB_FIRST + slot, block))
			continue;
		problem = tlfs_super_problem(sb);
		if (problem) {
			if (le32_to_cpu(sb->magic) == TLFS_SUPER_MAGIC)
				report(c, TLFS_SB_FIRST + slot, problem);
			continue;
		}
		if (!found || le64_to_cpu(sb->generation) > le64_to_cpu(out->generation)) {
			memcpy(out, block, sizeof(*out));
			found = 1;
		}
	}
	return found ? 0 : -ENOENT;
}

static void check_refcounts(struct checker *c, const struct tlfs_super *sb)
{
	u8 block[TLFS_BLOCK_SIZE];
	u64 pages = le64_to_cpu(sb->rc_pages);

	for (u64 p = 0; p < pages; p++) {
		int good = 0;

		for (u64 slot = 0; slot < 2; slot++) {
			const struct tlfs_rc_page *page = (const struct tlfs_rc_page *)block;
			u64 bnr = TLFS_RC_START + 2 * p + slot;

			if (read_block(c->fd, bnr, block))
				continue;
			if (le32_to_cpu(page->magic) != TLFS_RC_MAGIC)
				continue;
			if (!tlfs_block_csum_ok(block) || le64_to_cpu(page->index) != p)
				report(c, bnr, "damaged refcount page");
			else if (le64_to_cpu(page->generation) <= c->generation)
				good = 1;
		}
		if (!good)
			report(c, TLFS_RC_START + 2 * p, "no valid copy of refcount page");
	}
}

static void walk(struct checker *c, u64 bnr, int level, void (*leaf)(struct checker *, const void *))
{
	u8 *block = malloc(TLFS_BLOCK_SIZE);
	const char *problem;

	if (!block)
		return report(c, bnr, "out of memory");
	if (bnr >= c->total) {
		report(c, bnr, "pointer outside the device");
	} else if (read_block(c->fd, bnr, block)) {
		report(c, bnr, "unreadable");
	} else if ((problem = tlfs_node_problem(block, bnr, level))) {
		report(c, bnr, problem);
	} else if (tlfs_node_level(block)) {
		for (unsigned int i = 0; i < tlfs_node_nritems(block); i++)
			walk(c, tlfs_node_child(block, i), (int)tlfs_node_level(block) - 1, leaf);
	} else if (leaf) {
		leaf(c, block);
	}
	free(block);
}

static void branch_leaf(struct checker *c, const void *block)
{
	for (unsigned int i = 0; i < tlfs_node_nritems(block); i++) {
		struct tlfs_key key;
		const struct tlfs_branch_item *branch;
		u16 size;

		tlfs_node_key(block, i, &key);
		if (key.type != TLFS_BRANCH_KEY)
			continue;
		branch = tlfs_item_data(block, i, &size);
		if (size < sizeof(*branch)) {
			report(c, le64_to_cpu(((const struct tlfs_node_header *)block)->bytenr), "short branch item");
			continue;
		}
		walk(c, le64_to_cpu(branch->root), branch->level, NULL);
	}
}

int main(int argc, char **argv)
{
	struct checker c = { 0 };
	struct tlfs_super sb = { 0 };

	if (argc != 2) {
		fprintf(stderr, "usage: fsck.tlfs <device>\n");
		return 2;
	}
	c.fd = open(argv[1], O_RDONLY);
	if (c.fd < 0) {
		perror(argv[1]);
		return 2;
	}
	if (pick_super(&c, &sb)) {
		printf("no valid superblock\n");
		return 1;
	}
	c.total = le64_to_cpu(sb.total_blocks);
	c.generation = le64_to_cpu(sb.generation);
	check_refcounts(&c, &sb);
	walk(&c, le64_to_cpu(sb.root_tree), sb.root_level, branch_leaf);
	printf("%s: %u problem(s), generation %llu\n", argv[1], c.problems, (unsigned long long)c.generation);
	return c.problems ? 1 : 0;
}
