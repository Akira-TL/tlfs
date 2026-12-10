// SPDX-License-Identifier: GPL-2.0
#include "core.h"

#define LEAF_MAX_ITEMS	(TLFS_LEAF_SPACE / sizeof(struct tlfs_item))
#define MERGE_BELOW	(TLFS_LEAF_SPACE / 4)
#define PUSH_SLACK	(TLFS_LEAF_SPACE / 16)

struct entry {
	struct tlfs_key key;
	u16 size;
	const u8 *data;
};

struct leaf {
	unsigned int n;
	struct entry e[2 * LEAF_MAX_ITEMS + 1];
	u8 copy[2 * TLFS_NODE_SIZE];
	unsigned int used;
};

struct ptr {
	struct tlfs_key key;
	u64 bnr;
};

struct inner {
	unsigned int n;
	struct ptr p[2 * TLFS_PTRS_PER_NODE + 1];
};

struct change {
	u64 bnr;
	struct tlfs_key first;
	bool done;
	bool empty;
	bool split;
	bool key_gone;
	bool narrowed;
	u64 right;
	struct tlfs_key right_first;
};

struct tx {
	const struct tlfs_tx_ops *ops;
	void *ctx;
	u64 generation;
	u64 owner;
	struct tlfs_root *root;
	unsigned int *write_level;
};

struct frame {
	struct frame *up;
	void *block;
	unsigned int slot;
	u64 bnr;
	unsigned int level;
	bool locked;
	bool shared;
};

static struct tlfs_node_header *hdr(void *block)
{
	return block;
}

static unsigned int leaf_bytes(const struct leaf *l)
{
	unsigned int i, bytes = 0;

	for (i = 0; i < l->n; i++)
		bytes += sizeof(struct tlfs_item) + l->e[i].size;
	return bytes;
}

static void leaf_append(struct leaf *l, const void *block)
{
	unsigned int i, n = tlfs_node_nritems(block);

	for (i = 0; i < n; i++) {
		struct entry *e = &l->e[l->n++];
		const void *data = tlfs_item_data(block, i, &e->size);

		tlfs_node_key(block, i, &e->key);
		memcpy(l->copy + l->used, data, e->size);
		e->data = l->copy + l->used;
		l->used += e->size;
	}
}

static void leaf_pack(void *block, const struct entry *e, unsigned int n)
{
	struct tlfs_item *items = (struct tlfs_item *)((u8 *)block + TLFS_NODE_HEADER);
	unsigned int i, end = TLFS_NODE_SIZE;

	for (i = 0; i < n; i++) {
		end -= e[i].size;
		memmove((u8 *)block + end, e[i].data, e[i].size);
		tlfs_key_to_disk(&items[i].key, &e[i].key);
		items[i].offset = cpu_to_le16(end);
		items[i].size = cpu_to_le16(e[i].size);
	}
	hdr(block)->nritems = cpu_to_le16(n);
	hdr(block)->level = 0;
}

static void inner_load(struct inner *in, const void *block)
{
	unsigned int i, n = tlfs_node_nritems(block);

	in->n = n;
	for (i = 0; i < n; i++) {
		tlfs_node_key(block, i, &in->p[i].key);
		in->p[i].bnr = tlfs_node_child(block, i);
	}
}

static void inner_pack(void *block, const struct ptr *p, unsigned int n, unsigned int level, u64 generation)
{
	struct tlfs_key_ptr *ptrs = (struct tlfs_key_ptr *)((u8 *)block + TLFS_NODE_HEADER);
	unsigned int i;

	for (i = 0; i < n; i++) {
		tlfs_key_to_disk(&ptrs[i].key, &p[i].key);
		ptrs[i].blockptr = cpu_to_le64(p[i].bnr);
		ptrs[i].generation = cpu_to_le64(generation);
	}
	hdr(block)->nritems = cpu_to_le16(n);
	hdr(block)->level = level;
}

static void init_header(void *block, u64 bnr, const struct tx *tx, unsigned int level)
{
	memset(block, 0, TLFS_NODE_SIZE);
	hdr(block)->magic = cpu_to_le32(TLFS_NODE_MAGIC);
	hdr(block)->bytenr = cpu_to_le64(bnr);
	hdr(block)->generation = cpu_to_le64(tx->generation);
	hdr(block)->owner = cpu_to_le64(tx->owner);
	hdr(block)->level = level;
}

static int new_node(const struct tx *tx, unsigned int level, u64 *bnr, void **data, void **handle)
{
	int err = tx->ops->alloc(tx->ctx, bnr, data, handle);

	if (err)
		return err;
	init_header(*data, *bnr, tx, level);
	tx->ops->dirty(tx->ctx, *handle);
	return 0;
}

static int child_refs(const struct tx *tx, const void *block, int delta)
{
	unsigned int i, n = tlfs_node_nritems(block);
	int err = 0;

	for (i = 0; i < n && !err; i++) {
		if (tlfs_node_level(block)) {
			err = tx->ops->ref(tx->ctx, tlfs_node_child(block, i), delta);
		} else {
			struct tlfs_key key;
			const void *data;
			u16 size;

			tlfs_node_key(block, i, &key);
			data = tlfs_item_data(block, i, &size);
			if (tx->ops->item_refs)
				err = tx->ops->item_refs(tx->ctx, &key, data, size, delta);
			if (!err && tx->ops->backref)
				err = tx->ops->backref(tx->ctx, &key, data, size, delta);
		}
	}
	return err;
}

static int read_node(const struct tx *tx, u64 bnr, int level, void **data, void **handle)
{
	int err = tx->ops->get(tx->ctx, bnr, data, handle);

	if (err)
		return err;
	if (!tlfs_node_level_ok(*data, level)) {
		tx->ops->put(tx->ctx, *handle);
		return -EUCLEAN;
	}
	return 0;
}

static int writable(const struct tx *tx, u64 bnr, u32 *count, bool *yes)
{
	int err = tx->ops->refcount(tx->ctx, bnr, count);

	*yes = !err && *count == 1 && tx->ops->fresh(tx->ctx, bnr);
	return err;
}

static int cow(const struct tx *tx, u64 bnr, int level, u64 *out, void **data, void **handle)
{
	void *old, *old_handle;
	bool in_place;
	u32 count;
	int err;

	err = read_node(tx, bnr, level, &old, &old_handle);
	if (err)
		return err;
	err = writable(tx, bnr, &count, &in_place);
	if (err) {
		tx->ops->put(tx->ctx, old_handle);
		return err;
	}
	if (in_place) {
		tx->ops->dirty(tx->ctx, old_handle);
		*out = bnr;
		*data = old;
		*handle = old_handle;
		return 0;
	}
	if (count > 1)
		err = child_refs(tx, old, 1);
	if (!err)
		err = tx->ops->alloc(tx->ctx, out, data, handle);
	if (err) {
		tx->ops->put(tx->ctx, old_handle);
		return err;
	}
	memcpy(*data, old, TLFS_NODE_SIZE);
	hdr(*data)->bytenr = cpu_to_le64(*out);
	hdr(*data)->generation = cpu_to_le64(tx->generation);
	hdr(*data)->owner = cpu_to_le64(tx->owner);
	tx->ops->dirty(tx->ctx, *handle);
	tx->ops->put(tx->ctx, old_handle);
	return tx->ops->ref(tx->ctx, bnr, -1);
}


static int cow_held(const struct tx *tx, u64 bnr, unsigned int level, enum tlfs_lock_mode mode,
		    struct tlfs_root *root, u64 *out, void **data, void **handle)
{
	int err = cow(tx, bnr, (int)level, out, data, handle);
	unsigned int now_level;
	u64 now;

	if (!err && *out != bnr && root)
		tlfs_root_publish(root, *out, level);
	if (err || *out != bnr)
		tlfs_node_unlock(tx->ops->locks, tx->ctx, bnr, level, mode);
	if (err || *out == bnr)
		return err;
	tlfs_node_lock(tx->ops->locks, tx->ctx, *out, level, mode);
	if (!root)
		return 0;
	tlfs_root_read(root, &now, &now_level);
	if (now == *out && now_level == level)
		return 0;
	tx->ops->put(tx->ctx, *handle);
	tlfs_node_unlock(tx->ops->locks, tx->ctx, *out, level, mode);
	return -EAGAIN;
}

static int cow_locked(const struct tx *tx, u64 bnr, unsigned int level, enum tlfs_lock_mode mode, u64 *out,
		      void **data, void **handle)
{
	int err;

	tlfs_node_lock(tx->ops->locks, tx->ctx, bnr, level, mode);
	err = cow_held(tx, bnr, level, mode, NULL, out, data, handle);
	return err;
}

static void unlock_node(const struct tx *tx, u64 bnr, unsigned int level, enum tlfs_lock_mode mode)
{
	tlfs_node_unlock(tx->ops->locks, tx->ctx, bnr, level, mode);
}
static void first_key(const void *block, struct tlfs_key *key)
{
	if (tlfs_node_nritems(block))
		tlfs_node_key(block, 0, key);
	else
		memset(key, 0, sizeof(*key));
}

static unsigned int split_point(const struct leaf *l, unsigned int slot)
{
	unsigned int i, half = leaf_bytes(l) / 2, bytes = 0;

	if (slot + 1 == l->n)
		return slot;
	for (i = 0; i + 1 < l->n; i++) {
		bytes += sizeof(struct tlfs_item) + l->e[i].size;
		if (bytes >= half)
			return i + 1;
	}
	return l->n - 1;
}

static int store_leaf(const struct tx *tx, void *block, struct leaf *l, unsigned int slot, struct change *out)
{
	void *right, *right_handle;
	unsigned int cut;
	int err;

	out->empty = l->n == 0;
	out->split = false;
	if (leaf_bytes(l) <= TLFS_LEAF_SPACE) {
		leaf_pack(block, l->e, l->n);
		first_key(block, &out->first);
		return 0;
	}
	cut = split_point(l, slot);
	err = new_node(tx, 0, &out->right, &right, &right_handle);
	if (err)
		return err;
	leaf_pack(block, l->e, cut);
	leaf_pack(right, l->e + cut, l->n - cut);
	first_key(block, &out->first);
	first_key(right, &out->right_first);
	out->split = true;
	tx->ops->put(tx->ctx, right_handle);
	return 0;
}

static int store_inner(const struct tx *tx, void *block, struct inner *in, unsigned int level,
		       struct change *out)
{
	void *right, *right_handle;
	unsigned int cut;
	int err;

	out->empty = in->n == 0;
	out->split = false;
	if (in->n <= TLFS_PTRS_PER_NODE) {
		inner_pack(block, in->p, in->n, level, tx->generation);
		out->first = in->n ? in->p[0].key : out->first;
		return 0;
	}
	cut = in->n / 2;
	err = new_node(tx, level, &out->right, &right, &right_handle);
	if (err)
		return err;
	inner_pack(block, in->p, cut, level, tx->generation);
	inner_pack(right, in->p + cut, in->n - cut, level, tx->generation);
	out->first = in->p[0].key;
	out->right_first = in->p[cut].key;
	out->split = true;
	tx->ops->put(tx->ctx, right_handle);
	return 0;
}

static struct tlfs_key_ptr *node_ptrs(void *block)
{
	return (struct tlfs_key_ptr *)((u8 *)block + TLFS_NODE_HEADER);
}

static void ptr_set(void *block, unsigned int slot, const struct tlfs_key *key, u64 bnr, u64 generation)
{
	struct tlfs_key_ptr *p = &node_ptrs(block)[slot];

	tlfs_key_to_disk(&p->key, key);
	p->blockptr = cpu_to_le64(bnr);
	p->generation = cpu_to_le64(generation);
}

static void ptr_repoint(void *block, unsigned int slot, u64 bnr, u64 generation)
{
	struct tlfs_key_ptr *p = &node_ptrs(block)[slot];

	p->blockptr = cpu_to_le64(bnr);
	p->generation = cpu_to_le64(generation);
}

static void ptr_insert(void *block, unsigned int slot, const struct tlfs_key *key, u64 bnr, u64 generation)
{
	struct tlfs_key_ptr *p = node_ptrs(block);
	unsigned int n = tlfs_node_nritems(block);

	memmove(p + slot + 1, p + slot, (n - slot) * sizeof(*p));
	ptr_set(block, slot, key, bnr, generation);
	hdr(block)->nritems = cpu_to_le16(n + 1);
}

void tlfs_node_remove_ptr(void *block, unsigned int slot)
{
	struct tlfs_key_ptr *p = node_ptrs(block);
	unsigned int n = tlfs_node_nritems(block);

	memmove(p + slot, p + slot + 1, (n - slot - 1) * sizeof(*p));
	hdr(block)->nritems = cpu_to_le16(n - 1);
}

static unsigned int node_fill(void *block)
{
	unsigned int n = tlfs_node_nritems(block);

	if (n == 0)
		return 0;

	if (tlfs_node_level(block))
		return n * sizeof(struct tlfs_key_ptr);
	return TLFS_LEAF_SPACE - (le16_to_cpu(((struct tlfs_item *)((u8 *)block + TLFS_NODE_HEADER))[n - 1].offset)
				  - TLFS_NODE_HEADER - n * sizeof(struct tlfs_item));
}

static int merge_fits(const struct tx *tx, u64 abnr, u64 bbnr, unsigned int level, bool *fits)
{
	void *a, *ah, *b, *bh;
	int err = read_node(tx, abnr, (int)level, &a, &ah);

	if (err)
		return err;
	err = read_node(tx, bbnr, (int)level, &b, &bh);
	if (!err) {
		*fits = level ? tlfs_node_nritems(a) + tlfs_node_nritems(b) <= TLFS_PTRS_PER_NODE :
				node_fill(a) + node_fill(b) <= TLFS_LEAF_SPACE;
		tx->ops->put(tx->ctx, bh);
	}
	tx->ops->put(tx->ctx, ah);
	return err;
}

static int merge_into(const struct tx *tx, void *a, const void *b, unsigned int level)
{
	if (level == 0) {
		struct leaf *l = tlfs_malloc(sizeof(*l));

		if (!l)
			return -ENOMEM;
		l->n = 0;
		l->used = 0;
		leaf_append(l, a);
		leaf_append(l, b);
		leaf_pack(a, l->e, l->n);
		tlfs_free(l);
	} else {
		struct inner *x = tlfs_malloc(sizeof(*x)), *y = tlfs_malloc(sizeof(*y));

		if (!x || !y) {
			tlfs_free(x);
			tlfs_free(y);
			return -ENOMEM;
		}
		inner_load(x, a);
		inner_load(y, b);
		memcpy(x->p + x->n, y->p, y->n * sizeof(y->p[0]));
		inner_pack(a, x->p, x->n + y->n, level, tx->generation);
		tlfs_free(x);
		tlfs_free(y);
	}
	return 0;
}

static int try_merge(const struct tx *tx, void *parent, unsigned int slot, unsigned int level)
{
	unsigned int left = slot > 0 ? slot - 1 : slot, right = left + 1;
	void *a, *ah, *b, *bh;
	u64 abnr, bbnr;
	bool fits = false;
	int err;

	if (right >= tlfs_node_nritems(parent))
		return 0;
	abnr = tlfs_node_child(parent, left);
	bbnr = tlfs_node_child(parent, right);
	tlfs_node_lock(tx->ops->locks, tx->ctx, abnr, level - 1, TLFS_LOCK_WRITE);
	tlfs_node_lock(tx->ops->locks, tx->ctx, bbnr, level - 1, TLFS_LOCK_SIBLING);
	err = merge_fits(tx, abnr, bbnr, level - 1, &fits);
	unlock_node(tx, bbnr, level - 1, TLFS_LOCK_SIBLING);
	if (err || !fits) {
		unlock_node(tx, abnr, level - 1, TLFS_LOCK_WRITE);
		return err;
	}
	err = cow_held(tx, abnr, level - 1, TLFS_LOCK_WRITE, NULL, &abnr, &a, &ah);
	if (err)
		return err;
	err = cow_locked(tx, bbnr, level - 1, TLFS_LOCK_SIBLING, &bbnr, &b, &bh);
	if (err) {
		tx->ops->put(tx->ctx, ah);
		unlock_node(tx, abnr, level - 1, TLFS_LOCK_WRITE);
		return err;
	}
	ptr_repoint(parent, left, abnr, tx->generation);
	ptr_repoint(parent, right, bbnr, tx->generation);
	err = merge_into(tx, a, b, level - 1);
	if (!err) {
		memset(b, 0, TLFS_NODE_SIZE);
		err = tx->ops->ref(tx->ctx, bbnr, -1);
		tlfs_node_remove_ptr(parent, right);
	}
	tx->ops->put(tx->ctx, ah);
	tx->ops->put(tx->ctx, bh);
	unlock_node(tx, abnr, level - 1, TLFS_LOCK_WRITE);
	unlock_node(tx, bbnr, level - 1, TLFS_LOCK_SIBLING);
	return err;
}

enum op { OP_INSERT, OP_REPLACE, OP_PUT, OP_DELETE };

struct request {
	enum op op;
	const struct tlfs_key *key;
	const void *data;
	u16 size;
	bool keep_refs;
	const struct tlfs_batch_item *rest;
	unsigned int nrest;
	unsigned int taken;
	bool puts;
};

static struct tlfs_item *leaf_items(void *block)
{
	return (struct tlfs_item *)((u8 *)block + TLFS_NODE_HEADER);
}

static unsigned int leaf_data_end(void *block)
{
	unsigned int n = tlfs_node_nritems(block);

	return n ? le16_to_cpu(leaf_items(block)[n - 1].offset) : TLFS_NODE_SIZE;
}

static void leaf_remove(void *block, unsigned int slot)
{
	struct tlfs_item *it = leaf_items(block);
	unsigned int n = tlfs_node_nritems(block), end = leaf_data_end(block), i;
	unsigned int off = le16_to_cpu(it[slot].offset), size = le16_to_cpu(it[slot].size);

	memmove((u8 *)block + end + size, (u8 *)block + end, off - end);
	for (i = slot + 1; i < n; i++)
		it[i].offset = cpu_to_le16(le16_to_cpu(it[i].offset) + size);
	memmove(it + slot, it + slot + 1, (n - slot - 1) * sizeof(*it));
	hdr(block)->nritems = cpu_to_le16(n - 1);
}

static void leaf_insert_run(void *block, unsigned int slot, const struct entry *e, unsigned int k)
{
	struct tlfs_item *it = leaf_items(block);
	unsigned int n = tlfs_node_nritems(block), end = leaf_data_end(block), bytes = 0, i;
	unsigned int top = slot < n ? le16_to_cpu(it[slot].offset) + le16_to_cpu(it[slot].size) : end;

	for (i = 0; i < k; i++)
		bytes += e[i].size;
	memmove((u8 *)block + end - bytes, (u8 *)block + end, top - end);
	for (i = slot; i < n; i++)
		it[i].offset = cpu_to_le16(le16_to_cpu(it[i].offset) - bytes);
	memmove(it + slot + k, it + slot, (n - slot) * sizeof(*it));
	for (i = 0; i < k; i++) {
		top -= e[i].size;
		tlfs_key_to_disk(&it[slot + i].key, &e[i].key);
		it[slot + i].offset = cpu_to_le16(top);
		it[slot + i].size = cpu_to_le16(e[i].size);
		memcpy((u8 *)block + top, e[i].data, e[i].size);
	}
	hdr(block)->nritems = cpu_to_le16(n + k);
}

static void leaf_insert(void *block, unsigned int slot, const struct request *rq)
{
	struct entry e = { *rq->key, rq->size, rq->data };

	leaf_insert_run(block, slot, &e, 1);
}

static unsigned int share(const struct leaf *l, unsigned int have, bool front)
{
	unsigned int total = leaf_bytes(l), half = (have + total) / 2, moved = 0, k = 0;

	if (have + total > 2 * (TLFS_LEAF_SPACE - PUSH_SLACK))
		return 0;
	while (k + 1 < l->n) {
		const struct entry *e = &l->e[front ? k : l->n - 1 - k];
		unsigned int next = have + moved + sizeof(struct tlfs_item) + e->size;

		if (next > TLFS_LEAF_SPACE || (next > half && total - moved <= TLFS_LEAF_SPACE))
			break;
		moved = next - have;
		k++;
	}
	return total - moved <= TLFS_LEAF_SPACE ? k : 0;
}

static int open_sibling(const struct tx *tx, const struct frame *up, unsigned int slot, const struct leaf *l,
			bool left, void **block, void **handle)
{
	u64 bnr = tlfs_node_child(up->block, slot), now;
	unsigned int moved = 0;
	u32 count;
	int err;

	tlfs_node_lock(tx->ops->locks, tx->ctx, bnr, 0, TLFS_LOCK_SIBLING);
	err = read_node(tx, bnr, 0, block, handle);
	if (!err) {
		err = tx->ops->refcount(tx->ctx, bnr, &count);
		if (!err && count == 1)
			moved = share(l, node_fill(*block), left);
		tx->ops->put(tx->ctx, *handle);
	}
	if (err || !moved) {
		unlock_node(tx, bnr, 0, TLFS_LOCK_SIBLING);
		return err;
	}
	err = cow_held(tx, bnr, 0, TLFS_LOCK_SIBLING, NULL, &now, block, handle);
	if (err)
		return err;
	ptr_repoint(up->block, slot, now, tx->generation);
	return (int)moved;
}

static int push(const struct tx *tx, const struct frame *up, const struct leaf *l, bool left, unsigned int *moved)
{
	unsigned int slot = left ? up->slot - 1 : up->slot + 1;
	void *block, *handle;
	int got;

	if (left ? !up->slot : slot >= tlfs_node_nritems(up->block))
		return 0;
	got = open_sibling(tx, up, slot, l, left, &block, &handle);
	if (got <= 0)
		return got;
	*moved = (unsigned int)got;
	if (left) {
		leaf_insert_run(block, tlfs_node_nritems(block), l->e, *moved);
	} else {
		leaf_insert_run(block, 0, l->e + l->n - *moved, *moved);
		ptr_set(up->block, slot, &l->e[l->n - *moved].key, tlfs_node_child(up->block, slot), tx->generation);
	}
	tx->ops->put(tx->ctx, handle);
	unlock_node(tx, tlfs_node_child(up->block, slot), 0, TLFS_LOCK_SIBLING);
	return 0;
}

static int push_aside(const struct tx *tx, const struct frame *up, void *block, const struct leaf *l,
		      unsigned int slot, struct change *out)
{
	unsigned int left = 0, right = 0;
	int err;

	if (!up || !up->locked || up->shared)
		return 0;
	err = push(tx, up, l, true, &left);
	if (!err && !left)
		err = push(tx, up, l, false, &right);
	if (err || !(left || right))
		return err;
	leaf_pack(block, l->e + left, l->n - left - right);
	first_key(block, &out->first);
	out->empty = false;
	out->split = false;
	out->key_gone = slot < left;
	out->narrowed = right != 0;
	if (right)
		out->right_first = l->e[l->n - right].key;
	return 1;
}

static int leaf_split_insert(const struct tx *tx, const struct frame *up, void *block, unsigned int slot,
			     const struct request *rq, struct change *out)
{
	struct leaf *l = tlfs_malloc(sizeof(*l));
	int err;

	if (!l)
		return -ENOMEM;
	l->n = 0;
	l->used = 0;
	leaf_append(l, block);
	memmove(l->e + slot + 1, l->e + slot, (l->n - slot) * sizeof(l->e[0]));
	l->e[slot] = (struct entry){ *rq->key, rq->size, rq->data };
	l->n++;
	err = push_aside(tx, up, block, l, slot, out);
	if (!err)
		err = store_leaf(tx, block, l, slot, out);
	tlfs_free(l);
	return err < 0 ? err : 0;
}

static int leaf_apply(const struct tx *tx, const struct frame *up, void *block, const struct request *rq,
		      struct change *out)
{
	bool insert = rq->op != OP_DELETE;
	unsigned int slot;
	int miss = tlfs_node_search(block, rq->key, &slot), err = 0;

	if (miss && (rq->op == OP_DELETE || rq->op == OP_REPLACE))
		return -ENOENT;
	if (!miss && rq->op == OP_INSERT)
		return -EEXIST;
	if (!miss) {
		struct tlfs_item *it = &leaf_items(block)[slot];
		u8 *data = (u8 *)block + le16_to_cpu(it->offset);
		u16 old = le16_to_cpu(it->size);

		if (tx->ops->item_refs && !rq->keep_refs)
			err = tx->ops->item_refs(tx->ctx, rq->key, data, old, -1);
		if (!err && tx->ops->backref)
			err = tx->ops->backref(tx->ctx, rq->key, data, old, -1);
		if (err)
			return err;
		if (insert && rq->size == old) {
			memcpy(data, rq->data, old);
			insert = false;
		} else {
			leaf_remove(block, slot);
		}
	}
	if (rq->op != OP_DELETE && tx->ops->backref)
		err = tx->ops->backref(tx->ctx, rq->key, rq->data, rq->size, 1);
	if (err)
		return err;
	if (insert && node_fill(block) + sizeof(struct tlfs_item) + rq->size > TLFS_LEAF_SPACE)
		return leaf_split_insert(tx, up, block, slot, rq, out);
	if (insert)
		leaf_insert(block, slot, rq);
	out->empty = tlfs_node_nritems(block) == 0;
	out->split = false;
	first_key(block, &out->first);
	return 0;
}

static int split_insert(const struct tx *tx, void *block, unsigned int slot, const struct change *child,
			unsigned int level, struct change *out)
{
	struct inner *in = tlfs_malloc(sizeof(*in));
	int err;

	if (!in)
		return -ENOMEM;
	inner_load(in, block);
	memmove(in->p + slot + 2, in->p + slot + 1, (in->n - slot - 1) * sizeof(in->p[0]));
	in->p[slot + 1] = (struct ptr){ child->right_first, child->right };
	in->n++;
	err = store_inner(tx, block, in, level, out);
	tlfs_free(in);
	return err;
}

static int merge_if_small(const struct tx *tx, void *block, unsigned int slot, unsigned int level)
{
	unsigned int n = tlfs_node_nritems(block), s = slot < n ? slot : n - 1;
	void *c, *ch;
	u64 child;
	bool small = false;
	int err;

	if (n < 2)
		return 0;
	child = tlfs_node_child(block, s);
	tlfs_node_lock(tx->ops->locks, tx->ctx, child, level - 1, TLFS_LOCK_READ);
	err = tx->ops->get(tx->ctx, child, &c, &ch);
	if (!err) {
		small = node_fill(c) < MERGE_BELOW;
		tx->ops->put(tx->ctx, ch);
	}
	tlfs_node_unlock(tx->ops->locks, tx->ctx, child, level - 1, TLFS_LOCK_READ);
	if (err)
		return err;
	return small ? try_merge(tx, block, s, level) : 0;
}

static void release_up(const struct tx *tx, struct frame *f)
{
	for (; f && f->locked; f = f->up) {
		unlock_node(tx, f->bnr, f->level, f->shared ? TLFS_LOCK_READ : TLFS_LOCK_WRITE);
		f->locked = false;
	}
}

static bool safe(void *block, unsigned int level, const struct request *rq)
{
	unsigned int n = tlfs_node_nritems(block), slot;
	struct tlfs_key first;
	u16 size = 0;

	if (!n || (rq->nrest && !rq->puts))
		return false;
	tlfs_node_key(block, 0, &first);
	if (tlfs_key_cmp(rq->key, &first) <= 0)
		return false;
	if (rq->op != OP_DELETE)
		return level ? n < TLFS_PTRS_PER_NODE :
			       node_fill(block) + sizeof(struct tlfs_item) + rq->size <= TLFS_LEAF_SPACE;
	if (level)
		return (n - 1) * sizeof(struct tlfs_key_ptr) >= MERGE_BELOW;
	if (!tlfs_node_search(block, rq->key, &slot))
		tlfs_item_data(block, slot, &size);
	return node_fill(block) >= MERGE_BELOW + sizeof(struct tlfs_item) + size;
}

static int claim(const struct tx *tx, struct frame *up, u64 bnr, unsigned int level, const struct request *rq,
		 void **data, void **handle)
{
	bool in_place;
	u32 count;
	int err;

	tlfs_node_lock(tx->ops->locks, tx->ctx, bnr, level, TLFS_LOCK_WRITE);
	err = read_node(tx, bnr, (int)level, data, handle);
	if (!err) {
		err = writable(tx, bnr, &count, &in_place);
		if (!err && in_place && safe(*data, level, rq)) {
			tx->ops->dirty(tx->ctx, *handle);
			release_up(tx, up);
			return 0;
		}
		tx->ops->put(tx->ctx, *handle);
	}
	unlock_node(tx, bnr, level, TLFS_LOCK_WRITE);
	if (err)
		return err;
	*tx->write_level = level + 1;
	return -EAGAIN;
}

static bool fits(void *block, const struct request *rq)
{
	unsigned int slot;
	u16 old = 0;

	if (rq->op == OP_DELETE)
		return true;
	if (!tlfs_node_search(block, rq->key, &slot)) {
		tlfs_item_data(block, slot, &old);
		return node_fill(block) - old + rq->size <= TLFS_LEAF_SPACE;
	}
	return node_fill(block) + sizeof(struct tlfs_item) + rq->size <= TLFS_LEAF_SPACE;
}

static struct request item_request(const struct tlfs_batch_item *it)
{
	return (struct request){ .op = it->remove ? OP_DELETE : OP_PUT, .key = &it->key, .data = it->data, .size = it->size };
}

static int leaf_batch(const struct tx *tx, void *block, struct request *rq, const struct tlfs_key *hi,
		      struct change *out)
{
	int err = 0;

	while (!err && rq->taken < rq->nrest) {
		struct request next = item_request(&rq->rest[rq->taken]);

		if ((hi && tlfs_key_cmp(next.key, hi) >= 0) || !fits(block, &next))
			break;
		err = leaf_apply(tx, NULL, block, &next, out);
		if (!err)
			rq->taken++;
	}
	return err;
}

static int grow_root(const struct tx *tx, struct frame *me, struct change *out)
{
	struct ptr p[2] = { { out->first, out->bnr }, { out->right_first, out->right } };
	void *block, *handle;
	u64 bnr;
	int err = new_node(tx, me->level + 1, &bnr, &block, &handle);

	if (err)
		return err;
	inner_pack(block, p, 2, me->level + 1, tx->generation);
	tx->ops->put(tx->ctx, handle);
	tlfs_root_publish(tx->root, bnr, me->level + 1);
	out->split = false;
	return 0;
}

static int shrink_root(const struct tx *tx, struct frame *me, void **handle)
{
	while (me->level > 0 && tlfs_node_nritems(me->block) == 1) {
		u64 child = tlfs_node_child(me->block, 0), old = me->bnr;
		void *block, *h;
		int err;

		tlfs_node_lock(tx->ops->locks, tx->ctx, child, me->level - 1, TLFS_LOCK_WRITE);
		err = read_node(tx, child, (int)me->level - 1, &block, &h);
		if (err) {
			tlfs_node_unlock(tx->ops->locks, tx->ctx, child, me->level - 1, TLFS_LOCK_WRITE);
			return err;
		}
		tlfs_root_publish(tx->root, child, me->level - 1);
		err = tx->ops->ref(tx->ctx, old, -1);
		tx->ops->put(tx->ctx, *handle);
		unlock_node(tx, old, me->level, TLFS_LOCK_WRITE);
		*handle = h;
		me->block = block;
		me->bnr = child;
		me->level--;
		if (err)
			return err;
	}
	return 0;
}

static int settle_root(const struct tx *tx, struct frame *me, void **handle, struct change *out)
{
	if (out->split)
		return grow_root(tx, me, out);
	if (me->level == 0 && out->empty) {
		init_header(me->block, me->bnr, tx, 0);
		tx->ops->dirty(tx->ctx, *handle);
		out->empty = false;
		return 0;
	}
	return shrink_root(tx, me, handle);
}

static int apply(const struct tx *tx, struct frame *up, u64 bnr, unsigned int level, struct request *rq,
		 const struct tlfs_key *hi, struct change *out)
{
	struct frame me = { up, NULL, 0, 0, level, true, false };
	bool under_shared = up && up->shared;
	struct tlfs_key next;
	struct change child;
	void *handle;
	int miss, err;

	out->bnr = bnr;
	if (under_shared)
		err = claim(tx, up, bnr, level, rq, &me.block, &handle);
	else if (up)
		err = cow_locked(tx, bnr, level, TLFS_LOCK_WRITE, &out->bnr, &me.block, &handle);
	else
		err = cow_held(tx, bnr, level, TLFS_LOCK_WRITE, tx->root, &out->bnr, &me.block, &handle);
	if (err)
		return err;
	me.bnr = out->bnr;
	out->done = false;
	if (up && !under_shared) {
		ptr_repoint(up->block, up->slot, me.bnr, tx->generation);
		if (safe(me.block, level, rq))
			release_up(tx, up);
	}
	if (level == 0) {
		out->key_gone = false;
		out->narrowed = false;
		err = leaf_apply(tx, up, me.block, rq, out);
		if (!err && !out->split && !out->key_gone)
			err = leaf_batch(tx, me.block, rq, out->narrowed ? &out->right_first : hi, out);
		goto out;
	}
	miss = tlfs_node_search(me.block, rq->key, &me.slot);
	if (miss && me.slot > 0)
		me.slot--;
	if (me.slot + 1 < tlfs_node_nritems(me.block)) {
		tlfs_node_key(me.block, me.slot + 1, &next);
		hi = &next;
	}
	err = apply(tx, &me, tlfs_node_child(me.block, me.slot), level - 1, rq, hi, &child);
	if (err || !me.locked)
		goto out;
	if (child.empty) {
		err = tx->ops->ref(tx->ctx, child.bnr, -1);
		tlfs_node_remove_ptr(me.block, me.slot);
	} else {
		ptr_set(me.block, me.slot, &child.first, child.bnr, tx->generation);
		if (child.split && tlfs_node_nritems(me.block) == TLFS_PTRS_PER_NODE) {
			err = split_insert(tx, me.block, me.slot, &child, level, out);
			goto out;
		}
		if (child.split)
			ptr_insert(me.block, me.slot + 1, &child.right_first, child.right, tx->generation);
	}
	if (!err && (rq->op == OP_DELETE || rq->nrest))
		err = merge_if_small(tx, me.block, me.slot, level);
	out->empty = tlfs_node_nritems(me.block) == 0;
	out->split = false;
	first_key(me.block, &out->first);
out:
	if (!err && !up && me.locked)
		err = settle_root(tx, &me, &handle, out);
	out->done = !me.locked;
	tx->ops->put(tx->ctx, handle);
	if (me.locked)
		unlock_node(tx, me.bnr, me.level, TLFS_LOCK_WRITE);
	return err;
}

static int read_down(const struct tx *tx, u64 bnr, unsigned int level, struct request *rq, struct change *out)
{
	struct tlfs_key bound;
	bool bounded = false;

	for (;;) {
		struct frame me = { NULL, NULL, 0, bnr, level, true, true };
		void *handle;
		u32 count = 0;
		u64 child;
		int miss, err = read_node(tx, bnr, (int)level, &me.block, &handle);

		if (!err) {
			err = tx->ops->refcount(tx->ctx, bnr, &count);
			if (err || count > 1)
				tx->ops->put(tx->ctx, handle);
		}
		if (err || count > 1) {
			unlock_node(tx, bnr, level, TLFS_LOCK_READ);
			if (err)
				return err;
			*tx->write_level = level + 1;
			return -EAGAIN;
		}
		miss = tlfs_node_search(me.block, rq->key, &me.slot);
		if (miss && me.slot > 0)
			me.slot--;
		child = tlfs_node_child(me.block, me.slot);
		if (me.slot + 1 < tlfs_node_nritems(me.block)) {
			tlfs_node_key(me.block, me.slot + 1, &bound);
			bounded = true;
		}
		if (level - 1 <= *tx->write_level) {
			err = apply(tx, &me, child, level - 1, rq, bounded ? &bound : NULL, out);
			tx->ops->put(tx->ctx, handle);
			if (me.locked)
				unlock_node(tx, bnr, level, TLFS_LOCK_READ);
			return err;
		}
		tlfs_node_lock(tx->ops->locks, tx->ctx, child, level - 1, TLFS_LOCK_READ);
		tx->ops->put(tx->ctx, handle);
		unlock_node(tx, bnr, level, TLFS_LOCK_READ);
		bnr = child;
		level--;
	}
}

static int descend(const struct tx *tx, struct request *rq, struct change *out)
{
	enum tlfs_lock_mode mode;
	unsigned int level;
	u64 bnr;
	int err;

	tlfs_root_read(tx->root, &bnr, &level);
	mode = level > *tx->write_level ? TLFS_LOCK_READ : TLFS_LOCK_WRITE;
	err = tlfs_root_enter(tx->ops->locks, tx->ctx, tx->root, mode, &bnr, &level);
	if (err || mode == TLFS_LOCK_WRITE)
		return err ?: apply(tx, NULL, bnr, level, rq, NULL, out);
	if (level > *tx->write_level)
		return read_down(tx, bnr, level, rq, out);
	unlock_node(tx, bnr, level, TLFS_LOCK_READ);
	return -EAGAIN;
}

static int run(const struct tlfs_tx_ops *ops, void *ctx, u64 generation, struct tlfs_root *root, struct request *rq)
{
	unsigned int write_level = rq->nrest && !rq->puts ? TLFS_MAX_LEVEL : 0;
	struct tx tx = { ops, ctx, generation, root->owner, root, &write_level };
	struct change top;
	int err;

	if (rq->op != OP_DELETE && rq->size > TLFS_MAX_ITEM)
		return -E2BIG;
	do
		err = descend(&tx, rq, &top);
	while (err == -EAGAIN);
	return err;
}

int tlfs_tree_create(const struct tlfs_tx_ops *ops, void *ctx, u64 generation, u64 owner,
		     struct tlfs_root *root)
{
	struct tx tx = { ops, ctx, generation, owner, NULL, NULL };
	void *block, *handle;
	int err = new_node(&tx, 0, &root->bnr, &block, &handle);

	if (err)
		return err;
	ops->put(ctx, handle);
	root->level = 0;
	root->owner = owner;
	return 0;
}

int tlfs_tree_put(const struct tlfs_tx_ops *ops, void *ctx, u64 generation, struct tlfs_root *root,
		  const struct tlfs_key *key, const void *data, u16 size, bool replace)
{
	struct request rq = { .op = replace ? OP_PUT : OP_INSERT, .key = key, .data = data, .size = size };

	return run(ops, ctx, generation, root, &rq);
}

int tlfs_tree_delete(const struct tlfs_tx_ops *ops, void *ctx, u64 generation,
		     struct tlfs_root *root, const struct tlfs_key *key)
{
	struct request rq = { .op = OP_DELETE, .key = key };

	return run(ops, ctx, generation, root, &rq);
}

int tlfs_tree_take(const struct tlfs_tx_ops *ops, void *ctx, u64 generation, struct tlfs_root *root,
		   const struct tlfs_key *key)
{
	struct request rq = { .op = OP_DELETE, .key = key, .keep_refs = true };

	return run(ops, ctx, generation, root, &rq);
}

int tlfs_tree_batch(const struct tlfs_tx_ops *ops, void *ctx, u64 generation, struct tlfs_root *root,
		    const struct tlfs_batch_item *items, unsigned int n)
{
	unsigned int i, puts;
	int err = 0;

	for (i = 0; i < n; i++) {
		if (i && tlfs_key_cmp(&items[i - 1].key, &items[i].key) >= 0)
			return -EINVAL;
		if (!items[i].remove && items[i].size > TLFS_MAX_ITEM)
			return -E2BIG;
	}
	for (puts = n; puts > 0 && !items[puts - 1].remove; puts--)
		;
	for (i = 0; !err && i < n; i++) {
		struct request rq = item_request(&items[i]);

		rq.rest = items + i + 1;
		rq.nrest = n - i - 1;
		rq.puts = i >= puts;
		err = run(ops, ctx, generation, root, &rq);
		i += rq.taken;
	}
	return err;
}

static int drop(const struct tx *tx, u64 bnr, int level)
{
	void *block, *handle;
	u32 count;
	unsigned int i;
	int err = tx->ops->refcount(tx->ctx, bnr, &count);

	if (err)
		return err;
	if (count > 1)
		return tx->ops->ref(tx->ctx, bnr, -1);
	err = read_node(tx, bnr, level, &block, &handle);
	if (err)
		return err;
	if (tlfs_node_level(block)) {
		for (i = 0; i < tlfs_node_nritems(block) && !err; i++)
			err = drop(tx, tlfs_node_child(block, i), (int)tlfs_node_level(block) - 1);
	} else {
		err = child_refs(tx, block, -1);
	}
	tx->ops->put(tx->ctx, handle);
	return err ? err : tx->ops->ref(tx->ctx, bnr, -1);
}

int tlfs_tree_drop(const struct tlfs_tx_ops *ops, void *ctx, const struct tlfs_root *root)
{
	struct tx tx = { ops, ctx, 0, root->owner, NULL, NULL };

	return root->level < TLFS_MAX_LEVEL ? drop(&tx, root->bnr, root->level) : -EUCLEAN;
}

static void successor(struct tlfs_key *k)
{
	if (k->offset != ~0ULL) {
		k->offset++;
	} else if (k->type != 0xff) {
		k->type++;
		k->offset = 0;
	} else {
		k->objectid++;
		k->type = 0;
		k->offset = 0;
	}
}

static int visit_leaf(const void *block, unsigned int slot, tlfs_visit_fn visit, void *arg)
{
	unsigned int n = tlfs_node_nritems(block);
	int err = 0;

	for (; slot < n && !err; slot++) {
		struct tlfs_key key;
		const void *data;
		u16 size;

		data = tlfs_item_data(block, slot, &size);
		tlfs_node_key(block, slot, &key);
		err = visit(arg, &key, data, size);
	}
	return err;
}

static int scan_from(const struct tlfs_block_ops *ops, void *ctx, const struct tlfs_root *at, u64 bnr,
		     unsigned int level, const struct tlfs_key *want, u64 since, bool ahead, tlfs_visit_fn visit,
		     void *arg, struct tlfs_key *next, bool *more)
{
	int err;

	*more = false;
	if (at) {
		err = tlfs_root_enter(ops->locks, ctx, at, TLFS_LOCK_READ, &bnr, &level);
		if (err)
			return err;
	} else {
		tlfs_node_lock(ops->locks, ctx, bnr, level, TLFS_LOCK_READ);
	}
	for (;;) {
		const void *block;
		void *handle;
		unsigned int slot, n;
		u64 child;
		int miss;

		err = ops->get(ctx, bnr, &block, &handle);
		if (err)
			break;
		if (!tlfs_node_level_ok(block, level)) {
			ops->put(ctx, handle);
			err = -EUCLEAN;
			break;
		}
		n = tlfs_node_nritems(block);
		miss = tlfs_node_search(block, want, &slot);
		if (level == 0) {
			err = visit_leaf(block, slot, visit, arg);
			ops->put(ctx, handle);
			break;
		}
		if (miss && slot > 0)
			slot--;
		if (slot + 1 < n) {
			tlfs_node_key(block, slot + 1, next);
			*more = true;
		}
		if (since && tlfs_node_child_gen(block, slot) <= since) {
			ops->put(ctx, handle);
			break;
		}
		if (ahead && level == 1)
			tlfs_node_read_ahead(ops, ctx, block, slot + 1);
		child = tlfs_node_child(block, slot);
		ops->put(ctx, handle);
		tlfs_node_lock(ops->locks, ctx, child, level - 1, TLFS_LOCK_READ);
		tlfs_node_unlock(ops->locks, ctx, bnr, level, TLFS_LOCK_READ);
		bnr = child;
		level--;
	}
	tlfs_node_unlock(ops->locks, ctx, bnr, level, TLFS_LOCK_READ);
	return err;
}

int tlfs_tree_scan(const struct tlfs_block_ops *ops, void *ctx, u64 root, unsigned int level,
		   const struct tlfs_key *after, tlfs_visit_fn visit, void *arg)
{
	return tlfs_tree_scan_since(ops, ctx, root, level, after, 0, visit, arg);
}

static int scan(const struct tlfs_block_ops *ops, void *ctx, const struct tlfs_root *at, u64 root,
		unsigned int level, const struct tlfs_key *after, const struct tlfs_key *end, u64 since,
		tlfs_visit_fn visit, void *arg)
{
	struct tlfs_key want = *after, next;
	bool more, ahead = false;
	int err;

	if (level >= TLFS_MAX_LEVEL)
		return -EUCLEAN;
	successor(&want);
	for (;;) {
		err = scan_from(ops, ctx, at, root, level, &want, since, ahead, visit, arg, &next, &more);
		if (err)
			return err < 0 ? err : 0;
		if (!more || (end && tlfs_key_cmp(&next, end) >= 0))
			return -ENOENT;
		want = next;
		ahead = true;
	}
}

struct first {
	struct tlfs_key *key;
	void *out;
	u16 room;
	u16 *size;
};

static int take_first(void *arg, const struct tlfs_key *key, const void *data, u16 size)
{
	struct first *f = arg;

	*f->key = *key;
	*f->size = size;
	if (size > f->room)
		return -EOVERFLOW;
	memcpy(f->out, data, size);
	return 1;
}

int tlfs_tree_scan_since(const struct tlfs_block_ops *ops, void *ctx, u64 root, unsigned int level,
			 const struct tlfs_key *after, u64 since, tlfs_visit_fn visit, void *arg)
{
	return scan(ops, ctx, NULL, root, level, after, NULL, since, visit, arg);
}

int tlfs_tree_scan_at(const struct tlfs_block_ops *ops, void *ctx, const struct tlfs_root *root,
		      const struct tlfs_key *after, u64 since, tlfs_visit_fn visit, void *arg)
{
	return scan(ops, ctx, root, 0, 0, after, NULL, since, visit, arg);
}

struct bounded {
	const struct tlfs_key *end;
	tlfs_visit_fn visit;
	void *arg;
};

static int visit_below(void *arg, const struct tlfs_key *key, const void *data, u16 size)
{
	struct bounded *b = arg;

	return tlfs_key_cmp(key, b->end) >= 0 ? 1 : b->visit(b->arg, key, data, size);
}

int tlfs_tree_range_at(const struct tlfs_block_ops *ops, void *ctx, const struct tlfs_root *root,
		       const struct tlfs_key *after, const struct tlfs_key *end, tlfs_visit_fn visit, void *arg)
{
	struct bounded b = { end, visit, arg };

	return scan(ops, ctx, root, 0, 0, after, end, 0, visit_below, &b);
}

int tlfs_tree_next(const struct tlfs_block_ops *ops, void *ctx, u64 root, unsigned int level,
		   const struct tlfs_key *after, struct tlfs_key *key, void *out, u16 room, u16 *size)
{
	struct first f = { key, out, room, size };

	return tlfs_tree_scan(ops, ctx, root, level, after, take_first, &f);
}

int tlfs_tree_next_at(const struct tlfs_block_ops *ops, void *ctx, const struct tlfs_root *root,
		      const struct tlfs_key *after, struct tlfs_key *key, void *out, u16 room, u16 *size)
{
	struct first f = { key, out, room, size };

	return tlfs_tree_scan_at(ops, ctx, root, after, 0, take_first, &f);
}

struct diff {
	const struct tlfs_block_ops *ops;
	void *ctx;
	tlfs_diff_fn fn;
	void *arg;
};

static bool key_in_range(const struct tlfs_key *k, const struct tlfs_key *lo, const struct tlfs_key *hi)
{
	return (!lo || tlfs_key_cmp(k, lo) >= 0) && (!hi || tlfs_key_cmp(k, hi) < 0);
}

static unsigned int first_in(const void *leaf, const struct tlfs_key *lo)
{
	unsigned int n = tlfs_node_nritems(leaf), slot = 0;
	struct tlfs_key k;

	while (slot < n && lo) {
		tlfs_node_key(leaf, slot, &k);
		if (tlfs_key_cmp(&k, lo) >= 0)
			break;
		slot++;
	}
	return slot;
}

static int diff_leaves(struct diff *d, const void *a, const void *b, const struct tlfs_key *lo,
		       const struct tlfs_key *hi)
{
	unsigned int i = first_in(a, lo), j = first_in(b, lo), na = tlfs_node_nritems(a), nb = tlfs_node_nritems(b);
	int err = 0;

	while (!err) {
		struct tlfs_key ka, kb;
		bool has_a = i < na, has_b = j < nb;
		const void *da = NULL, *db = NULL;
		u16 sa = 0, sb = 0;
		int cmp;

		if (has_a) {
			tlfs_node_key(a, i, &ka);
			has_a = key_in_range(&ka, lo, hi);
		}
		if (has_b) {
			tlfs_node_key(b, j, &kb);
			has_b = key_in_range(&kb, lo, hi);
		}
		if (!has_a && !has_b)
			break;
		cmp = !has_a ? 1 : !has_b ? -1 : tlfs_key_cmp(&ka, &kb);
		if (cmp <= 0)
			da = tlfs_item_data(a, i++, &sa);
		if (cmp >= 0)
			db = tlfs_item_data(b, j++, &sb);
		if (cmp || sa != sb || memcmp(da, db, sa))
			err = d->fn(d->arg, cmp <= 0 ? &ka : &kb, da, sa, db, sb);
	}
	return err;
}

static void child_range(const void *block, unsigned int i, const struct tlfs_key *lo, const struct tlfs_key *hi,
			struct tlfs_key *from, struct tlfs_key *to, const struct tlfs_key **clo, const struct tlfs_key **chi)
{
	unsigned int n = tlfs_node_nritems(block);

	*clo = lo;
	*chi = hi;
	if (i > 0) {
		tlfs_node_key(block, i, from);
		if (!lo || tlfs_key_cmp(from, lo) > 0)
			*clo = from;
	}
	if (i + 1 < n) {
		tlfs_node_key(block, i + 1, to);
		if (!hi || tlfs_key_cmp(to, hi) < 0)
			*chi = to;
	}
}

static bool empty_range(const struct tlfs_key *lo, const struct tlfs_key *hi)
{
	return lo && hi && tlfs_key_cmp(lo, hi) >= 0;
}

static int end_cmp(const struct tlfs_key *x, const struct tlfs_key *y)
{
	return !x ? (y ? 1 : 0) : !y ? -1 : tlfs_key_cmp(x, y);
}

static int diff_nodes(struct diff *d, u64 a, int la, u64 b, int lb, const struct tlfs_key *lo,
		      const struct tlfs_key *hi);

static int get_node(struct diff *d, u64 bnr, int level, const void **block, void **handle)
{
	int err = d->ops->get(d->ctx, bnr, block, handle);

	if (!err && !tlfs_node_level_ok(*block, level)) {
		d->ops->put(d->ctx, *handle);
		err = -EUCLEAN;
	}
	return err;
}

static int diff_join(struct diff *d, const void *na, int la, const void *nb, int lb, const struct tlfs_key *lo,
		     const struct tlfs_key *hi)
{
	unsigned int i = 0, j = 0, n = tlfs_node_nritems(na), m = tlfs_node_nritems(nb);
	int err = 0;

	while (!err && i < n && j < m) {
		struct tlfs_key fa, ta, fb, tb;
		const struct tlfs_key *alo, *ahi, *blo, *bhi, *clo, *chi;
		int c;

		child_range(na, i, lo, hi, &fa, &ta, &alo, &ahi);
		child_range(nb, j, lo, hi, &fb, &tb, &blo, &bhi);
		clo = !alo ? blo : !blo ? alo : tlfs_key_cmp(alo, blo) >= 0 ? alo : blo;
		c = end_cmp(ahi, bhi);
		chi = c <= 0 ? ahi : bhi;
		if (!empty_range(clo, chi))
			err = diff_nodes(d, tlfs_node_child(na, i), la - 1, tlfs_node_child(nb, j), lb - 1, clo, chi);
		i += c <= 0;
		j += c >= 0;
	}
	return err;
}

static int diff_nodes(struct diff *d, u64 a, int la, u64 b, int lb, const struct tlfs_key *lo,
		      const struct tlfs_key *hi)
{
	const void *block, *other;
	void *handle, *other_handle;
	bool expand_a = la > lb;
	unsigned int i, n;
	int err;

	if (a == b && la == lb)
		return 0;
	if (la == lb) {
		err = get_node(d, a, la, &block, &handle);
		if (err)
			return err;
		err = get_node(d, b, lb, &other, &other_handle);
		if (!err) {
			err = la ? diff_join(d, block, la, other, lb, lo, hi) : diff_leaves(d, block, other, lo, hi);
			d->ops->put(d->ctx, other_handle);
		}
		d->ops->put(d->ctx, handle);
		return err;
	}
	err = get_node(d, expand_a ? a : b, expand_a ? la : lb, &block, &handle);
	if (err)
		return err;
	n = tlfs_node_nritems(block);
	for (i = 0, err = 0; i < n && !err; i++) {
		struct tlfs_key from, to;
		const struct tlfs_key *clo, *chi;

		child_range(block, i, lo, hi, &from, &to, &clo, &chi);
		if (empty_range(clo, chi))
			continue;
		err = expand_a ? diff_nodes(d, tlfs_node_child(block, i), la - 1, b, lb, clo, chi) :
				 diff_nodes(d, a, la, tlfs_node_child(block, i), lb - 1, clo, chi);
	}
	d->ops->put(d->ctx, handle);
	return err;
}

int tlfs_tree_diff(const struct tlfs_block_ops *ops, void *ctx, u64 a, unsigned int la, u64 b, unsigned int lb,
		   tlfs_diff_fn fn, void *arg)
{
	struct diff d = { ops, ctx, fn, arg };

	if (la >= TLFS_MAX_LEVEL || lb >= TLFS_MAX_LEVEL)
		return -EUCLEAN;
	return diff_nodes(&d, a, (int)la, b, (int)lb, NULL, NULL);
}
