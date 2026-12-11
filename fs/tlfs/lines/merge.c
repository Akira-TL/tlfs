// SPDX-License-Identifier: GPL-2.0
#include <linux/bsearch.h>
#include <linux/cred.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/unaligned.h>
#include <linux/uaccess.h>
#include <linux/xxhash.h>

#include "lines.h"

struct pos {
	u32 id;
	u32 idx;
};

struct out {
	struct tlfs_hunk h;
	const char *text;
	u32 len;
};

struct merge {
	struct tlfs_order *b;
	struct tlfs_order *c;
	s32 *at;
	struct out *outs;
	u32 nouts;
	u32 cap;
};

static int cmp_pos(const void *a, const void *b)
{
	u32 x = ((const struct pos *)a)->id, y = ((const struct pos *)b)->id;

	return x < y ? -1 : x > y;
}

s32 *tlfs_map_ids(const struct tlfs_order *from, const struct tlfs_order *to)
{
	struct pos *p = kvmalloc_array(to->n + 1, sizeof(*p), GFP_KERNEL);
	s32 *at = kvmalloc_array(from->n + 1, sizeof(*at), GFP_KERNEL);
	u32 i;

	if (!p || !at) {
		kvfree(p);
		kvfree(at);
		return NULL;
	}
	for (i = 0; i < to->n; i++)
		p[i] = (struct pos){ to->line_id[i], i };
	sort(p, to->n, sizeof(*p), cmp_pos, NULL);
	for (i = 0; i < from->n; i++) {
		struct pos key = { from->line_id[i], 0 }, *hit = bsearch(&key, p, to->n, sizeof(*p), cmp_pos);

		at[i] = hit ? hit->idx : -1;
	}
	kvfree(p);
	return at;
}

static int map_lines(struct merge *m)
{
	m->at = tlfs_map_ids(m->b, m->c);
	return m->at ? 0 : -ENOMEM;
}

static bool kept(struct merge *m, u32 i)
{
	s32 at = m->at[i];

	return at >= 0 && (m->c->rec[at] == m->b->rec[i] || m->c->hash[at] == m->b->hash[i]);
}

static bool shares_ids(const struct merge *m)
{
	u32 i;

	for (i = 0; i < m->b->n; i++)
		if (m->at[i] >= 0)
			return true;
	return !m->b->n || !m->c->n;
}

static u32 next_after(struct merge *m, u32 gap)
{
	u32 i;

	for (i = gap; i < m->b->n; i++)
		if (m->at[i] >= 0)
			return m->at[i];
	return m->c->n;
}

static u32 prev_before(struct merge *m, u32 gap)
{
	u32 i;

	for (i = gap; i > 0; i--)
		if (m->at[i - 1] >= 0)
			return m->at[i - 1] + 1;
	return 0;
}

static int emit(struct merge *m, u32 pos, u32 del, const char *text, u32 len, u32 lines)
{
	if (m->nouts == m->cap) {
		struct out *more = kvmalloc_array(m->cap ? m->cap * 2 : 16, sizeof(*more), GFP_KERNEL);

		if (!more)
			return -ENOMEM;
		if (m->nouts)
			memcpy(more, m->outs, m->nouts * sizeof(*more));
		kvfree(m->outs);
		m->outs = more;
		m->cap = m->cap ? m->cap * 2 : 16;
	}
	m->outs[m->nouts++] = (struct out){ { pos, del, 0, lines }, text, len };
	return 0;
}

static const char *line_at(const char *text, u32 len, u32 k, u32 *n)
{
	const char *s = text, *end = text + len;

	while (k--)
		s = memchr(s, '\n', end - s) + 1;
	*n = (const char *)memchr(s, '\n', end - s) - s;
	return s;
}

static int add_theirs(struct tlfs_conflict_rec *c, u32 *cap, const char *line, u32 len)
{
	if (c->theirs_len + len + 1 > *cap) {
		u32 want = max(2 * *cap, c->theirs_len + len + 1);
		char *more = kvrealloc(c->theirs, want, GFP_KERNEL);

		if (!more)
			return -ENOMEM;
		c->theirs = more;
		*cap = want;
	}
	memcpy(c->theirs + c->theirs_len, line, len);
	c->theirs_len += len;
	c->theirs[c->theirs_len++] = '\n';
	return 0;
}

static int add_conflict(struct tlfs_branch *br, u64 lineage, struct merge *m, struct tlfs_edit_job *f,
			const struct tlfs_edit_range *r, u8 kind)
{
	u32 lo = prev_before(m, r->start), hi = next_after(m, r->start + r->count), i, len, id, cap = 0;
	struct tlfs_conflict_rec *c, *more;
	char *line;
	int err = 0;

	more = krealloc(f->conflicts, (f->nconflicts + 1) * sizeof(*more), GFP_KERNEL);
	if (!more)
		return -ENOMEM;
	f->conflicts = more;
	c = &f->conflicts[f->nconflicts++];
	memset(c, 0, sizeof(*c));
	c->kind = kind;
	c->base_start = r->start;
	c->base_count = r->count;
	c->before = lo ? m->c->line_id[lo - 1] : 0;
	c->after = hi < m->c->n ? m->c->line_id[hi] : 0;
	c->nlines = hi - lo;
	c->ours = kvmalloc(r->len + 1, GFP_KERNEL);
	c->ids = kvmalloc_array(c->nlines + 1, sizeof(u32), GFP_KERNEL);
	c->hashes = kvmalloc_array(c->nlines + 1, sizeof(u64), GFP_KERNEL);
	line = kvmalloc(LINE_ROOM, GFP_KERNEL);
	if (!c->ours || !c->ids || !c->hashes || !line) {
		kvfree(line);
		return -ENOMEM;
	}
	memcpy(c->ours, f->text + r->text, r->len);
	c->ours_len = r->len;
	for (i = 0; !err && i < c->nlines; i++) {
		c->ids[i] = m->c->line_id[lo + i];
		c->hashes[i] = m->c->hash[lo + i];
		err = tlfs_read_line(br, NULL, lineage, m->c->rec[lo + i], line, &len, &id);
		if (!err)
			err = add_theirs(c, &cap, line, len);
	}
	kvfree(line);
	return err;
}

static bool context_gone(const struct merge *m, u32 s, u32 c)
{
	return (s > 0 && m->at[s - 1] < 0) || (s + c < m->b->n && m->at[s + c] < 0);
}

static bool inserted_around(struct merge *m, u32 s, u32 c)
{
	u32 lo = prev_before(m, s), hi = next_after(m, s + c), kept_lines = 0, k;

	for (k = s; k < s + c; k++)
		kept_lines += m->at[k] >= 0;
	return hi > lo + kept_lines;
}

static int merge_range(struct tlfs_branch *br, u64 lineage, struct merge *m, struct tlfs_edit_job *f,
		       const struct tlfs_edit_range *r)
{
	const char *text = f->text + r->text;
	u32 s = r->start, c = r->count, k, n, changed = 0, modified = 0;
	bool clash = false;

	if (!c && r->lines && context_gone(m, s, 0))
		return add_conflict(br, lineage, m, f, r, TLFS_CONFLICT_CONFLICT);
	if (!c) {
		u32 lo = prev_before(m, s), hi = next_after(m, s);

		if (hi > lo && r->lines && hi - lo == r->lines) {
			bool same = true;

			for (k = 0; same && k < r->lines; k++) {
				const char *l = line_at(text, r->len, k, &n);

				same = xxh64(l, n, 0) == m->c->hash[lo + k];
			}
			if (same)
				return 0;
		}
		if (hi > lo && r->lines) {
			int err = add_conflict(br, lineage, m, f, r, TLFS_CONFLICT_HINT);

			if (err)
				return err;
		}
		return r->lines ? emit(m, hi, 0, text, r->len, r->lines) : 0;
	}
	for (k = 0; k < c; k++) {
		if (kept(m, s + k))
			continue;
		changed++;
		modified += m->at[s + k] >= 0;
	}
	if (!r->lines) {
		if (modified || inserted_around(m, s, c))
			return add_conflict(br, lineage, m, f, r, TLFS_CONFLICT_CONFLICT);
		for (k = 0; k < c; k++)
			if (m->at[s + k] >= 0) {
				int err = emit(m, m->at[s + k], 1, NULL, 0, 0);

				if (err)
					return err;
			}
		return 0;
	}
	if (c == r->lines) {
		for (k = 0; k < c && !clash; k++) {
			const char *l = line_at(text, r->len, k, &n);

			if (m->at[s + k] < 0)
				clash = true;
			else if (!kept(m, s + k) && xxh64(l, n, 0) != m->c->hash[m->at[s + k]])
				clash = true;
		}
		if (clash)
			return add_conflict(br, lineage, m, f, r, TLFS_CONFLICT_CONFLICT);
		for (k = 0; k < c; k++) {
			const char *l = line_at(text, r->len, k, &n);
			int err;

			if (!kept(m, s + k) || xxh64(l, n, 0) == m->c->hash[m->at[s + k]])
				continue;
			err = emit(m, m->at[s + k], 1, l, n + 1, 1);
			if (err)
				return err;
		}
		return 0;
	}
	if (changed || inserted_around(m, s, c) || context_gone(m, s, c))
		return add_conflict(br, lineage, m, f, r, TLFS_CONFLICT_CONFLICT);
	return emit(m, m->at[s], c, text, r->len, r->lines);
}

static int cmp_out(const void *a, const void *b)
{
	const struct out *x = a, *y = b;

	if (x->h.old_pos != y->h.old_pos)
		return x->h.old_pos < y->h.old_pos ? -1 : 1;
	return (x->h.del > 0) - (y->h.del > 0);
}

static int carry_ids(const struct tlfs_edit_job *f, const struct merge *m, u32 **out)
{
	u32 i, k, lines = 0, total = 0, *starts, *ids;

	for (i = 0; i < f->req.nranges; i++)
		lines += f->ranges[i].lines;
	for (i = 0; i < m->nouts; i++)
		total += m->outs[i].h.ins;
	starts = kvmalloc_array(lines + 1, sizeof(u32), GFP_KERNEL);
	ids = kvmalloc_array(total + 1, sizeof(u32), GFP_KERNEL);
	if (!starts || !ids) {
		kvfree(starts);
		kvfree(ids);
		return -ENOMEM;
	}
	for (i = 0, k = 0; i < f->req.nranges; i++) {
		const char *s = f->text + f->ranges[i].text, *end = s + f->ranges[i].len;

		for (; s < end; s = (const char *)memchr(s, '\n', end - s) + 1)
			starts[k++] = s - f->text;
	}
	for (i = 0, total = 0; i < m->nouts; i++) {
		u32 off = m->outs[i].text ? m->outs[i].text - f->text : 0, *hit;

		if (!m->outs[i].h.ins)
			continue;
		hit = bsearch(&off, starts, lines, sizeof(u32), tlfs_cmp_u32);
		for (k = 0; k < m->outs[i].h.ins; k++)
			ids[total++] = hit ? f->ids[hit - starts + k] : 0;
	}
	kvfree(starts);
	*out = ids;
	return 0;
}

int tlfs_merge(struct tlfs_branch *br, u64 lineage, struct tlfs_edit_job *f, struct tlfs_order *base,
	       struct tlfs_order *cur)
{
	struct merge m = { base, cur };
	struct tlfs_edit_range *ranges = NULL;
	u64 total = 0, at = 0;
	u32 *ids = NULL;
	char *text = NULL;
	u32 i, oi = 0;
	int err = map_lines(&m);
	bool shared = !err && shares_ids(&m);

	for (i = 0; !err && i < f->req.nranges; i++) {
		const struct tlfs_edit_range *r = &f->ranges[i];

		if (r->start < oi || r->start > base->n || r->count > base->n - r->start)
			err = r->start < oi ? -EINVAL : -ERANGE;
		else if (shared)
			err = merge_range(br, lineage, &m, f, r);
		else
			err = add_conflict(br, lineage, &m, f, r, TLFS_CONFLICT_CONFLICT);
		oi = r->start + r->count;
	}
	if (!err) {
		sort(m.outs, m.nouts, sizeof(*m.outs), cmp_out, NULL);
		for (i = 0; i < m.nouts; i++)
			total += m.outs[i].len;
		ranges = kvmalloc_array(m.nouts + 1, sizeof(*ranges), GFP_KERNEL);
		text = kvmalloc(total + 1, GFP_KERNEL);
		if (!ranges || !text)
			err = -ENOMEM;
	}
	for (i = 0; !err && i < m.nouts; i++) {
		memcpy(text + at, m.outs[i].text, m.outs[i].len);
		ranges[i] = (struct tlfs_edit_range){ m.outs[i].h.old_pos, m.outs[i].h.del, m.outs[i].h.ins,
						      m.outs[i].len, at };
		at += m.outs[i].len;
	}
	if (!err && f->ids)
		err = carry_ids(f, &m, &ids);
	if (!err) {
		kvfree(f->ranges);
		kvfree(f->text);
		kvfree(f->ids);
		f->ranges = ranges;
		f->text = text;
		f->ids = ids;
		f->req.nranges = m.nouts;
		ranges = NULL;
		text = NULL;
		ids = NULL;
	}
	kvfree(ranges);
	kvfree(text);
	kvfree(ids);
	kvfree(m.at);
	kvfree(m.outs);
	return err;
}

void tlfs_free_conflicts(struct tlfs_edit_job *f)
{
	u32 i;

	for (i = 0; i < f->nconflicts; i++) {
		kvfree(f->conflicts[i].ids);
		kvfree(f->conflicts[i].hashes);
		kvfree(f->conflicts[i].ours);
		kvfree(f->conflicts[i].theirs);
	}
	kfree(f->conflicts);
	f->conflicts = NULL;
	f->nconflicts = 0;
}

static int put_blob(struct tlfs_op *op, u64 lineage, u64 id, const u8 *blob, u64 size)
{
	u64 off;
	u32 part = 0;

	for (off = 0; off < size; off += TLFS_CONFLICT_PART, part++) {
		struct tlfs_key key = { lineage, TLFS_CONFLICT_KEY, (id << 8) | part };
		int err;

		if (part > 255)
			return -E2BIG;
		err = tlfs_op_put(op, &key, blob + off, min_t(u64, TLFS_CONFLICT_PART, size - off), true);
		if (err)
			return err;
	}
	return 0;
}

int tlfs_op_put_conflicts(struct tlfs_op *op, u64 lineage, struct tlfs_edit_job *f, u64 group)
{
	struct timespec64 now;
	u32 i;
	int err = 0;

	ktime_get_real_ts64(&now);
	for (i = 0; !err && i < f->nconflicts; i++) {
		struct tlfs_conflict_rec *c = &f->conflicts[i];
		u64 size = sizeof(struct tlfs_conflict) + c->nlines * (u64)TLFS_CONFLICT_LINE + c->ours_len + c->theirs_len;
		struct tlfs_conflict *h = kvzalloc(size, GFP_KERNEL);
		u8 *p = (u8 *)(h + 1);
		u32 k;

		if (!h)
			return -ENOMEM;
		*h = (struct tlfs_conflict){
			.state = c->kind == TLFS_CONFLICT_HINT ? TLFS_CONFLICT_RESOLVED : TLFS_CONFLICT_OPEN,
			.kind = c->kind,
			.base_start = cpu_to_le32(c->base_start),
			.base_count = cpu_to_le32(c->base_count),
			.nlines = cpu_to_le32(c->nlines),
			.base = cpu_to_le64(f->base),
			.theirs = cpu_to_le64(f->req.base),
			.ours = cpu_to_le64(f->version),
			.group = cpu_to_le64(group),
			.before = cpu_to_le32(c->before),
			.after = cpu_to_le32(c->after),
			.time = { cpu_to_le64(now.tv_sec), cpu_to_le32(now.tv_nsec) },
			.uid = cpu_to_le32(from_kuid(&init_user_ns, current_fsuid())),
			.pid = cpu_to_le32(task_tgid_nr(current)),
			.ours_len = cpu_to_le32(c->ours_len),
			.theirs_len = cpu_to_le32(c->theirs_len),
		};
		strscpy_pad(h->comm, current->comm);
		for (k = 0; k < c->nlines; k++, p += 4)
			put_unaligned_le32(c->ids[k], p);
		for (k = 0; k < c->nlines; k++, p += 8)
			put_unaligned_le64(c->hashes[k], p);
		memcpy(p, c->ours, c->ours_len);
		memcpy(p + c->ours_len, c->theirs, c->theirs_len);
		c->id = tlfs_take_id(op->fs, &op->fs->next_conflict);
		err = put_blob(op, lineage, c->id, (const u8 *)h, size);
		if (!err)
			tlfs_conflict_event(op, f->inode, TLFS_EVENT_NEW, c->id, (const u8 *)h);
		kvfree(h);
	}
	return err;
}

int tlfs_read_conflict(struct tlfs_branch *br, struct tlfs_op *op, u64 lineage, u64 id, u8 **out, u64 *size)
{
	u8 *buf = NULL;
	u32 part;
	int err = 0;

	*size = 0;
	for (part = 0; part < 256; part++) {
		struct tlfs_key key = { lineage, TLFS_CONFLICT_KEY, (id << 8) | part };
		u8 *more = kvrealloc(buf, *size + TLFS_CONFLICT_PART, GFP_KERNEL);
		u16 got;

		if (!more) {
			err = -ENOMEM;
			break;
		}
		buf = more;
		err = op ? tlfs_op_lookup(op, &key, buf + *size, TLFS_CONFLICT_PART, &got) :
			   tlfs_br_lookup(br, &key, buf + *size, TLFS_CONFLICT_PART, &got);
		if (err == -ENOENT && part) {
			err = 0;
			break;
		}
		if (err)
			break;
		*size += got;
	}
	if (!err && *size < sizeof(struct tlfs_conflict))
		err = -EUCLEAN;
	if (!err) {
		const struct tlfs_conflict *h = (const struct tlfs_conflict *)buf;

		if (*size != tlfs_conflict_ours(h) - buf + le32_to_cpu(h->ours_len) + le32_to_cpu(h->theirs_len))
			err = -EUCLEAN;
	}
	if (err)
		kvfree(buf);
	else
		*out = buf;
	return err;
}

int tlfs_op_set_conflict(struct tlfs_op *op, u64 lineage, u64 id, u8 state, u64 resolver)
{
	struct tlfs_key key = { lineage, TLFS_CONFLICT_KEY, id << 8 };
	u8 buf[TLFS_CONFLICT_PART];
	struct tlfs_conflict *h = (struct tlfs_conflict *)buf;
	u16 size;
	int err = tlfs_op_lookup(op, &key, buf, sizeof(buf), &size);

	if (err)
		return err;
	h->state = state;
	h->resolver = cpu_to_le64(resolver);
	return tlfs_op_put(op, &key, buf, size, true);
}

#define MISSING S64_MIN

static s64 neighbour(u32 id, s32 at, s64 edge)
{
	return !id ? edge : at >= 0 ? at : MISSING;
}

static int locate(const struct tlfs_conflict *h, const struct tlfs_order *o, s32 **at)
{
	u32 n = le32_to_cpu(h->nlines), k;
	u32 *ids = kvmalloc_array(n + 2, sizeof(u32), GFP_KERNEL);
	const u8 *p = (const u8 *)(h + 1);
	struct tlfs_order probe = { .n = n + 2, .line_id = ids };

	if (!ids)
		return -ENOMEM;
	ids[0] = le32_to_cpu(h->before);
	for (k = 0; k < n; k++)
		ids[k + 1] = get_unaligned_le32(p + k * 4ULL);
	ids[n + 1] = le32_to_cpu(h->after);
	*at = tlfs_map_ids(&probe, o);
	kvfree(ids);
	return *at ? 0 : -ENOMEM;
}

static bool area_changed(const struct tlfs_conflict *h, const struct tlfs_order *o, const s32 *at)
{
	u32 n = le32_to_cpu(h->nlines), k;
	const u8 *hashes = (const u8 *)(h + 1) + n * 4ULL;
	s64 before = neighbour(le32_to_cpu(h->before), at[0], -1);
	s64 after = neighbour(le32_to_cpu(h->after), at[n + 1], o->n);

	for (k = 0; k < n; k++)
		if (at[k + 1] < 0 || o->hash[at[k + 1]] != get_unaligned_le64(hashes + k * 8ULL))
			return true;
	return before != MISSING && after != MISSING && after - before - 1 != n;
}

int tlfs_conflict_area(const struct tlfs_conflict *h, const struct tlfs_order *o, u32 *start, u32 *count)
{
	u32 n = le32_to_cpu(h->nlines), k, lo = U32_MAX, hi = 0;
	s64 before, after;
	s32 *at;
	int err = locate(h, o, &at);

	if (err)
		return err;
	before = neighbour(le32_to_cpu(h->before), at[0], -1);
	after = neighbour(le32_to_cpu(h->after), at[n + 1], o->n);
	for (k = 0; k < n; k++)
		if (at[k + 1] >= 0) {
			lo = min_t(u32, lo, at[k + 1]);
			hi = max_t(u32, hi, at[k + 1]);
		}
	if (before != MISSING && after != MISSING && after > before) {
		*start = before + 1;
		*count = after - before - 1;
	} else if (lo <= hi) {
		*start = lo;
		*count = hi - lo + 1;
	} else {
		err = -ESTALE;
	}
	kvfree(at);
	return err;
}

static int next_conflict(struct tlfs_op *op, u64 lineage, struct tlfs_key *after, u8 *part, u64 *id)
{
	const struct tlfs_conflict *h = (const struct tlfs_conflict *)part;
	struct tlfs_key key;
	u16 size;
	int err;

	for (;;) {
		err = tlfs_op_next(op, after, &key, part, TLFS_CONFLICT_PART, &size);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) &&
				       (key.objectid != lineage || key.type != TLFS_CONFLICT_KEY)))
			return -ENOENT;
		if (err)
			return err;
		*after = (struct tlfs_key){ lineage, TLFS_CONFLICT_KEY, key.offset | 0xff };
		if (!(key.offset & 0xff) && size >= sizeof(*h) && h->kind == TLFS_CONFLICT_CONFLICT) {
			*id = key.offset >> 8;
			return 0;
		}
	}
}

static int resolve_one(struct tlfs_op *op, struct inode *inode, u64 lineage, u64 id, const struct tlfs_order *o,
		       u64 version)
{
	const struct tlfs_conflict *h;
	u64 size;
	s32 *at = NULL;
	u8 *blob;
	int err = tlfs_read_conflict(op->br, op, lineage, id, &blob, &size);

	if (err)
		return err;
	h = (const struct tlfs_conflict *)blob;
	err = locate(h, o, &at);
	if (!err && area_changed(h, o, at)) {
		err = tlfs_op_set_conflict(op, lineage, id, TLFS_CONFLICT_RESOLVED, version);
		if (!err)
			tlfs_conflict_event(op, inode, TLFS_EVENT_RESOLVED, id, blob);
	}
	kvfree(at);
	kvfree(blob);
	return err;
}

int tlfs_op_resolve_touched(struct tlfs_op *op, struct inode *inode, u64 lineage, u64 version, u64 base)
{
	struct tlfs_key after = { lineage, TLFS_CONFLICT_KEY - 1, ~0ULL };
	u8 *part = kmalloc(TLFS_CONFLICT_PART, GFP_KERNEL);
	const struct tlfs_conflict *h = (const struct tlfs_conflict *)part;
	struct tlfs_order o = { 0 };
	bool loaded = false;
	int err = part ? 0 : -ENOMEM;
	u64 id;

	while (!err && !(err = next_conflict(op, lineage, &after, part, &id))) {
		if (h->state != TLFS_CONFLICT_OPEN || base < le64_to_cpu(h->ours))
			continue;
		if (!loaded) {
			err = tlfs_load_order(op->br, op, lineage, version, &o) ?:
			      tlfs_fill_lines(op->br, op, lineage, &o);
			loaded = true;
		}
		if (!err)
			err = resolve_one(op, inode, lineage, id, &o, version);
	}
	tlfs_free_order(&o);
	kfree(part);
	return err == -ENOENT ? 0 : err;
}

int tlfs_op_reopen_conflicts(struct tlfs_op *op, struct inode *inode, u64 lineage, u64 lo, u64 hi)
{
	struct tlfs_key after = { lineage, TLFS_CONFLICT_KEY - 1, ~0ULL };
	u8 *part = kmalloc(TLFS_CONFLICT_PART, GFP_KERNEL);
	const struct tlfs_conflict *h = (const struct tlfs_conflict *)part;
	int err = part ? 0 : -ENOMEM;
	u64 id, by, size;
	u8 *blob;

	while (!err && !(err = next_conflict(op, lineage, &after, part, &id))) {
		by = le64_to_cpu(h->resolver);
		if (h->state != TLFS_CONFLICT_RESOLVED || by < lo || by > hi || le64_to_cpu(h->ours) >= lo)
			continue;
		err = tlfs_op_set_conflict(op, lineage, id, TLFS_CONFLICT_OPEN, 0);
		if (!err)
			err = tlfs_read_conflict(op->br, op, lineage, id, &blob, &size);
		if (!err) {
			tlfs_conflict_event(op, inode, TLFS_EVENT_NEW, id, blob);
			kvfree(blob);
		}
	}
	kfree(part);
	return err == -ENOENT ? 0 : err;
}

long tlfs_conflicts_ioctl(struct file *file, struct tlfs_conflicts_arg __user *uarg)
{
	struct inode *inode = file_inode(file);
	u64 lineage = READ_ONCE(TLFS_I(inode)->lineage);
	struct tlfs_key after, key;
	struct tlfs_conflicts_arg arg;
	struct tlfs_conflict h;
	u32 used = 0;
	u16 size;
	int err = 0;

	if (!(file->f_mode & FMODE_READ))
		return -EBADF;
	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	arg.filled = 0;
	after = (struct tlfs_key){ lineage, TLFS_CONFLICT_KEY, arg.start ? (arg.start << 8) - 1 : 0 };
	while (lineage && arg.filled < arg.count) {
		struct tlfs_conflict_info info;
		u8 *blob;
		u64 bsize, id;
		u32 text;

		err = tlfs_br_next(TLFS_BR(file_inode(file)), &after, &key, &h, sizeof(h), &size);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) &&
				       (key.objectid != lineage || key.type != TLFS_CONFLICT_KEY))) {
			err = 0;
			break;
		}
		if (err && err != -EOVERFLOW)
			break;
		id = key.offset >> 8;
		after = (struct tlfs_key){ lineage, TLFS_CONFLICT_KEY, key.offset | 0xff };
		err = tlfs_read_conflict(TLFS_BR(file_inode(file)), NULL, lineage, id, &blob, &bsize);
		if (err)
			break;
		h = *(struct tlfs_conflict *)blob;
		text = le32_to_cpu(h.ours_len) + le32_to_cpu(h.theirs_len);
		if (used + text > arg.text_len) {
			kvfree(blob);
			err = arg.filled ? 0 : -ENOBUFS;
			break;
		}
		info = (struct tlfs_conflict_info){
			.id = id, .base = le64_to_cpu(h.base), .theirs = le64_to_cpu(h.theirs),
			.ours = le64_to_cpu(h.ours), .group = le64_to_cpu(h.group), .time_sec = le64_to_cpu(h.time.sec),
			.uid = le32_to_cpu(h.uid), .pid = le32_to_cpu(h.pid), .base_start = le32_to_cpu(h.base_start),
			.base_count = le32_to_cpu(h.base_count), .ours_off = used, .ours_len = le32_to_cpu(h.ours_len),
			.theirs_off = used + le32_to_cpu(h.ours_len), .theirs_len = le32_to_cpu(h.theirs_len),
			.state = h.state, .kind = h.kind,
		};
		memcpy(info.comm, h.comm, sizeof(info.comm));
		if (copy_to_user(u64_to_user_ptr(arg.text + used), tlfs_conflict_ours((struct tlfs_conflict *)blob), text) ||
		    copy_to_user(u64_to_user_ptr(arg.info + (u64)arg.filled * sizeof(info)), &info, sizeof(info)))
			err = -EFAULT;
		kvfree(blob);
		if (err)
			break;
		used += text;
		arg.filled++;
	}
	if (!err && copy_to_user(uarg, &arg, sizeof(arg)))
		err = -EFAULT;
	return err;
}
