// SPDX-License-Identifier: GPL-2.0
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "disk.h"

struct checker {
	int fd;
	struct tlfs_super sb;
	u64 total;
	u64 data_start;
	u64 generation;
	u32 *stored;
	u32 *found;
	unsigned char *seen;
	unsigned int problems;
};

static void report(struct checker *c, u64 bnr, const char *what)
{
	printf("block %llu: %s\n", (unsigned long long)bnr, what);
	c->problems++;
}

static int pick_super(struct checker *c)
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
		if (!found || le64_to_cpu(sb->generation) > le64_to_cpu(c->sb.generation)) {
			memcpy(&c->sb, block, sizeof(c->sb));
			found = 1;
		}
	}
	return found ? 0 : -ENOENT;
}

static void load_refcounts(struct checker *c)
{
	u8 block[TLFS_BLOCK_SIZE], best[TLFS_BLOCK_SIZE];
	u64 pages = le64_to_cpu(c->sb.rc_pages);

	for (u64 p = 0; p < pages; p++) {
		u64 best_gen = 0;
		int good = 0;

		for (u64 slot = 0; slot < 2; slot++) {
			const struct tlfs_rc_page *page = (const struct tlfs_rc_page *)block;
			u64 bnr = TLFS_RC_START + 2 * p + slot, gen;

			if (read_block(c->fd, bnr, block) || le32_to_cpu(page->magic) != TLFS_RC_MAGIC)
				continue;
			gen = le64_to_cpu(page->generation);
			if (!tlfs_block_csum_ok(block) || le64_to_cpu(page->index) != p) {
				if (gen <= c->generation)
					report(c, bnr, "damaged refcount page");
				continue;
			}
			if (gen <= c->generation && (!good || gen > best_gen)) {
				memcpy(best, block, sizeof(best));
				best_gen = gen;
				good = 1;
			}
		}
		if (!good) {
			report(c, TLFS_RC_START + 2 * p, "no valid copy of refcount page");
			continue;
		}
		for (u64 i = 0; i < TLFS_RC_PER_PAGE && p * TLFS_RC_PER_PAGE + i < c->total; i++)
			c->stored[p * TLFS_RC_PER_PAGE + i] = le32_to_cpu(((struct tlfs_rc_page *)best)->count[i]);
	}
}

static void leaf_refs(struct checker *c, u64 bnr, const void *block)
{
	for (unsigned int i = 0; i < tlfs_node_nritems(block); i++) {
		struct tlfs_key key;
		const struct tlfs_extent *ext;
		u64 first, count;
		u16 size;

		tlfs_node_key(block, i, &key);
		if (key.type != TLFS_EXTENT_KEY)
			continue;
		ext = tlfs_item_data(block, i, &size);
		if (size < sizeof(*ext)) {
			report(c, bnr, "short extent item");
			continue;
		}
		first = le64_to_cpu(ext->bytenr);
		count = le64_to_cpu(ext->blocks);
		if (!first)
			continue;
		if (first < c->data_start || first + count > c->total || first + count < first) {
			report(c, bnr, "extent outside the data area");
			continue;
		}
		for (u64 b = first; b < first + count; b++)
			c->found[b]++;
	}
}

static void walk(struct checker *c, u64 bnr, int level, const struct tlfs_key *lo, const struct tlfs_key *hi,
		 void (*leaf)(struct checker *, u64, const void *))
{
	u8 *block;
	const char *problem;
	unsigned int n;

	if (bnr < c->data_start || bnr >= c->total) {
		report(c, bnr, "pointer outside the data area");
		return;
	}
	c->found[bnr]++;
	if (c->seen[bnr])
		return;
	c->seen[bnr] = 1;
	block = malloc(TLFS_BLOCK_SIZE);
	if (!block)
		return report(c, bnr, "out of memory");
	if (read_block(c->fd, bnr, block)) {
		report(c, bnr, "unreadable");
		goto out;
	}
	if (!tlfs_block_csum_ok(block)) {
		report(c, bnr, "bad checksum");
		goto out;
	}
	problem = tlfs_node_problem(block, bnr, level);
	if (problem) {
		report(c, bnr, problem);
		goto out;
	}
	n = tlfs_node_nritems(block);
	for (unsigned int i = 0; i < n; i++) {
		struct tlfs_key k;

		tlfs_node_key(block, i, &k);
		if ((lo && tlfs_key_cmp(lo, &k) > 0) || (hi && tlfs_key_cmp(&k, hi) >= 0)) {
			report(c, bnr, "key outside the range its parent gives");
			break;
		}
	}
	if (tlfs_node_level(block)) {
		for (unsigned int i = 0; i < n; i++) {
			struct tlfs_key k, next;

			tlfs_node_key(block, i, &k);
			if (i + 1 < n)
				tlfs_node_key(block, i + 1, &next);
			walk(c, tlfs_node_child(block, i), (int)tlfs_node_level(block) - 1, i ? &k : lo,
			     i + 1 < n ? &next : hi, leaf);
		}
	} else {
		leaf_refs(c, bnr, block);
		if (leaf)
			leaf(c, bnr, block);
	}
out:
	free(block);
}

static void branch_leaf(struct checker *c, u64 bnr, const void *block)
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
			report(c, bnr, "short branch item");
			continue;
		}
		walk(c, le64_to_cpu(branch->root), branch->level, NULL, NULL, NULL);
	}
}

static void compare_refcounts(struct checker *c)
{
	char what[96];

	for (u64 b = 0; b < c->total; b++) {
		u32 want = b < c->data_start ? 1 : c->found[b];

		if (c->stored[b] == want)
			continue;
		snprintf(what, sizeof(what), "refcount %u but %u reference(s)%s", c->stored[b], want,
			 want ? "" : " (leaked)");
		report(c, b, what);
	}
}

int main(int argc, char **argv)
{
	struct checker c = { 0 };

	if (argc != 2) {
		fprintf(stderr, "usage: fsck.tlfs <device>\n");
		return 2;
	}
	c.fd = open(argv[1], O_RDONLY);
	if (c.fd < 0) {
		perror(argv[1]);
		return 2;
	}
	if (pick_super(&c)) {
		printf("no valid superblock\n");
		return 1;
	}
	c.total = le64_to_cpu(c.sb.total_blocks);
	c.generation = le64_to_cpu(c.sb.generation);
	c.data_start = TLFS_RC_START + 2 * le64_to_cpu(c.sb.rc_pages);
	c.stored = calloc(c.total, sizeof(u32));
	c.found = calloc(c.total, sizeof(u32));
	c.seen = calloc(c.total, 1);
	if (!c.stored || !c.found || !c.seen) {
		printf("out of memory\n");
		return 2;
	}
	load_refcounts(&c);
	walk(&c, le64_to_cpu(c.sb.root_tree), c.sb.root_level, NULL, NULL, branch_leaf);
	compare_refcounts(&c);
	printf("%s: %u problem(s), generation %llu\n", argv[1], c.problems, (unsigned long long)c.generation);
	return c.problems ? 1 : 0;
}
