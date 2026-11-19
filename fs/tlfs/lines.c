// SPDX-License-Identifier: GPL-2.0
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/unaligned.h>
#include <linux/uaccess.h>
#include <linux/xxhash.h>

#include <tlfs/ioctl.h>

#include "tlfs.h"

#define READ_LIMIT (1U << 20)
#define PART_ROOM (TLFS_MAX_ITEM & ~7UL)
#define MAX_PARTS 256
#define MAX_LINES 30000
#define DIFF_LIMIT 256
#define LINE_ROOM (TLFS_LINE_MAX * TLFS_LINE_PARTS)

struct text {
	char *buf;
	u64 len;
	u32 n;
	u32 *start;
	u32 *size;
	u64 *hash;
	u8 flags;
};

struct order {
	u32 n;
	u32 cap;
	u64 *rec;
	u32 *line_id;
	u64 *hash;
	u8 flags;
};

struct hunk {
	u32 old_pos;
	u32 del;
	u32 new_pos;
	u32 ins;
};

static int lnext(struct tlfs_fs *fs, struct tlfs_op *op, const struct tlfs_key *after, struct tlfs_key *key,
		 void *out, u16 room, u16 *size)
{
	return op ? tlfs_op_next(op, after, key, out, room, size) : tlfs_main_next(fs, after, key, out, room, size);
}

static int llookup(struct tlfs_fs *fs, struct tlfs_op *op, const struct tlfs_key *key, void *out, u16 room, u16 *size)
{
	return op ? tlfs_op_lookup(op, key, out, room, size) : tlfs_main_lookup(fs, key, out, room, size);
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
		op->fs->line_bytes += size;
	else
		op->fs->line_bytes -= min_t(u64, size, op->fs->line_bytes);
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

static void free_text(struct text *t)
{
	kvfree(t->buf);
	kvfree(t->start);
	kvfree(t->size);
	kvfree(t->hash);
}

static int split(struct text *t)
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

static void free_order(struct order *o)
{
	kvfree(o->rec);
	kvfree(o->line_id);
	kvfree(o->hash);
	memset(o, 0, sizeof(*o));
}

static int grow_order(struct order *o, u32 want)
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

static int apply_part(struct order *o, const u8 *data, u16 size)
{
	const struct tlfs_linever *h = (const struct tlfs_linever *)data;
	const u8 *p = data + sizeof(*h), *end = data + size;
	u32 i, count = le16_to_cpu(h->count);
	int err;

	for (i = 0; i < count; i++) {
		const struct tlfs_line_hunk *k = (const struct tlfs_line_hunk *)p;
		u32 pos, del, ins;

		if (h->kind == TLFS_LINEVER_CHECKPOINT) {
			if (p + 8 > end)
				return -EUCLEAN;
			err = grow_order(o, o->n + 1 > o->cap ? max(o->cap * 2, 64U) : o->cap);
			if (err)
				return err;
			o->rec[o->n++] = get_unaligned_le64(p);
			p += 8;
			continue;
		}
		if (p + sizeof(*k) > end)
			return -EUCLEAN;
		pos = le32_to_cpu(k->pos);
		del = le32_to_cpu(k->del);
		ins = le32_to_cpu(k->ins);
		p += sizeof(*k);
		if (pos > o->n || del > o->n - pos || p + (u64)ins * 8 > end)
			return -EUCLEAN;
		err = grow_order(o, o->n - del + ins > o->cap ? max(o->cap * 2, o->n - del + ins) : o->cap);
		if (err)
			return err;
		memmove(o->rec + pos + ins, o->rec + pos + del, (o->n - pos - del) * sizeof(u64));
		for (; ins; ins--, pos++, p += 8)
			o->rec[pos] = get_unaligned_le64(p);
		o->n = o->n - del + le32_to_cpu(k->ins);
	}
	return 0;
}

static int read_parts(struct tlfs_fs *fs, struct tlfs_op *op, u64 lineage, u64 version, u8 *buf,
		      int (*each)(void *ctx, const u8 *data, u16 size), void *ctx)
{
	struct tlfs_key after = { lineage, TLFS_LINEVER_KEY, (version << 8) - 1 }, key;
	u16 size;
	int err, parts = 0;

	for (;;) {
		err = lnext(fs, op, &after, &key, buf, PART_ROOM, &size);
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
	struct order *o = ctx;

	o->flags = ((const struct tlfs_linever *)data)->flags;
	return apply_part(o, data, size);
}

static int head_part(void *ctx, const u8 *data, u16 size)
{
	*(u8 *)ctx = ((const struct tlfs_linever *)data)->kind;
	return 1;
}

static int version_kind(struct tlfs_fs *fs, struct tlfs_op *op, u64 lineage, u64 version, u8 *buf, u8 *kind)
{
	int err = read_parts(fs, op, lineage, version, buf, head_part, kind);

	return err == 1 ? 0 : err ? err : -EUCLEAN;
}

static int load_order(struct tlfs_fs *fs, struct tlfs_op *op, u64 lineage, u64 version, struct order *o)
{
	u8 *buf = kmalloc(PART_ROOM, GFP_KERNEL);
	u64 from = version;
	u8 kind = 0;
	int err;

	if (!buf)
		return -ENOMEM;
	memset(o, 0, sizeof(*o));
	for (;;) {
		err = version_kind(fs, op, lineage, from, buf, &kind);
		if (err || kind == TLFS_LINEVER_CHECKPOINT)
			break;
		if (from == 1) {
			err = -EUCLEAN;
			break;
		}
		from--;
	}
	for (; !err && from <= version; from++)
		err = read_parts(fs, op, lineage, from, buf, order_part, o);
	kfree(buf);
	if (err)
		free_order(o);
	return err;
}

static int read_line(struct tlfs_fs *fs, struct tlfs_op *op, u64 lineage, u64 rec, char *out, u32 *len,
		     u32 *line_id)
{
	u8 buf[sizeof(struct tlfs_line_rec) + TLFS_LINE_MAX];
	const struct tlfs_line_rec *r = (const struct tlfs_line_rec *)buf;
	u32 part;

	*len = 0;
	for (part = 0; part < TLFS_LINE_PARTS; part++) {
		struct tlfs_key key = { lineage, TLFS_LINE_KEY, rec + part };
		u16 size;
		int err = llookup(fs, op, &key, buf, sizeof(buf), &size);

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

static int fill_lines(struct tlfs_fs *fs, u64 lineage, struct order *o)
{
	char *line = kvmalloc(LINE_ROOM, GFP_KERNEL);
	u32 i, len;
	int err = 0;

	o->line_id = kvmalloc_array(o->n + 1, sizeof(u32), GFP_KERNEL);
	o->hash = kvmalloc_array(o->n + 1, sizeof(u64), GFP_KERNEL);
	if (!line || !o->line_id || !o->hash)
		err = -ENOMEM;
	for (i = 0; !err && i < o->n; i++) {
		err = read_line(fs, NULL, lineage, o->rec[i], line, &len, &o->line_id[i]);
		if (!err)
			o->hash[i] = xxh64(line, len, 0);
	}
	kvfree(line);
	return err;
}

long tlfs_read_lines(struct tlfs_fs *fs, u64 lineage, u64 version, u64 size, const struct tlfs_read_version_arg *arg)
{
	u64 end = arg->offset + min3(arg->len, size - arg->offset, (u64)READ_LIMIT), pos = 0;
	struct order o;
	char *buf;
	u32 i, len, id;
	int err = load_order(fs, NULL, lineage, version, &o);

	if (err)
		return err;
	buf = kvmalloc(size + LINE_ROOM + 2, GFP_KERNEL);
	if (!buf) {
		free_order(&o);
		return -ENOMEM;
	}
	for (i = 0; !err && i < o.n; i++) {
		err = read_line(fs, NULL, lineage, o.rec[i], buf + pos, &len, &id);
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
	if (!err && copy_to_user(u64_to_user_ptr(arg->buf), buf + arg->offset, end - arg->offset))
		err = -EFAULT;
	kvfree(buf);
	free_order(&o);
	return err ? err : (long)(end - arg->offset);
}

static int add_hunk(struct hunk **list, u32 *n, u32 *cap, struct hunk h)
{
	if (!h.del && !h.ins)
		return 0;
	if (*n == *cap) {
		struct hunk *more = kvmalloc_array(*cap ? *cap * 2 : 16, sizeof(*more), GFP_KERNEL);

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

static int myers(const u64 *a, int n, const u64 *b, int m, u32 base, struct hunk **list, u32 *count, u32 *cap)
{
	int max = min(n + m, DIFF_LIMIT), width = 2 * max + 3, off = max + 1, d, k, x = 0, y, found = -1;
	int *v = kvcalloc((size_t)(max + 1) * width, sizeof(int), GFP_KERNEL);
	struct step *steps = kmalloc_array(DIFF_LIMIT, sizeof(*steps), GFP_KERNEL);
	struct hunk cur = { 0 };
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
		return add_hunk(list, count, cap, (struct hunk){ base, n, base, m });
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

		if ((cur.del || cur.ins) && (s->x != cur.old_pos - base + cur.del || s->y != cur.new_pos - base + cur.ins)) {
			err = add_hunk(list, count, cap, cur);
			cur = (struct hunk){ 0 };
		}
		if (!cur.del && !cur.ins) {
			cur.old_pos = base + s->x;
			cur.new_pos = base + s->y;
		}
		if (s->ins)
			cur.ins++;
		else
			cur.del++;
	}
	kfree(steps);
	return err ? err : add_hunk(list, count, cap, cur);
}

static int diff(const struct order *o, const struct text *t, struct hunk **list, u32 *count)
{
	u32 p = 0, s = 0, cap = 0;

	*list = NULL;
	*count = 0;
	while (p < o->n && p < t->n && o->hash[p] == t->hash[p])
		p++;
	while (s < o->n - p && s < t->n - p && o->hash[o->n - 1 - s] == t->hash[t->n - 1 - s])
		s++;
	if (p + s == o->n && p + s == t->n)
		return 0;
	return myers(o->hash + p, o->n - p - s, t->hash + p, t->n - p - s, p, list, count, &cap);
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

static int read_state(struct tlfs_fs *fs, struct tlfs_op *op, u64 lineage, struct tlfs_line_state *st)
{
	struct tlfs_key key = { lineage, TLFS_LINESTATE_KEY, 0 };
	u16 size;
	int err = llookup(fs, op, &key, st, sizeof(*st), &size);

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
		op->fs->history_blocks -= min(blocks, op->fs->history_blocks);
		item.history = 0;
		if (!err)
			err = tlfs_op_put(op, &key, &item, sizeof(item), true);
		if (err)
			return err;
	}
}

struct plan {
	struct text t;
	struct order o;
	struct hunk *hunks;
	u32 nhunks;
	bool text;
	bool prev;
};

static void free_plan(struct plan *p)
{
	free_text(&p->t);
	free_order(&p->o);
	kvfree(p->hunks);
}

static int make_plan(struct inode *inode, u64 lineage, u64 v, u64 size, struct plan *p)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	struct tlfs_version_item prev;
	int err;

	memset(p, 0, sizeof(*p));
	if (size > TLFS_LINES_FILE_MAX)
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
	if (v < 2 || tlfs_lookup_version(fs, lineage, v - 1, &prev) ||
	    !(le64_to_cpu(prev.flags) & TLFS_VERSION_LINES))
		return 0;
	err = load_order(fs, NULL, lineage, v - 1, &p->o);
	if (!err)
		err = fill_lines(fs, lineage, &p->o);
	if (!err)
		err = diff(&p->o, &p->t, &p->hunks, &p->nhunks);
	p->prev = !err;
	return err;
}

static int store_plan(struct tlfs_op *op, u64 lineage, u64 v, struct plan *p, struct tlfs_line_state *st)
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
		struct hunk cur = h < p->nhunks && p->prev ? p->hunks[h] :
				  (struct hunk){ p->prev ? p->o.n : 0, 0, p->prev ? p->t.n : 0, p->prev ? 0 : p->t.n };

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

static int convert_one(struct inode *inode, u64 v)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	u64 lineage = READ_ONCE(TLFS_I(inode)->lineage);
	struct tlfs_version_item item, prev;
	struct tlfs_line_state st;
	struct tlfs_op op;
	struct plan p;
	u64 first_rec;
	int err = tlfs_lookup_version(fs, lineage, v, &item);

	if (err)
		return err == -ENOENT ? 0 : err;
	if (le64_to_cpu(item.flags) & TLFS_VERSION_LINES)
		return 0;
	err = make_plan(inode, lineage, v, le64_to_cpu(item.size), &p);
	if (!err)
		err = tlfs_op_begin(fs, &op);
	if (err) {
		free_plan(&p);
		return err;
	}
	if (READ_ONCE(TLFS_I(inode)->lineage) != lineage || !owns(&op, lineage, inode->i_ino))
		goto out;
	err = tlfs_op_lookup(&op, &(struct tlfs_key){ lineage, TLFS_VERSION_KEY, v }, &item, sizeof(item),
			     &(u16){ 0 });
	if (!err && (le64_to_cpu(item.flags) & TLFS_VERSION_LINES))
		goto out;
	if (!err && p.prev && (tlfs_op_lookup(&op, &(struct tlfs_key){ lineage, TLFS_VERSION_KEY, v - 1 }, &prev,
					      sizeof(prev), &(u16){ 0 }) ||
			       !(le64_to_cpu(prev.flags) & TLFS_VERSION_LINES)))
		goto out;
	if (!err)
		err = read_state(fs, &op, lineage, &st);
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
	if (!err && p.text && xa_is_err(xa_store(&fs->name_changed, inode->i_ino, xa_mk_value(1), GFP_NOFS)))
		fs->names_lost = true;
out:
	err = tlfs_op_end(&op, err == -ENOENT ? 0 : err);
	free_plan(&p);
	if (!err)
		tlfs_history_check(fs);
	return err;
}

static int convert_inode(struct inode *inode)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	u64 lineage = READ_ONCE(TLFS_I(inode)->lineage), v, latest = READ_ONCE(TLFS_I(inode)->versions);
	struct tlfs_line_state st;
	int err;

	if (!lineage || (TLFS_I(inode)->flags & FS_NOCOW_FL))
		return 0;
	err = read_state(fs, NULL, lineage, &st);
	for (v = le64_to_cpu(st.converted) + 1; !err && v <= latest && !READ_ONCE(fs->shutdown); v++)
		err = convert_one(inode, v);
	return err;
}

void tlfs_lines_queue(struct inode *inode)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);

	if (!S_ISREG(inode->i_mode) || i_size_read(inode) > TLFS_LINES_FILE_MAX || READ_ONCE(fs->stopping) ||
	    (TLFS_I(inode)->flags & FS_NOCOW_FL))
		return;
	if (!xa_is_err(xa_store(&fs->lines_pending, inode->i_ino, xa_mk_value(1), GFP_NOFS)))
		queue_work(system_unbound_wq, &fs->lines_work);
}

void tlfs_lines_work(struct work_struct *work)
{
	struct tlfs_fs *fs = container_of(work, struct tlfs_fs, lines_work);
	unsigned long ino;
	void *entry;
	int err;

	if (!sb_start_write_trylock(fs->sb))
		return;
	xa_for_each(&fs->lines_pending, ino, entry) {
		struct inode *inode;

		xa_erase(&fs->lines_pending, ino);
		if (READ_ONCE(fs->stopping))
			break;
		inode = ilookup(fs->sb, ino);
		if (!inode)
			continue;
		err = convert_inode(inode);
		if (err && err != -EIO && err != -ENOSPC && err != -EROFS && !READ_ONCE(fs->shutdown) &&
		    !READ_ONCE(fs->error))
			tlfs_err(fs->sb, "inode %lu: line conversion failed (%d)", ino, err);
		iput(inode);
	}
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
	struct tlfs_fs *fs = op->fs;
	struct tlfs_version_item item, next;
	struct order old = { 0 }, cur = { 0 };
	bool keep_next;
	u32 i, j = 0;
	int err;

	err = tlfs_op_lookup(op, &(struct tlfs_key){ lineage, TLFS_VERSION_KEY, version }, &item, sizeof(item),
			     &(u16){ 0 });
	if (err || !(le64_to_cpu(item.flags) & TLFS_VERSION_LINES))
		return err == -ENOENT ? 0 : err;
	err = load_order(fs, op, lineage, version, &old);
	if (err)
		return err;
	keep_next = !tlfs_op_lookup(op, &(struct tlfs_key){ lineage, TLFS_VERSION_KEY, version + 1 }, &next,
				   sizeof(next), &(u16){ 0 }) && (le64_to_cpu(next.flags) & TLFS_VERSION_LINES);
	if (keep_next) {
		struct writer w = { op, lineage, version + 1, TLFS_LINEVER_CHECKPOINT };

		err = load_order(fs, op, lineage, version + 1, &cur);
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
	free_order(&old);
	free_order(&cur);
	return err;
}

struct intro {
	u64 first_rec;
	u64 version;
};

static int load_intro(struct tlfs_fs *fs, u64 lineage, struct intro **out, u32 *n)
{
	struct tlfs_key after = { lineage, TLFS_VERSION_KEY - 1, ~0ULL }, key;
	struct tlfs_version_item item;
	u32 cap = 0;
	u16 size;
	int err;

	*out = NULL;
	*n = 0;
	for (;;) {
		err = tlfs_main_next(fs, &after, &key, &item, sizeof(item), &size);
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

long tlfs_lines_ioctl(struct file *file, struct tlfs_lines_arg __user *uarg)
{
	struct inode *inode = file_inode(file);
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	u64 lineage = READ_ONCE(TLFS_I(inode)->lineage);
	struct tlfs_version_item item;
	struct tlfs_lines_arg arg;
	struct tlfs_line_info info;
	struct intro *intro = NULL;
	struct order o = { 0 };
	u32 i, nintro = 0, used = 0, len, id;
	char *line = NULL;
	int err;

	if (!(file->f_mode & FMODE_READ))
		return -EBADF;
	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	if (!arg.version || arg.version > READ_ONCE(TLFS_I(inode)->versions))
		return -ENOENT;
	err = tlfs_lookup_version(fs, lineage, arg.version, &item);
	if (!err && !(le64_to_cpu(item.flags) & TLFS_VERSION_LINES))
		err = -ENODATA;
	if (!err)
		err = load_order(fs, NULL, lineage, arg.version, &o);
	if (!err)
		err = load_intro(fs, lineage, &intro, &nintro);
	line = err ? NULL : kvmalloc(LINE_ROOM, GFP_KERNEL);
	if (!err && !line)
		err = -ENOMEM;
	arg.filled = 0;
	for (i = arg.start; !err && i < o.n && arg.filled < arg.count; i++) {
		err = read_line(fs, NULL, lineage, o.rec[i], line, &len, &id);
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
	free_order(&o);
	return err;
}
