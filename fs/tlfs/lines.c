// SPDX-License-Identifier: GPL-2.0
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/file.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/unaligned.h>
#include <linux/uaccess.h>
#include <linux/xxhash.h>

#include <tlfs/ioctl.h>

#include "tlfs.h"
#include "lines.h"

#define READ_LIMIT (1U << 20)
#define PART_ROOM (TLFS_MAX_ITEM & ~7UL)
#define MAX_PARTS 256
#define MAX_LINES 30000
#define DIFF_LIMIT 256

static int lnext(struct tlfs_branch *br, struct tlfs_op *op, const struct tlfs_key *after, struct tlfs_key *key,
		 void *out, u16 room, u16 *size)
{
	return op ? tlfs_op_next(op, after, key, out, room, size) : tlfs_br_next(br, after, key, out, room, size);
}

static int llookup(struct tlfs_branch *br, struct tlfs_op *op, const struct tlfs_key *key, void *out, u16 room,
		   u16 *size)
{
	return op ? tlfs_op_lookup(op, key, out, room, size) : tlfs_br_lookup(br, key, out, room, size);
}

static bool is_line_item(u8 type)
{
	return type == TLFS_LINE_KEY || type == TLFS_LINEVER_KEY || type == TLFS_LINESTATE_KEY;
}

void tlfs_op_count_line_item(struct tlfs_op *op, const struct tlfs_key *key, u16 size, int sign)
{
	if (!is_line_item(key->type))
		return;
	if (sign > 0)
		tlfs_br_add(op->br, &op->br->line_bytes, size);
	else
		tlfs_br_add(op->br, &op->br->line_bytes, -(s64)size);
}

static int put_item(struct tlfs_op *op, const struct tlfs_key *key, const void *data, u16 size)
{
	u8 old[sizeof(struct tlfs_line_state)];
	u16 old_size;
	int err = tlfs_op_lookup(op, key, old, sizeof(old), &old_size);

	if (!err || err == -EOVERFLOW)
		tlfs_op_count_line_item(op, key, old_size, -1);
	else if (err != -ENOENT)
		return err;
	err = tlfs_op_put(op, key, data, size, true);
	if (!err)
		tlfs_op_count_line_item(op, key, size, 1);
	return err;
}

static int del_item(struct tlfs_op *op, const struct tlfs_key *key, u16 size)
{
	int err = tlfs_op_delete(op, key);

	if (!err)
		tlfs_op_count_line_item(op, key, size, -1);
	return err;
}

static bool valid_utf8(const u8 *s, u64 n)
{
	u64 i = 0;

	while (i < n) {
		u8 c = s[i];
		u32 need, cp, k;

		if (!c)
			return false;
		if (c < 0x80) {
			i++;
			continue;
		}
		if ((c & 0xe0) == 0xc0) {
			need = 1;
			cp = c & 0x1f;
		} else if ((c & 0xf0) == 0xe0) {
			need = 2;
			cp = c & 0x0f;
		} else if ((c & 0xf8) == 0xf0) {
			need = 3;
			cp = c & 0x07;
		} else {
			return false;
		}
		if (i + need >= n)
			return false;
		for (k = 1; k <= need; k++) {
			if ((s[i + k] & 0xc0) != 0x80)
				return false;
			cp = (cp << 6) | (s[i + k] & 0x3f);
		}
		if ((need == 1 && cp < 0x80) || (need == 2 && cp < 0x800) || (need == 3 && cp < 0x10000) ||
		    cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
			return false;
		i += need + 1;
	}
	return true;
}

static void free_text(struct tlfs_text *t)
{
	kvfree(t->buf);
	kvfree(t->start);
	kvfree(t->size);
	kvfree(t->hash);
}

static int split(struct tlfs_text *t)
{
	u32 i, n = 0, crlf = 0, ended = 0;
	u64 pos, from;

	if (!valid_utf8((const u8 *)t->buf, t->len))
		return -EINVAL;
	for (pos = 0; pos < t->len; pos++)
		n += t->buf[pos] == '\n';
	if (t->len && t->buf[t->len - 1] != '\n')
		n++;
	if (n > MAX_LINES)
		return -E2BIG;
	t->n = n;
	t->start = kvmalloc_array(n + 1, sizeof(u32), GFP_KERNEL);
	t->size = kvmalloc_array(n + 1, sizeof(u32), GFP_KERNEL);
	t->hash = kvmalloc_array(n + 1, sizeof(u64), GFP_KERNEL);
	if (!t->start || !t->size || !t->hash)
		return -ENOMEM;
	for (i = 0, from = 0, pos = 0; pos < t->len; pos++) {
		if (t->buf[pos] != '\n')
			continue;
		t->start[i] = from;
		t->size[i++] = pos - from;
		ended++;
		crlf += pos > from && t->buf[pos - 1] == '\r';
		from = pos + 1;
	}
	t->flags = 0;
	if (from < t->len) {
		t->start[i] = from;
		t->size[i++] = t->len - from;
		t->flags |= TLFS_LINES_NOEOL;
	}
	if (ended && crlf == ended) {
		t->flags |= TLFS_LINES_CRLF;
		for (i = 0; i < ended; i++)
			t->size[i]--;
	}
	for (i = 0; i < n; i++) {
		if (t->size[i] > LINE_ROOM)
			return -E2BIG;
		t->hash[i] = xxh64(t->buf + t->start[i], t->size[i], 0);
	}
	return 0;
}

void tlfs_free_order(struct tlfs_order *o)
{
	kvfree(o->rec);
	kvfree(o->line_id);
	kvfree(o->hash);
	memset(o, 0, sizeof(*o));
}

static int grow_order(struct tlfs_order *o, u32 want)
{
	u64 *rec;

	if (want <= o->cap)
		return 0;
	if (want > MAX_LINES * 2)
		return -E2BIG;
	rec = kvmalloc_array(want, sizeof(u64), GFP_KERNEL);
	if (!rec)
		return -ENOMEM;
	if (o->n)
		memcpy(rec, o->rec, o->n * sizeof(u64));
	kvfree(o->rec);
	o->rec = rec;
	o->cap = want;
	return 0;
}

struct replay {
	struct tlfs_order *o;
	u64 *old;
	u32 old_n;
	u32 old_cap;
	u32 r;
};

static int reserve(struct tlfs_order *o, u32 more)
{
	u32 want = o->n + more;

	return want > o->cap ? grow_order(o, max(want, min_t(u32, max(o->cap * 2, 64U), MAX_LINES * 2))) : 0;
}

static int copy_old(struct replay *p, u32 count)
{
	int err = reserve(p->o, count);

	if (err)
		return err;
	memcpy(p->o->rec + p->o->n, p->old + p->r, count * sizeof(u64));
	p->o->n += count;
	p->r += count;
	return 0;
}

static void begin_version(struct replay *p)
{
	struct tlfs_order *o = p->o;
	u64 *rec = o->rec;
	u32 cap = o->cap;

	p->old_n = o->n;
	o->rec = p->old;
	o->cap = p->old_cap;
	o->n = 0;
	p->old = rec;
	p->old_cap = cap;
	p->r = 0;
}

static int end_version(struct replay *p)
{
	return copy_old(p, p->old_n - p->r);
}

static int apply_part(struct replay *p, const u8 *data, u16 size)
{
	const struct tlfs_linever *h = (const struct tlfs_linever *)data;
	const u8 *at = data + sizeof(*h), *end = data + size;
	struct tlfs_order *o = p->o;
	u32 i, count = le16_to_cpu(h->count);
	int err = 0;

	if (h->kind == TLFS_LINEVER_CHECKPOINT)
		p->r = p->old_n;
	for (i = 0; !err && i < count; i++) {
		const struct tlfs_line_hunk *k = (const struct tlfs_line_hunk *)at;
		u32 pos, del, ins;

		if (h->kind == TLFS_LINEVER_CHECKPOINT) {
			if (at + 8 > end)
				return -EUCLEAN;
			err = reserve(o, 1);
			if (!err)
				o->rec[o->n++] = get_unaligned_le64(at);
			at += 8;
			continue;
		}
		if (at + sizeof(*k) > end)
			return -EUCLEAN;
		pos = le32_to_cpu(k->pos);
		del = le32_to_cpu(k->del);
		ins = le32_to_cpu(k->ins);
		at += sizeof(*k);
		if (pos < o->n || pos - o->n > p->old_n - p->r || at + (u64)ins * 8 > end)
			return -EUCLEAN;
		err = copy_old(p, pos - o->n);
		if (!err && del > p->old_n - p->r)
			err = -EUCLEAN;
		if (!err)
			err = reserve(o, ins);
		if (err)
			break;
		p->r += del;
		for (; ins; ins--, at += 8)
			o->rec[o->n++] = get_unaligned_le64(at);
	}
	return err;
}

static int read_parts(struct tlfs_branch *br, struct tlfs_op *op, u64 lineage, u64 version, u8 *buf,
		      int (*each)(void *ctx, const u8 *data, u16 size), void *ctx)
{
	struct tlfs_key after = { lineage, TLFS_LINEVER_KEY, (version << 8) - 1 }, key;
	u16 size;
	int err, parts = 0;

	for (;;) {
		err = lnext(br, op, &after, &key, buf, PART_ROOM, &size);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) &&
				       (key.objectid != lineage || key.type != TLFS_LINEVER_KEY ||
					key.offset >> 8 != version)))
			return parts ? 0 : -ENOENT;
		if (!err && size < sizeof(struct tlfs_linever))
			err = -EUCLEAN;
		if (err)
			return err;
		after = key;
		parts++;
		err = each(ctx, buf, size);
		if (err)
			return err;
	}
}

static int order_part(void *ctx, const u8 *data, u16 size)
{
	struct replay *p = ctx;

	p->o->flags = ((const struct tlfs_linever *)data)->flags;
	return apply_part(p, data, size);
}

static int head_part(void *ctx, const u8 *data, u16 size)
{
	*(u8 *)ctx = ((const struct tlfs_linever *)data)->kind;
	return 1;
}

static int version_kind(struct tlfs_branch *br, struct tlfs_op *op, u64 lineage, u64 version, u8 *buf, u8 *kind)
{
	int err = read_parts(br, op, lineage, version, buf, head_part, kind);

	return err == 1 ? 0 : err ? err : -EUCLEAN;
}

int tlfs_load_order(struct tlfs_branch *br, struct tlfs_op *op, u64 lineage, u64 version, struct tlfs_order *o)
{
	u8 *buf = kmalloc(PART_ROOM, GFP_KERNEL);
	struct replay p = { .o = o };
	u64 from = version;
	u8 kind = 0;
	int err;

	if (!buf)
		return -ENOMEM;
	memset(o, 0, sizeof(*o));
	for (;;) {
		err = version_kind(br, op, lineage, from, buf, &kind);
		if (err || kind == TLFS_LINEVER_CHECKPOINT)
			break;
		if (from == 1) {
			err = -EUCLEAN;
			break;
		}
		from--;
	}
	for (; !err && from <= version; from++) {
		begin_version(&p);
		err = read_parts(br, op, lineage, from, buf, order_part, &p) ?: end_version(&p);
	}
	kvfree(p.old);
	kfree(buf);
	if (err)
		tlfs_free_order(o);
	return err;
}

int tlfs_read_line(struct tlfs_branch *br, struct tlfs_op *op, u64 lineage, u64 rec, char *out, u32 *len,
		     u32 *line_id)
{
	u8 buf[sizeof(struct tlfs_line_rec) + TLFS_LINE_MAX];
	const struct tlfs_line_rec *r = (const struct tlfs_line_rec *)buf;
	u32 part;

	*len = 0;
	for (part = 0; part < TLFS_LINE_PARTS; part++) {
		struct tlfs_key key = { lineage, TLFS_LINE_KEY, rec + part };
		u16 size;
		int err = llookup(br, op, &key, buf, sizeof(buf), &size);

		if (err)
			return err == -ENOENT ? -EUCLEAN : err;
		if (size < sizeof(*r) || size != sizeof(*r) + le16_to_cpu(r->len))
			return -EUCLEAN;
		if (!part)
			*line_id = le32_to_cpu(r->line_id);
		memcpy(out + *len, r + 1, le16_to_cpu(r->len));
		*len += le16_to_cpu(r->len);
		if (!(r->flags & TLFS_LINE_CONT))
			return 0;
	}
	return -EUCLEAN;
}

int tlfs_fill_lines(struct tlfs_branch *br, u64 lineage, struct tlfs_order *o)
{
	char *line = kvmalloc(LINE_ROOM, GFP_KERNEL);
	u32 i, len;
	int err = 0;

	o->line_id = kvmalloc_array(o->n + 1, sizeof(u32), GFP_KERNEL);
	o->hash = kvmalloc_array(o->n + 1, sizeof(u64), GFP_KERNEL);
	if (!line || !o->line_id || !o->hash)
		err = -ENOMEM;
	for (i = 0; !err && i < o->n; i++) {
		err = tlfs_read_line(br, NULL, lineage, o->rec[i], line, &len, &o->line_id[i]);
		if (!err)
			o->hash[i] = xxh64(line, len, 0);
	}
	kvfree(line);
	return err;
}

char *tlfs_assemble_lines(struct tlfs_branch *br, u64 lineage, u64 version, u64 size)
{
	u64 pos = 0;
	struct tlfs_order o;
	char *buf;
	u32 i, len, id;
	int err = tlfs_load_order(br, NULL, lineage, version, &o);

	if (err)
		return ERR_PTR(err);
	buf = kvmalloc(size + LINE_ROOM + 2, GFP_KERNEL);
	if (!buf) {
		tlfs_free_order(&o);
		return ERR_PTR(-ENOMEM);
	}
	for (i = 0; !err && i < o.n; i++) {
		err = tlfs_read_line(br, NULL, lineage, o.rec[i], buf + pos, &len, &id);
		pos += len;
		if (!err && (i + 1 < o.n || !(o.flags & TLFS_LINES_NOEOL))) {
			if (o.flags & TLFS_LINES_CRLF)
				buf[pos++] = '\r';
			buf[pos++] = '\n';
		}
		if (!err && pos > size)
			err = -EUCLEAN;
	}
	if (!err && pos != size)
		err = -EUCLEAN;
	tlfs_free_order(&o);
	if (err) {
		kvfree(buf);
		return ERR_PTR(err);
	}
	return buf;
}

long tlfs_read_lines(struct tlfs_branch *br, u64 lineage, u64 version, u64 size,
		     const struct tlfs_read_version_arg *arg)
{
	u64 end = arg->offset + min3(arg->len, size - arg->offset, (u64)READ_LIMIT);
	char *buf = tlfs_assemble_lines(br, lineage, version, size);
	long ret;

	if (IS_ERR(buf))
		return PTR_ERR(buf);
	ret = copy_to_user(u64_to_user_ptr(arg->buf), buf + arg->offset, end - arg->offset) ? -EFAULT :
										       (long)(end - arg->offset);
	kvfree(buf);
	return ret;
}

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

static int diff(const struct tlfs_order *o, const struct tlfs_text *t, struct tlfs_hunk **list, u32 *count)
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

struct writer {
	struct tlfs_op *op;
	u64 lineage;
	u64 version;
	u8 kind;
	u8 flags;
	u32 lines;
	u8 *buf;
	u16 used;
	u16 count;
	u32 part;
};

static int w_flush(struct writer *w)
{
	struct tlfs_linever *h = (struct tlfs_linever *)w->buf;
	struct tlfs_key key = { w->lineage, TLFS_LINEVER_KEY, (w->version << 8) | w->part };
	int err;

	if (!w->count && w->part)
		return 0;
	if (w->part >= MAX_PARTS)
		return -E2BIG;
	*h = (struct tlfs_linever){ w->kind, w->flags, cpu_to_le16(w->count), cpu_to_le32(w->lines) };
	err = put_item(w->op, &key, w->buf, w->used);
	w->part++;
	w->used = sizeof(*h);
	w->count = 0;
	return err;
}

static int w_room(struct writer *w, u16 need)
{
	return w->used + need > PART_ROOM ? w_flush(w) : 0;
}

static int w_id(struct writer *w, u64 rec)
{
	int err = w_room(w, 8);

	if (err)
		return err;
	put_unaligned_le64(rec, w->buf + w->used);
	w->used += 8;
	w->count++;
	return 0;
}

static int w_hunk(struct writer *w, u32 pos, u32 del, const u64 *ids, u32 n)
{
	u32 done = 0;
	bool first = true;

	do {
		struct tlfs_line_hunk *h;
		u32 k;
		int err = w_room(w, sizeof(*h) + (n ? 8 : 0));

		if (err)
			return err;
		k = min_t(u32, n - done, (PART_ROOM - w->used - sizeof(*h)) / 8);
		h = (struct tlfs_line_hunk *)(w->buf + w->used);
		*h = (struct tlfs_line_hunk){ cpu_to_le32(pos + done), cpu_to_le32(first ? del : 0), cpu_to_le32(k) };
		w->used += sizeof(*h);
		for (; k; k--, done++, w->used += 8)
			put_unaligned_le64(ids[done], w->buf + w->used);
		w->count++;
		first = false;
	} while (done < n);
	return 0;
}

static int read_state(struct tlfs_branch *br, struct tlfs_op *op, u64 lineage, struct tlfs_line_state *st)
{
	struct tlfs_key key = { lineage, TLFS_LINESTATE_KEY, 0 };
	u16 size;
	int err = llookup(br, op, &key, st, sizeof(*st), &size);

	if (err == -ENOENT) {
		memset(st, 0, sizeof(*st));
		st->next_rec = cpu_to_le64(1);
		st->next_line = cpu_to_le64(1);
		return 0;
	}
	return !err && size != sizeof(*st) ? -EUCLEAN : err;
}

static int put_state(struct tlfs_op *op, u64 lineage, const struct tlfs_line_state *st)
{
	struct tlfs_key key = { lineage, TLFS_LINESTATE_KEY, 0 };

	return put_item(op, &key, st, sizeof(*st));
}

static int write_line(struct tlfs_op *op, u64 lineage, struct tlfs_line_state *st, u32 line_id, const char *s,
		      u32 len, u64 *rec)
{
	u8 buf[sizeof(struct tlfs_line_rec) + TLFS_LINE_MAX];
	struct tlfs_line_rec *r = (struct tlfs_line_rec *)buf;
	u32 part = 0, done = 0;

	*rec = le64_to_cpu(st->next_rec);
	do {
		u32 n = min_t(u32, len - done, TLFS_LINE_MAX);
		struct tlfs_key key = { lineage, TLFS_LINE_KEY, *rec + part };
		int err;

		*r = (struct tlfs_line_rec){ cpu_to_le32(line_id), cpu_to_le16(n), done + n < len ? TLFS_LINE_CONT : 0 };
		memcpy(r + 1, s + done, n);
		err = put_item(op, &key, buf, sizeof(*r) + n);
		if (err)
			return err;
		done += n;
		part++;
	} while (done < len);
	st->next_rec = cpu_to_le64(*rec + part);
	return 0;
}

static int set_lines_flag(struct tlfs_op *op, u64 lineage, u64 version, u64 first_rec)
{
	struct tlfs_key key = { lineage, TLFS_VERSION_KEY, version };
	struct tlfs_version_item item;
	u16 size;
	int err = tlfs_op_lookup(op, &key, &item, sizeof(item), &size);

	if (err)
		return err;
	item.flags = cpu_to_le64(le64_to_cpu(item.flags) | TLFS_VERSION_LINES);
	item.first_rec = cpu_to_le64(first_rec);
	return tlfs_op_put(op, &key, &item, sizeof(item), true);
}

static int drop_old_history(struct tlfs_op *op, u64 lineage, u64 upto)
{
	struct tlfs_key after = { lineage, TLFS_VERSION_KEY - 1, ~0ULL }, key;
	struct tlfs_version_item item;
	u16 size;
	int err;

	for (;;) {
		u64 blocks = 0;

		err = tlfs_op_next(op, &after, &key, &item, sizeof(item), &size);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) &&
				       (key.objectid != lineage || key.type != TLFS_VERSION_KEY || key.offset > upto)))
			return 0;
		if (!err && size != sizeof(item))
			err = -EUCLEAN;
		if (err)
			return err;
		after = key;
		if (!(le64_to_cpu(item.flags) & TLFS_VERSION_LINES))
			return 0;
		if (!item.history)
			continue;
		err = tlfs_op_delete_object(op, le64_to_cpu(item.history), &blocks);
		tlfs_br_add(op->br, &op->br->history_blocks, -blocks);
		item.history = 0;
		if (!err)
			err = tlfs_op_put(op, &key, &item, sizeof(item), true);
		if (err)
			return err;
	}
}

static void free_plan(struct tlfs_plan *p)
{
	free_text(&p->t);
	tlfs_free_order(&p->o);
	kvfree(p->hunks);
}

static int make_plan(struct inode *inode, u64 lineage, u64 v, u64 size, struct tlfs_plan *p)
{
	struct tlfs_version_item prev;
	int err;

	memset(p, 0, sizeof(*p));
	if (size > READ_ONCE(TLFS_FS(inode->i_sb)->lines_max))
		return 0;
	p->t.buf = kvmalloc(size + 1, GFP_KERNEL);
	if (!p->t.buf)
		return -ENOMEM;
	p->t.len = size;
	err = tlfs_read_version_kernel(inode, v, p->t.buf, size);
	if (err)
		return err;
	err = split(&p->t);
	if (err == -EINVAL || err == -E2BIG)
		return 0;
	if (err)
		return err;
	p->text = true;
	if (v < 2 || tlfs_lookup_version(TLFS_BR(inode), lineage, v - 1, &prev) ||
	    !(le64_to_cpu(prev.flags) & TLFS_VERSION_LINES))
		return 0;
	p->trims = READ_ONCE(TLFS_BR(inode)->line_trims);
	err = tlfs_load_order(TLFS_BR(inode), NULL, lineage, v - 1, &p->o);
	if (!err)
		err = tlfs_fill_lines(TLFS_BR(inode), lineage, &p->o);
	if (!err)
		err = diff(&p->o, &p->t, &p->hunks, &p->nhunks);
	if (err && READ_ONCE(TLFS_BR(inode)->line_trims) != p->trims)
		err = 0;
	else
		p->prev = !err;
	return err;
}

static int store_plan(struct tlfs_op *op, u64 lineage, u64 v, struct tlfs_plan *p, struct tlfs_line_state *st)
{
	struct writer w = { op, lineage, v, TLFS_LINEVER_CHECKPOINT, p->t.flags, p->t.n };
	u64 *ids = kvmalloc_array(p->t.n + 1, sizeof(u64), GFP_KERNEL);
	u32 h, i, oi = 0, ni = 0, cost = 0;
	int err = ids ? 0 : -ENOMEM;

	w.buf = kmalloc(PART_ROOM, GFP_KERNEL);
	w.used = sizeof(struct tlfs_linever);
	if (!w.buf)
		err = -ENOMEM;
	for (h = 0; !err && h <= (p->prev ? p->nhunks : 0); h++) {
		struct tlfs_hunk cur = h < p->nhunks && p->prev ? p->hunks[h] :
				  (struct tlfs_hunk){ p->prev ? p->o.n : 0, 0, p->prev ? p->t.n : 0, p->prev ? 0 : p->t.n };

		while (p->prev && oi < cur.old_pos)
			ids[ni++] = p->o.rec[oi++];
		for (i = 0; !err && i < cur.ins; i++) {
			u32 line = i < cur.del ? p->o.line_id[cur.old_pos + i] : (u32)le64_to_cpu(st->next_line);
			u32 at = cur.new_pos + i;

			if (i >= cur.del)
				st->next_line = cpu_to_le64(line + 1);
			err = write_line(op, lineage, st, line, p->t.buf + p->t.start[at], p->t.size[at], &ids[ni++]);
		}
		oi += cur.del;
		cost += cur.ins + 3;
	}
	if (!err && p->prev && le64_to_cpu(st->since_checkpoint) + cost <= p->t.n) {
		w.kind = TLFS_LINEVER_DELTA;
		for (h = 0; !err && h < p->nhunks; h++)
			err = w_hunk(&w, p->hunks[h].new_pos, p->hunks[h].del, ids + p->hunks[h].new_pos,
				     p->hunks[h].ins);
		st->since_checkpoint = cpu_to_le64(le64_to_cpu(st->since_checkpoint) + cost);
	} else {
		for (i = 0; !err && i < p->t.n; i++)
			err = w_id(&w, ids[i]);
		st->since_checkpoint = 0;
	}
	if (!err)
		err = w_flush(&w);
	kfree(w.buf);
	kvfree(ids);
	return err;
}

static bool owns(struct tlfs_op *op, u64 lineage, u64 ino)
{
	struct tlfs_key key = { lineage, TLFS_LINEAGE_KEY, 0 };
	struct tlfs_lineage_item li;
	u16 size;

	return !tlfs_op_lookup(op, &key, &li, sizeof(li), &size) && le64_to_cpu(li.owner) == ino;
}

static bool plan_stale(struct tlfs_op *op, u64 lineage, u64 v, const struct tlfs_plan *p)
{
	struct tlfs_key key = { lineage, TLFS_VERSION_KEY, v - 1 };
	struct tlfs_version_item prev;
	u16 size;

	return READ_ONCE(op->br->line_trims) != p->trims || tlfs_op_lookup(op, &key, &prev, sizeof(prev), &size) ||
	       !(le64_to_cpu(prev.flags) & TLFS_VERSION_LINES);
}

static int convert_one(struct inode *inode, u64 v)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	u64 lineage = READ_ONCE(TLFS_I(inode)->lineage);
	struct tlfs_version_item item;
	struct tlfs_line_state st;
	struct tlfs_op op;
	struct tlfs_plan p;
	u64 first_rec;
	int err = tlfs_lookup_version(TLFS_BR(inode), lineage, v, &item);

	if (err)
		return err == -ENOENT ? 0 : err;
	if (le64_to_cpu(item.flags) & TLFS_VERSION_LINES)
		return 0;
	err = make_plan(inode, lineage, v, le64_to_cpu(item.size), &p);
	if (!err)
		err = tlfs_meta_space(fs) ?: tlfs_op_begin_shared(TLFS_BR(inode), &op, inode, NULL);
	if (err) {
		free_plan(&p);
		return err == -ENOENT ? 0 : err;
	}
	if (READ_ONCE(TLFS_I(inode)->lineage) != lineage || !owns(&op, lineage, inode->i_ino))
		goto out;
	err = tlfs_op_lookup(&op, &(struct tlfs_key){ lineage, TLFS_VERSION_KEY, v }, &item, sizeof(item),
			     &(u16){ 0 });
	if (!err && (le64_to_cpu(item.flags) & TLFS_VERSION_LINES))
		goto out;
	if (!err && p.prev && plan_stale(&op, lineage, v, &p))
		p.prev = false;
	if (!err)
		err = read_state(TLFS_BR(inode), &op, lineage, &st);
	if (err)
		goto out;
	first_rec = le64_to_cpu(st.next_rec);
	if (!err && p.text)
		err = store_plan(&op, lineage, v, &p, &st);
	if (!err && p.text)
		err = set_lines_flag(&op, lineage, v, first_rec);
	st.converted = cpu_to_le64(v);
	if (!err)
		err = put_state(&op, lineage, &st);
	if (!err && p.text)
		err = drop_old_history(&op, lineage, min(v, READ_ONCE(TLFS_I(inode)->versions) - 1));
	if (!err && p.text)
		err = tlfs_op_resolve_touched(&op, inode, lineage, v);
	if (!err && p.text)
		tlfs_log_needs_commit(op.br, inode);
out:
	err = tlfs_op_end(&op, err == -ENOENT ? 0 : err);
	free_plan(&p);
	if (!err)
		tlfs_history_check(fs);
	return err;
}

static bool converting(struct tlfs_fs *fs)
{
	return !READ_ONCE(fs->shutdown) && !READ_ONCE(fs->stopping);
}

int tlfs_lines_convert(struct inode *inode)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	u64 lineage = READ_ONCE(TLFS_I(inode)->lineage), v, latest = READ_ONCE(TLFS_I(inode)->versions);
	struct tlfs_line_state st;
	int err;

	if (!lineage || tlfs_no_history(inode) || IS_ENCRYPTED(inode))
		return 0;
	err = read_state(TLFS_BR(inode), NULL, lineage, &st);
	for (v = le64_to_cpu(st.converted) + 1; !err && v <= latest && converting(fs); v++)
		err = convert_one(inode, v);
	return err;
}

void tlfs_lines_queue(struct inode *inode)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);

	if (!S_ISREG(inode->i_mode) || IS_ENCRYPTED(inode) || i_size_read(inode) > READ_ONCE(fs->lines_max) ||
	    READ_ONCE(TLFS_I(inode)->versions) < 2 || READ_ONCE(fs->stopping) || tlfs_no_history(inode))
		return;
	if (!xa_is_err(xa_store(&TLFS_BR(inode)->lines_pending, inode->i_ino, xa_mk_value(1), GFP_NOFS)))
		queue_delayed_work(system_unbound_wq, &fs->lines_work, TLFS_LINES_DELAY);
}

void tlfs_lines_work(struct work_struct *work)
{
	struct tlfs_fs *fs = container_of(to_delayed_work(work), struct tlfs_fs, lines_work);
	struct inode **todo = NULL, **more;
	struct tlfs_branch *br;
	unsigned long id, ino;
	u32 n = 0, cap = 0, i;
	void *entry;
	int err;

	if (!sb_start_write_trylock(fs->sb))
		return;
	mutex_lock(&fs->branch_lock);
	xa_for_each(&fs->branches, id, br) {
		xa_for_each(&br->lines_pending, ino, entry) {
			struct inode *inode = tlfs_ilookup(br, ino);

			xa_erase(&br->lines_pending, ino);
			if (!inode)
				continue;
			if (n == cap) {
				more = krealloc(todo, (cap ? cap * 2 : 16) * sizeof(*todo), GFP_NOFS);
				if (!more) {
					iput(inode);
					continue;
				}
				todo = more;
				cap = cap ? cap * 2 : 16;
			}
			todo[n++] = inode;
		}
	}
	mutex_unlock(&fs->branch_lock);
	for (i = 0; i < n; i++) {
		err = tlfs_lines_convert(todo[i]);
		if (err && err != -EIO && err != -ENOSPC && err != -EROFS && !READ_ONCE(fs->shutdown) &&
		    !READ_ONCE(fs->error))
			tlfs_err(fs->sb, "inode %llu: line conversion failed (%d)", (u64)todo[i]->i_ino, err);
		iput(todo[i]);
	}
	kfree(todo);
	sb_end_write(fs->sb);
}

static int cmp_u64(const void *a, const void *b)
{
	u64 x = *(const u64 *)a, y = *(const u64 *)b;

	return x < y ? -1 : x > y;
}

static int drop_parts(struct tlfs_op *op, u64 lineage, u64 version)
{
	struct tlfs_key after = { lineage, TLFS_LINEVER_KEY, (version << 8) - 1 }, key;
	u8 *buf = kmalloc(PART_ROOM, GFP_KERNEL);
	u16 size;
	int err = buf ? 0 : -ENOMEM;

	while (!err) {
		err = tlfs_op_next(op, &after, &key, buf, PART_ROOM, &size);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) &&
				       (key.objectid != lineage || key.type != TLFS_LINEVER_KEY ||
					key.offset >> 8 != version))) {
			err = 0;
			break;
		}
		if (!err)
			err = del_item(op, &key, size);
	}
	kfree(buf);
	return err;
}

static int drop_record(struct tlfs_op *op, u64 lineage, u64 rec)
{
	u8 buf[sizeof(struct tlfs_line_rec) + TLFS_LINE_MAX];
	const struct tlfs_line_rec *r = (const struct tlfs_line_rec *)buf;
	u32 part;

	for (part = 0; part < TLFS_LINE_PARTS; part++) {
		struct tlfs_key key = { lineage, TLFS_LINE_KEY, rec + part };
		u16 size;
		int err = tlfs_op_lookup(op, &key, buf, sizeof(buf), &size);

		if (err)
			return err == -ENOENT ? 0 : err;
		err = del_item(op, &key, size);
		if (err || !(r->flags & TLFS_LINE_CONT))
			return err;
	}
	return 0;
}

int tlfs_op_trim_lines(struct tlfs_op *op, u64 lineage, u64 version)
{
	struct tlfs_version_item item, next;
	struct tlfs_order old = { 0 }, cur = { 0 };
	bool keep_next;
	u32 i, j = 0;
	int err;

	err = tlfs_op_lookup(op, &(struct tlfs_key){ lineage, TLFS_VERSION_KEY, version }, &item, sizeof(item),
			     &(u16){ 0 });
	if (err || !(le64_to_cpu(item.flags) & TLFS_VERSION_LINES))
		return err == -ENOENT ? 0 : err;
	WRITE_ONCE(op->br->line_trims, op->br->line_trims + 1);
	err = tlfs_load_order(op->br, op, lineage, version, &old);
	if (err)
		return err;
	keep_next = !tlfs_op_lookup(op, &(struct tlfs_key){ lineage, TLFS_VERSION_KEY, version + 1 }, &next,
				   sizeof(next), &(u16){ 0 }) && (le64_to_cpu(next.flags) & TLFS_VERSION_LINES);
	if (keep_next) {
		struct writer w = { op, lineage, version + 1, TLFS_LINEVER_CHECKPOINT };

		err = tlfs_load_order(op->br, op, lineage, version + 1, &cur);
		w.flags = cur.flags;
		w.lines = cur.n;
		w.buf = kmalloc(PART_ROOM, GFP_KERNEL);
		w.used = sizeof(struct tlfs_linever);
		if (!err && !w.buf)
			err = -ENOMEM;
		if (!err)
			err = drop_parts(op, lineage, version + 1);
		for (i = 0; !err && i < cur.n; i++)
			err = w_id(&w, cur.rec[i]);
		if (!err)
			err = w_flush(&w);
		kfree(w.buf);
		if (!err)
			sort(cur.rec, cur.n, sizeof(u64), cmp_u64, NULL);
	}
	if (!err)
		sort(old.rec, old.n, sizeof(u64), cmp_u64, NULL);
	for (i = 0; !err && i < old.n; i++) {
		while (j < cur.n && cur.rec[j] < old.rec[i])
			j++;
		if (j < cur.n && cur.rec[j] == old.rec[i])
			continue;
		err = drop_record(op, lineage, old.rec[i]);
	}
	if (!err)
		err = drop_parts(op, lineage, version);
	tlfs_free_order(&old);
	tlfs_free_order(&cur);
	return err;
}

struct intro {
	u64 first_rec;
	u64 version;
};

static int load_intro(struct tlfs_branch *br, u64 lineage, struct intro **out, u32 *n)
{
	struct tlfs_key after = { lineage, TLFS_VERSION_KEY - 1, ~0ULL }, key;
	struct tlfs_version_item item;
	u32 cap = 0;
	u16 size;
	int err;

	*out = NULL;
	*n = 0;
	for (;;) {
		err = tlfs_br_next(br, &after, &key, &item, sizeof(item), &size);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) &&
				       (key.objectid != lineage || key.type != TLFS_VERSION_KEY)))
			return 0;
		if (!err && size != sizeof(item))
			err = -EUCLEAN;
		if (err)
			return err;
		after = key;
		if (!(le64_to_cpu(item.flags) & TLFS_VERSION_LINES))
			continue;
		if (*n == cap) {
			struct intro *more = kvmalloc_array(cap ? cap * 2 : 64, sizeof(*more), GFP_KERNEL);

			if (!more)
				return -ENOMEM;
			if (*n)
				memcpy(more, *out, *n * sizeof(*more));
			kvfree(*out);
			*out = more;
			cap = cap ? cap * 2 : 64;
		}
		(*out)[(*n)++] = (struct intro){ le64_to_cpu(item.first_rec), key.offset };
	}
}

static u64 intro_of(const struct intro *t, u32 n, u64 rec)
{
	u32 lo = 0, hi = n;

	while (lo < hi) {
		u32 mid = (lo + hi) / 2;

		if (t[mid].first_rec <= rec)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo ? t[lo - 1].version : 0;
}

static int lines_for_read(struct file *file, u64 lineage, u64 version, struct tlfs_version_item *item)
{
	int err = tlfs_lookup_version(TLFS_BR(file_inode(file)), lineage, version, item);

	if (err || (le64_to_cpu(item->flags) & TLFS_VERSION_LINES))
		return err;
	err = mnt_want_write_file(file);
	if (!err) {
		err = tlfs_lines_convert(file_inode(file));
		mnt_drop_write_file(file);
		if (!err)
			err = tlfs_lookup_version(TLFS_BR(file_inode(file)), lineage, version, item);
	}
	if (err && err != -EROFS)
		return err;
	return le64_to_cpu(item->flags) & TLFS_VERSION_LINES ? 0 : -ENODATA;
}

long tlfs_lines_ioctl(struct file *file, struct tlfs_lines_arg __user *uarg)
{
	struct inode *inode = file_inode(file);
	u64 lineage = READ_ONCE(TLFS_I(inode)->lineage);
	struct tlfs_version_item item;
	struct tlfs_lines_arg arg;
	struct tlfs_line_info info;
	struct intro *intro = NULL;
	struct tlfs_order o = { 0 };
	u32 i, nintro = 0, used = 0, len, id;
	char *line = NULL;
	int err;

	if (!(file->f_mode & FMODE_READ))
		return -EBADF;
	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	if (!arg.version || arg.version > READ_ONCE(TLFS_I(inode)->versions))
		return -ENOENT;
	err = lines_for_read(file, lineage, arg.version, &item);
	if (!err)
		err = tlfs_load_order(TLFS_BR(file_inode(file)), NULL, lineage, arg.version, &o);
	if (!err)
		err = load_intro(TLFS_BR(file_inode(file)), lineage, &intro, &nintro);
	line = err ? NULL : kvmalloc(LINE_ROOM, GFP_KERNEL);
	if (!err && !line)
		err = -ENOMEM;
	arg.filled = 0;
	for (i = arg.start; !err && i < o.n && arg.filled < arg.count; i++) {
		err = tlfs_read_line(TLFS_BR(file_inode(file)), NULL, lineage, o.rec[i], line, &len, &id);
		if (err)
			break;
		if (used + len > arg.text_len) {
			err = arg.filled ? 0 : -ENOBUFS;
			break;
		}
		info = (struct tlfs_line_info){ o.rec[i], intro_of(intro, nintro, o.rec[i]), id, used, len };
		if (copy_to_user(u64_to_user_ptr(arg.text + used), line, len) ||
		    copy_to_user(u64_to_user_ptr(arg.info + (u64)arg.filled * sizeof(info)), &info, sizeof(info)))
			err = -EFAULT;
		used += len;
		arg.filled++;
	}
	arg.total = o.n;
	arg.flags = o.flags;
	if (!err && copy_to_user(uarg, &arg, sizeof(arg)))
		err = -EFAULT;
	kvfree(line);
	kvfree(intro);
	tlfs_free_order(&o);
	return err;
}

#define EDIT_RANGES 4096
#define EDIT_TEXT (1U << 20)

static int edit_fetch(struct tlfs_edit_job *f)
{
	u64 total = 0, at = 0;
	u32 i;

	if (!f->req.nranges || f->req.nranges > EDIT_RANGES)
		return -EINVAL;
	f->ranges = kvmalloc_array(f->req.nranges, sizeof(*f->ranges), GFP_KERNEL);
	if (!f->ranges)
		return -ENOMEM;
	if (copy_from_user(f->ranges, u64_to_user_ptr(f->req.ranges), f->req.nranges * sizeof(*f->ranges)))
		return -EFAULT;
	for (i = 0; i < f->req.nranges; i++)
		total += f->ranges[i].len;
	if (total > EDIT_TEXT)
		return -E2BIG;
	f->text = kvmalloc(total + 1, GFP_KERNEL);
	if (!f->text)
		return -ENOMEM;
	for (i = 0; i < f->req.nranges; i++) {
		const char *t = f->text + at;
		u32 len = f->ranges[i].len, lines = 0, k;

		if (copy_from_user(f->text + at, u64_to_user_ptr(f->ranges[i].text), len))
			return -EFAULT;
		for (k = 0; k < len; k++)
			lines += t[k] == '\n';
		if (lines != f->ranges[i].lines || (len && t[len - 1] != '\n'))
			return -EINVAL;
		f->ranges[i].text = at;
		at += len;
	}
	return 0;
}

static void put_eol(char *buf, u64 *pos, bool crlf)
{
	if (crlf)
		buf[(*pos)++] = '\r';
	buf[(*pos)++] = '\n';
}

static int edit_build(struct tlfs_branch *br, u64 lineage, u64 base_size, struct tlfs_edit_job *f)
{
	struct tlfs_order *o = &f->p.o;
	bool crlf = o->flags & TLFS_LINES_CRLF;
	u64 cap = base_size + 2 * (u64)o->n + 2, pos = 0, old = 0;
	u32 i, oi = 0, len, id, cap_hunks = 0, total = 0;
	s64 shift = 0;
	int err = 0;

	for (i = 0; i < f->req.nranges; i++) {
		cap += f->ranges[i].len + 2 * (u64)f->ranges[i].lines;
		total += f->ranges[i].lines;
	}
	if (cap > TLFS_LINES_FILE_MAX + EDIT_TEXT * 2)
		return -EFBIG;
	f->p.t.buf = kvmalloc(cap + LINE_ROOM, GFP_KERNEL);
	if (!f->p.t.buf)
		return -ENOMEM;
	for (i = 0; !err && i <= f->req.nranges; i++) {
		const struct tlfs_edit_range *r = i < f->req.nranges ? &f->ranges[i] : NULL;
		u32 until = r ? r->start : o->n, k, done = 0;
		const char *s, *end;

		if (r && (r->start < oi || r->start > o->n || r->count > o->n - r->start)) {
			err = r->start < oi ? -EINVAL : -ERANGE;
			break;
		}
		for (; !err && oi < until; oi++) {
			err = tlfs_read_line(br, NULL, lineage, o->rec[oi], f->p.t.buf + pos, &len, &id);
			old += len;
			if (!err && old > base_size)
				err = -EUCLEAN;
			if (err)
				break;
			pos += len;
			put_eol(f->p.t.buf, &pos, crlf);
		}
		if (!r || err)
			break;
		s = f->text + r->text;
		end = s + r->len;
		for (k = 0; k < r->lines; k++) {
			const char *nl = memchr(s, '\n', end - s);

			if (!nl || nl - s > LINE_ROOM) {
				err = nl ? -E2BIG : -EINVAL;
				break;
			}
			memcpy(f->p.t.buf + pos, s, nl - s);
			pos += nl - s;
			put_eol(f->p.t.buf, &pos, crlf);
			s = nl + 1;
			done++;
		}
		if (!err && s != end)
			err = -EINVAL;
		if (!err && (r->count || r->lines))
			err = tlfs_add_hunk(&f->p.hunks, &f->p.nhunks, &cap_hunks,
				       (struct tlfs_hunk){ r->start, r->count, r->start + shift, r->lines });
		shift += (s64)r->lines - r->count;
		oi = r->start + r->count;
	}
	if (err)
		return err;
	if ((o->flags & TLFS_LINES_NOEOL) && pos)
		pos -= crlf ? 2 : 1;
	if (pos > READ_ONCE(br->fs->lines_max))
		return -EFBIG;
	f->p.t.len = pos;
	err = split(&f->p.t);
	if (err == -EINVAL)
		return -EILSEQ;
	if (err)
		return err;
	f->p.text = true;
	f->p.prev = true;
	return 0;
}

static int write_blocks(struct block_device *bdev, u64 bnr, const char *data, u64 len)
{
	struct page *page = alloc_page(GFP_KERNEL);
	u64 off;
	int err = page ? 0 : -ENOMEM;

	for (off = 0; !err && off < len; off += TLFS_BLOCK_SIZE, bnr++) {
		struct bio_vec bv;
		struct bio bio;
		u64 n = min_t(u64, TLFS_BLOCK_SIZE, len - off);

		memcpy(page_address(page), data + off, n);
		memset(page_address(page) + n, 0, TLFS_BLOCK_SIZE - n);
		bio_init(&bio, bdev, &bv, 1, REQ_OP_WRITE | REQ_META);
		bio.bi_iter.bi_sector = bnr << (TLFS_BLOCK_SHIFT - SECTOR_SHIFT);
		__bio_add_page(&bio, page, TLFS_BLOCK_SIZE, 0);
		err = submit_bio_wait(&bio);
		bio_uninit(&bio);
	}
	if (page)
		__free_page(page);
	return err;
}

static void edit_unreserve(struct tlfs_fs *fs, struct tlfs_edit_job *f)
{
	while (f->nruns) {
		f->nruns--;
		tlfs_unreserve(fs, f->run_start[f->nruns], f->run_count[f->nruns]);
	}
}

static int edit_write(struct tlfs_fs *fs, struct tlfs_edit_job *f)
{
	u64 need = DIV_ROUND_UP(f->p.t.len, TLFS_BLOCK_SIZE), done = 0;
	int err = 0;

	if (tlfs_avail_after_commit(fs, need) < (s64)need)
		return -ENOSPC;
	while (!err && done < need) {
		u64 start, got;

		err = tlfs_reserve(fs, 0, need - done, &start, &got);
		if (err)
			break;
		f->run_start[f->nruns] = start;
		f->run_count[f->nruns++] = got;
		err = write_blocks(f->inode->i_sb->s_bdev, start, f->p.t.buf + done * TLFS_BLOCK_SIZE,
				   min_t(u64, got * TLFS_BLOCK_SIZE, f->p.t.len - done * TLFS_BLOCK_SIZE));
		done += got;
	}
	if (!err)
		err = blkdev_issue_flush(f->inode->i_sb->s_bdev);
	if (err)
		edit_unreserve(fs, f);
	return err;
}

static int edit_apply(struct tlfs_op *op, struct tlfs_edit_job *f, u64 group)
{
	struct inode *inode = f->inode;
	struct tlfs_inode *ti = TLFS_I(inode);
	struct tlfs_line_state st;
	u64 first = 0, lineage = ti->lineage, first_rec;
	u32 i;
	int err = tlfs_set_range(op, inode, DIV_ROUND_UP(f->p.t.len, TLFS_BLOCK_SIZE), U64_MAX, 0, 0);

	for (i = 0; !err && i < f->nruns; i++) {
		tlfs_claim(op->fs, f->run_start[i], f->run_count[i]);
		err = tlfs_set_range(op, inode, first, first + f->run_count[i], f->run_start[i], tlfs_stamp(inode, 0));
		first += f->run_count[i];
	}
	f->nruns = 0;
	if (err)
		return err;
	i_size_write(inode, f->p.t.len);
	ti->disk_size = f->p.t.len;
	inode_set_mtime_to_ts(inode, inode_set_ctime_current(inode));
	err = tlfs_op_seal(op, inode, group);
	if (!err)
		err = read_state(op->br, op, lineage, &st);
	if (err)
		return err;
	f->version = ti->versions;
	first_rec = le64_to_cpu(st.next_rec);
	err = store_plan(op, lineage, f->version, &f->p, &st);
	if (!err)
		err = set_lines_flag(op, lineage, f->version, first_rec);
	st.converted = cpu_to_le64(f->version);
	if (!err)
		err = put_state(op, lineage, &st);
	if (!err)
		err = drop_old_history(op, lineage, f->version - 1);
	if (!err)
		err = tlfs_op_resolve_touched(op, inode, lineage, f->version);
	if (!err)
		err = tlfs_op_put_conflicts(op, lineage, f, group);
	if (!err)
		tlfs_log_needs_commit(op->br, inode);
	return err;
}

static int put_group(struct tlfs_op *op, u64 group, struct tlfs_edit_job *files, u32 n, const char *agent, u32 alen)
{
	size_t size = sizeof(struct tlfs_group) + n * sizeof(struct tlfs_group_file) + alen;
	struct tlfs_key key = { TLFS_GROUP_OBJECTID, TLFS_GROUP_KEY, group };
	struct tlfs_group *g = kzalloc(size, GFP_KERNEL);
	struct tlfs_group_file *gf = (struct tlfs_group_file *)(g + 1);
	struct timespec64 now;
	u32 i;
	int err;

	if (!g)
		return -ENOMEM;
	ktime_get_real_ts64(&now);
	g->time.sec = cpu_to_le64(now.tv_sec);
	g->time.nsec = cpu_to_le32(now.tv_nsec);
	g->uid = cpu_to_le32(from_kuid(&init_user_ns, current_fsuid()));
	g->pid = cpu_to_le32(task_tgid_nr(current));
	strscpy_pad(g->comm, current->comm);
	g->nfiles = cpu_to_le16(n);
	g->agent_len = cpu_to_le16(alen);
	for (i = 0; i < n; i++)
		gf[i] = (struct tlfs_group_file){ cpu_to_le64(files[i].inode->i_ino),
						  cpu_to_le64(TLFS_I(files[i].inode)->lineage),
						  cpu_to_le64(files[i].version) };
	memcpy(gf + n, agent, alen);
	err = tlfs_op_put(op, &key, g, size, false);
	kfree(g);
	if (!err && group > TLFS_GROUPS_KEPT) {
		key.offset = group - TLFS_GROUPS_KEPT;
		err = tlfs_op_delete(op, &key);
		if (err == -ENOENT)
			err = 0;
	}
	return err;
}

static int line_version(struct tlfs_branch *br, u64 lineage, u64 version, struct tlfs_version_item *item)
{
	int err = tlfs_lookup_version(br, lineage, version, item);

	if (err)
		return err == -ENOENT ? -ESTALE : err;
	if (!(le64_to_cpu(item->flags) & TLFS_VERSION_LINES))
		return le64_to_cpu(item->size) > READ_ONCE(br->fs->lines_max) ? -EFBIG : -EILSEQ;
	return 0;
}

static int edit_prepare(struct tlfs_fs *fs, struct tlfs_edit_job *f)
{
	struct inode *inode = f->inode;
	struct tlfs_inode *ti = TLFS_I(inode);
	struct tlfs_version_item item, base;
	struct tlfs_order old = { 0 };
	int err;

	err = tlfs_may_rewrite(inode);
	if (err)
		return err;
	if (tlfs_no_history(inode))
		return -EOPNOTSUPP;
	err = tlfs_version_seal(inode);
	if (!err)
		err = filemap_write_and_wait(inode->i_mapping);
	if (err)
		return err;
	if (!ti->versions || !f->req.base || f->req.base > ti->versions)
		return -ESTALE;
	f->base = f->req.base;
	err = tlfs_lines_convert(inode);
	if (!err)
		err = line_version(TLFS_BR(f->inode), ti->lineage, ti->versions, &item);
	if (!err && f->req.base != ti->versions)
		err = line_version(TLFS_BR(f->inode), ti->lineage, f->req.base, &base);
	if (!err && f->req.base != ti->versions)
		err = tlfs_load_order(TLFS_BR(f->inode), NULL, ti->lineage, f->req.base, &old);
	if (!err && f->req.base != ti->versions)
		err = tlfs_fill_lines(TLFS_BR(f->inode), ti->lineage, &old);
	if (!err)
		err = tlfs_load_order(TLFS_BR(f->inode), NULL, ti->lineage, ti->versions, &f->p.o);
	if (!err)
		err = tlfs_fill_lines(TLFS_BR(f->inode), ti->lineage, &f->p.o);
	if (!err && !f->loaded)
		err = edit_fetch(f);
	if (!err && f->req.base != ti->versions)
		err = tlfs_merge(TLFS_BR(f->inode), ti->lineage, f, &old, &f->p.o);
	tlfs_free_order(&old);
	f->req.base = ti->versions;
	return err ? err : edit_build(TLFS_BR(f->inode), ti->lineage, le64_to_cpu(item.size), f);
}

static int by_ino(const void *a, const void *b)
{
	u64 x = ((const struct tlfs_edit_job *)a)->inode->i_ino, y = ((const struct tlfs_edit_job *)b)->inode->i_ino;

	return x < y ? -1 : x > y;
}

static void swap_files(void *a, void *b, int size)
{
	struct tlfs_edit_job t;

	memcpy(&t, a, sizeof(t));
	memcpy(a, b, sizeof(t));
	memcpy(b, &t, sizeof(t));
}

static int edit_run(struct tlfs_fs *fs, struct tlfs_edit_job *files, u32 n, const char *agent, u32 alen, u64 *group)
{
	struct tlfs_op op;
	u32 i, locked = 0, mapped = 0;
	int err = 0;

	for (i = 1; i < n; i++)
		if (TLFS_BR(files[i].inode) != TLFS_BR(files[0].inode))
			return -EXDEV;
	mutex_lock(&fs->edit_lock);
	for (; locked < n; locked++)
		down_write_nest_lock(&files[locked].inode->i_rwsem, &fs->edit_lock);
	for (i = 0; !err && i < n; i++)
		err = edit_prepare(fs, &files[i]);
	for (i = 0; !err && i < n; i++)
		err = edit_write(fs, &files[i]);
	for (; !err && mapped < n; mapped++)
		down_write_nest_lock(&files[mapped].inode->i_mapping->invalidate_lock, &fs->edit_lock);
	if (!err)
		err = tlfs_op_begin(TLFS_BR(files[0].inode), &op);
	if (!err) {
		*group = fs->next_group;
		for (i = 0; !err && i < n; i++)
			err = edit_apply(&op, &files[i], *group);
		if (!err)
			err = put_group(&op, *group, files, n, agent, alen);
		if (!err)
			fs->next_group++;
		err = tlfs_op_end(&op, err);
	}
	for (i = 0; i < mapped; i++) {
		truncate_inode_pages(files[i].inode->i_mapping, 0);
		up_write(&files[i].inode->i_mapping->invalidate_lock);
	}
	for (i = 0; i < n; i++)
		edit_unreserve(fs, &files[i]);
	if (!err)
		err = tlfs_commit(fs);
	while (locked)
		up_write(&files[--locked].inode->i_rwsem);
	mutex_unlock(&fs->edit_lock);
	return err;
}

static int put_result(struct tlfs_edit_file __user *u, const struct tlfs_edit_job *f)
{
	u64 ptr;
	u32 max, i;

	if (put_user(f->version, &u->version) || put_user(f->nconflicts, &u->nconflicts) ||
	    get_user(ptr, &u->conflicts) || get_user(max, &u->max_conflicts))
		return -EFAULT;
	for (i = 0; i < f->nconflicts && i < max; i++)
		if (put_user(f->conflicts[i].id, (u64 __user *)u64_to_user_ptr(ptr) + i))
			return -EFAULT;
	return 0;
}

long tlfs_edit_ioctl(struct file *file, struct tlfs_edit_arg __user *uarg)
{
	struct super_block *sb = file_inode(file)->i_sb;
	struct tlfs_fs *fs = TLFS_FS(sb);
	struct tlfs_edit_arg arg;
	struct tlfs_edit_job *files;
	char agent[TLFS_GROUP_AGENT];
	u32 i;
	int err = 0;

	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	if (!arg.nfiles || arg.nfiles > TLFS_GROUP_FILES || arg.agent_len > TLFS_GROUP_AGENT)
		return -EINVAL;
	if (copy_from_user(agent, u64_to_user_ptr(arg.agent), arg.agent_len))
		return -EFAULT;
	files = kvcalloc(arg.nfiles, sizeof(*files), GFP_KERNEL);
	if (!files)
		return -ENOMEM;
	for (i = 0; !err && i < arg.nfiles; i++) {
		struct tlfs_edit_file __user *u = u64_to_user_ptr(arg.files) + i * sizeof(struct tlfs_edit_file);

		if (copy_from_user(&files[i].req, u, sizeof(files[i].req))) {
			err = -EFAULT;
			break;
		}
		files[i].file = fget(files[i].req.fd);
		if (!files[i].file)
			err = -EBADF;
		else if (file_inode(files[i].file)->i_sb != sb || !S_ISREG(file_inode(files[i].file)->i_mode))
			err = -EXDEV;
		else if (!(files[i].file->f_mode & FMODE_WRITE))
			err = -EBADF;
		else
			files[i].inode = file_inode(files[i].file);
	}
	if (!err) {
		sort(files, arg.nfiles, sizeof(*files), by_ino, swap_files);
		for (i = 1; i < arg.nfiles; i++)
			if (files[i].inode == files[i - 1].inode)
				err = -EINVAL;
	}
	if (!err) {
		sb_start_write(sb);
		err = edit_run(fs, files, arg.nfiles, agent, arg.agent_len, &arg.group);
		sb_end_write(sb);
	}
	for (i = 0; !err && i < arg.nfiles; i++) {
		struct tlfs_edit_file __user *u = u64_to_user_ptr(arg.files);

		for (u32 k = 0; k < arg.nfiles; k++) {
			s32 fd;

			if (get_user(fd, &u[k].fd))
				err = -EFAULT;
			else if (fd == files[i].req.fd)
				err = put_result(&u[k], &files[i]);
		}
	}
	if (!err && copy_to_user(uarg, &arg, sizeof(arg)))
		err = -EFAULT;
	for (i = 0; i < arg.nfiles; i++) {
		if (files[i].file)
			fput(files[i].file);
		kvfree(files[i].ranges);
		kvfree(files[i].text);
		free_plan(&files[i].p);
		tlfs_free_conflicts(&files[i]);
	}
	kvfree(files);
	return err;
}

long tlfs_group_ioctl(struct file *file, struct tlfs_group_info __user *uarg)
{
	size_t room = sizeof(struct tlfs_group) + TLFS_GROUP_FILES * sizeof(struct tlfs_group_file) + TLFS_GROUP_AGENT;
	struct tlfs_group_info *info = kzalloc(sizeof(*info), GFP_KERNEL);
	struct tlfs_group *g = kmalloc(room, GFP_KERNEL);
	const struct tlfs_group_file *gf;
	struct tlfs_key key = { TLFS_GROUP_OBJECTID, TLFS_GROUP_KEY, 0 };
	u16 size, i, n;
	int err = info && g ? 0 : -ENOMEM;

	if (!err && get_user(info->group, &uarg->group))
		err = -EFAULT;
	key.offset = info ? info->group : 0;
	if (!err)
		err = tlfs_br_lookup(TLFS_BR(file_inode(file)), &key, g, room, &size);
	n = err ? 0 : le16_to_cpu(g->nfiles);
	if (!err && (size < sizeof(*g) || n > TLFS_GROUP_FILES || le16_to_cpu(g->agent_len) > TLFS_GROUP_AGENT ||
		     size != sizeof(*g) + n * sizeof(*gf) + le16_to_cpu(g->agent_len)))
		err = -EUCLEAN;
	if (!err) {
		gf = (const struct tlfs_group_file *)(g + 1);
		info->time_sec = le64_to_cpu(g->time.sec);
		info->time_nsec = le32_to_cpu(g->time.nsec);
		info->uid = le32_to_cpu(g->uid);
		info->pid = le32_to_cpu(g->pid);
		info->nfiles = n;
		memcpy(info->comm, g->comm, sizeof(info->comm));
		memcpy(info->agent, gf + n, le16_to_cpu(g->agent_len));
		for (i = 0; i < n; i++) {
			info->ino[i] = le64_to_cpu(gf[i].ino);
			info->version[i] = le64_to_cpu(gf[i].version);
		}
		if (copy_to_user(uarg, info, sizeof(*info)))
			err = -EFAULT;
	}
	kfree(info);
	kfree(g);
	return err;
}

static int resolve_ours(struct file *file, const struct tlfs_conflict *h, const u8 *blob)
{
	struct inode *inode = file_inode(file);
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	u32 nrecs = le32_to_cpu(h->nrecs), len = le32_to_cpu(h->ours_len), i, k, lo = U32_MAX, hi = 0, found = 0;
	const u8 *recs = blob + sizeof(*h);
	const char *ours = (const char *)recs + nrecs * 8ULL;
	struct tlfs_edit_job *job = kvzalloc(sizeof(*job), GFP_KERNEL);
	struct tlfs_order o = { 0 };
	u64 version, group, anchor = le64_to_cpu(h->anchor);
	u32 start, count = 0, lines = 0;
	int err = job ? tlfs_lines_convert(inode) : -ENOMEM;

	version = READ_ONCE(TLFS_I(inode)->versions);
	if (!err)
		err = tlfs_load_order(TLFS_BR(file_inode(file)), NULL, READ_ONCE(TLFS_I(inode)->lineage), version, &o);
	start = o.n;
	for (i = 0; !err && i < o.n; i++) {
		for (k = 0; k < nrecs && get_unaligned_le64(recs + k * 8ULL) != o.rec[i]; k++)
			;
		if (k < nrecs) {
			lo = min(lo, i);
			hi = max(hi, i);
			found++;
		} else if (anchor && o.rec[i] == anchor && start == o.n) {
			start = i;
		}
	}
	if (!err && found && hi - lo + 1 != found)
		err = -ESTALE;
	if (!err && found) {
		start = lo;
		count = found;
	}
	for (i = 0; i < len; i++)
		lines += ours[i] == '\n';
	if (!err) {
		job->ranges = kvmalloc(sizeof(*job->ranges), GFP_KERNEL);
		job->text = kvmemdup(ours, len, GFP_KERNEL);
		err = job->ranges && job->text ? 0 : -ENOMEM;
	}
	if (!err) {
		*job->ranges = (struct tlfs_edit_range){ start, count, lines, len, 0 };
		job->file = get_file(file);
		job->inode = inode;
		job->req.base = version;
		job->req.nranges = 1;
		job->loaded = true;
		sb_start_write(inode->i_sb);
		err = edit_run(fs, job, 1, "", 0, &group);
		sb_end_write(inode->i_sb);
	}
	tlfs_free_order(&o);
	if (job) {
		if (job->file)
			fput(job->file);
		kvfree(job->ranges);
		kvfree(job->text);
		free_plan(&job->p);
		tlfs_free_conflicts(job);
		kvfree(job);
	}
	return err;
}

long tlfs_resolve_ioctl(struct file *file, struct tlfs_resolve_arg __user *uarg)
{
	struct inode *inode = file_inode(file);
	u64 lineage = READ_ONCE(TLFS_I(inode)->lineage);
	struct tlfs_resolve_arg arg;
	const struct tlfs_conflict *h;
	struct tlfs_op op;
	u8 *blob;
	u64 size;
	int err;

	if (!(file->f_mode & FMODE_WRITE))
		return -EBADF;
	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	if (arg.choice != TLFS_RESOLVE_OURS && arg.choice != TLFS_RESOLVE_THEIRS)
		return -EINVAL;
	err = tlfs_read_conflict(TLFS_BR(file_inode(file)), NULL, lineage, arg.id, &blob, &size);
	if (err)
		return err;
	h = (const struct tlfs_conflict *)blob;
	if (h->state != TLFS_CONFLICT_OPEN || h->kind != TLFS_CONFLICT_CONFLICT)
		err = -EINVAL;
	if (!err && arg.choice == TLFS_RESOLVE_OURS)
		err = resolve_ours(file, h, blob);
	kvfree(blob);
	if (!err)
		err = tlfs_op_begin(TLFS_BR(file_inode(file)), &op);
	if (err)
		return err;
	err = tlfs_read_conflict(TLFS_BR(file_inode(file)), &op, lineage, arg.id, &blob, &size);
	if (err)
		return tlfs_op_end(&op, err);
	if (((struct tlfs_conflict *)blob)->state == TLFS_CONFLICT_OPEN) {
		err = tlfs_op_set_conflict(&op, lineage, arg.id, TLFS_CONFLICT_RESOLVED);
		if (!err)
			tlfs_conflict_event(&op, inode, TLFS_EVENT_RESOLVED, arg.id, blob);
	}
	kvfree(blob);
	return tlfs_op_end(&op, err);
}

int tlfs_content_prepare(struct inode *inode, char *content, u64 size, struct tlfs_edit_job **out)
{
	struct tlfs_edit_job *job = kvzalloc(sizeof(*job), GFP_KERNEL);
	int err;

	*out = NULL;
	if (!job)
		return -ENOMEM;
	job->inode = inode;
	job->p.t.buf = content;
	job->p.t.len = size;
	err = edit_write(TLFS_FS(inode->i_sb), job);
	job->p.t.buf = NULL;
	if (err) {
		kvfree(job);
		return err;
	}
	*out = job;
	return 0;
}

int tlfs_op_apply_content(struct tlfs_op *op, struct tlfs_edit_job *job)
{
	struct inode *inode = job->inode;
	struct tlfs_inode *ti = TLFS_I(inode);
	u64 size = job->p.t.len, first = 0;
	u32 i;
	int err;

	op->changed = true;
	err = tlfs_set_range(op, inode, DIV_ROUND_UP(size, TLFS_BLOCK_SIZE), U64_MAX, 0, 0);
	for (i = 0; !err && i < job->nruns; i++) {
		tlfs_claim(op->fs, job->run_start[i], job->run_count[i]);
		err = tlfs_set_range(op, inode, first, first + job->run_count[i], job->run_start[i],
				     tlfs_stamp(inode, 0));
		first += job->run_count[i];
	}
	job->nruns = 0;
	if (err)
		return err;
	i_size_write(inode, size);
	ti->disk_size = size;
	inode_set_mtime_to_ts(inode, inode_set_ctime_current(inode));
	return tlfs_op_seal(op, inode, 0);
}

void tlfs_content_done(struct tlfs_edit_job *job)
{
	if (!job)
		return;
	edit_unreserve(TLFS_FS(job->inode->i_sb), job);
	kvfree(job);
}

static int revert_content(struct inode *inode, char *content, u64 size)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	struct tlfs_edit_job *job;
	struct tlfs_op op;
	int err = tlfs_content_prepare(inode, content, size, &job);

	if (err)
		return err;
	filemap_invalidate_lock(inode->i_mapping);
	err = tlfs_op_begin(TLFS_BR(inode), &op);
	if (!err)
		err = tlfs_op_end(&op, tlfs_op_apply_content(&op, job));
	truncate_inode_pages(inode->i_mapping, 0);
	filemap_invalidate_unlock(inode->i_mapping);
	tlfs_content_done(job);
	if (!err)
		err = tlfs_commit(fs);
	if (!err)
		tlfs_lines_queue(inode);
	return err;
}

static int revert_file(struct inode *inode, u32 by, u64 target, const struct tlfs_point *at, u64 *out)
{
	struct tlfs_inode *ti = TLFS_I(inode);
	struct tlfs_version_item item;
	u64 version = target;
	int err;

	if (!S_ISREG(inode->i_mode))
		return -EINVAL;
	err = tlfs_may_rewrite(inode);
	if (err)
		return err;
	if (tlfs_no_history(inode))
		return -EOPNOTSUPP;
	inode_lock(inode);
	err = tlfs_version_seal(inode);
	if (!err)
		err = filemap_write_and_wait(inode->i_mapping);
	if (!err && by != TLFS_REVERT_BY_VERSION)
		err = tlfs_version_before(TLFS_BR(inode), ti->lineage, at, &version, &item);
	if (!err && (!version || version > ti->versions))
		err = -ENOENT;
	if (!err)
		err = tlfs_lookup_version(TLFS_BR(inode), ti->lineage, version, &item);
	if (!err && (le64_to_cpu(item.flags) & TLFS_VERSION_LINES)) {
		char *content = tlfs_assemble_lines(TLFS_BR(inode), ti->lineage, version, le64_to_cpu(item.size));

		err = IS_ERR(content) ? PTR_ERR(content) : revert_content(inode, content, le64_to_cpu(item.size));
		if (!IS_ERR(content))
			kvfree(content);
	} else if (!err) {
		err = tlfs_revert_extents(inode, version, le64_to_cpu(item.size));
	}
	*out = ti->versions;
	inode_unlock(inode);
	return err;
}

static int job_from_text(struct tlfs_edit_job *f, u64 version, struct tlfs_text *t);

static int inverse_job(struct tlfs_fs *fs, struct tlfs_edit_job *f, u64 version)
{
	u64 lineage = TLFS_I(f->inode)->lineage;
	struct tlfs_version_item prev, cur;
	struct tlfs_text t = { 0 };
	int err = version > 1 ? 0 : -EOPNOTSUPP;

	if (!err)
		err = tlfs_lookup_version(TLFS_BR(f->inode), lineage, version - 1, &prev);
	if (!err)
		err = tlfs_lookup_version(TLFS_BR(f->inode), lineage, version, &cur);
	if (!err && (!(le64_to_cpu(prev.flags) & TLFS_VERSION_LINES) || !(le64_to_cpu(cur.flags) & TLFS_VERSION_LINES)))
		err = -EILSEQ;
	if (!err) {
		t.buf = tlfs_assemble_lines(TLFS_BR(f->inode), lineage, version - 1, le64_to_cpu(prev.size));
		if (IS_ERR(t.buf)) {
			err = PTR_ERR(t.buf);
			t.buf = NULL;
		}
	}
	t.len = le64_to_cpu(prev.size);
	if (!err)
		err = job_from_text(f, version, &t);
	free_text(&t);
	return err;
}

static int job_from_text(struct tlfs_edit_job *f, u64 version, struct tlfs_text *t)
{
	u64 lineage = TLFS_I(f->inode)->lineage;
	struct tlfs_order o = { 0 };
	struct tlfs_hunk *hunks = NULL;
	u32 n = 0, h, k;
	u64 total = 0, at = 0;
	int err = tlfs_load_order(TLFS_BR(f->inode), NULL, lineage, version, &o);

	if (!err)
		err = tlfs_fill_lines(TLFS_BR(f->inode), lineage, &o);
	if (!err)
		err = split(t);
	if (!err)
		err = diff(&o, t, &hunks, &n);
	for (h = 0; !err && h < n; h++)
		for (k = 0; k < hunks[h].ins; k++)
			total += t->size[hunks[h].new_pos + k] + 1;
	if (!err) {
		f->ranges = kvmalloc_array(n + 1, sizeof(*f->ranges), GFP_KERNEL);
		f->text = kvmalloc(total + 1, GFP_KERNEL);
		if (!f->ranges || !f->text)
			err = -ENOMEM;
	}
	for (h = 0; !err && h < n; h++) {
		u64 start = at;

		for (k = 0; k < hunks[h].ins; k++) {
			u32 i = hunks[h].new_pos + k;

			memcpy(f->text + at, t->buf + t->start[i], t->size[i]);
			at += t->size[i];
			f->text[at++] = '\n';
		}
		f->ranges[h] = (struct tlfs_edit_range){ hunks[h].old_pos, hunks[h].del, hunks[h].ins, at - start, start };
	}
	f->req.base = version;
	f->req.nranges = n;
	f->loaded = true;
	kvfree(hunks);
	tlfs_free_order(&o);
	return err;
}

static int revert_group(struct file *file, u64 group, struct tlfs_revert_arg *arg)
{
	struct tlfs_fs *fs = TLFS_FS(file_inode(file)->i_sb);
	size_t room = sizeof(struct tlfs_group) + TLFS_GROUP_FILES * sizeof(struct tlfs_group_file) + TLFS_GROUP_AGENT;
	struct tlfs_key key = { TLFS_GROUP_OBJECTID, TLFS_GROUP_KEY, group };
	struct tlfs_group *g = kmalloc(room, GFP_KERNEL);
	const struct tlfs_group_file *gf;
	struct tlfs_edit_job *jobs = NULL;
	u32 n = 0, i, filled = 0;
	u16 size;
	int err = g ? tlfs_br_lookup(TLFS_BR(file_inode(file)), &key, g, room, &size) : -ENOMEM;

	if (!err && (size < sizeof(*g) || le16_to_cpu(g->nfiles) > TLFS_GROUP_FILES ||
		     size < sizeof(*g) + le16_to_cpu(g->nfiles) * sizeof(*gf)))
		err = -EUCLEAN;
	if (!err && !uid_eq(current_fsuid(), make_kuid(&init_user_ns, le32_to_cpu(g->uid))) && !capable(CAP_SYS_ADMIN))
		err = -EPERM;
	if (!err) {
		n = le16_to_cpu(g->nfiles);
		gf = (const struct tlfs_group_file *)(g + 1);
		jobs = kvcalloc(n, sizeof(*jobs), GFP_KERNEL);
		if (!jobs)
			err = -ENOMEM;
	}
	for (i = 0; !err && i < n; i++) {
		struct inode *inode = tlfs_iget_br(TLFS_BR(file_inode(file)), le64_to_cpu(gf[i].ino));

		if (IS_ERR(inode)) {
			err = PTR_ERR(inode);
			break;
		}
		jobs[i].inode = inode;
		if (!inode->i_nlink || TLFS_I(inode)->lineage != le64_to_cpu(gf[i].lineage))
			err = -ESTALE;
		if (!err)
			err = inode_permission(file_mnt_idmap(file), inode, MAY_WRITE);
		if (!err)
			err = inverse_job(fs, &jobs[i], le64_to_cpu(gf[i].version));
	}
	if (!err) {
		sort(jobs, n, sizeof(*jobs), by_ino, swap_files);
		err = edit_run(fs, jobs, n, "", 0, &arg->group);
	}
	for (i = 0; !err && i < n; i++) {
		u32 c;

		for (c = 0; c < jobs[i].nconflicts && filled < arg->max_conflicts; c++, filled++)
			if (put_user(jobs[i].conflicts[c].id, (u64 __user *)u64_to_user_ptr(arg->conflicts) + filled))
				err = -EFAULT;
		arg->nconflicts += jobs[i].nconflicts;
	}
	for (i = 0; jobs && i < n; i++) {
		if (jobs[i].inode)
			iput(jobs[i].inode);
		kvfree(jobs[i].ranges);
		kvfree(jobs[i].text);
		free_plan(&jobs[i].p);
		tlfs_free_conflicts(&jobs[i]);
	}
	kvfree(jobs);
	kfree(g);
	return err;
}

static int revert_point(struct tlfs_fs *fs, struct tlfs_revert_arg *arg, struct tlfs_point *at)
{
	*at = (struct tlfs_point){ 0 };
	switch (arg->kind == TLFS_REVERT_GROUP ? TLFS_REVERT_BY_VERSION : arg->by) {
	case TLFS_REVERT_BY_VERSION:
		return 0;
	case TLFS_REVERT_BY_TIME:
		at->ns = arg->target >= U64_MAX / NSEC_PER_SEC ? U64_MAX : (arg->target + 1) * NSEC_PER_SEC - 1;
		return 0;
	case TLFS_REVERT_BY_SNAPSHOT:
		return tlfs_snapshot_point(fs, arg->target, at);
	default:
		return -EINVAL;
	}
}

long tlfs_revert_ioctl(struct file *file, struct tlfs_revert_arg __user *uarg)
{
	struct inode *inode = file_inode(file);
	struct tlfs_revert_arg arg;
	struct tlfs_point at;
	u32 by;
	int err;

	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	arg.nconflicts = 0;
	arg.restored = 0;
	arg.removed = 0;
	arg.reverted = 0;
	arg.skipped = 0;
	err = revert_point(TLFS_FS(inode->i_sb), &arg, &at);
	if (err)
		return err;
	by = arg.by == TLFS_REVERT_BY_VERSION ? arg.by : TLFS_REVERT_BY_TIME;
	if (arg.kind == TLFS_REVERT_FILE) {
		if (!(file->f_mode & FMODE_WRITE))
			return -EBADF;
		err = mnt_want_write_file(file);
		if (!err) {
			err = revert_file(inode, by, arg.target, &at, &arg.version);
			mnt_drop_write_file(file);
		}
	} else if (arg.kind == TLFS_REVERT_GROUP) {
		err = mnt_want_write_file(file);
		if (!err) {
			err = revert_group(file, arg.target, &arg);
			mnt_drop_write_file(file);
		}
	} else if (arg.kind == TLFS_REVERT_DIR) {
		err = tlfs_revert_dir(file, by, arg.target, &at, &arg);
	} else {
		err = -EINVAL;
	}
	if (!err && copy_to_user(uarg, &arg, sizeof(arg)))
		err = -EFAULT;
	return err;
}

int tlfs_merge_text(struct inode *target, u64 base, char *text, u64 len, u32 *conflicts)
{
	struct tlfs_fs *fs = TLFS_FS(target->i_sb);
	struct tlfs_edit_job job = { .inode = target };
	struct tlfs_text t = { .buf = text, .len = len };
	struct tlfs_op op;
	u64 group;
	int err = job_from_text(&job, base, &t);

	t.buf = NULL;
	free_text(&t);
	if (!err)
		err = edit_prepare(fs, &job);
	if (!err)
		err = edit_write(fs, &job);
	if (!err)
		err = tlfs_op_begin(TLFS_BR(target), &op);
	if (!err) {
		group = fs->next_group;
		err = edit_apply(&op, &job, group);
		if (!err)
			err = put_group(&op, group, &job, 1, "", 0);
		if (!err)
			fs->next_group++;
		err = tlfs_op_end(&op, err);
	}
	truncate_inode_pages(target->i_mapping, 0);
	edit_unreserve(fs, &job);
	*conflicts = job.nconflicts;
	kvfree(job.ranges);
	kvfree(job.text);
	free_plan(&job.p);
	tlfs_free_conflicts(&job);
	return err;
}
