// SPDX-License-Identifier: GPL-2.0
#include "core.h"

const char *tlfs_extent_problem(const struct tlfs_key *key, const void *data, u16 size)
{
	const struct tlfs_zextent *z = data;
	bool packed = size == sizeof(*z);
	u64 blocks, flags;
	u16 disk, ram;

	if (size != sizeof(z->ext) && !packed)
		return "extent item has the wrong size";
	blocks = le64_to_cpu(z->ext.blocks);
	flags = le64_to_cpu(z->ext.flags);
	if (!blocks || blocks > key->offset + 1 || !z->ext.bytenr || packed != !!(flags & TLFS_EXTENT_COMPRESSED) ||
	    (flags & TLFS_EXTENT_FLAG_MASK & ~(u64)(TLFS_EXTENT_UNWRITTEN | TLFS_EXTENT_COMPRESSED)))
		return "malformed extent";
	if (!packed)
		return NULL;
	disk = le16_to_cpu(z->disk_blocks);
	ram = le16_to_cpu(z->ram_blocks);
	if (z->algo != TLFS_COMPRESS_ZSTD || !disk || disk >= ram || ram > TLFS_ZUNIT_BLOCKS ||
	    le16_to_cpu(z->skip) + blocks > ram || (flags & TLFS_EXTENT_UNWRITTEN))
		return "malformed compressed extent";
	return NULL;
}

int tlfs_extent_disk(const struct tlfs_key *key, const void *data, u16 size, u64 *bnr, u64 *n, u64 *shift)
{
	const struct tlfs_zextent *z = data;
	u64 blocks;

	if (size != sizeof(z->ext) && size != sizeof(*z))
		return -EUCLEAN;
	*bnr = le64_to_cpu(z->ext.bytenr);
	if (!*bnr)
		return 1;
	blocks = le64_to_cpu(z->ext.blocks);
	*n = size == sizeof(*z) ? le16_to_cpu(z->disk_blocks) : blocks;
	*shift = key->offset + 1 - blocks - (size == sizeof(*z) ? le16_to_cpu(z->skip) : 0) - *bnr;
	return 0;
}

static struct tlfs_holder *holder(struct tlfs_holders *s, u64 objectid, u64 shift)
{
	struct tlfs_holder *h;
	unsigned int i;

	for (i = 0; i < s->n; i++)
		if (s->h[i].objectid == objectid && s->h[i].shift == shift)
			return &s->h[i];
	if (s->n == s->cap) {
		unsigned int cap = s->cap ? 2 * s->cap : 4;

		h = tlfs_malloc(cap * sizeof(*h));
		if (!h)
			return NULL;
		if (s->n)
			memcpy(h, s->h, s->n * sizeof(*h));
		tlfs_free(s->h);
		s->h = h;
		s->cap = cap;
	}
	h = &s->h[s->n++];
	memset(h, 0, sizeof(*h));
	h->objectid = objectid;
	h->shift = shift;
	return h;
}

int tlfs_holders_add(struct tlfs_holders *s, u64 objectid, u64 shift, u64 mask, s64 delta)
{
	struct tlfs_holder *h = holder(s, objectid, shift);
	unsigned int i;

	if (!h)
		return -ENOMEM;
	for (i = 0; i < TLFS_BACKREF_BLOCKS; i++) {
		if (!(mask >> i & 1))
			continue;
		if ((s64)h->refs[i] + delta < 0)
			return -EUCLEAN;
		h->refs[i] += delta;
	}
	return 0;
}

int tlfs_holders_merge(struct tlfs_holders *dst, const struct tlfs_holders *src, int sign)
{
	unsigned int i, b;
	int err = 0;

	for (i = 0; !err && i < src->n; i++)
		for (b = 0; !err && b < TLFS_BACKREF_BLOCKS; b++)
			if (src->h[i].refs[b])
				err = tlfs_holders_add(dst, src->h[i].objectid, src->h[i].shift, 1ULL << b,
						       sign * (s64)src->h[i].refs[b]);
	return err;
}

int tlfs_holders_load(struct tlfs_holders *s, const struct tlfs_backref *e, unsigned int n)
{
	unsigned int i;
	int err = 0;

	for (i = 0; !err && i < n; i++)
		err = tlfs_holders_add(s, le64_to_cpu(e[i].objectid), le64_to_cpu(e[i].shift), le64_to_cpu(e[i].mask),
				       le32_to_cpu(e[i].refs));
	return err;
}

static u64 same_refs(const struct tlfs_holder *h, unsigned int b)
{
	u64 mask = 0;
	unsigned int i;

	for (i = b; i < TLFS_BACKREF_BLOCKS; i++)
		if (h->refs[i] == h->refs[b])
			mask |= 1ULL << i;
	return mask;
}

unsigned int tlfs_holders_store(const struct tlfs_holders *s, struct tlfs_backref *out)
{
	unsigned int i, b, n = 0;

	for (i = 0; i < s->n; i++) {
		u64 done = 0;

		for (b = 0; b < TLFS_BACKREF_BLOCKS; b++) {
			u64 mask;

			if (!s->h[i].refs[b] || (done >> b & 1))
				continue;
			mask = same_refs(&s->h[i], b);
			done |= mask;
			if (out)
				out[n] = (struct tlfs_backref){ .objectid = cpu_to_le64(s->h[i].objectid),
								.shift = cpu_to_le64(s->h[i].shift),
								.mask = cpu_to_le64(mask),
								.refs = cpu_to_le32(s->h[i].refs[b]) };
			n++;
		}
	}
	return n;
}

void tlfs_holders_free(struct tlfs_holders *s)
{
	tlfs_free(s->h);
	*s = (struct tlfs_holders){ 0 };
}

static struct tlfs_key backref_key(u64 group, unsigned int slot)
{
	return (struct tlfs_key){ TLFS_BACKREF_OBJECTID, TLFS_BACKREF_KEY,
				  TLFS_BACKREF_OFFSET(group * TLFS_BACKREF_BLOCKS, slot) };
}

int tlfs_backref_read(const struct tlfs_block_ops *ops, void *ctx, u64 root, unsigned int level, u64 group,
		      struct tlfs_holders *h, unsigned int *items)
{
	struct tlfs_backref *buf = tlfs_malloc(TLFS_MAX_ITEM);
	int err = buf ? 0 : -ENOMEM;

	for (*items = 0; !err; (*items)++) {
		struct tlfs_key key = backref_key(group, *items);
		u16 size;

		err = tlfs_tree_lookup(ops, ctx, root, level, &key, buf, TLFS_MAX_ITEM, &size);
		if (err == -ENOENT) {
			err = 0;
			break;
		}
		if (!err && size % sizeof(*buf))
			err = -EUCLEAN;
		if (!err)
			err = tlfs_holders_load(h, buf, size / sizeof(*buf));
	}
	tlfs_free(buf);
	return err;
}

int tlfs_backref_write(const struct tlfs_tx_ops *ops, void *ctx, u64 generation, struct tlfs_root *root, u64 group,
		       const struct tlfs_holders *h, unsigned int old)
{
	unsigned int per = TLFS_MAX_ITEM / sizeof(struct tlfs_backref), n = tlfs_holders_store(h, NULL), slot;
	struct tlfs_backref *out = n ? tlfs_malloc(n * sizeof(*out)) : NULL;
	int err = n && !out ? -ENOMEM : 0;

	if (out)
		tlfs_holders_store(h, out);
	for (slot = 0; !err && slot * per < n; slot++) {
		struct tlfs_key key = backref_key(group, slot);
		unsigned int count = n - slot * per < per ? n - slot * per : per;

		err = tlfs_tree_put(ops, ctx, generation, root, &key, out + slot * per, count * sizeof(*out), true);
	}
	for (; !err && slot < old; slot++) {
		struct tlfs_key key = backref_key(group, slot);

		err = tlfs_tree_delete(ops, ctx, generation, root, &key);
	}
	tlfs_free(out);
	return err;
}
