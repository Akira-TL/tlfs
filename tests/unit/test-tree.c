// SPDX-License-Identifier: GPL-2.0
#include <assert.h>
#include <stdio.h>
#include <signal.h>
#include <stdlib.h>
#include <unistd.h>

#include "disk.h"

#define BLOCKS 8192
#define TREES 3
#define EXTENTS 64
#define MAX_ITEMS 20000
#define BATCH_MAX 48

struct store {
	u8 (*mem)[TLFS_NODE_SIZE];
	u8 (*disk)[TLFS_NODE_SIZE];
	u32 ref[BLOCKS], disk_ref[BLOCKS];
	u32 ext[EXTENTS], disk_ext[EXTENTS];
	bool fresh[BLOCKS], pinned[BLOCKS], dirty[BLOCKS];
	u64 generation;
	unsigned int alloc_hint;
};

struct item {
	struct tlfs_key key;
	u16 size;
	u8 data[TLFS_MAX_ITEM];
};

struct model {
	unsigned int n;
	struct item *items;
};

static struct store s;
static struct tlfs_root roots[TREES], disk_roots[TREES];
static struct model models[TREES], disk_models[TREES];
static u64 seed = 88172645463325252ULL;
static unsigned long step;
static const char *last_op = "";
static int last_tree;

static void on_abort(int sig)
{
	(void)sig;
	fprintf(stderr, "failed at step %lu, last op %s on tree %d (level %u, items %u)\n", step, last_op, last_tree,
		roots[last_tree].level, models[last_tree].n);
	_exit(1);
}

static u64 rnd(void)
{
	seed ^= seed << 13;
	seed ^= seed >> 7;
	seed ^= seed << 17;
	return seed;
}

static int st_get(void *ctx, u64 bnr, void **data, void **handle)
{
	(void)ctx;
	if (bnr >= BLOCKS)
		return -EIO;
	if (!s.fresh[bnr] && tlfs_node_read_problem(s.mem[bnr], bnr))
		return -EUCLEAN;
	*data = s.mem[bnr];
	*handle = NULL;
	return 0;
}

static int st_alloc(void *ctx, u64 *bnr, void **data, void **handle)
{
	(void)ctx;
	for (unsigned int i = 0; i < BLOCKS; i++) {
		unsigned int b = (s.alloc_hint + i) % BLOCKS;

		if (b >= 8 && s.ref[b] == 0 && !s.pinned[b]) {
			s.ref[b] = 1;
			s.fresh[b] = true;
			s.alloc_hint = b + 1;
			memset(s.mem[b], 0, TLFS_NODE_SIZE);
			*bnr = b;
			*data = s.mem[b];
			*handle = NULL;
			return 0;
		}
	}
	return -ENOSPC;
}

static void st_put(void *ctx, void *handle)
{
	(void)ctx;
	(void)handle;
}

static void st_dirty(void *ctx, void *handle)
{
	(void)ctx;
	(void)handle;
}

static bool st_fresh(void *ctx, u64 bnr)
{
	(void)ctx;
	return s.fresh[bnr];
}

static int st_refcount(void *ctx, u64 bnr, u32 *count)
{
	(void)ctx;
	*count = s.ref[bnr];
	return 0;
}

static int st_ref(void *ctx, u64 bnr, int delta)
{
	(void)ctx;
	assert((int)s.ref[bnr] + delta >= 0);
	s.ref[bnr] += delta;
	if (s.ref[bnr] == 0) {
		if (s.fresh[bnr])
			s.fresh[bnr] = false;
		else
			s.pinned[bnr] = true;
	}
	return 0;
}

static u32 extent_of(const void *data, u16 size)
{
	u32 e = 0;

	if (size >= 4)
		memcpy(&e, data, 4);
	return e;
}

static int st_item_refs(void *ctx, const struct tlfs_key *key, const void *data, u16 size, int delta)
{
	u32 e = extent_of(data, size);

	(void)ctx;
	(void)key;
	if (e) {
		assert((int)s.ext[e] + delta >= 0);
		s.ext[e] += delta;
	}
	return 0;
}


static struct {
	u64 bnr[TLFS_MAX_LEVEL * 2];
	unsigned int level[TLFS_MAX_LEVEL * 2];
	enum tlfs_lock_mode mode[TLFS_MAX_LEVEL * 2];
	unsigned int n;
} held;

static void check_lock(void *ctx, u64 bnr, unsigned int level, enum tlfs_lock_mode mode)
{
	bool parent_write = false;

	(void)ctx;
	for (unsigned int i = 0; i < held.n; i++)
		parent_write |= held.level[i] == level + 1 && held.mode[i] != TLFS_LOCK_READ;
	assert(mode != TLFS_LOCK_SIBLING || parent_write);
	for (unsigned int i = 0; i < held.n; i++) {
		assert(held.bnr[i] != bnr || held.level[i] != level);
		assert(held.level[i] > level || (held.level[i] == level && mode == TLFS_LOCK_SIBLING));
	}
	assert(held.n < TLFS_MAX_LEVEL * 2);
	held.bnr[held.n] = bnr;
	held.level[held.n] = level;
	held.mode[held.n++] = mode;
}

static void check_unlock(void *ctx, u64 bnr, unsigned int level, enum tlfs_lock_mode mode)
{
	unsigned int i = 0;

	(void)ctx;
	while (i < held.n && (held.bnr[i] != bnr || held.level[i] != level))
		i++;
	assert(i < held.n && held.mode[i] == mode);
	held.n--;
	held.bnr[i] = held.bnr[held.n];
	held.level[i] = held.level[held.n];
	held.mode[i] = held.mode[held.n];
}

static const struct tlfs_lock_ops check_locks = { .lock = check_lock, .unlock = check_unlock };
static const struct tlfs_tx_ops tx_ops = {
	.get = st_get, .alloc = st_alloc, .put = st_put, .dirty = st_dirty, .fresh = st_fresh,
	.refcount = st_refcount, .ref = st_ref, .item_refs = st_item_refs, .locks = &check_locks,
};

static int ro_get(void *ctx, u64 bnr, const void **data, void **handle)
{
	(void)ctx;
	if (bnr >= BLOCKS)
		return -EIO;
	if (!s.fresh[bnr] && tlfs_node_read_problem(s.mem[bnr], bnr))
		return -EUCLEAN;
	*data = s.mem[bnr];
	*handle = NULL;
	return 0;
}

static const struct tlfs_block_ops ro_ops = { .get = ro_get, .put = st_put, .locks = &check_locks };
static unsigned long reads;

static int counting_get(void *ctx, u64 bnr, const void **data, void **handle)
{
	reads++;
	return ro_get(ctx, bnr, data, handle);
}

static const struct tlfs_block_ops counting_ops = { .get = counting_get, .put = st_put, .locks = &check_locks };

static void commit(void)
{
	for (unsigned int b = 0; b < BLOCKS; b++) {
		if (s.fresh[b] && s.ref[b]) {
			tlfs_node_seal(s.mem[b]);
			memcpy(s.disk[b], s.mem[b], TLFS_NODE_SIZE);
		}
		s.fresh[b] = false;
		s.pinned[b] = false;
	}
	memcpy(s.disk_ref, s.ref, sizeof(s.ref));
	memcpy(s.disk_ext, s.ext, sizeof(s.ext));
	memcpy(disk_roots, roots, sizeof(roots));
	for (int t = 0; t < TREES; t++) {
		disk_models[t].n = models[t].n;
		memcpy(disk_models[t].items, models[t].items, models[t].n * sizeof(struct item));
	}
	s.generation++;
}

static void torn_commit(void)
{
	for (unsigned int b = 0; b < BLOCKS; b++) {
		if (!s.fresh[b] || !s.ref[b] || rnd() % 2)
			continue;
		tlfs_node_seal(s.mem[b]);
		memcpy(s.disk[b], s.mem[b], rnd() % 4 ? TLFS_NODE_SIZE : TLFS_NODE_SIZE / 2);
	}
}

static void crash(void)
{
	memcpy(s.mem, s.disk, (size_t)BLOCKS * TLFS_NODE_SIZE);
	memcpy(s.ref, s.disk_ref, sizeof(s.ref));
	memcpy(s.ext, s.disk_ext, sizeof(s.ext));
	memset(s.fresh, 0, sizeof(s.fresh));
	memset(s.pinned, 0, sizeof(s.pinned));
	memcpy(roots, disk_roots, sizeof(roots));
	for (int t = 0; t < TREES; t++) {
		models[t].n = disk_models[t].n;
		memcpy(models[t].items, disk_models[t].items, disk_models[t].n * sizeof(struct item));
	}
}

static int model_find(const struct model *m, const struct tlfs_key *k, unsigned int *pos)
{
	unsigned int lo = 0, hi = m->n;

	while (lo < hi) {
		unsigned int mid = (lo + hi) / 2;
		int c = tlfs_key_cmp(&m->items[mid].key, k);

		if (c == 0) {
			*pos = mid;
			return 1;
		}
		if (c < 0)
			lo = mid + 1;
		else
			hi = mid;
	}
	*pos = lo;
	return 0;
}

static void check_contents(int t)
{
	struct tlfs_key at = { 0, 0, 0 }, key;
	static u8 buf[TLFS_NODE_SIZE];
	unsigned int i = 0;
	u16 size;

	if (models[t].n && tlfs_tree_lookup(&ro_ops, NULL, roots[t].bnr, roots[t].level, &at, buf,
					    sizeof(buf), &size) == 0) {
		assert(tlfs_key_cmp(&models[t].items[0].key, &at) == 0);
		i = 1;
	}
	while (tlfs_tree_next(&ro_ops, NULL, roots[t].bnr, roots[t].level, &at, &key, buf, sizeof(buf),
			      &size) == 0) {
		if (i >= models[t].n || tlfs_key_cmp(&key, &models[t].items[i].key)) {
			fprintf(stderr, "tree %d item %u: got (%llu,%u,%llu)", t, i, (unsigned long long)key.objectid,
				key.type, (unsigned long long)key.offset);
			for (unsigned int j = 0; j < models[t].n; j++)
				fprintf(stderr, "%s(%llu,%u,%llu)", j ? " " : " model ",
					(unsigned long long)models[t].items[j].key.objectid, models[t].items[j].key.type,
					(unsigned long long)models[t].items[j].key.offset);
			fprintf(stderr, "\n");
			abort();
		}
		assert(size == models[t].items[i].size && !memcmp(buf, models[t].items[i].data, size));
		at = key;
		i++;
	}
	assert(i == models[t].n);
}

static u32 expect_ref[BLOCKS], expect_ext[EXTENTS];
static bool seen[BLOCKS];

static void visit(u64 bnr, int level, const struct tlfs_key *lo, const struct tlfs_key *hi)
{
	const u8 *block = s.mem[bnr];
	unsigned int n = tlfs_node_nritems(block);
	struct tlfs_key k;

	expect_ref[bnr]++;
	if (seen[bnr])
		return;
	seen[bnr] = true;
	assert(s.fresh[bnr] || tlfs_node_csum_ok(block));
	assert(tlfs_node_problem(block, bnr, level) == NULL);
	for (unsigned int i = 0; i < n; i++) {
		tlfs_node_key(block, i, &k);
		assert(!lo || tlfs_key_cmp(lo, &k) <= 0);
		assert(!hi || tlfs_key_cmp(&k, hi) < 0);
	}
	if (level == 0) {
		for (unsigned int i = 0; i < n; i++) {
			u16 size;
			const void *data = tlfs_item_data(block, i, &size);
			u32 e = extent_of(data, size);

			if (e)
				expect_ext[e]++;
		}
		return;
	}
	assert(n >= 1);
	for (unsigned int i = 0; i < n; i++) {
		struct tlfs_key next;

		tlfs_node_key(block, i, &k);
		if (i + 1 < n)
			tlfs_node_key(block, i + 1, &next);
		visit(tlfs_node_child(block, i), level - 1, i ? &k : lo, i + 1 < n ? &next : hi);
	}
}

static void check_structure(void)
{
	memset(expect_ref, 0, sizeof(expect_ref));
	memset(expect_ext, 0, sizeof(expect_ext));
	memset(seen, 0, sizeof(seen));
	for (unsigned int b = 0; b < 8; b++)
		expect_ref[b] = 1;
	for (int t = 0; t < TREES; t++)
		visit(roots[t].bnr, roots[t].level, NULL, NULL);
	for (unsigned int b = 0; b < BLOCKS; b++) {
		if (s.ref[b] != expect_ref[b]) {
			fprintf(stderr, "block %u: refcount %u, referenced %u, level %u, items %u\n", b, s.ref[b],
				expect_ref[b], tlfs_node_level(s.mem[b]), tlfs_node_nritems(s.mem[b]));
			abort();
		}
	}
	for (unsigned int e = 1; e < EXTENTS; e++)
		assert(s.ext[e] == expect_ext[e]);
}

struct diff_state {
	const struct model *a, *b;
	unsigned int found;
	struct tlfs_key last;
};

static bool same_item(const struct item *x, const struct item *y)
{
	return x->size == y->size && !memcmp(x->data, y->data, x->size);
}

static int diff_cb(void *arg, const struct tlfs_key *key, const void *a, u16 asize, const void *b, u16 bsize)
{
	struct diff_state *st = arg;
	unsigned int pa, pb;
	int in_a = model_find(st->a, key, &pa), in_b = model_find(st->b, key, &pb);

	assert(!st->found || tlfs_key_cmp(&st->last, key) < 0);
	st->last = *key;
	assert(in_a == (a != NULL) && in_b == (b != NULL));
	assert(!a || (asize == st->a->items[pa].size && !memcmp(a, st->a->items[pa].data, asize)));
	assert(!b || (bsize == st->b->items[pb].size && !memcmp(b, st->b->items[pb].data, bsize)));
	assert(!(in_a && in_b && same_item(&st->a->items[pa], &st->b->items[pb])));
	st->found++;
	return 0;
}

static unsigned int expected_diff(const struct model *a, const struct model *b)
{
	unsigned int i = 0, j = 0, n = 0;

	while (i < a->n || j < b->n) {
		int c = i == a->n ? 1 : j == b->n ? -1 : tlfs_key_cmp(&a->items[i].key, &b->items[j].key);

		if (c != 0 || !same_item(&a->items[i], &b->items[j]))
			n++;
		i += c <= 0;
		j += c >= 0;
	}
	return n;
}

static void check_diff(int x, int y)
{
	struct diff_state st = { &models[x], &models[y], 0, { 0, 0, 0 } };

	assert(tlfs_tree_diff(&counting_ops, NULL, roots[x].bnr, roots[x].level, roots[y].bnr, roots[y].level,
			      diff_cb, &st) == 0);
	assert(st.found == expected_diff(&models[x], &models[y]));
}

static bool deep;

static void random_item(struct item *it)
{
	u32 e = rnd() % 4 ? 0 : 1 + rnd() % (EXTENTS - 1);
	unsigned int big = deep || rnd() % 10 == 0;

	it->key.objectid = 256 + rnd() % 3000;
	it->key.type = 1 + rnd() % 4;
	it->key.offset = rnd() % 16;
	it->size = (u16)(big ? 4 + rnd() % (TLFS_MAX_ITEM - 4) : 4 + rnd() % 120);
	for (u16 i = 0; i < it->size; i++)
		it->data[i] = (u8)rnd();
	memcpy(it->data, &e, 4);
}

static void do_put(int t, bool replace)
{
	struct item it;
	unsigned int pos;
	int had, err;
	u32 e;

	random_item(&it);
	had = model_find(&models[t], &it.key, &pos);
	e = extent_of(it.data, it.size);
	if (e)
		s.ext[e]++;
	err = tlfs_tree_put(&tx_ops, NULL, s.generation, &roots[t], &it.key, it.data, it.size, replace);
	if (had && !replace) {
		assert(err == -EEXIST);
		if (e)
			s.ext[e]--;
		return;
	}
	assert(err == 0);
	if (!had) {
		assert(models[t].n < MAX_ITEMS);
		memmove(&models[t].items[pos + 1], &models[t].items[pos],
			(models[t].n - pos) * sizeof(struct item));
		models[t].n++;
	}
	models[t].items[pos] = it;
}

static void do_delete(int t)
{
	unsigned int pos;
	struct tlfs_key k;
	int err;

	if (models[t].n && rnd() % 4) {
		pos = rnd() % models[t].n;
		k = models[t].items[pos].key;
	} else {
		k = (struct tlfs_key){ 256 + rnd() % 400, 1 + rnd() % 4, rnd() % 16 };
	}
	err = tlfs_tree_delete(&tx_ops, NULL, s.generation, &roots[t], &k);
	if (model_find(&models[t], &k, &pos)) {
		assert(err == 0);
		memmove(&models[t].items[pos], &models[t].items[pos + 1],
			(models[t].n - pos - 1) * sizeof(struct item));
		models[t].n--;
	} else {
		assert(err == -ENOENT);
	}
}

struct change_item {
	struct item it;
	bool remove;
};

static int cmp_change(const void *a, const void *b)
{
	return tlfs_key_cmp(&((const struct change_item *)a)->it.key, &((const struct change_item *)b)->it.key);
}

static void model_apply(struct model *m, const struct item *it, bool remove)
{
	unsigned int pos;
	int had = model_find(m, &it->key, &pos);

	if (remove) {
		assert(had);
		memmove(&m->items[pos], &m->items[pos + 1], (m->n - pos - 1) * sizeof(struct item));
		m->n--;
		return;
	}
	if (!had) {
		assert(m->n < MAX_ITEMS);
		memmove(&m->items[pos + 1], &m->items[pos], (m->n - pos) * sizeof(struct item));
		m->n++;
	}
	m->items[pos] = *it;
}

static void do_batch(int t)
{
	static struct change_item ch[BATCH_MAX];
	struct tlfs_batch_item batch[BATCH_MAX];
	unsigned int n = 1 + rnd() % BATCH_MAX, k = 0;

	for (unsigned int i = 0; i < n; i++) {
		ch[i].remove = !deep && models[t].n && rnd() % 3 == 0;
		if (ch[i].remove)
			ch[i].it = models[t].items[rnd() % models[t].n];
		else
			random_item(&ch[i].it);
	}
	qsort(ch, n, sizeof(ch[0]), cmp_change);
	for (unsigned int i = 0; i < n; i++)
		if (i + 1 == n || tlfs_key_cmp(&ch[i].it.key, &ch[i + 1].it.key))
			ch[k++] = ch[i];
	for (unsigned int i = 0; i < k; i++) {
		u32 e = extent_of(ch[i].it.data, ch[i].it.size);

		batch[i] = (struct tlfs_batch_item){ ch[i].it.key, ch[i].it.data, ch[i].it.size, ch[i].remove };
		if (!ch[i].remove && e)
			s.ext[e]++;
	}
	assert(tlfs_tree_batch(&tx_ops, NULL, s.generation, &roots[t], batch, k) == 0);
	for (unsigned int i = 0; i < k; i++)
		model_apply(&models[t], &ch[i].it, ch[i].remove);
}

static void deep_batches(int t)
{
	assert(tlfs_tree_drop(&tx_ops, NULL, &roots[t]) == 0);
	assert(tlfs_tree_create(&tx_ops, NULL, s.generation, (u64)t + 1, &roots[t]) == 0);
	models[t].n = 0;
	deep = true;
	while (roots[t].level < 2 && models[t].n < MAX_ITEMS - BATCH_MAX)
		do_put(t, true);
	assert(roots[t].level >= 2);
	for (int i = 1; i <= 2000 && models[t].n < MAX_ITEMS - BATCH_MAX; i++) {
		do_batch(t);
		if (i % 100 == 0) {
			commit();
			check_structure();
			check_contents(t);
		}
	}
	deep = false;
}

static void leaf_use(u64 bnr, unsigned long *leaves, unsigned long *used)
{
	const u8 *block = s.mem[bnr];
	unsigned int n = tlfs_node_nritems(block);

	if (tlfs_node_level(block)) {
		for (unsigned int i = 0; i < n; i++)
			leaf_use(tlfs_node_child(block, i), leaves, used);
		return;
	}
	++*leaves;
	for (unsigned int i = 0; i < n; i++) {
		u16 size;

		tlfs_item_data(block, i, &size);
		*used += sizeof(struct tlfs_item) + size;
	}
}

static unsigned int random_fill(int t)
{
	unsigned long leaves = 0, used = 0;

	assert(tlfs_tree_drop(&tx_ops, NULL, &roots[t]) == 0);
	assert(tlfs_tree_create(&tx_ops, NULL, s.generation, (u64)t + 1, &roots[t]) == 0);
	models[t].n = 0;
	for (int i = 1; models[t].n < MAX_ITEMS / 2; i++) {
		do_put(t, true);
		if (i % 64 == 0)
			commit();
	}
	commit();
	check_structure();
	check_contents(t);
	leaf_use(roots[t].bnr, &leaves, &used);
	return (unsigned int)(used * 1000 / (leaves * TLFS_LEAF_SPACE));
}

static void do_clone(int from, int to)
{
	if (from == to)
		return;
	assert(tlfs_tree_drop(&tx_ops, NULL, &roots[to]) == 0);
	roots[to] = roots[from];
	s.ref[roots[to].bnr]++;
	models[to].n = models[from].n;
	memcpy(models[to].items, models[from].items, models[from].n * sizeof(struct item));
}

int main(int argc, char **argv)
{
	unsigned long ops = argc > 1 ? strtoul(argv[1], NULL, 10) : 100000;
	unsigned long splits = 0, crashes = 0;

	s.mem = calloc(BLOCKS, TLFS_NODE_SIZE);
	s.disk = calloc(BLOCKS, TLFS_NODE_SIZE);
	assert(s.mem && s.disk);
	for (unsigned int b = 0; b < 8; b++)
		s.ref[b] = 1;
	s.generation = 1;
	for (int t = 0; t < TREES; t++) {
		models[t].items = calloc(MAX_ITEMS, sizeof(struct item));
		disk_models[t].items = calloc(MAX_ITEMS, sizeof(struct item));
		assert(tlfs_tree_create(&tx_ops, NULL, s.generation, (u64)t + 1, &roots[t]) == 0);
	}
	commit();
	bool every = getenv("TLFS_TEST_EVERY") != NULL;

	signal(SIGABRT, on_abort);
	for (unsigned long i = 1; i <= ops; i++) {
		int t = (int)(rnd() % TREES);
		unsigned int r = rnd() % 100;
		unsigned int before = roots[t].level;

		assert(held.n == 0);
		step = i;
		last_tree = t;
		last_op = r < 50 ? "insert" : r < 60 ? "put" : r < 88 ? "delete" : r < 97 ? "batch" : "clone";
		if (models[t].n >= MAX_ITEMS - BATCH_MAX)
			do_delete(t);
		else if (r < 50)
			do_put(t, false);
		else if (r < 60)
			do_put(t, true);
		else if (r < 88)
			do_delete(t);
		else if (r < 97)
			do_batch(t);
		else
			do_clone(t, (int)(rnd() % TREES));
		if (every)
			check_contents(t);
		splits += roots[t].level > before;
		if (rnd() % 8 == 0)
			commit();
		else if (rnd() % 400 == 0) {
			if (rnd() % 2)
				torn_commit();
			crash();
			crashes++;
			check_structure();
			for (int k = 0; k < TREES; k++)
				check_contents(k);
		}
		if (i % 97 == 0)
			check_contents(t);
		if (i % 500 == 0)
			check_diff((int)(rnd() % TREES), (int)(rnd() % TREES));
		if (i % 1000 == 0) {
			commit();
			check_structure();
			for (int k = 0; k < TREES; k++)
				check_contents(k);
		}
	}
	commit();
	check_structure();
	for (int t = 0; t < TREES; t++)
		check_contents(t);
	deep_batches(2);
	printf("test-tree: put-only batches on a tree of %u levels, %u items\n", roots[2].level + 1, models[2].n);
	unsigned int fill = random_fill(2);

	assert(fill >= 750);
	printf("test-tree: leaves %u.%u%% full after inserts in random order\n", fill / 10, fill % 10);
	static u8 big[TLFS_MAX_ITEM + 1];
	struct tlfs_batch_item two[2] = { { { 1, 1, 0 }, big, 4, false }, { { 1, 1, 1 }, big, sizeof(big), false } };

	assert(tlfs_tree_batch(&tx_ops, NULL, s.generation, &roots[2], two, 2) == -E2BIG);
	while (models[0].n < 5000)
		do_put(0, false);
	do_clone(0, 1);
	for (int k = 0; k < 5; k++)
		do_put(1, true);
	reads = 0;
	check_diff(0, 1);
	assert(reads <= 2 * (unsigned long)(roots[0].level + 1) * 5 + 2);
	printf("test-tree: diff of a clone with 5 changes read %lu block(s)\n", reads);
	printf("test-tree: %lu operations, %lu root splits, %lu crashes, levels %u/%u/%u, items %u/%u/%u\n",
	       ops, splits, crashes, roots[0].level, roots[1].level, roots[2].level, models[0].n,
	       models[1].n, models[2].n);
	return 0;
}
