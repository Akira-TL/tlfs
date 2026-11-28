// SPDX-License-Identifier: GPL-2.0
#include <stdio.h>
#include <stdlib.h>

#include "image.h"
#include "repair.h"

static int drop_backrefs(struct image *img)
{
	struct tlfs_key after = { TLFS_BACKREF_OBJECTID, TLFS_BACKREF_KEY - 1, ~0ULL }, key;
	u8 buf[TLFS_MAX_ITEM];
	u16 size;
	int err;

	while (!(err = tlfs_tree_next(&image_block_ops, img, img->roots.bnr, img->roots.level, &after, &key, buf,
				      sizeof(buf), &size)) &&
	       key.objectid == TLFS_BACKREF_OBJECTID && key.type == TLFS_BACKREF_KEY) {
		err = tlfs_tree_delete(&image_tx_ops, img, img->generation, &img->roots, &key);
		if (err)
			return err;
		after = key;
	}
	return err == -ENOENT || !err ? 0 : err;
}

static int write_backrefs(struct image *img, const struct backrefs *b)
{
	size_t i = 0;
	int err = drop_backrefs(img);

	while (!err && i < b->n) {
		struct tlfs_holders h = { 0 };
		u64 group = b->recs[i].group;

		for (; !err && i < b->n && b->recs[i].group == group; i++)
			err = tlfs_holders_add(&h, b->recs[i].objectid, b->recs[i].shift, b->recs[i].mask, 1);
		if (!err)
			err = tlfs_backref_write(&image_tx_ops, img, img->generation, &img->roots, group, &h, 0);
		tlfs_holders_free(&h);
	}
	return err;
}

static int set_counts(struct image *img, const struct branch_counts *f)
{
	struct tlfs_key key = { f->branch, TLFS_BRANCH_KEY, 0 };
	struct tlfs_branch_item it;
	u16 size;
	int err;

	if (f->branch == TLFS_MAIN_BRANCH) {
		img->sb.inode_count = cpu_to_le64(f->inodes);
		img->sb.history_blocks = cpu_to_le64(f->history);
		img->sb.line_bytes = cpu_to_le64(f->lines);
		return 0;
	}
	err = tlfs_tree_lookup(&image_block_ops, img, img->roots.bnr, img->roots.level, &key, &it, sizeof(it), &size);
	if (err || size != sizeof(it))
		return err ?: -EUCLEAN;
	it.inode_count = cpu_to_le64(f->inodes);
	it.history_blocks = cpu_to_le64(f->history);
	it.line_bytes = cpu_to_le64(f->lines);
	return tlfs_tree_put(&image_tx_ops, img, img->generation, &img->roots, &key, &it, sizeof(it), true);
}

int repair_derived(const char *path, struct space *sp, struct backrefs *b, const struct branch_counts *found,
		   size_t nfound)
{
	struct image img;
	int err = image_open(&img, path, false);

	if (!err) {
		space_counts(sp, img.rc);
		err = write_backrefs(&img, b);
	}
	for (size_t i = 0; !err && i < nfound; i++)
		err = set_counts(&img, &found[i]);
	if (!err)
		err = image_commit(&img);
	image_close(&img);
	if (err)
		printf("cannot rebuild the reference counts and back references (%d)\n", err);
	else
		printf("rebuilt the reference counts, back references and branch counts\n");
	return err;
}
