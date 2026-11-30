// SPDX-License-Identifier: GPL-2.0
#include <linux/file.h>
#include <linux/namei.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/uaccess.h>
#include <linux/unaligned.h>

#include <tlfs/ioctl.h>

#include "tlfs.h"
#include "lines.h"

#define CHANGED_DATA 1UL
#define CHANGED_NAMES 2UL

enum { ACT_CREATE, ACT_ADD, ACT_TAKE, ACT_DROP, ACT_TEXT };

struct view {
	struct tlfs_fs *fs;
	struct tlfs_root root;
	struct tlfs_branch *live;
};

struct name_ent {
	u64 ino;
	u16 len;
	char name[TLFS_NAME_LEN];
};

struct names {
	struct name_ent *e;
	u32 n;
	u32 cap;
};

struct action {
	u8 kind;
	bool gone;
	u64 dir;
	u64 ino;
	u64 from;
	u64 base;
	u16 len;
	char name[TLFS_NAME_LEN];
};

struct plan {
	struct view base;
	struct view src;
	struct view dst;
	struct xarray cs;
	struct xarray ct;
	struct xarray created;
	struct action *acts;
	u32 nacts;
	u32 cap;
	struct tlfs_branch *child;
	struct tlfs_root merged;
	struct tlfs_merge_conflict *conflicts;
	u32 nconflicts;
	u32 max_conflicts;
	u32 total_conflicts;
	u32 texts;
};

static int view_lookup(const struct view *v, const struct tlfs_key *key, void *out, u16 room, u16 *size)
{
	if (v->live)
		return tlfs_br_lookup(v->live, key, out, room, size);
	return tlfs_tree_lookup(&tlfs_bh_ops, v->fs, v->root.bnr, v->root.level, key, out, room, size);
}

static int view_next(const struct view *v, const struct tlfs_key *after, struct tlfs_key *key, void *out, u16 room,
		     u16 *size)
{
	if (v->live)
		return tlfs_br_next(v->live, after, key, out, room, size);
	return tlfs_tree_next(&tlfs_bh_ops, v->fs, v->root.bnr, v->root.level, after, key, out, room, size);
}

static int view_inode(const struct view *v, u64 ino, struct tlfs_inode_item *it)
{
	struct tlfs_key key = { ino, TLFS_INODE_KEY, 0 };
	u16 size;
	int err = view_lookup(v, &key, it, sizeof(*it), &size);

	return !err && size != sizeof(*it) ? -EUCLEAN : err;
}

static bool view_has(const struct view *v, u64 ino, struct tlfs_inode_item *it)
{
	return !view_inode(v, ino, it) && le32_to_cpu(it->nlink);
}

static int add_name(struct names *l, const char *name, u16 len, u64 ino)
{
	if (l->n == l->cap) {
		struct name_ent *more = kvmalloc_array(l->cap ? l->cap * 2 : 32, sizeof(*more), GFP_KERNEL);

		if (!more)
			return -ENOMEM;
		if (l->n)
			memcpy(more, l->e, l->n * sizeof(*more));
		kvfree(l->e);
		l->e = more;
		l->cap = l->cap ? l->cap * 2 : 32;
	}
	l->e[l->n].ino = ino;
	l->e[l->n].len = len;
	memcpy(l->e[l->n].name, name, len);
	l->n++;
	return 0;
}

static int view_names(const struct view *v, u64 dir, struct names *l)
{
	struct tlfs_key after = { dir, TLFS_DIRINDEX_KEY, 0 }, key;
	u16 room = tlfs_dirent_size(TLFS_NAME_LEN), size;
	u8 *buf = kmalloc(room, GFP_KERNEL);
	int err = buf ? 0 : -ENOMEM;

	l->n = 0;
	while (!err) {
		const struct tlfs_dirent *de;
		const char *name;
		u16 pos = 0;

		err = view_next(v, &after, &key, buf, room, &size);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) &&
				       (key.objectid != dir || key.type != TLFS_DIRINDEX_KEY))) {
			err = 0;
			break;
		}
		if (!err && tlfs_dirent_next(buf, size, &pos, &de, &name) != 1)
			err = -EUCLEAN;
		if (!err)
			err = add_name(l, name, le16_to_cpu(de->name_len), le64_to_cpu(de->ino));
		after = key;
	}
	kfree(buf);
	return err;
}

static u64 find_name(const struct names *l, const char *name, u16 len)
{
	u32 i;

	for (i = 0; i < l->n; i++)
		if (l->e[i].len == len && !memcmp(l->e[i].name, name, len))
			return l->e[i].ino;
	return 0;
}

static bool same_content(const struct tlfs_inode_item *x, const struct tlfs_inode_item *y)
{
	return x->size == y->size && x->mode == y->mode && x->uid == y->uid && x->gid == y->gid && x->rdev == y->rdev &&
	       (le64_to_cpu(x->flags) & TLFS_FL_MASK) == (le64_to_cpu(y->flags) & TLFS_FL_MASK) &&
	       x->mtime.sec == y->mtime.sec && x->mtime.nsec == y->mtime.nsec;
}

static bool same_extent(const struct tlfs_zextent *x, const struct tlfs_zextent *y, u16 size)
{
	return x->ext.bytenr == y->ext.bytenr && x->ext.blocks == y->ext.blocks &&
	       ((le64_to_cpu(x->ext.flags) ^ le64_to_cpu(y->ext.flags)) & TLFS_EXTENT_FLAG_MASK) == 0 &&
	       (size == sizeof(x->ext) || !memcmp(&x->disk_blocks, &y->disk_blocks, size - sizeof(x->ext)));
}

static int note_change(void *arg, const struct tlfs_key *key, const void *a, u16 asize, const void *b, u16 bsize)
{
	struct xarray *x = arg;
	unsigned long bits;

	if (key->objectid < TLFS_ROOT_INO)
		return 0;
	switch (key->type) {
	case TLFS_INODE_KEY:
		if (a && b && asize == sizeof(struct tlfs_inode_item) && bsize == asize && same_content(a, b))
			return 0;
		bits = CHANGED_DATA;
		break;
	case TLFS_EXTENT_KEY:
		if (a && b && bsize == asize && !tlfs_extent_problem(key, a, asize) && same_extent(a, b, asize))
			return 0;
		fallthrough;
	case TLFS_INLINE_KEY:
	case TLFS_XATTR_KEY:
	case TLFS_ACL_KEY:
		bits = CHANGED_DATA;
		break;
	case TLFS_DIRENT_KEY:
	case TLFS_DIRINDEX_KEY:
		bits = CHANGED_NAMES;
		break;
	default:
		return 0;
	}
	bits |= xa_to_value(xa_load(x, key->objectid) ?: xa_mk_value(0));
	return xa_err(xa_store(x, key->objectid, xa_mk_value(bits), GFP_KERNEL));
}

static int changes(const struct view *base, const struct view *v, struct xarray *x)
{
	return tlfs_tree_diff(&tlfs_bh_ops, base->fs, base->root.bnr, base->root.level, v->root.bnr, v->root.level,
			      note_change, x);
}

static int add_action(struct plan *p, u8 kind, u64 dir, u64 ino, const char *name, u16 len)
{
	struct action *a;

	if (p->nacts == p->cap) {
		struct action *more = kvmalloc_array(p->cap ? p->cap * 2 : 64, sizeof(*more), GFP_KERNEL);

		if (!more)
			return -ENOMEM;
		if (p->nacts)
			memcpy(more, p->acts, p->nacts * sizeof(*more));
		kvfree(p->acts);
		p->acts = more;
		p->cap = p->cap ? p->cap * 2 : 64;
	}
	a = &p->acts[p->nacts++];
	*a = (struct action){ .kind = kind, .dir = dir, .ino = ino, .from = ino, .base = ino, .len = len };
	if (len)
		memcpy(a->name, name, len);
	return 0;
}

static void conflict(struct plan *p, u64 ino, u32 kind)
{
	if (p->nconflicts < p->max_conflicts)
		p->conflicts[p->nconflicts++] = (struct tlfs_merge_conflict){ ino, kind };
	p->total_conflicts++;
}

static bool changed_in_target(struct plan *p, u64 ino)
{
	return xa_load(&p->ct, ino);
}

static int plan_create(struct plan *p, u64 ino, u64 dir)
{
	struct tlfs_inode_item it;

	if (view_has(&p->dst, ino, &it) || xa_load(&p->created, ino))
		return 0;
	if (!view_inode(&p->dst, ino, &it))
		return -EEXIST;
	return xa_err(xa_store(&p->created, ino, xa_mk_value(1), GFP_KERNEL)) ?:
	       add_action(p, ACT_CREATE, dir, ino, NULL, 0);
}

static int add_drop(struct plan *p, u64 dir, u64 ino, const char *name, u16 len, bool gone)
{
	int err = add_action(p, ACT_DROP, dir, ino, name, len);

	if (!err)
		p->acts[p->nacts - 1].gone = gone;
	return err;
}

static int plan_drop(struct plan *p, u64 dir, const char *name, u16 len, u64 ino, bool *ok)
{
	struct tlfs_inode_item it;
	struct names l = { 0 };
	bool gone = !view_has(&p->src, ino, &it);
	int err = 0;
	u32 i;

	*ok = !gone || !changed_in_target(p, ino);
	if (!*ok || !gone || view_inode(&p->dst, ino, &it) || !S_ISDIR(le32_to_cpu(it.mode)))
		return *ok ? add_drop(p, dir, ino, name, len, gone) : 0;
	err = view_names(&p->dst, ino, &l);
	for (i = 0; !err && *ok && i < l.n; i++)
		err = plan_drop(p, ino, l.e[i].name, l.e[i].len, l.e[i].ino, ok);
	if (!err && *ok)
		err = add_drop(p, dir, ino, name, len, true);
	kvfree(l.e);
	return err;
}

static u64 target_of(struct plan *p, u64 b, const struct tlfs_inode_item *bi)
{
	struct tlfs_key key = { le64_to_cpu(bi->lineage), TLFS_LINEAGE_KEY, 0 };
	struct tlfs_lineage_item li;
	struct tlfs_inode_item it;
	u16 size;

	if (view_has(&p->dst, b, &it))
		return b;
	if (!key.objectid || view_lookup(&p->dst, &key, &li, sizeof(li), &size) ||
	    !view_has(&p->dst, le64_to_cpu(li.owner), &it) || it.lineage != bi->lineage)
		return 0;
	return le64_to_cpu(li.owner);
}

static int plan_content(struct plan *p, u64 from, u64 b, const struct tlfs_inode_item *bi)
{
	u64 t = target_of(p, b, bi);
	bool changed = t != b || (xa_to_value(xa_load(&p->ct, t) ?: xa_mk_value(0)) & CHANGED_DATA);
	int err;

	if (!t) {
		conflict(p, from, TLFS_MERGE_CONFLICT_DELETE);
		return 0;
	}
	if ((le64_to_cpu(bi->state) & TLFS_INODE_ENCRYPTED) && (changed || t != from)) {
		conflict(p, from, TLFS_MERGE_CONFLICT_CONTENT);
		return 0;
	}
	err = add_action(p, changed ? ACT_TEXT : ACT_TAKE, 0, t, NULL, 0);
	if (!err) {
		p->acts[p->nacts - 1].from = from;
		p->acts[p->nacts - 1].base = b;
	}
	return err;
}

static bool same_file(struct plan *p, u64 b, u64 s, struct tlfs_inode_item *bi)
{
	struct tlfs_inode_item si;

	return b && s && view_has(&p->base, b, bi) && view_has(&p->src, s, &si) && bi->lineage &&
	       bi->lineage == si.lineage && S_ISREG(le32_to_cpu(si.mode));
}

static int plan_name(struct plan *p, u64 dir, const char *name, u16 len, u64 b, u64 s, u64 t)
{
	struct tlfs_inode_item bi;

	u32 start = p->nacts;
	bool ok = true;
	int err = 0;

	if (s == b || t == s)
		return 0;
	if (same_file(p, b, s, &bi))
		return plan_content(p, s, b, &bi);
	if (t != b) {
		conflict(p, dir, TLFS_MERGE_CONFLICT_NAME);
		return 0;
	}
	if (b) {
		err = plan_drop(p, dir, name, len, b, &ok);
		if (!err && !ok) {
			p->nacts = start;
			conflict(p, b, TLFS_MERGE_CONFLICT_DELETE);
			return 0;
		}
	}
	if (!err && s)
		err = plan_create(p, s, dir);
	if (err == -EEXIST) {
		p->nacts = start;
		conflict(p, s, TLFS_MERGE_CONFLICT_DELETE);
		return 0;
	}
	if (!err && s)
		err = add_action(p, ACT_ADD, dir, s, name, len);
	return err;
}

static int plan_dir(struct plan *p, u64 dir)
{
	struct names bl = { 0 }, sl = { 0 }, tl = { 0 };
	struct tlfs_inode_item it;
	int err = 0;
	u32 i;

	if (view_has(&p->base, dir, &it))
		err = view_names(&p->base, dir, &bl);
	if (!err)
		err = view_names(&p->src, dir, &sl);
	if (!err && view_has(&p->dst, dir, &it))
		err = view_names(&p->dst, dir, &tl);
	else if (!err && bl.n)
		conflict(p, dir, TLFS_MERGE_CONFLICT_DELETE);
	for (i = 0; !err && i < sl.n; i++)
		err = plan_name(p, dir, sl.e[i].name, sl.e[i].len, find_name(&bl, sl.e[i].name, sl.e[i].len),
				sl.e[i].ino, find_name(&tl, sl.e[i].name, sl.e[i].len));
	for (i = 0; !err && i < bl.n; i++)
		if (!find_name(&sl, bl.e[i].name, bl.e[i].len))
			err = plan_name(p, dir, bl.e[i].name, bl.e[i].len, bl.e[i].ino, 0,
					find_name(&tl, bl.e[i].name, bl.e[i].len));
	kvfree(bl.e);
	kvfree(sl.e);
	kvfree(tl.e);
	return err;
}

static int plan_merge(struct plan *p)
{
	struct tlfs_inode_item si, bi;
	unsigned long ino;
	void *entry;
	int err;

	down_read(&p->src.live->tree.lock);
	p->src.root = tlfs_root_snapshot(&p->src.live->tree.root);
	err = changes(&p->base, &(struct view){ p->src.fs, p->src.root }, &p->cs);
	up_read(&p->src.live->tree.lock);
	if (!err) {
		down_read(&p->dst.live->tree.lock);
		p->dst.root = tlfs_root_snapshot(&p->dst.live->tree.root);
		err = changes(&p->base, &(struct view){ p->dst.fs, p->dst.root }, &p->ct);
		up_read(&p->dst.live->tree.lock);
	}
	xa_for_each(&p->cs, ino, entry) {
		unsigned long bits = xa_to_value(entry);
		bool in_s, in_b;

		if (err)
			break;
		in_s = view_has(&p->src, ino, &si);
		in_b = view_has(&p->base, ino, &bi);
		if (!in_s && !in_b)
			continue;
		if (in_s && S_ISDIR(le32_to_cpu(si.mode))) {
			if (bits & CHANGED_NAMES)
				err = plan_dir(p, ino);
			continue;
		}
		if (!in_s || !in_b || !(bits & CHANGED_DATA))
			continue;
		err = plan_content(p, ino, ino, &bi);
	}
	return err;
}

struct source {
	struct tlfs_inode_item item;
	u8 *xattrs;
	u32 xlen;
	u8 acl[TLFS_ACL_ITEM_MAX];
	u16 acl_len;
	u8 ctx[TLFS_CRYPT_CONTEXT_MAX];
	u16 ctx_len;
	struct tlfs_runs runs;
	struct tlfs_runs base;
	char *link;
};

static int read_extra(const struct view *v, u64 ino, u8 type, void *out, u16 room, u16 *len)
{
	struct tlfs_key key = { ino, type, 0 };
	int err = view_lookup(v, &key, out, room, len);

	if (err == -ENOENT)
		*len = 0;
	return err == -ENOENT ? 0 : err;
}

static int read_acl(const struct view *v, u64 ino, struct source *s)
{
	int err = read_extra(v, ino, TLFS_ACL_KEY, s->acl, sizeof(s->acl), &s->acl_len);

	return err ? err : read_extra(v, ino, TLFS_CRYPT_KEY, s->ctx, sizeof(s->ctx), &s->ctx_len);
}

static int view_get(const void *src, const struct tlfs_key *key, void *out, u16 room, u16 *size)
{
	return view_lookup(src, key, out, room, size);
}

static int read_runs(const struct view *v, u64 ino, u64 size, struct tlfs_runs *r)
{
	struct tlfs_key after = { ino, TLFS_EXTENT_KEY - 1, ~0ULL }, key;
	struct tlfs_ext *runs = NULL;
	struct tlfs_zextent ext;
	u32 cap = 0;
	u16 sz;
	int err;

	memset(r, 0, sizeof(*r));
	r->size = size;
	for (;;) {
		err = view_next(v, &after, &key, &ext, sizeof(ext), &sz);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) &&
				       (key.objectid != ino || key.type != TLFS_EXTENT_KEY))) {
			err = 0;
			break;
		}
		if (err)
			break;
		after = key;
		if (r->n == cap) {
			struct tlfs_ext *more = kvmalloc_array(cap ? cap * 2 : 16, sizeof(*more), GFP_KERNEL);

			if (!more) {
				err = -ENOMEM;
				break;
			}
			if (r->n)
				memcpy(more, runs, r->n * sizeof(*more));
			kvfree(runs);
			runs = more;
			cap = cap ? cap * 2 : 16;
		}
		err = tlfs_ext_decode(&key, &ext, sz, &runs[r->n]);
		if (err)
			break;
		runs[r->n++].flags &= TLFS_EXTENT_FLAG_MASK;
	}
	r->runs = runs;
	return err || r->n ? err : tlfs_runs_inline(view_get, v, ino, r);
}

static int read_link(const struct view *v, u64 ino, u64 len, char **out)
{
	char *target = kmalloc(len + 1, GFP_KERNEL);
	u64 done = 0, chunk;
	int err = target ? 0 : -ENOMEM;

	for (chunk = 0; !err && done < len; chunk++) {
		struct tlfs_key key = { ino, TLFS_INLINE_KEY, chunk };
		u16 size;

		err = view_lookup(v, &key, target + done, min_t(u64, len - done, TLFS_INLINE_CHUNK), &size);
		done += size;
	}
	if (err) {
		kfree(target);
		return err;
	}
	target[len] = 0;
	*out = target;
	return 0;
}

static int read_type(const struct view *v, u64 ino, u8 type, struct source *s, u32 *cap)
{
	struct tlfs_key after = { ino, type - 1, ~0ULL }, key;
	u8 buf[TLFS_MAX_ITEM];
	u16 size;
	int err;

	for (;;) {
		err = view_next(v, &after, &key, buf, sizeof(buf), &size);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) && (key.objectid != ino || key.type != type)))
			return 0;
		if (err)
			return err == -EOVERFLOW ? -EUCLEAN : err;
		after = key;
		if (s->xlen + 11 + size > *cap) {
			u8 *more = kvmalloc(*cap ? *cap * 2 : 4096, GFP_KERNEL);

			if (!more)
				return -ENOMEM;
			if (s->xlen)
				memcpy(more, s->xattrs, s->xlen);
			kvfree(s->xattrs);
			s->xattrs = more;
			*cap = *cap ? *cap * 2 : 4096;
		}
		s->xattrs[s->xlen] = type;
		put_unaligned_le64(key.offset, s->xattrs + s->xlen + 1);
		put_unaligned_le16(size, s->xattrs + s->xlen + 9);
		memcpy(s->xattrs + s->xlen + 11, buf, size);
		s->xlen += 11 + size;
	}
}

static int read_xattrs(const struct view *v, u64 ino, struct source *s)
{
	u32 cap = 0;
	int i, err = 0;

	for (i = 0; !err && i < TLFS_SIDE_TYPES; i++)
		err = read_type(v, ino, tlfs_side_item_types[i], s, &cap);
	return err;
}

static int load_source(struct plan *p, struct source *src)
{
	struct tlfs_branch *br = p->src.live;
	struct view raw;
	u32 i;
	int err = 0;

	down_read(&br->tree.lock);
	p->merged = tlfs_root_snapshot(&br->tree.root);
	raw = (struct view){ p->src.fs, p->merged };
	for (i = 0; !err && i < p->nacts; i++) {
		const struct action *a = &p->acts[i];
		struct source *s = &src[i];
		umode_t mode;

		if (a->kind != ACT_CREATE && a->kind != ACT_TAKE && a->kind != ACT_TEXT)
			continue;
		err = view_inode(&raw, a->from, &s->item);
		if (!err && a->kind != ACT_TEXT)
			err = read_xattrs(&raw, a->from, s);
		if (!err && a->kind != ACT_TEXT)
			err = read_acl(&raw, a->from, s);
		mode = le32_to_cpu(s->item.mode);
		if (!err && S_ISREG(mode))
			err = read_runs(&raw, a->from, le64_to_cpu(s->item.size), &s->runs);
		if (!err && a->kind == ACT_TEXT) {
			struct tlfs_inode_item bi;

			err = view_inode(&p->base, a->base, &bi);
			if (!err)
				err = read_runs(&p->base, a->base, le64_to_cpu(bi.size), &s->base);
		}
		else if (!err && S_ISLNK(mode) && a->kind == ACT_CREATE)
			err = read_link(&raw, a->from, le64_to_cpu(s->item.size), &s->link);
	}
	up_read(&br->tree.lock);
	return err == -ENOENT ? -EAGAIN : err;
}

static struct inode *created(struct plan *p, u64 ino)
{
	void *entry = xa_load(&p->created, ino);

	return xa_is_value(entry) ? NULL : entry;
}

static int keep_mtime(struct tlfs_op *op, struct inode *inode, const struct tlfs_inode_item *it)
{
	inode_set_mtime_to_ts(inode, (struct timespec64){ le64_to_cpu(it->mtime.sec), le32_to_cpu(it->mtime.nsec) });
	return tlfs_op_write_inode(op, inode, false);
}

static int take_attrs(struct inode *inode, const struct tlfs_inode_item *it)
{
	inode->i_mode = le32_to_cpu(it->mode);
	inode->i_flags &= ~S_NOSEC;
	i_uid_write(inode, le32_to_cpu(it->uid));
	i_gid_write(inode, le32_to_cpu(it->gid));
	TLFS_I(inode)->flags = (u32)le64_to_cpu(it->flags) & TLFS_FL_MASK;
	return 0;
}

static int keep_lineage(struct tlfs_op *op, struct inode *inode, u64 lineage)
{
	struct tlfs_key key = { lineage, TLFS_LINEAGE_KEY, 0 };
	struct tlfs_lineage_item li;
	u16 size;
	int err;

	if (!lineage || !S_ISREG(inode->i_mode))
		return 0;
	err = tlfs_op_lookup(op, &key, &li, sizeof(li), &size);
	if (err != -ENOENT)
		return err;
	TLFS_I(inode)->lineage = lineage;
	return tlfs_op_put_lineage(op, lineage, inode->i_ino, op->fs->next_seq);
}

static int run_action(struct tlfs_op *op, struct plan *p, const struct action *a, struct source *s,
		      struct inode *dir, struct inode *inode, u8 *buf)
{
	struct qstr q = QSTR_INIT(a->name, a->len);
	int err;

	switch (a->kind) {
	case ACT_CREATE:
		inode = tlfs_clone_inode(op->br, a->ino, &s->item, a->dir);
		if (IS_ERR(inode))
			return PTR_ERR(inode);
		err = xa_err(xa_store(&p->created, a->ino, inode, GFP_NOFS));
		if (!err)
			err = keep_lineage(op, inode, le64_to_cpu(s->item.lineage));
		if (!err)
			err = tlfs_op_write_inode(op, inode, true);
		if (!err)
			tlfs_br_add(op->br, &op->br->inode_count, 1);
		if (!err && s->ctx_len)
			err = tlfs_op_put(op, &(struct tlfs_key){ a->ino, TLFS_CRYPT_KEY, 0 }, s->ctx, s->ctx_len,
					  true);
		if (!err && s->link)
			err = tlfs_op_write_symlink(op, inode, s->link, inode->i_size);
		if (!err && s->link && !IS_ENCRYPTED(inode)) {
			inode->i_link = s->link;
			s->link = NULL;
		}
		if (!err && S_ISREG(inode->i_mode))
			err = tlfs_op_apply_runs(op, inode, &s->runs);
		if (!err)
			err = tlfs_op_replace_side_items(op, inode->i_ino, s->xattrs, s->xlen);
		if (!err)
			err = tlfs_op_take_acl(op, inode, s->acl, s->acl_len);
		return err ? err : keep_mtime(op, inode, &s->item);
	case ACT_ADD:
		return tlfs_op_merge_add(op, dir, &q, inode, buf, created(p, a->ino) != NULL);
	case ACT_TAKE:
		take_attrs(inode, &s->item);
		err = tlfs_op_apply_runs(op, inode, &s->runs);
		if (!err)
			err = tlfs_op_replace_side_items(op, inode->i_ino, s->xattrs, s->xlen);
		if (!err)
			err = tlfs_op_take_acl(op, inode, s->acl, s->acl_len);
		return err ? err : keep_mtime(op, inode, &s->item);
	default:
		return a->gone ? tlfs_op_drop_name(op, dir, &q, inode, buf) :
				 tlfs_op_merge_move_out(op, dir, &q, inode, buf);
	}
}

static int cmp_inode_ptr(const void *x, const void *y)
{
	u64 a = (*(struct inode *const *)x)->i_ino, b = (*(struct inode *const *)y)->i_ino;

	return a < b ? -1 : a > b;
}

struct held {
	struct inode **v;
	u32 n;
};

static struct inode *held_find(const struct held *h, u64 ino)
{
	u32 i;

	for (i = 0; i < h->n; i++)
		if (h->v[i]->i_ino == ino)
			return h->v[i];
	return NULL;
}

static int hold(struct plan *p, struct held *h, u64 ino, struct mnt_idmap *idmap)
{
	struct inode *inode;
	int err;

	if (!ino || created(p, ino) || xa_load(&p->created, ino) || held_find(h, ino))
		return 0;
	inode = tlfs_iget_br(p->dst.live, ino);
	if (IS_ERR(inode))
		return PTR_ERR(inode) == -ENOENT ? -EAGAIN : PTR_ERR(inode);
	h->v[h->n++] = inode;
	if (IS_VERITY(inode))
		return -EPERM;
	err = inode_permission(idmap, inode, S_ISDIR(inode->i_mode) ? MAY_WRITE | MAY_EXEC : MAY_WRITE);
	return err;
}

static void forget_names(struct plan *p, const struct held *h)
{
	u32 i;

	for (i = 0; i < p->nacts; i++) {
		const struct action *a = &p->acts[i];
		struct inode *dir = held_find(h, a->dir);
		struct dentry *alias, *d;

		if ((a->kind != ACT_ADD && a->kind != ACT_DROP) || !dir)
			continue;
		alias = d_find_any_alias(dir);
		if (!alias)
			continue;
		d = try_lookup_noperm(&QSTR_LEN(a->name, a->len), alias);
		if (!IS_ERR_OR_NULL(d)) {
			d_invalidate(d);
			dput(d);
		}
		dput(alias);
	}
}

static int advance_base(struct plan *p)
{
	struct tlfs_branch *child = p->child;
	struct tlfs_fs *fs = child->fs;
	struct tlfs_root old = child->base;
	int err = tlfs_ref_node(fs, p->merged.bnr, 1);

	if (!err && old.bnr)
		err = tlfs_tree_drop(&tlfs_tx_ops, fs, &old);
	if (err) {
		tlfs_abort(fs, err);
		return err;
	}
	child->base = (struct tlfs_root){ .bnr = p->merged.bnr, .level = p->merged.level, .owner = child->id };
	child->fresh = true;
	fs->changed = true;
	return 0;
}

static char *read_text(struct super_block *sb, const struct tlfs_runs *r)
{
	const struct tlfs_ext *runs = r->runs;
	u8 *block = NULL;
	char *text;
	int err = 0;
	u32 i;
	u64 b;

	if (r->size > TLFS_LINES_FILE_MAX)
		return ERR_PTR(-EFBIG);
	text = kvzalloc(r->size + 1, GFP_KERNEL);
	block = text ? kmalloc(TLFS_BLOCK_SIZE, GFP_KERNEL) : NULL;
	if (!block) {
		kvfree(text);
		return ERR_PTR(-ENOMEM);
	}
	if (r->inl)
		memcpy(text, r->inl, min_t(u64, r->inl_len, r->size));
	for (i = 0; !err && i < r->n; i++) {
		if (runs[i].flags & TLFS_EXTENT_UNWRITTEN)
			continue;
		for (b = runs[i].first; !err && b < runs[i].first + runs[i].count; b++) {
			u64 off = b * TLFS_BLOCK_SIZE;

			if (off >= r->size)
				break;
			err = tlfs_ext_read_block(TLFS_FS(sb), &runs[i], b, block);
			if (!err)
				memcpy(text + off, block, min_t(u64, TLFS_BLOCK_SIZE, r->size - off));
		}
	}
	kfree(block);
	if (err) {
		kvfree(text);
		return ERR_PTR(err);
	}
	if (memchr(text, 0, r->size)) {
		kvfree(text);
		return ERR_PTR(-EILSEQ);
	}
	return text;
}

static u64 version_with(struct inode *inode, const char *text, u64 size)
{
	struct tlfs_inode *ti = TLFS_I(inode);
	u64 v, last = READ_ONCE(ti->versions);

	for (v = last; v > 0 && v + 64 > last; v--) {
		struct tlfs_version_item item;
		char *have;
		bool same;

		if (tlfs_lookup_version(TLFS_BR(inode), ti->lineage, v, &item) || le64_to_cpu(item.size) != size ||
		    !(le64_to_cpu(item.flags) & TLFS_VERSION_LINES))
			continue;
		have = tlfs_assemble_lines(TLFS_BR(inode), ti->lineage, v, size);
		if (IS_ERR(have))
			continue;
		same = !memcmp(have, text, size);
		kvfree(have);
		if (same)
			return v;
	}
	return 0;
}

static void merge_text(struct plan *p, const struct action *a, struct source *s, struct inode *target)
{
	char *text = read_text(target->i_sb, &s->runs);
	char *base = IS_ERR(text) ? ERR_CAST(text) : read_text(target->i_sb, &s->base);
	u64 v = IS_ERR(base) ? 0 : version_with(target, base, s->base.size);
	u32 found = 0;
	int err = PTR_ERR_OR_ZERO(base);

	if (!err)
		err = v ? tlfs_merge_text(target, v, text, s->runs.size, &found) : -ENOENT;
	if (!IS_ERR(base))
		kvfree(base);
	if (err) {
		conflict(p, a->ino, TLFS_MERGE_CONFLICT_CONTENT);
	} else {
		p->texts++;
		while (found--)
			conflict(p, a->ino, TLFS_MERGE_CONFLICT_LINES);
	}
	if (!IS_ERR(text))
		kvfree(text);
}

static int apply_merge(struct plan *p, struct mnt_idmap *idmap)
{
	struct tlfs_branch *br = p->dst.live;
	struct tlfs_fs *fs = br->fs;
	struct held h = { kvcalloc(2 * p->nacts + 1, sizeof(struct inode *), GFP_KERNEL), 0 };
	struct source *src = kvcalloc(p->nacts + 1, sizeof(*src), GFP_KERNEL);
	u8 *buf = kmalloc(TLFS_MAX_ITEM, GFP_KERNEL);
	unsigned long ino;
	struct tlfs_op op;
	void *entry;
	u32 i;
	int err = h.v && src && buf ? 0 : -ENOMEM;

	for (i = 0; !err && i < p->nacts; i++) {
		const struct action *a = &p->acts[i];

		if (a->kind == ACT_TEXT)
			err = hold(p, &h, a->ino, idmap);
		else if (a->kind != ACT_CREATE)
			err = hold(p, &h, a->kind == ACT_TAKE ? 0 : a->dir, idmap) ?:
			      hold(p, &h, a->kind == ACT_ADD && xa_load(&p->created, a->ino) ? 0 : a->ino, idmap);
	}
	if (err)
		goto out;
	sort(h.v, h.n, sizeof(*h.v), cmp_inode_ptr, NULL);
	mutex_lock(&fs->edit_lock);
	for (i = 0; i < h.n; i++)
		down_write_nest_lock(&h.v[i]->i_rwsem, &fs->edit_lock);
	for (i = 0; !err && i < p->nacts; i++)
		if (p->acts[i].kind == ACT_TAKE || p->acts[i].kind == ACT_TEXT)
			err = filemap_write_and_wait(held_find(&h, p->acts[i].ino)->i_mapping);
	for (i = 0; i < h.n; i++)
		if (S_ISREG(h.v[i]->i_mode))
			down_write_nest_lock(&h.v[i]->i_mapping->invalidate_lock, &fs->edit_lock);
	WRITE_ONCE(fs->merging, current);
	if (!err)
		err = tlfs_tx_begin(fs);
	if (!err) {
		err = load_source(p, src);
		tlfs_op_enter(br, &op);
		op.changed = !err;
		for (i = 0; !err && i < p->nacts; i++) {
			const struct action *a = &p->acts[i];
			struct inode *dir = created(p, a->dir) ?: held_find(&h, a->dir);
			struct inode *inode = created(p, a->ino) ?: held_find(&h, a->ino);

			if (a->kind != ACT_TEXT)
				err = run_action(&op, p, a, &src[i], dir, inode, buf);
		}
		err = tlfs_op_leave(&op, err);
		if (!err && p->child)
			err = advance_base(p);
		tlfs_tx_end(fs);
	}
	for (i = 0; !err && i < p->nacts; i++)
		if (p->acts[i].kind == ACT_TEXT)
			merge_text(p, &p->acts[i], &src[i], held_find(&h, p->acts[i].ino));
	for (i = 0; i < h.n; i++)
		if (S_ISREG(h.v[i]->i_mode)) {
			truncate_inode_pages(h.v[i]->i_mapping, 0);
			up_write(&h.v[i]->i_mapping->invalidate_lock);
		}
	for (i = 0; i < h.n; i++)
		up_write(&h.v[i]->i_rwsem);
	mutex_unlock(&fs->edit_lock);
	WRITE_ONCE(fs->merging, NULL);
	wake_up_all(&fs->merge_wait);
	forget_names(p, &h);
out:
	xa_for_each(&p->created, ino, entry) {
		struct inode *inode = xa_is_value(entry) ? NULL : entry;

		if (!inode)
			continue;
		if (err)
			make_bad_inode(inode);
		unlock_new_inode(inode);
		iput(inode);
	}
	for (i = 0; i < h.n; i++)
		iput(h.v[i]);
	for (i = 0; src && i < p->nacts; i++) {
		tlfs_free_runs(&src[i].runs);
		tlfs_free_runs(&src[i].base);
		kvfree(src[i].xattrs);
		kfree(src[i].link);
	}
	kvfree(h.v);
	kvfree(src);
	kfree(buf);
	return err;
}

static int pick_base(struct plan *p)
{
	struct tlfs_branch *s = p->src.live, *t = p->dst.live;
	struct tlfs_root base;

	if (s->parent == t->id) {
		base = s->base;
		p->child = s;
	} else if (t->parent == s->id) {
		base = t->base;
		p->child = t;
	} else if (s->parent && s->parent == t->parent) {
		base = s->fork_seq <= t->fork_seq ? s->base : t->base;
	} else {
		return -EINVAL;
	}
	if (!base.bnr)
		return -EINVAL;
	p->base = (struct view){ s->fs, base };
	return 0;
}

static void count(const struct plan *p, struct tlfs_merge_arg *arg)
{
	u32 i;

	arg->created = arg->added = arg->removed = arg->updated = 0;
	for (i = 0; i < p->nacts; i++) {
		arg->created += p->acts[i].kind == ACT_CREATE;
		arg->added += p->acts[i].kind == ACT_ADD;
		arg->updated += p->acts[i].kind == ACT_TAKE;
		arg->removed += p->acts[i].kind == ACT_DROP;
	}
	arg->merged = p->texts;
	arg->nconflicts = p->total_conflicts;
}

static int sync_volume(struct super_block *sb)
{
	int err;

	down_read(&sb->s_umount);
	err = sync_filesystem(sb);
	up_read(&sb->s_umount);
	return err;
}

long tlfs_merge_ioctl(struct file *file, struct tlfs_merge_arg __user *uarg)
{
	struct inode *dir = file_inode(file);
	struct tlfs_fs *fs = TLFS_FS(dir->i_sb);
	bool check;
	struct tlfs_merge_arg arg;
	struct plan p = { 0 };
	struct inode *from;
	int err;

	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	CLASS(fd, f)(arg.src_fd);
	if (fd_empty(f))
		return -EBADF;
	from = file_inode(fd_file(f));
	if (from->i_sb != dir->i_sb)
		return -EXDEV;
	if (TLFS_BR(from) == TLFS_BR(dir))
		return -EINVAL;
	check = arg.flags & TLFS_MERGE_CHECK;
	p.max_conflicts = min_t(u32, arg.max_conflicts, 1024);
	p.conflicts = kvcalloc(p.max_conflicts + 1, sizeof(*p.conflicts), GFP_KERNEL);
	if (!p.conflicts)
		return -ENOMEM;
	err = check ? 0 : mnt_want_write_file(file);
	if (err)
		goto out;
	xa_init(&p.cs);
	xa_init(&p.ct);
	xa_init(&p.created);
	p.src = (struct view){ fs, { 0 }, TLFS_BR(from) };
	p.dst = (struct view){ fs, { 0 }, TLFS_BR(dir) };
	mutex_lock(&fs->merge_lock);
	mutex_lock(&fs->branch_lock);
	atomic_inc(&p.src.live->inodes);
	atomic_inc(&p.dst.live->inodes);
	err = pick_base(&p);
	mutex_unlock(&fs->branch_lock);
	if (!err)
		err = sync_volume(dir->i_sb);
	if (!err)
		err = plan_merge(&p);
	if (!err && !check)
		err = apply_merge(&p, file_mnt_idmap(file));
	atomic_dec(&p.src.live->inodes);
	atomic_dec(&p.dst.live->inodes);
	mutex_unlock(&fs->merge_lock);
	if (!err)
		count(&p, &arg);
	if (!err && copy_to_user(u64_to_user_ptr(arg.conflicts), p.conflicts,
				 min(p.nconflicts, p.max_conflicts) * sizeof(*p.conflicts)))
		err = -EFAULT;
	if (!err && copy_to_user(uarg, &arg, sizeof(arg)))
		err = -EFAULT;
	if (!err && !check)
		err = tlfs_commit(fs);
	if (!check)
		mnt_drop_write_file(file);
	xa_destroy(&p.cs);
	xa_destroy(&p.ct);
	xa_destroy(&p.created);
	kvfree(p.acts);
out:
	kvfree(p.conflicts);
	return err;
}
