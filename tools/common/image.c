// SPDX-License-Identifier: GPL-2.0
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

#include "image.h"

static int img_get(void *ctx, u64 bnr, void **data, void **handle)
{
	struct image *img = ctx;
	u8 *buf;
	int err;

	if (bnr < img->data_start || bnr >= img->total)
		return -EUCLEAN;
	if (img->dirty[bnr]) {
		*data = img->dirty[bnr];
		*handle = NULL;
		return 0;
	}
	buf = malloc(TLFS_NODE_SIZE);
	if (!buf)
		return -ENOMEM;
	err = read_node(img->fd, bnr, buf);
	if (!err && tlfs_node_read_problem(buf, bnr))
		err = -EUCLEAN;
	if (err) {
		free(buf);
		return err;
	}
	*data = buf;
	*handle = buf;
	return 0;
}

static int img_ro_get(void *ctx, u64 bnr, const void **data, void **handle)
{
	return img_get(ctx, bnr, (void **)data, handle);
}

static void img_put(void *ctx, void *handle)
{
	(void)ctx;
	free(handle);
}

static bool usable(const struct image *img, u64 b)
{
	for (u64 copy = 0; copy < img->node_blocks; copy++)
		if (img->rc[b + copy] || img->pinned[b + copy])
			return false;
	return true;
}

static int img_alloc(void *ctx, u64 *bnr, void **data, void **handle)
{
	struct image *img = ctx;

	for (u64 b = round_up(img->data_start, TLFS_NODE_SPAN); b + img->node_blocks <= img->total;
	     b += TLFS_NODE_SPAN) {
		if (!usable(img, b))
			continue;
		img->dirty[b] = calloc(1, TLFS_NODE_SIZE);
		if (!img->dirty[b])
			return -ENOMEM;
		for (u64 copy = 0; copy < img->node_blocks; copy++) {
			img->rc[b + copy] = 1;
			img->fresh[b + copy] = true;
		}
		*bnr = b;
		*data = img->dirty[b];
		*handle = NULL;
		return 0;
	}
	return -ENOSPC;
}

static void img_dirty(void *ctx, void *handle)
{
	(void)ctx;
	(void)handle;
}

static bool img_fresh(void *ctx, u64 bnr)
{
	return ((struct image *)ctx)->fresh[bnr];
}

static int img_refcount(void *ctx, u64 bnr, u32 *count)
{
	*count = ((struct image *)ctx)->rc[bnr];
	return 0;
}

static int img_ref(void *ctx, u64 bnr, int delta)
{
	struct image *img = ctx;

	if (bnr < img->data_start || bnr + img->node_blocks > img->total || (int)img->rc[bnr] + delta < 0)
		return -EUCLEAN;
	for (u64 b = bnr; b < bnr + img->node_blocks; b++) {
		img->rc[b] += delta;
		if (img->rc[b])
			continue;
		if (img->fresh[b]) {
			img->fresh[b] = false;
			free(img->dirty[b]);
			img->dirty[b] = NULL;
		} else {
			img->pinned[b] = true;
		}
	}
	return 0;
}

const struct tlfs_tx_ops image_tx_ops = {
	.get = img_get, .alloc = img_alloc, .put = img_put, .dirty = img_dirty, .fresh = img_fresh,
	.refcount = img_refcount, .ref = img_ref,
};

const struct tlfs_block_ops image_block_ops = { .get = img_ro_get, .put = img_put };

static int load_page(struct image *img, u64 p)
{
	u8 slots[2 * TLFS_BLOCK_SIZE];
	const struct tlfs_rc_page *page;
	bool rewrite;
	int best;

	if (read_block(img->fd, tlfs_rc_slot(&img->rc_map, p, 0), slots) ||
	    read_block(img->fd, tlfs_rc_slot(&img->rc_map, p, 1), slots + TLFS_BLOCK_SIZE))
		return -EIO;
	best = tlfs_rc_choose(slots, slots + TLFS_BLOCK_SIZE, p, img->fsid, img->generation, false, 0, &rewrite);
	if (best < 0)
		return best;
	img->rc_slot[p] = best == TLFS_RC_EMPTY ? 1 : (u8)best;
	if (best == TLFS_RC_EMPTY)
		return 0;
	page = (const struct tlfs_rc_page *)(slots + best * TLFS_BLOCK_SIZE);
	for (u64 i = 0; i < TLFS_RC_PER_PAGE && p * TLFS_RC_PER_PAGE + i < img->total; i++)
		img->rc[p * TLFS_RC_PER_PAGE + i] = le32_to_cpu(page->count[i]);
	return 0;
}

static int load_refcounts(struct image *img)
{
	int err = 0;

	for (u64 p = 0; p < img->rc_map.pages; p++)
		err = load_page(img, p) ?: err;
	return err;
}

int image_open(struct image *img, const char *path, bool trust_refcounts)
{
	u8 block[TLFS_BLOCK_SIZE];
	struct tlfs_key key = { TLFS_MAIN_BRANCH, TLFS_BRANCH_KEY, 0 };
	struct tlfs_branch_item branch;
	int found = 0;
	u16 size;

	memset(img, 0, sizeof(*img));
	img->fd = open_device(path, O_RDWR);
	if (img->fd < 0)
		return -errno;
	for (int slot = 0; slot < TLFS_SB_SLOTS; slot++) {
		const struct tlfs_super *sb = (const struct tlfs_super *)block;

		if (read_block(img->fd, TLFS_SB_FIRST + slot, block) || tlfs_super_problem(sb))
			continue;
		if (!found || le64_to_cpu(sb->generation) > le64_to_cpu(img->sb.generation)) {
			memcpy(&img->sb, block, sizeof(img->sb));
			found = 1;
		}
	}
	if (!found)
		return -EUCLEAN;
	img->total = le64_to_cpu(img->sb.total_blocks);
	img->node_blocks = TLFS_NODE_BLOCKS(le64_to_cpu(img->sb.feature_incompat));
	img->generation = le64_to_cpu(img->sb.generation);
	img->fsid = tlfs_fsid(&img->sb);
	img->data_start = TLFS_DATA_START(le64_to_cpu(img->sb.rc_pages));
	if (tlfs_rc_map_load(read_raw, &img->fd, &img->sb, img->fsid, &img->rc_map))
		return -EUCLEAN;
	img->rc = calloc(img->total, sizeof(u32));
	img->rc_slot = calloc(img->rc_map.pages, 1);
	img->fresh = calloc(img->total, sizeof(bool));
	img->pinned = calloc(img->total, sizeof(bool));
	img->dirty = calloc(img->total, sizeof(u8 *));
	if (!img->rc || !img->rc_slot || !img->fresh || !img->pinned || !img->dirty)
		return -ENOMEM;
	if (load_refcounts(img) && trust_refcounts)
		return -EUCLEAN;
	img->roots = (struct tlfs_root){ .bnr = le64_to_cpu(img->sb.root_tree), .level = img->sb.root_level,
					.owner = TLFS_ROOT_TREE };
	if (tlfs_tree_lookup(&image_block_ops, img, img->roots.bnr, img->roots.level, &key, &branch,
			     sizeof(branch), &size))
		return -EUCLEAN;
	img->main = (struct tlfs_root){ .bnr = le64_to_cpu(branch.root), .level = branch.level, .owner = TLFS_MAIN_BRANCH };
	img->generation++;
	return 0;
}

static u64 count_free(const struct image *img)
{
	u64 n = 0;

	for (u64 b = img->data_start; b < img->total; b++)
		n += !img->rc[b];
	return n;
}

int image_commit(struct image *img)
{
	struct tlfs_key key = { TLFS_MAIN_BRANCH, TLFS_BRANCH_KEY, 0 };
	struct tlfs_branch_item branch;
	u64 pages = img->rc_map.pages;
	u8 block[TLFS_BLOCK_SIZE];
	u16 size;
	int err;

	err = tlfs_tree_lookup(&image_block_ops, img, img->roots.bnr, img->roots.level, &key, &branch,
			       sizeof(branch), &size);
	if (err)
		return err;
	branch.root = cpu_to_le64(img->main.bnr);
	branch.level = img->main.level;
	err = tlfs_tree_put(&image_tx_ops, img, img->generation, &img->roots, &key, &branch, sizeof(branch), true);
	if (err)
		return err;
	for (u64 b = 0; b < img->total; b++) {
		if (!img->dirty[b])
			continue;
		tlfs_node_seal(img->dirty[b]);
		for (u64 copy = 0; !err && copy < img->node_blocks / TLFS_NODE_SPAN; copy++)
			err = write_node(img->fd, b + copy * TLFS_NODE_SPAN, img->dirty[b]);
		if (err)
			return err;
		free(img->dirty[b]);
		img->dirty[b] = NULL;
	}
	for (u64 p = 0; p < pages; p++) {
		struct tlfs_rc_page *page = (struct tlfs_rc_page *)block;

		memset(block, 0, sizeof(block));
		page->magic = cpu_to_le32(TLFS_RC_MAGIC);
		page->generation = cpu_to_le64(img->generation);
		page->index = cpu_to_le64(p);
		page->fsid = cpu_to_le64(img->fsid);
		for (u64 i = 0; i < TLFS_RC_PER_PAGE && p * TLFS_RC_PER_PAGE + i < img->total; i++)
			page->count[i] = cpu_to_le32(img->rc[p * TLFS_RC_PER_PAGE + i]);
		tlfs_block_seal(block);
		err = write_block(img->fd, tlfs_rc_slot(&img->rc_map, p, !img->rc_slot[p]), block);
		if (err)
			return err;
		img->rc_slot[p] = !img->rc_slot[p];
	}
	if (fsync(img->fd))
		return -errno;
	memset(block, 0, sizeof(block));
	memcpy(block, &img->sb, sizeof(img->sb));
	((struct tlfs_super *)block)->generation = cpu_to_le64(img->generation);
	((struct tlfs_super *)block)->root_tree = cpu_to_le64(img->roots.bnr);
	((struct tlfs_super *)block)->root_level = img->roots.level;
	((struct tlfs_super *)block)->free_blocks = cpu_to_le64(count_free(img));
	tlfs_block_seal(block);
	err = write_block(img->fd, TLFS_SB_FIRST + img->generation % TLFS_SB_SLOTS, block);
	if (!err && fsync(img->fd))
		err = -errno;
	if (err)
		return err;
	memcpy(&img->sb, block, sizeof(img->sb));
	memset(img->fresh, 0, img->total * sizeof(bool));
	memset(img->pinned, 0, img->total * sizeof(bool));
	img->generation++;
	return 0;
}

void image_close(struct image *img)
{
	if (img->dirty)
		for (u64 b = 0; b < img->total; b++)
			free(img->dirty[b]);
	free(img->dirty);
	free(img->rc);
	free(img->rc_slot);
	tlfs_rc_map_free(&img->rc_map);
	free(img->fresh);
	free(img->pinned);
	if (img->fd > 0)
		close(img->fd);
}
