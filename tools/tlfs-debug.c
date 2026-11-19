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

static void dump_block(const u8 *block, u64 bnr)
{
	const struct tlfs_log_block *lb = (const struct tlfs_log_block *)block;
	u32 used = le32_to_cpu(lb->used), pos = sizeof(*lb);

	printf("log block %llu seq %llu\n", (unsigned long long)bnr, (unsigned long long)le64_to_cpu(lb->seq));
	while (pos + sizeof(struct tlfs_log_record) <= used) {
		const struct tlfs_log_record *rec = (const struct tlfs_log_record *)(block + pos);
		u16 type = le16_to_cpu(rec->type), len = le16_to_cpu(rec->len);
		unsigned long long ino = le64_to_cpu(rec->ino);

		if (type == TLFS_LOG_INODE) {
			const struct tlfs_inode_item *it = (const void *)(rec + 1);

			printf("  inode %llu size %llu blocks %llu\n", ino, (unsigned long long)le64_to_cpu(it->size),
			       (unsigned long long)le64_to_cpu(it->blocks));
		} else if (type == TLFS_LOG_VERSION) {
			const struct tlfs_log_version *v = (const void *)(rec + 1);

			printf("  version %llu of %llu history %llu\n", (unsigned long long)le64_to_cpu(v->version), ino,
			       (unsigned long long)le64_to_cpu(v->item.history));
		} else if (type == TLFS_LOG_DROP_EXTENTS) {
			printf("  drop extents of %llu\n", ino);
		} else {
			const struct tlfs_log_extent *x = (const void *)(rec + 1);

			for (u32 i = 0; i < len / sizeof(*x); i++)
				printf("  extent %llu: %llu+%llu at %llu flags %llu\n", ino,
				       (unsigned long long)le64_to_cpu(x[i].first), (unsigned long long)le64_to_cpu(x[i].count),
				       (unsigned long long)le64_to_cpu(x[i].bytenr), (unsigned long long)le64_to_cpu(x[i].flags));
		}
		pos += sizeof(*rec) + len;
	}
}

static int dump_log(int fd)
{
	u8 block[TLFS_BLOCK_SIZE], *chain = NULL;
	struct tlfs_super sb;
	u64 anchor, seq = 0, head = 0, n = 0;
	int found = 0;

	if (read_super(fd, &sb))
		return 1;
	anchor = TLFS_LOG_ANCHOR(le64_to_cpu(sb.rc_pages));
	for (int s = 0; s < TLFS_LOG_ANCHORS; s++) {
		const struct tlfs_log_anchor *a = (const struct tlfs_log_anchor *)block;

		if (read_block(fd, anchor + s, block) || le32_to_cpu(a->magic) != TLFS_ANCHOR_MAGIC ||
		    !tlfs_block_csum_ok(block) || le64_to_cpu(a->committed) != le64_to_cpu(sb.generation))
			continue;
		if (!found || le64_to_cpu(a->seq) > seq) {
			seq = le64_to_cpu(a->seq);
			head = le64_to_cpu(a->head);
			found = 1;
		}
	}
	printf("anchor: %s seq %llu head %llu\n", found ? "valid" : "none", (unsigned long long)seq,
	       (unsigned long long)head);
	for (u64 b = head; found && b; n++) {
		chain = realloc(chain, (n + 1) * TLFS_BLOCK_SIZE);
		if (!chain || read_block(fd, b, chain + n * TLFS_BLOCK_SIZE))
			return 1;
		b = le64_to_cpu(((const struct tlfs_log_block *)(chain + n * TLFS_BLOCK_SIZE))->prev);
	}
	for (u64 i = n; i > 0; i--)
		dump_block(chain + (i - 1) * TLFS_BLOCK_SIZE,
			   le64_to_cpu(((const struct tlfs_log_block *)(chain + (i - 1) * TLFS_BLOCK_SIZE))->bytenr));
	free(chain);
	return 0;
}

static int dump_rc(int fd)
{
	u8 block[TLFS_BLOCK_SIZE];
	struct tlfs_super sb;
	u64 pages, fsid;

	if (read_super(fd, &sb))
		return 1;
	pages = le64_to_cpu(sb.rc_pages);
	fsid = tlfs_fsid(&sb);
	printf("super generation %llu free %llu\n", (unsigned long long)le64_to_cpu(sb.generation),
	       (unsigned long long)le64_to_cpu(sb.free_blocks));
	for (u64 i = 0; i < TLFS_INTENT_BLOCKS; i++) {
		const struct tlfs_intent *in = (const struct tlfs_intent *)block;

		if (read_block(fd, TLFS_INTENT(pages) + i, block) || le32_to_cpu(in->magic) != TLFS_INTENT_MAGIC)
			continue;
		printf("intent block %llu generation %llu ranges %u flags %u:", (unsigned long long)i,
		       (unsigned long long)le64_to_cpu(in->generation), le32_to_cpu(in->nranges), le32_to_cpu(in->flags));
		for (u32 r = 0; r < le32_to_cpu(in->nranges) && r < TLFS_INTENT_RANGES; r++)
			printf(" %llu+%llu", (unsigned long long)le64_to_cpu(in->range[r].first),
			       (unsigned long long)le64_to_cpu(in->range[r].count));
		printf("\n");
	}
	for (u64 p = 0; p < pages; p++) {
		printf("page %llu:", (unsigned long long)p);
		for (int s = 0; s < 2; s++) {
			const struct tlfs_rc_page *rp = (const struct tlfs_rc_page *)block;
			bool ours;

			if (read_block(fd, TLFS_RC_START + 2 * p + s, block))
				return 1;
			ours = le32_to_cpu(rp->magic) == TLFS_RC_MAGIC && le64_to_cpu(rp->fsid) == fsid;
			printf(" slot%d %s gen %llu%s", s, ours ? "ours" : "empty",
			       (unsigned long long)le64_to_cpu(rp->generation), tlfs_block_csum_ok(block) ? "" : " badsum");
		}
		printf("\n");
	}
	return 0;
}

int main(int argc, char **argv)
{
	int fd;

	if (argc < 3 || (strcmp(argv[1], "stale-refcount") && strcmp(argv[1], "dump-log") && strcmp(argv[1], "dump-rc")) ||
	    (!strcmp(argv[1], "stale-refcount") && argc != 4)) {
		fprintf(stderr, "usage: tlfs-debug stale-refcount <device> <page>\n       tlfs-debug dump-log <device>\n");
		return 2;
	}
	fd = open(argv[2], strcmp(argv[1], "stale-refcount") ? O_RDONLY : O_RDWR);
	if (fd < 0) {
		perror(argv[2]);
		return 2;
	}
	if (!strcmp(argv[1], "dump-log"))
		return dump_log(fd);
	if (!strcmp(argv[1], "dump-rc"))
		return dump_rc(fd);
	return stale_refcount(fd, strtoull(argv[3], NULL, 0));
}
