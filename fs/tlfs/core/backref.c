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

#define PER_SLOT (TLFS_MAX_ITEM / sizeof(struct tlfs_backref))

static struct tlfs_backref_slot *add_slot(struct tlfs_backref_slot **v, unsigned int *n, unsigned int slot)
{
	if (!(*n & (*n - 1))) {
		struct tlfs_backref_slot *more = tlfs_malloc((*n ? 2 * *n : 1) * sizeof(*more));

		if (!more)
			return NULL;
		if (*n)
			memcpy(more, *v, *n * sizeof(*more));
		tlfs_free(*v);
		*v = more;
	}
	(*v)[*n] = (struct tlfs_backref_slot){ .slot = slot };
	return &(*v)[(*n)++];
}

static int open_slot(struct tlfs_backref_slot *s)
{
	int err = 0;

	if (s->raw) {
		err = tlfs_holders_load(&s->h, s->raw, s->used);
		tlfs_free(s->raw);
		s->raw = NULL;
	}
	return err;
}

struct slot_scan {
	u64 group;
	struct tlfs_backref_slot *v;
	unsigned int n;
};

static int visit_slot(void *arg, const struct tlfs_key *key, const void *data, u16 size)
{
	struct slot_scan *sc = arg;
	struct tlfs_backref_slot *s;

	if (key->objectid != TLFS_BACKREF_OBJECTID || key->type != TLFS_BACKREF_KEY ||
	    key->offset >> TLFS_BACKREF_SLOT_BITS != sc->group)
		return 1;
	if (size % sizeof(struct tlfs_backref))
		return -EUCLEAN;
	s = add_slot(&sc->v, &sc->n, key->offset & ((1U << TLFS_BACKREF_SLOT_BITS) - 1));
	if (!s)
		return -ENOMEM;
	s->used = size / sizeof(struct tlfs_backref);
	s->raw = tlfs_malloc(size ?: 1);
	if (!s->raw)
		return -ENOMEM;
	memcpy(s->raw, data, size);
	return 0;
}

int tlfs_backref_slots(const struct tlfs_block_ops *ops, void *ctx, u64 root, unsigned int level, u64 group,
		       struct tlfs_backref_slot **out, unsigned int *n)
{
	struct slot_scan sc = { .group = group };
	struct tlfs_key after = backref_key(group, 0);
	int err;

	if (after.offset)
		after.offset--;
	else
		after = (struct tlfs_key){ TLFS_BACKREF_OBJECTID, TLFS_BACKREF_KEY - 1, ~0ULL };
	err = tlfs_tree_scan(ops, ctx, root, level, &after, visit_slot, &sc);
	if (err == -ENOENT)
		err = 0;
	if (err) {
		tlfs_backref_slots_free(sc.v, sc.n);
		sc.v = NULL;
		sc.n = 0;
	}
	*out = sc.v;
	*n = sc.n;
	return err;
}

void tlfs_backref_slots_free(struct tlfs_backref_slot *v, unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n; i++) {
		tlfs_free(v[i].raw);
		tlfs_holders_free(&v[i].h);
	}
	tlfs_free(v);
}

int tlfs_backref_read(const struct tlfs_block_ops *ops, void *ctx, u64 root, unsigned int level, u64 group,
		      struct tlfs_holders *h, unsigned int *items)
{
	struct tlfs_backref_slot *v;
	unsigned int n, i;
	int err = tlfs_backref_slots(ops, ctx, root, level, group, &v, &n);

	for (i = 0; !err && i < n; i++)
		err = open_slot(&v[i]) ?: tlfs_holders_merge(h, &v[i].h, 1);
	tlfs_backref_slots_free(v, n);
	*items = n;
	return err;
}

static bool live(const struct tlfs_holder *h)
{
	unsigned int b;

	for (b = 0; b < TLFS_BACKREF_BLOCKS; b++)
		if (h->refs[b])
			return true;
	return false;
}

static int find_holder(const struct tlfs_backref_slot *v, unsigned int n, u64 objectid, u64 shift,
		       unsigned int from)
{
	unsigned int i, k;

	for (i = from; i < n; i++) {
		for (k = 0; v[i].raw && k < v[i].used; k++)
			if (le64_to_cpu(v[i].raw[k].objectid) == objectid && le64_to_cpu(v[i].raw[k].shift) == shift &&
			    v[i].raw[k].refs)
				return i;
		for (k = 0; !v[i].raw && k < v[i].h.n; k++)
			if (v[i].h.h[k].objectid == objectid && v[i].h.h[k].shift == shift && live(&v[i].h.h[k]))
				return i;
	}
	return -1;
}

static int move_holder(struct tlfs_backref_slot *from, struct tlfs_holders *to, u64 objectid, u64 shift)
{
	unsigned int k, b;
	int err = open_slot(from);

	for (k = 0; k < from->h.n; k++) {
		struct tlfs_holder *h = &from->h.h[k];

		if (h->objectid != objectid || h->shift != shift)
			continue;
		for (b = 0; !err && b < TLFS_BACKREF_BLOCKS; b++)
			if (h->refs[b])
				err = tlfs_holders_add(to, objectid, shift, 1ULL << b, h->refs[b]);
		memset(h->refs, 0, sizeof(h->refs));
		from->dirty = true;
	}
	from->used = tlfs_holders_store(&from->h, NULL);
	return err;
}

static unsigned int free_slot(const struct tlfs_backref_slot *v, unsigned int n)
{
	unsigned int slot, i;

	for (slot = 0;; slot++) {
		for (i = 0; i < n && v[i].slot != slot; i++)
			;
		if (i == n)
			return slot;
	}
}

static int spread(struct tlfs_backref_slot **v, unsigned int *n, const struct tlfs_holders *one, unsigned int need)
{
	struct tlfs_backref *e = tlfs_malloc(need * sizeof(*e));
	unsigned int k;
	int err = e ? 0 : -ENOMEM;

	if (e)
		tlfs_holders_store(one, e);
	for (k = 0; !err && k < need; k += PER_SLOT) {
		struct tlfs_backref_slot *s = add_slot(v, n, free_slot(*v, *n));

		if (!s) {
			err = -ENOMEM;
			break;
		}
		s->dirty = true;
		s->used = need - k < PER_SLOT ? need - k : PER_SLOT;
		err = tlfs_holders_load(&s->h, e + k, s->used);
	}
	tlfs_free(e);
	return err;
}

static int place(struct tlfs_backref_slot **v, unsigned int *n, const struct tlfs_holders *one)
{
	unsigned int need = tlfs_holders_store(one, NULL), i;
	struct tlfs_backref_slot *s = NULL;
	int err;

	if (need > PER_SLOT)
		return spread(v, n, one, need);

	for (i = 0; !s && i < *n; i++)
		if ((*v)[i].used + need <= PER_SLOT)
			s = &(*v)[i];
	if (!s)
		s = add_slot(v, n, free_slot(*v, *n));
	if (!s)
		return -ENOMEM;
	err = open_slot(s);
	s->dirty = true;
	s->used += need;
	return err ?: tlfs_holders_merge(&s->h, one, 1);
}

static int change(struct tlfs_backref_slot **v, unsigned int *n, const struct tlfs_holder *d, int sign)
{
	struct tlfs_holders one = { 0 };
	int at = find_holder(*v, *n, d->objectid, d->shift, 0), other, err = 0;
	unsigned int b, need;

	if (at >= 0)
		while (!err && (other = find_holder(*v, *n, d->objectid, d->shift, at + 1)) >= 0)
			err = move_holder(&(*v)[other], &(*v)[at].h, d->objectid, d->shift);
	if (!err && at >= 0)
		err = move_holder(&(*v)[at], &one, d->objectid, d->shift);
	for (b = 0; !err && b < TLFS_BACKREF_BLOCKS; b++)
		if (d->refs[b])
			err = tlfs_holders_add(&one, d->objectid, d->shift, 1ULL << b, sign * (s64)d->refs[b]);
	need = err ? 0 : tlfs_holders_store(&one, NULL);
	if (need && at >= 0 && (*v)[at].used + need <= PER_SLOT) {
		(*v)[at].used += need;
		err = tlfs_holders_merge(&(*v)[at].h, &one, 1);
	} else if (need) {
		err = place(v, n, &one);
	}
	tlfs_holders_free(&one);
	return err;
}

int tlfs_backref_update(struct tlfs_backref_slot **v, unsigned int *n, const struct tlfs_holders *adds,
			const struct tlfs_holders *drops)
{
	unsigned int i;
	int err = 0;

	for (i = 0; !err && i < adds->n; i++)
		err = change(v, n, &adds->h[i], 1);
	for (i = 0; !err && i < drops->n; i++)
		err = change(v, n, &drops->h[i], -1);
	return err;
}

int tlfs_backref_write_slots(const struct tlfs_tx_ops *ops, void *ctx, u64 generation, struct tlfs_root *root,
			     u64 group, const struct tlfs_backref_slot *v, unsigned int n)
{
	struct tlfs_backref *out = tlfs_malloc(PER_SLOT * sizeof(*out));
	unsigned int i;
	int err = out ? 0 : -ENOMEM;

	for (i = 0; !err && i < n; i++) {
		struct tlfs_key key = backref_key(group, v[i].slot);
		unsigned int count;

		if (!v[i].dirty)
			continue;
		if (tlfs_holders_store(&v[i].h, NULL) > PER_SLOT) {
			err = -EUCLEAN;
			break;
		}
		count = tlfs_holders_store(&v[i].h, out);
		err = count ? tlfs_tree_put(ops, ctx, generation, root, &key, out, count * sizeof(*out), true) :
			      tlfs_tree_delete(ops, ctx, generation, root, &key);
		if (err == -ENOENT && !count)
			err = 0;
	}
	tlfs_free(out);
	return err;
}
