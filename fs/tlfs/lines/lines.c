// SPDX-License-Identifier: GPL-2.0
#include <linux/bsearch.h>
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

void tlfs_free_text(struct tlfs_text *t)
{
	kvfree(t->buf);
	kvfree(t->start);
	kvfree(t->size);
	kvfree(t->hash);
}

int tlfs_text_split(struct tlfs_text *t)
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

int tlfs_line_state_read(struct tlfs_branch *br, struct tlfs_op *op, u64 lineage, struct tlfs_line_state *st)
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

int tlfs_line_state_put(struct tlfs_op *op, u64 lineage, const struct tlfs_line_state *st)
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

int tlfs_op_set_lines_flag(struct tlfs_op *op, u64 lineage, u64 version, u64 first_rec)
{
	struct tlfs_key key = { lineage, TLFS_VERSION_KEY, version };
	struct tlfs_version_item item;
	int err = tlfs_op_lookup_item(op, &key, &item, sizeof(item));

	if (err)
		return err;
	item.flags = cpu_to_le64(le64_to_cpu(item.flags) | TLFS_VERSION_LINES);
	item.first_rec = cpu_to_le64(first_rec);
	return tlfs_op_put(op, &key, &item, sizeof(item), true);
}

int tlfs_op_drop_old_history(struct tlfs_op *op, u64 lineage, u64 upto)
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

void tlfs_free_plan(struct tlfs_plan *p)
{
	kvfree(p->prefer);
	tlfs_free_text(&p->t);
	tlfs_free_order(&p->o);
	kvfree(p->hunks);
}

static u64 lined_before(struct tlfs_branch *br, u64 lineage, u64 v)
{
	struct tlfs_version_item item;
	u64 from;

	for (from = v - 1; from > 0; from--) {
		if (tlfs_lookup_version(br, lineage, from, &item))
			return 0;
		if (le64_to_cpu(item.flags) & TLFS_VERSION_LINES)
			return from;
	}
	return 0;
}

static int make_plan(struct inode *inode, u64 lineage, u64 v, u64 size, u64 from, struct tlfs_plan *p)
{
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
	err = tlfs_text_split(&p->t);
	if (err == -EINVAL || err == -E2BIG)
		return 0;
	if (err)
		return err;
	p->text = true;
	if (from && lined_before(TLFS_BR(inode), lineage, from + 1) != from)
		from = 0;
	p->from = from ?: v > 1 ? lined_before(TLFS_BR(inode), lineage, v) : 0;
	if (!p->from)
		return 0;
	p->gap = p->from != v - 1;
	p->trims = READ_ONCE(TLFS_BR(inode)->line_trims);
	err = tlfs_load_order(TLFS_BR(inode), NULL, lineage, p->from, &p->o);
	if (!err)
		err = tlfs_fill_lines(TLFS_BR(inode), lineage, &p->o);
	if (!err)
		err = tlfs_line_diff(&p->o, &p->t, &p->hunks, &p->nhunks);
	if (err && READ_ONCE(TLFS_BR(inode)->line_trims) != p->trims)
		err = 0;
	else
		p->prev = !err;
	return err;
}

static int cmp_u32(const void *a, const void *b)
{
	u32 x = *(const u32 *)a, y = *(const u32 *)b;

	return x < y ? -1 : x > y;
}

static int cmp_prefer(const void *a, const void *b)
{
	u64 x = ((const struct tlfs_prefer *)a)->hash, y = ((const struct tlfs_prefer *)b)->hash;

	return x < y ? -1 : x > y;
}

static u32 *present_ids(const struct tlfs_plan *p)
{
	u32 *ids;

	if (!p->nprefer || !p->prev)
		return NULL;
	ids = kvmalloc_array(p->o.n + 1, sizeof(u32), GFP_KERNEL);
	if (ids) {
		memcpy(ids, p->o.line_id, p->o.n * sizeof(u32));
		sort(ids, p->o.n, sizeof(u32), cmp_u32, NULL);
	}
	return ids;
}

int tlfs_prefer_removed(struct tlfs_branch *br, u64 lineage, u64 version, struct tlfs_plan *p)
{
	struct tlfs_order before = { 0 }, after = { 0 };
	u32 i;
	int err = tlfs_load_order(br, NULL, lineage, version - 1, &before) ?: tlfs_fill_lines(br, lineage, &before) ?:
		  tlfs_load_order(br, NULL, lineage, version, &after) ?: tlfs_fill_lines(br, lineage, &after);

	if (!err) {
		p->prefer = kvmalloc_array(before.n + 1, sizeof(*p->prefer), GFP_KERNEL);
		err = p->prefer ? 0 : -ENOMEM;
	}
	if (!err) {
		sort(after.line_id, after.n, sizeof(u32), cmp_u32, NULL);
		for (i = 0; i < before.n; i++)
			if (!bsearch(&before.line_id[i], after.line_id, after.n, sizeof(u32), cmp_u32))
				p->prefer[p->nprefer++] = (struct tlfs_prefer){ before.hash[i], before.line_id[i] };
		sort(p->prefer, p->nprefer, sizeof(*p->prefer), cmp_prefer, NULL);
	}
	tlfs_free_order(&before);
	tlfs_free_order(&after);
	return err;
}

static u32 preferred(struct tlfs_plan *p, const u32 *present, u64 hash)
{
	struct tlfs_prefer key = { hash, 0 }, *e;

	if (!present)
		return 0;
	e = bsearch(&key, p->prefer, p->nprefer, sizeof(key), cmp_prefer);
	while (e && e > p->prefer && e[-1].hash == hash)
		e--;
	for (; e && e < p->prefer + p->nprefer && e->hash == hash; e++) {
		u32 id = e->id;

		e->id = 0;
		if (id && !bsearch(&id, present, p->o.n, sizeof(u32), cmp_u32))
			return id;
	}
	return 0;
}

int tlfs_op_store_plan(struct tlfs_op *op, u64 lineage, u64 v, struct tlfs_plan *p, struct tlfs_line_state *st)
{
	struct writer w = { op, lineage, v, TLFS_LINEVER_CHECKPOINT, p->t.flags, p->t.n };
	u64 *ids = kvmalloc_array(p->t.n + 1, sizeof(u64), GFP_KERNEL);
	u32 h, i, oi = 0, ni = 0, cost = 0, *present = present_ids(p);
	int err = ids ? 0 : -ENOMEM;

	w.buf = kmalloc(PART_ROOM, GFP_KERNEL);
	w.used = sizeof(struct tlfs_linever);
	if (!w.buf)
		err = -ENOMEM;
	for (h = 0; !err && h <= (p->prev ? p->nhunks : 0); h++) {
		struct tlfs_hunk cur = h < p->nhunks && p->prev ? p->hunks[h] :
				  (struct tlfs_hunk){ p->prev ? p->o.n : 0, 0, p->prev ? p->t.n : 0, p->prev ? 0 : p->t.n };

		for (; !err && p->prev && oi < cur.old_pos; oi++, ni++) {
			if (p->gap)
				err = write_line(op, lineage, st, p->o.line_id[oi], p->t.buf + p->t.start[ni], p->t.size[ni],
						 &ids[ni]);
			else
				ids[ni] = p->o.rec[oi];
		}
		for (i = 0; !err && i < cur.ins; i++) {
			u32 at = cur.new_pos + i;
			u32 line = i < cur.del ? p->o.line_id[cur.old_pos + i] : preferred(p, present, p->t.hash[at]);

			if (!line) {
				line = (u32)le64_to_cpu(st->next_line);
				st->next_line = cpu_to_le64(line + 1);
			}
			err = write_line(op, lineage, st, line, p->t.buf + p->t.start[at], p->t.size[at], &ids[ni++]);
		}
		oi += cur.del;
		cost += cur.ins + 3;
	}
	if (!err && p->prev && !p->gap && le64_to_cpu(st->since_checkpoint) + cost <= p->t.n) {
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
	kvfree(present);
	return err;
}

static bool owns(struct tlfs_op *op, u64 lineage, u64 ino)
{
	struct tlfs_key key = { lineage, TLFS_LINEAGE_KEY, 0 };
	struct tlfs_lineage_item li;

	return !tlfs_op_lookup_item(op, &key, &li, sizeof(li)) && le64_to_cpu(li.owner) == ino;
}

static bool plan_stale(struct tlfs_op *op, u64 lineage, const struct tlfs_plan *p)
{
	struct tlfs_key key = { lineage, TLFS_VERSION_KEY, p->from };
	struct tlfs_version_item prev;

	return READ_ONCE(op->br->line_trims) != p->trims || tlfs_op_lookup_item(op, &key, &prev, sizeof(prev)) ||
	       !(le64_to_cpu(prev.flags) & TLFS_VERSION_LINES);
}

static int convert_one(struct inode *inode, u64 v, u64 from)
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
	err = make_plan(inode, lineage, v, le64_to_cpu(item.size), from, &p);
	if (!err)
		err = tlfs_meta_space(fs) ?: tlfs_op_begin_shared(TLFS_BR(inode), &op, inode, NULL);
	if (err) {
		tlfs_free_plan(&p);
		return err == -ENOENT ? 0 : err;
	}
	if (READ_ONCE(TLFS_I(inode)->lineage) != lineage || !owns(&op, lineage, inode->i_ino))
		goto out;
	err = tlfs_op_lookup_item(&op, &(struct tlfs_key){ lineage, TLFS_VERSION_KEY, v }, &item, sizeof(item));
	if (!err && (le64_to_cpu(item.flags) & TLFS_VERSION_LINES))
		goto out;
	if (!err && p.prev && plan_stale(&op, lineage, &p))
		p.prev = false;
	if (!err)
		err = tlfs_line_state_read(TLFS_BR(inode), &op, lineage, &st);
	if (err)
		goto out;
	first_rec = le64_to_cpu(st.next_rec);
	if (!err && p.text)
		err = tlfs_op_store_plan(&op, lineage, v, &p, &st);
	if (!err && p.text)
		err = tlfs_op_set_lines_flag(&op, lineage, v, first_rec);
	st.converted = cpu_to_le64(v);
	if (!err)
		err = tlfs_line_state_put(&op, lineage, &st);
	if (!err && p.text)
		err = tlfs_op_drop_old_history(&op, lineage, min(v, READ_ONCE(TLFS_I(inode)->versions) - 1));
	if (!err && p.text)
		err = tlfs_op_resolve_touched(&op, inode, lineage, v);
	if (!err && p.text)
		tlfs_log_needs_commit(op.br, inode);
out:
	err = tlfs_op_end(&op, err == -ENOENT ? 0 : err);
	tlfs_free_plan(&p);
	if (!err)
		tlfs_history_check(fs);
	return err;
}

static bool converting(struct tlfs_fs *fs)
{
	return !READ_ONCE(fs->shutdown) && !READ_ONCE(fs->stopping);
}

int tlfs_lines_convert_as(struct inode *inode, u64 from)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	u64 lineage = READ_ONCE(TLFS_I(inode)->lineage), v, latest = READ_ONCE(TLFS_I(inode)->versions);
	struct tlfs_line_state st;
	int err;

	if (!lineage || tlfs_no_history(inode) || IS_ENCRYPTED(inode))
		return 0;
	err = tlfs_line_state_read(TLFS_BR(inode), NULL, lineage, &st);
	for (v = le64_to_cpu(st.converted) + 1; !err && v <= latest && converting(fs); v++)
		err = convert_one(inode, v, v == latest ? from : 0);
	return err;
}

int tlfs_lines_convert(struct inode *inode)
{
	return tlfs_lines_convert_as(inode, 0);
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

	err = tlfs_op_lookup_item(op, &(struct tlfs_key){ lineage, TLFS_VERSION_KEY, version }, &item, sizeof(item));
	if (err || !(le64_to_cpu(item.flags) & TLFS_VERSION_LINES))
		return err == -ENOENT ? 0 : err;
	WRITE_ONCE(op->br->line_trims, op->br->line_trims + 1);
	err = tlfs_load_order(op->br, op, lineage, version, &old);
	if (err)
		return err;
	keep_next = !tlfs_op_lookup_item(op, &(struct tlfs_key){ lineage, TLFS_VERSION_KEY, version + 1 }, &next,
					sizeof(next)) && (le64_to_cpu(next.flags) & TLFS_VERSION_LINES);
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
