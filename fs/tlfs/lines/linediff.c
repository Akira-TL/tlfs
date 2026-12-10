// SPDX-License-Identifier: GPL-2.0
#include <linux/slab.h>
#include <linux/sort.h>

#include "lines.h"

#define DIFF_LIMIT 256

int tlfs_add_hunk(struct tlfs_hunk **list, u32 *n, u32 *cap, struct tlfs_hunk h)
{
	if (!h.del && !h.ins)
		return 0;
	if (*n == *cap) {
		struct tlfs_hunk *more = kvmalloc_array(*cap ? *cap * 2 : 16, sizeof(*more), GFP_KERNEL);

		if (!more)
			return -ENOMEM;
		if (*n)
			memcpy(more, *list, *n * sizeof(*more));
		kvfree(*list);
		*list = more;
		*cap = *cap ? *cap * 2 : 16;
	}
	(*list)[(*n)++] = h;
	return 0;
}

struct step {
	u32 x;
	u32 y;
	bool ins;
};

static int myers(const u64 *a, int n, const u64 *b, int m, u32 abase, u32 bbase, struct tlfs_hunk **list, u32 *count,
		 u32 *cap)
{
	int max = min(n + m, DIFF_LIMIT), width = 2 * max + 3, off = max + 1, d, k, x = 0, y, found = -1;
	int *v = kvcalloc((size_t)(max + 1) * width, sizeof(int), GFP_KERNEL);
	struct step *steps = kmalloc_array(DIFF_LIMIT, sizeof(*steps), GFP_KERNEL);
	struct tlfs_hunk cur = { 0 };
	int err = 0, i;

	if (!v || !steps) {
		kvfree(v);
		kfree(steps);
		return -ENOMEM;
	}
	for (d = 0; d <= max && found < 0; d++) {
		int *row = v + (size_t)d * width, *prev = row - width;

		for (k = -d; k <= d; k += 2) {
			if (!d)
				x = 0;
			else if (k == -d || (k != d && prev[off + k - 1] < prev[off + k + 1]))
				x = prev[off + k + 1];
			else
				x = prev[off + k - 1] + 1;
			y = x - k;
			while (x < n && y < m && a[x] == b[y])
				x++, y++;
			row[off + k] = x;
			if (x >= n && y >= m) {
				found = d;
				break;
			}
		}
	}
	if (found < 0) {
		kvfree(v);
		kfree(steps);
		return tlfs_add_hunk(list, count, cap, (struct tlfs_hunk){ abase, n, bbase, m });
	}
	x = n;
	y = m;
	for (d = found; d > 0; d--) {
		int *prev = v + (size_t)(d - 1) * width, pk, px, py;

		k = x - y;
		pk = (k == -d || (k != d && prev[off + k - 1] < prev[off + k + 1])) ? k + 1 : k - 1;
		px = prev[off + pk];
		py = px - pk;
		steps[d - 1] = (struct step){ px, py, pk == k + 1 };
		x = px;
		y = py;
	}
	kvfree(v);
	for (i = 0; i < found && !err; i++) {
		struct step *s = &steps[i];

		if ((cur.del || cur.ins) && (s->x != cur.old_pos - abase + cur.del || s->y != cur.new_pos - bbase + cur.ins)) {
			err = tlfs_add_hunk(list, count, cap, cur);
			cur = (struct tlfs_hunk){ 0 };
		}
		if (!cur.del && !cur.ins) {
			cur.old_pos = abase + s->x;
			cur.new_pos = bbase + s->y;
		}
		if (s->ins)
			cur.ins++;
		else
			cur.del++;
	}
	kfree(steps);
	return err ? err : tlfs_add_hunk(list, count, cap, cur);
}

struct span {
	const u64 *a;
	const u64 *b;
	struct tlfs_hunk **list;
	u32 *count;
	u32 cap;
};

static int diff_gap(struct span *sp, u32 as, u32 ae, u32 bs, u32 be)
{
	while (as < ae && bs < be && sp->a[as] == sp->b[bs])
		as++, bs++;
	while (as < ae && bs < be && sp->a[ae - 1] == sp->b[be - 1])
		ae--, be--;
	if (as == ae && bs == be)
		return 0;
	return myers(sp->a + as, ae - as, sp->b + bs, be - bs, as, bs, sp->list, sp->count, &sp->cap);
}

struct keyed {
	u64 hash;
	u32 at;
};

static int by_hash(const void *x, const void *y)
{
	const struct keyed *p = x, *q = y;

	return p->hash != q->hash ? (p->hash < q->hash ? -1 : 1) : (p->at > q->at) - (p->at < q->at);
}

static struct keyed *sorted(const u64 *h, u32 from, u32 to)
{
	struct keyed *k = kvmalloc_array(to - from + 1, sizeof(*k), GFP_KERNEL);
	u32 i;

	if (!k)
		return NULL;
	for (i = from; i < to; i++)
		k[i - from] = (struct keyed){ h[i], i };
	sort(k, to - from, sizeof(*k), by_hash, NULL);
	return k;
}

static u32 run_of(const struct keyed *k, u32 i, u32 n)
{
	u32 j = i + 1;

	while (j < n && k[j].hash == k[i].hash)
		j++;
	return j - i;
}

struct match {
	u32 a;
	u32 b;
};

static u32 unique_pairs(const struct keyed *ka, u32 na, const struct keyed *kb, u32 nb, struct match *pairs)
{
	u32 i = 0, j = 0, n = 0;

	while (i < na && j < nb) {
		u32 ra, rb;

		if (ka[i].hash < kb[j].hash) {
			i += run_of(ka, i, na);
			continue;
		}
		if (ka[i].hash > kb[j].hash) {
			j += run_of(kb, j, nb);
			continue;
		}
		ra = run_of(ka, i, na);
		rb = run_of(kb, j, nb);
		if (ra == 1 && rb == 1)
			pairs[n++] = (struct match){ ka[i].at, kb[j].at };
		i += ra;
		j += rb;
	}
	return n;
}

static int by_old(const void *x, const void *y)
{
	const struct match *p = x, *q = y;

	return (p->a > q->a) - (p->a < q->a);
}

static u32 longest_rise(const struct match *pairs, u32 n, u32 *tail, u32 *prev)
{
	u32 i, len = 0, k;

	for (i = 0; i < n; i++) {
		u32 lo = 0, hi = len;

		while (lo < hi) {
			u32 mid = (lo + hi) / 2;

			if (pairs[tail[mid]].b < pairs[i].b)
				lo = mid + 1;
			else
				hi = mid;
		}
		prev[i] = lo ? tail[lo - 1] : U32_MAX;
		tail[lo] = i;
		len = max(len, lo + 1);
	}
	for (k = len ? tail[len - 1] : U32_MAX, i = len; i--; k = prev[k])
		tail[i] = k;
	return len;
}

static int anchored(struct span *sp, u32 as, u32 ae, u32 bs, u32 be)
{
	struct keyed *ka = sorted(sp->a, as, ae), *kb = sorted(sp->b, bs, be);
	struct match *pairs = NULL;
	u32 *tail = NULL, *prev = NULL, n = 0, len = 0, i;
	int err = -ENOMEM;

	if (ka && kb)
		pairs = kvmalloc_array(min(ae - as, be - bs) + 1, sizeof(*pairs), GFP_KERNEL);
	if (pairs) {
		n = unique_pairs(ka, ae - as, kb, be - bs, pairs);
		tail = kvmalloc_array(n + 1, sizeof(u32), GFP_KERNEL);
		prev = kvmalloc_array(n + 1, sizeof(u32), GFP_KERNEL);
	}
	if (tail && prev) {
		sort(pairs, n, sizeof(*pairs), by_old, NULL);
		len = longest_rise(pairs, n, tail, prev);
		err = 0;
	}
	for (i = 0; !err && i <= len; i++) {
		u32 ao = i < len ? pairs[tail[i]].a : ae, bo = i < len ? pairs[tail[i]].b : be;

		err = diff_gap(sp, as, ao, bs, bo);
		as = ao + 1;
		bs = bo + 1;
	}
	kvfree(ka);
	kvfree(kb);
	kvfree(pairs);
	kvfree(tail);
	kvfree(prev);
	return err;
}

int tlfs_line_diff_range(const u64 *a, u32 as, u32 ae, const u64 *b, u32 bs, u32 be, struct tlfs_hunk **list,
			 u32 *count, u32 *cap)
{
	struct span sp = { a, b, list, count, *cap };
	int err = anchored(&sp, as, ae, bs, be);

	*cap = sp.cap;
	return err;
}

int tlfs_line_diff(const struct tlfs_order *o, const struct tlfs_text *t, struct tlfs_hunk **list, u32 *count)
{
	struct span sp = { o->hash, t->hash, list, count, 0 };
	u32 p = 0, s = 0;

	*list = NULL;
	*count = 0;
	while (p < o->n && p < t->n && o->hash[p] == t->hash[p])
		p++;
	while (s < o->n - p && s < t->n - p && o->hash[o->n - 1 - s] == t->hash[t->n - 1 - s])
		s++;
	if (p + s == o->n && p + s == t->n)
		return 0;
	return anchored(&sp, p, o->n - s, p, t->n - s);
}
