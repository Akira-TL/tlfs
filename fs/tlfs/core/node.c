// SPDX-License-Identifier: GPL-2.0
#include "core.h"

static const struct tlfs_node_header *header(const void *block)
{
	return block;
}

static const struct tlfs_item *items(const void *block)
{
	return (const struct tlfs_item *)((const u8 *)block + TLFS_NODE_HEADER);
}

static const struct tlfs_key_ptr *ptrs(const void *block)
{
	return (const struct tlfs_key_ptr *)((const u8 *)block + TLFS_NODE_HEADER);
}

int tlfs_key_cmp(const struct tlfs_key *a, const struct tlfs_key *b)
{
	if (a->objectid != b->objectid)
		return a->objectid < b->objectid ? -1 : 1;
	if (a->type != b->type)
		return a->type < b->type ? -1 : 1;
	if (a->offset != b->offset)
		return a->offset < b->offset ? -1 : 1;
	return 0;
}

void tlfs_key_to_disk(struct tlfs_disk_key *d, const struct tlfs_key *k)
{
	d->objectid = cpu_to_le64(k->objectid);
	d->type = k->type;
	d->offset = cpu_to_le64(k->offset);
}

void tlfs_key_from_disk(struct tlfs_key *k, const struct tlfs_disk_key *d)
{
	k->objectid = le64_to_cpu(d->objectid);
	k->type = d->type;
	k->offset = le64_to_cpu(d->offset);
}

u32 tlfs_block_csum(const void *block)
{
	return crc32c(~0U, (const u8 *)block + 4, TLFS_BLOCK_SIZE - 4);
}

void tlfs_block_seal(void *block)
{
	__le32 csum = cpu_to_le32(tlfs_block_csum(block));

	memcpy(block, &csum, sizeof(csum));
}

static u32 node_csum(const void *node)
{
	return crc32c(~0U, (const u8 *)node + 4, TLFS_NODE_SIZE - 4);
}

void tlfs_node_seal(void *node)
{
	__le32 csum = cpu_to_le32(node_csum(node));

	memcpy(node, &csum, sizeof(csum));
}

bool tlfs_node_csum_ok(const void *node)
{
	__le32 stored;

	memcpy(&stored, node, sizeof(stored));
	return le32_to_cpu(stored) == node_csum(node);
}

bool tlfs_block_csum_ok(const void *block)
{
	__le32 stored;

	memcpy(&stored, block, sizeof(stored));
	return le32_to_cpu(stored) == tlfs_block_csum(block);
}

u64 tlfs_unknown_compat(const struct tlfs_super *sb)
{
	return le64_to_cpu(sb->feature_compat) & ~TLFS_FEATURE_COMPAT_SUPP;
}

u64 tlfs_unknown_ro_compat(const struct tlfs_super *sb)
{
	return le64_to_cpu(sb->feature_ro_compat) & ~TLFS_FEATURE_RO_COMPAT_SUPP;
}

u64 tlfs_unknown_incompat(const struct tlfs_super *sb)
{
	return le64_to_cpu(sb->feature_incompat) & ~TLFS_FEATURE_INCOMPAT_SUPP;
}

const char *tlfs_super_problem(const struct tlfs_super *sb)
{
	if (le32_to_cpu(sb->magic) != TLFS_SUPER_MAGIC)
		return "bad magic";
	if (!tlfs_block_csum_ok(sb))
		return "bad checksum";
	if (le32_to_cpu(sb->version) != TLFS_VERSION)
		return "unsupported version";
	if (le32_to_cpu(sb->block_size) != TLFS_BLOCK_SIZE)
		return "unsupported block size";
	if (!(le64_to_cpu(sb->feature_incompat) & TLFS_FEATURE_INCOMPAT_NODE16K))
		return "old format with 4 KiB tree nodes, recreate it with mkfs.tlfs";
	if (!(le64_to_cpu(sb->feature_incompat) & TLFS_FEATURE_INCOMPAT_DIR_FILES))
		return "old format without directory entry counts, recreate it with mkfs.tlfs";
	if (!(le64_to_cpu(sb->feature_incompat) & TLFS_FEATURE_INCOMPAT_CONFLICT_IDS))
		return "old format with conflicts kept by record, recreate it with mkfs.tlfs";
	if (sb->root_level >= TLFS_MAX_LEVEL)
		return "root level out of range";
	if ((sb->rc_ext ? le64_to_cpu(sb->rc_pages) > TLFS_RC_PAGES(le64_to_cpu(sb->total_blocks)) :
			  le64_to_cpu(sb->rc_pages) != TLFS_RC_PAGES(le64_to_cpu(sb->total_blocks))) ||
	    TLFS_DATA_START(le64_to_cpu(sb->rc_pages)) >= le64_to_cpu(sb->total_blocks))
		return "layout does not match the device size";
	if (le64_to_cpu(sb->root_tree) < TLFS_DATA_START(le64_to_cpu(sb->rc_pages)) ||
	    le64_to_cpu(sb->root_tree) >= le64_to_cpu(sb->total_blocks))
		return "root tree outside the data area";
	if (le64_to_cpu(sb->free_blocks) > le64_to_cpu(sb->total_blocks))
		return "more free blocks than blocks";
	return NULL;
}

const char *tlfs_node_problem(const void *block, u64 bnr, int level)
{
	const struct tlfs_node_header *h = header(block);
	unsigned int n = le16_to_cpu(h->nritems);
	unsigned int i;

	if (le32_to_cpu(h->magic) != TLFS_NODE_MAGIC)
		return "bad magic";
	if (le64_to_cpu(h->bytenr) != bnr)
		return "written for another block";
	if (h->level >= TLFS_MAX_LEVEL || (level >= 0 && h->level != level))
		return "wrong level";
	if (h->level) {
		if (n == 0 || n > TLFS_PTRS_PER_NODE)
			return "item count out of range";
	} else {
		unsigned int end = TLFS_NODE_SIZE;

		if (n * sizeof(struct tlfs_item) > TLFS_LEAF_SPACE)
			return "item count out of range";
		for (i = 0; i < n; i++) {
			unsigned int off = le16_to_cpu(items(block)[i].offset);
			unsigned int size = le16_to_cpu(items(block)[i].size);

			if (off < TLFS_NODE_HEADER + n * sizeof(struct tlfs_item) || off + size > end)
				return "item data out of place";
			end = off;
		}
	}
	for (i = 1; i < n; i++) {
		struct tlfs_key a, b;

		tlfs_node_key(block, i - 1, &a);
		tlfs_node_key(block, i, &b);
		if (tlfs_key_cmp(&a, &b) >= 0)
			return "keys out of order";
	}
	return NULL;
}

const char *tlfs_node_read_problem(const void *block, u64 bnr)
{
	return tlfs_node_csum_ok(block) ? tlfs_node_problem(block, bnr, -1) : "bad checksum";
}

bool tlfs_node_level_ok(const void *block, int level)
{
	return level < 0 || header(block)->level == level;
}

unsigned int tlfs_node_nritems(const void *block)
{
	return le16_to_cpu(header(block)->nritems);
}

unsigned int tlfs_node_level(const void *block)
{
	return header(block)->level;
}

void tlfs_node_key(const void *block, unsigned int slot, struct tlfs_key *key)
{
	if (header(block)->level)
		tlfs_key_from_disk(key, &ptrs(block)[slot].key);
	else
		tlfs_key_from_disk(key, &items(block)[slot].key);
}

u64 tlfs_node_child(const void *block, unsigned int slot)
{
	return le64_to_cpu(ptrs(block)[slot].blockptr);
}

u64 tlfs_node_child_gen(const void *block, unsigned int slot)
{
	return le64_to_cpu(ptrs(block)[slot].generation);
}

const void *tlfs_item_data(const void *block, unsigned int slot, u16 *size)
{
	const struct tlfs_item *item = &items(block)[slot];

	*size = le16_to_cpu(item->size);
	return (const u8 *)block + le16_to_cpu(item->offset);
}

int tlfs_node_search(const void *block, const struct tlfs_key *key, unsigned int *slot)
{
	unsigned int lo = 0, hi = tlfs_node_nritems(block);

	while (lo < hi) {
		unsigned int mid = lo + (hi - lo) / 2;
		struct tlfs_key k;
		int cmp;

		tlfs_node_key(block, mid, &k);
		cmp = tlfs_key_cmp(&k, key);
		if (cmp == 0) {
			*slot = mid;
			return 0;
		}
		if (cmp < 0)
			lo = mid + 1;
		else
			hi = mid;
	}
	*slot = lo;
	return 1;
}

void tlfs_root_read(const struct tlfs_root *root, u64 *bnr, unsigned int *level)
{
	u32 seq;

	do {
		seq = READ_ONCE(root->seq);
		smp_rmb();
		*bnr = READ_ONCE(root->bnr);
		*level = READ_ONCE(root->level);
		smp_rmb();
	} while ((seq & 1) || seq != READ_ONCE(root->seq));
}

void tlfs_root_publish(struct tlfs_root *root, u64 bnr, unsigned int level)
{
	WRITE_ONCE(root->seq, root->seq + 1);
	smp_wmb();
	WRITE_ONCE(root->bnr, bnr);
	WRITE_ONCE(root->level, level);
	smp_wmb();
	WRITE_ONCE(root->seq, root->seq + 1);
}

struct tlfs_root tlfs_root_snapshot(const struct tlfs_root *root)
{
	struct tlfs_root s = { .owner = root->owner };
	unsigned int level;

	tlfs_root_read(root, &s.bnr, &level);
	s.level = level;
	return s;
}

int tlfs_root_enter(const struct tlfs_lock_ops *l, void *ctx, const struct tlfs_root *root,
		    enum tlfs_lock_mode mode, u64 *bnr, unsigned int *level)
{
	for (;;) {
		u64 now;
		unsigned int now_level;

		tlfs_root_read(root, bnr, level);
		if (*level >= TLFS_MAX_LEVEL)
			return -EUCLEAN;
		tlfs_node_lock(l, ctx, *bnr, *level, mode);
		tlfs_root_read(root, &now, &now_level);
		if (now == *bnr && now_level == *level)
			return 0;
		tlfs_node_unlock(l, ctx, *bnr, *level, mode);
	}
}

#define READ_AHEAD 32

void tlfs_node_read_ahead(const struct tlfs_block_ops *ops, void *ctx, const void *block, unsigned int from)
{
	unsigned int n = tlfs_node_nritems(block), i;

	for (i = from; ops->readahead && i < n && i < from + READ_AHEAD; i++)
		ops->readahead(ctx, tlfs_node_child(block, i));
}

static int lookup_locked(const struct tlfs_block_ops *ops, void *ctx, u64 bnr, unsigned int level,
			 const struct tlfs_key *key, bool near, void *out, u16 room, u16 *size)
{
	int err;

	for (;;) {
		const void *block, *data;
		void *handle;
		unsigned int slot;
		u64 child;
		int miss;
		u16 len;

		err = ops->get(ctx, bnr, &block, &handle);
		if (err)
			break;
		if (!tlfs_node_level_ok(block, level)) {
			ops->put(ctx, handle);
			err = -EUCLEAN;
			break;
		}
		miss = tlfs_node_search(block, key, &slot);
		if (level == 0) {
			data = miss ? NULL : tlfs_item_data(block, slot, &len);
			err = miss ? -ENOENT : len > room ? -EOVERFLOW : 0;
			if (data)
				*size = len;
			if (!err)
				memcpy(out, data, len);
			ops->put(ctx, handle);
			break;
		}
		if (miss && slot == 0) {
			ops->put(ctx, handle);
			err = -ENOENT;
			break;
		}
		slot = miss ? slot - 1 : slot;
		child = tlfs_node_child(block, slot);
		if (near && level == 1 && ops->cached && !ops->cached(ctx, child))
			tlfs_node_read_ahead(ops, ctx, block, slot + 1);
		ops->put(ctx, handle);
		tlfs_node_lock(ops->locks, ctx, child, level - 1, TLFS_LOCK_READ);
		tlfs_node_unlock(ops->locks, ctx, bnr, level, TLFS_LOCK_READ);
		bnr = child;
		level--;
	}
	tlfs_node_unlock(ops->locks, ctx, bnr, level, TLFS_LOCK_READ);
	return err;
}

static int lookup_from(const struct tlfs_block_ops *ops, void *ctx, u64 root, unsigned int level,
		       const struct tlfs_key *key, bool near, void *out, u16 room, u16 *size)
{
	if (level >= TLFS_MAX_LEVEL)
		return -EUCLEAN;
	tlfs_node_lock(ops->locks, ctx, root, level, TLFS_LOCK_READ);
	return lookup_locked(ops, ctx, root, level, key, near, out, room, size);
}

int tlfs_tree_lookup(const struct tlfs_block_ops *ops, void *ctx, u64 root, unsigned int level,
		     const struct tlfs_key *key, void *out, u16 room, u16 *size)
{
	return lookup_from(ops, ctx, root, level, key, false, out, room, size);
}

int tlfs_tree_lookup_near(const struct tlfs_block_ops *ops, void *ctx, u64 root, unsigned int level,
			  const struct tlfs_key *key, void *out, u16 room, u16 *size)
{
	return lookup_from(ops, ctx, root, level, key, true, out, room, size);
}

static int lookup_at(const struct tlfs_block_ops *ops, void *ctx, const struct tlfs_root *root,
		     const struct tlfs_key *key, bool near, void *out, u16 room, u16 *size)
{
	unsigned int level;
	u64 bnr;
	int err = tlfs_root_enter(ops->locks, ctx, root, TLFS_LOCK_READ, &bnr, &level);

	return err ?: lookup_locked(ops, ctx, bnr, level, key, near, out, room, size);
}

int tlfs_tree_lookup_at(const struct tlfs_block_ops *ops, void *ctx, const struct tlfs_root *root,
			const struct tlfs_key *key, void *out, u16 room, u16 *size)
{
	return lookup_at(ops, ctx, root, key, false, out, room, size);
}

int tlfs_tree_lookup_near_at(const struct tlfs_block_ops *ops, void *ctx, const struct tlfs_root *root,
			     const struct tlfs_key *key, void *out, u16 room, u16 *size)
{
	return lookup_at(ops, ctx, root, key, true, out, room, size);
}

u64 tlfs_fsid(const struct tlfs_super *sb)
{
	u64 a, b;

	memcpy(&a, sb->uuid, sizeof(a));
	memcpy(&b, sb->uuid + sizeof(a), sizeof(b));
	return a ^ b ^ TLFS_SUPER_MAGIC;
}

int tlfs_rc_choose(const void *slot0, const void *slot1, u64 page, u64 fsid, u64 committed, bool suspect,
		   u64 stale_gen, bool *rewrite)
{
	const struct tlfs_rc_page *slots[2] = { slot0, slot1 };
	bool damaged = false;
	u64 best_gen = 0;
	int best = -1, s;

	*rewrite = false;
	for (s = 0; s < 2; s++) {
		const struct tlfs_rc_page *rp = slots[s];
		u64 gen;

		if (le32_to_cpu(rp->magic) != TLFS_RC_MAGIC || le64_to_cpu(rp->fsid) != fsid ||
		    le64_to_cpu(rp->index) != page)
			continue;
		if (!tlfs_block_csum_ok(rp)) {
			if (suspect)
				*rewrite = true;
			else
				damaged = true;
			continue;
		}
		gen = le64_to_cpu(rp->generation);
		if (gen > committed || (suspect && gen == stale_gen)) {
			*rewrite = true;
			continue;
		}
		if (best < 0 || gen > best_gen) {
			best = s;
			best_gen = gen;
		}
	}
	if (best >= 0)
		return best;
	return damaged ? -EUCLEAN : TLFS_RC_EMPTY;
}

bool tlfs_intent_valid(const void *block, u64 fsid, u64 generation)
{
	const struct tlfs_intent *in = block;

	return le32_to_cpu(in->magic) == TLFS_INTENT_MAGIC && tlfs_block_csum_ok(block) &&
	       le64_to_cpu(in->fsid) == fsid && le64_to_cpu(in->generation) == generation &&
	       le32_to_cpu(in->nranges) <= TLFS_INTENT_RANGES;
}

bool tlfs_ranges_have(const struct tlfs_intent_range *r, u32 n, u64 page)
{
	u32 lo = 0, hi = n;

	while (lo < hi) {
		u32 mid = lo + (hi - lo) / 2;
		u64 first = le64_to_cpu(r[mid].first);

		if (page < first)
			hi = mid;
		else if (page >= first + le64_to_cpu(r[mid].count))
			lo = mid + 1;
		else
			return true;
	}
	return false;
}
