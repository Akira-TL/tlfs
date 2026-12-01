// SPDX-License-Identifier: GPL-2.0
#include <stdio.h>
#include <stdlib.h>

#include "backrefs.h"

#define PER_ITEM (TLFS_MAX_ITEM / sizeof(struct tlfs_backref))

static void add(struct backrefs *b, const struct backref_rec *r)
{
	if (b->n == b->cap) {
		b->cap = b->cap ? 2 * b->cap : 1024;
		b->recs = realloc(b->recs, b->cap * sizeof(*b->recs));
		if (!b->recs) {
			printf("out of memory\n");
			exit(2);
		}
	}
	b->recs[b->n++] = *r;
}

void backrefs_expect(struct backrefs *b, u64 objectid, u64 first, u64 bnr, u64 count)
{
	u64 end = bnr + count;

	while (bnr < end) {
		u64 group = bnr / TLFS_BACKREF_BLOCKS, stop = (group + 1) * TLFS_BACKREF_BLOCKS;
		unsigned int start = bnr % TLFS_BACKREF_BLOCKS, n = (stop < end ? stop : end) - bnr;
		u64 mask = (n == TLFS_BACKREF_BLOCKS ? ~0ULL : (1ULL << n) - 1) << start;

		add(b, &(struct backref_rec){ group, objectid, first - (end - count), mask });
		bnr += n;
	}
}

static int by_group(const void *a, const void *b)
{
	u64 x = ((const struct backref_rec *)a)->group, y = ((const struct backref_rec *)b)->group;

	return x < y ? -1 : x > y;
}

struct disk_items {
	int fd;
	u64 root;
	unsigned int level;
	struct tlfs_key key;
	struct tlfs_backref buf[PER_ITEM];
	u16 size;
	bool have;
};

static void next_item(struct disk_items *d)
{
	struct tlfs_key after = d->key;

	d->have = !tlfs_tree_next(&file_block_ops, &d->fd, d->root, d->level, &after, &d->key, d->buf, sizeof(d->buf),
				  &d->size) &&
		  d->key.objectid == TLFS_BACKREF_OBJECTID && d->key.type == TLFS_BACKREF_KEY;
}

static void check_group(u64 group, struct tlfs_holders *disk, const struct backref_rec *r, size_t n,
			space_report report, void *ctx)
{
	struct tlfs_holders want = { 0 };
	int err = 0;

	for (size_t i = 0; !err && i < n; i++)
		err = tlfs_holders_add(&want, r[i].objectid, r[i].shift, r[i].mask, 1);
	if (err || tlfs_holders_merge(disk, &want, -1) || tlfs_holders_store(disk, NULL))
		report(ctx, group * TLFS_BACKREF_BLOCKS, "back references disagree with the extents");
	tlfs_holders_free(&want);
}

void backrefs_check(struct backrefs *b, int fd, const struct tlfs_super *sb, space_report report, void *ctx)
{
	struct disk_items *d = calloc(1, sizeof(*d));
	size_t i = 0;

	if (!d)
		return report(ctx, 0, "out of memory");
	d->fd = fd;
	d->root = le64_to_cpu(sb->root_tree);
	d->level = sb->root_level;
	d->key = (struct tlfs_key){ TLFS_BACKREF_OBJECTID, TLFS_BACKREF_KEY - 1, ~0ULL };
	if (b->n)
		qsort(b->recs, b->n, sizeof(*b->recs), by_group);
	next_item(d);
	while (i < b->n || d->have) {
		u64 dg = d->have ? d->key.offset >> TLFS_BACKREF_SLOT_BITS : ~0ULL;
		u64 group = i < b->n && b->recs[i].group < dg ? b->recs[i].group : dg;
		struct tlfs_holders disk = { 0 };
		size_t from = i;

		for (; d->have && d->key.offset >> TLFS_BACKREF_SLOT_BITS == group; next_item(d))
			if (d->size % sizeof(struct tlfs_backref) ||
			    tlfs_holders_load(&disk, d->buf, d->size / sizeof(struct tlfs_backref)))
				report(ctx, group * TLFS_BACKREF_BLOCKS, "malformed back reference item");
		while (i < b->n && b->recs[i].group == group)
			i++;
		check_group(group, &disk, b->recs + from, i - from, report, ctx);
		tlfs_holders_free(&disk);
	}
	free(d);
}

void backrefs_free(struct backrefs *b)
{
	free(b->recs);
	*b = (struct backrefs){ 0 };
}
