// SPDX-License-Identifier: GPL-2.0
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "disk.h"

#define LEAVES 4
#define PER_LEAF 50

struct memdisk {
	u8 blocks[LEAVES + 1][TLFS_BLOCK_SIZE];
};

static int mem_get(void *ctx, u64 bnr, const void **data, void **handle)
{
	struct memdisk *d = ctx;

	if (bnr > LEAVES)
		return -EIO;
	if (tlfs_node_read_problem(d->blocks[bnr], bnr))
		return -EUCLEAN;
	*data = d->blocks[bnr];
	*handle = NULL;
	return 0;
}

static void mem_put(void *ctx, void *handle)
{
	(void)ctx;
	(void)handle;
}

static const struct tlfs_block_ops mem_ops = { .get = mem_get, .put = mem_put };

static struct tlfs_key key_of(u64 n)
{
	return (struct tlfs_key){ 300 + n / 3, (u8)(1 + n % 3), n * 7 };
}

static void build(struct memdisk *d)
{
	struct tlfs_node_header *top = (struct tlfs_node_header *)d->blocks[0];
	struct tlfs_key_ptr *ptrs = (struct tlfs_key_ptr *)(d->blocks[0] + TLFS_NODE_HEADER);

	memset(d, 0, sizeof(*d));
	for (u64 leaf = 0; leaf < LEAVES; leaf++) {
		struct leaf_builder b;

		leaf_init(&b, leaf + 1, 1, 1);
		for (u64 i = 0; i < PER_LEAF; i++) {
			u64 n = leaf * PER_LEAF + i, value = n * n;
			struct tlfs_key k = key_of(n);

			assert(leaf_add(&b, &k, &value, sizeof(value)) == 0);
		}
		leaf_finish(&b);
		memcpy(d->blocks[leaf + 1], b.block, TLFS_BLOCK_SIZE);
		struct tlfs_key first = key_of(leaf * PER_LEAF);

		tlfs_key_to_disk(&ptrs[leaf].key, &first);
		ptrs[leaf].blockptr = cpu_to_le64(leaf + 1);
		ptrs[leaf].generation = cpu_to_le64(1);
	}
	top->magic = cpu_to_le32(TLFS_NODE_MAGIC);
	top->bytenr = cpu_to_le64(0);
	top->generation = cpu_to_le64(1);
	top->level = 1;
	top->nritems = cpu_to_le16(LEAVES);
	tlfs_block_seal(d->blocks[0]);
}

static void finds_every_key(struct memdisk *d)
{
	for (u64 n = 0; n < LEAVES * PER_LEAF; n++) {
		struct tlfs_key k = key_of(n);
		u64 value = 0;
		u16 size = 0;

		assert(tlfs_tree_lookup(&mem_ops, d, 0, 1, &k, &value, sizeof(value), &size) == 0);
		assert(size == sizeof(value) && value == n * n);
	}
}

static void misses_absent_keys(struct memdisk *d)
{
	struct tlfs_key below = { 1, 1, 0 }, between = { 300, 1, 1 }, above = { ~0ULL, 255, ~0ULL };
	u64 value;
	u16 size;

	assert(tlfs_tree_lookup(&mem_ops, d, 0, 1, &below, &value, sizeof(value), &size) == -ENOENT);
	assert(tlfs_tree_lookup(&mem_ops, d, 0, 1, &between, &value, sizeof(value), &size) == -ENOENT);
	assert(tlfs_tree_lookup(&mem_ops, d, 0, 1, &above, &value, sizeof(value), &size) == -ENOENT);
}

static void rejects_damage(struct memdisk *d)
{
	struct tlfs_key k = key_of(70);
	u64 value;
	u16 size;

	assert(tlfs_node_problem(d->blocks[2], 2, 0) == NULL);
	d->blocks[2][TLFS_BLOCK_SIZE - 1] ^= 1;
	assert(!tlfs_block_csum_ok(d->blocks[2]));
	assert(tlfs_tree_lookup(&mem_ops, d, 0, 1, &k, &value, sizeof(value), &size) == -EUCLEAN);
	assert(tlfs_node_problem(d->blocks[3], 4, 0) != NULL);
	assert(tlfs_node_problem(d->blocks[3], 3, 1) != NULL);
}

static void rejects_unordered_leaf(void)
{
	struct leaf_builder b;
	struct tlfs_key k1 = { 5, 1, 0 }, k0 = { 4, 1, 0 };
	u8 v = 0;

	leaf_init(&b, 9, 1, 1);
	assert(leaf_add(&b, &k1, &v, 1) == 0);
	assert(leaf_add(&b, &k0, &v, 1) == -EINVAL);
}

int main(void)
{
	struct memdisk *d = malloc(sizeof(*d));

	assert(d);
	build(d);
	finds_every_key(d);
	misses_absent_keys(d);
	rejects_damage(d);
	rejects_unordered_leaf();
	free(d);
	printf("test-core: all passed\n");
	return 0;
}
