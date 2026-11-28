// SPDX-License-Identifier: GPL-2.0
#include "core.h"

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
