// SPDX-License-Identifier: GPL-2.0
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "disk.h"

#define LEAVES 4
#define PER_LEAF 50

struct memdisk {
	u8 blocks[LEAVES + 1][TLFS_NODE_SIZE];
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
		memcpy(d->blocks[leaf + 1], b.block, TLFS_NODE_SIZE);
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
	tlfs_node_seal(d->blocks[0]);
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
	d->blocks[2][TLFS_NODE_SIZE - 1] ^= 1;
	assert(!tlfs_node_csum_ok(d->blocks[2]));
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

#define SLOT_ROOM (TLFS_MAX_ITEM / sizeof(struct tlfs_backref))

static unsigned int live_entries(const struct tlfs_backref_slot *v, unsigned int n)
{
	unsigned int i, total = 0;

	for (i = 0; i < n; i++) {
		unsigned int here = tlfs_holders_store(&v[i].h, NULL);

		assert(here <= SLOT_ROOM);
		total += here;
	}
	return total;
}

static bool live_in(const struct tlfs_backref_slot *slot, const struct tlfs_holder *h)
{
	struct tlfs_backref out[SLOT_ROOM];
	unsigned int k, n = tlfs_holders_store(&slot->h, out);

	for (k = 0; k < n; k++)
		if (le64_to_cpu(out[k].objectid) == h->objectid && le64_to_cpu(out[k].shift) == h->shift)
			return true;
	return false;
}

static void holders_stay_in_one_slot(const struct tlfs_backref_slot *v, unsigned int n)
{
	unsigned int i, j, k;

	for (i = 0; i < n; i++)
		for (k = 0; k < v[i].h.n; k++)
			for (j = 0; j < n; j++)
				assert(j == i || !live_in(&v[j], &v[i].h.h[k]) || !live_in(&v[i], &v[i].h.h[k]));
}

static void backref_slots_follow_rules(void)
{
	struct tlfs_holders adds = { 0 }, drops = { 0 }, none = { 0 }, grow = { 0 };
	struct tlfs_backref_slot *v = NULL;
	unsigned int n = 0, i, b;

	for (i = 0; i < 100; i++)
		assert(!tlfs_holders_add(&adds, 1000 + i, 0, ~0ULL, 1));
	assert(!tlfs_backref_update(&v, &n, &adds, &none));
	assert(live_entries(v, n) == 100);
	assert(n == (100 + SLOT_ROOM - 1) / SLOT_ROOM);
	holders_stay_in_one_slot(v, n);
	for (i = 0; i < n; i++)
		v[i].dirty = false;
	for (i = 0; i < SLOT_ROOM; i++)
		assert(!tlfs_holders_add(&drops, 1000 + i, 0, ~0ULL, 1));
	assert(!tlfs_backref_update(&v, &n, &none, &drops));
	assert(live_entries(v, n) == 100 - SLOT_ROOM);
	assert(v[0].dirty && !tlfs_holders_store(&v[0].h, NULL));
	for (i = 1; i < n; i++)
		assert(!v[i].dirty);
	tlfs_holders_free(&adds);
	assert(!tlfs_holders_add(&adds, 5000, 0, ~0ULL, 1));
	assert(!tlfs_backref_update(&v, &n, &adds, &none));
	assert(live_entries(v, n) == 101 - SLOT_ROOM);
	assert(n == (100 + SLOT_ROOM - 1) / SLOT_ROOM);
	for (b = 0; b < TLFS_BACKREF_BLOCKS; b += 2)
		assert(!tlfs_holders_add(&grow, 1000 + SLOT_ROOM, 0, 1ULL << b, 1));
	assert(!tlfs_backref_update(&v, &n, &grow, &none));
	holders_stay_in_one_slot(v, n);
	live_entries(v, n);
	tlfs_backref_slots_free(v, n);
	tlfs_holders_free(&adds);
	tlfs_holders_free(&drops);
	tlfs_holders_free(&grow);
}

static void oversized_holder_spreads(void)
{
	struct tlfs_holders big = { 0 }, shrink = { 0 }, small = { 0 }, none = { 0 };
	struct tlfs_backref_slot *v = NULL;
	unsigned int n = 0, b;

	for (b = 0; b < TLFS_BACKREF_BLOCKS; b++) {
		assert(!tlfs_holders_add(&big, 7, 0, 1ULL << b, b + 1));
		if (b)
			assert(!tlfs_holders_add(&shrink, 7, 0, 1ULL << b, b));
	}
	assert(!tlfs_holders_add(&small, 8, 0, ~0ULL, 1));
	assert(!tlfs_backref_update(&v, &n, &big, &none));
	assert(live_entries(v, n) == TLFS_BACKREF_BLOCKS);
	assert(n == (TLFS_BACKREF_BLOCKS + SLOT_ROOM - 1) / SLOT_ROOM);
	assert(!tlfs_backref_update(&v, &n, &small, &none));
	assert(live_entries(v, n) == TLFS_BACKREF_BLOCKS + 1);
	assert(!tlfs_backref_update(&v, &n, &none, &shrink));
	assert(live_entries(v, n) == 2);
	holders_stay_in_one_slot(v, n);
	tlfs_backref_slots_free(v, n);
	tlfs_holders_free(&big);
	tlfs_holders_free(&shrink);
	tlfs_holders_free(&small);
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
	backref_slots_follow_rules();
	oversized_holder_spreads();
	free(d);
	printf("test-core: all passed\n");
	return 0;
}
