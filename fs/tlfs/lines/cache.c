// SPDX-License-Identifier: GPL-2.0
#include <linux/slab.h>

#include "lines.h"

static void snap_free(struct tlfs_line_snap *s)
{
	atomic64_sub(s->bytes, &s->fs->line_cache);
	tlfs_free_order(&s->o);
	tlfs_free_text(&s->t);
	kfree(s);
}

void tlfs_snap_put(struct tlfs_line_snap *s)
{
	if (s && refcount_dec_and_test(&s->ref))
		snap_free(s);
}

static struct tlfs_line_snap *snap_new(struct inode *inode, u64 lineage, u64 version)
{
	struct tlfs_line_snap *s = kzalloc(sizeof(*s), GFP_KERNEL);

	if (!s)
		return NULL;
	refcount_set(&s->ref, 1);
	s->fs = TLFS_FS(inode->i_sb);
	s->lineage = lineage;
	s->version = version;
	return s;
}

static void snap_count(struct tlfs_line_snap *s)
{
	s->bytes = s->t.len + (u64)s->o.n * (2 * sizeof(u64) + 3 * sizeof(u32));
	atomic64_add(s->bytes, &s->fs->line_cache);
}

static int victim(struct tlfs_line_snap *const *slot, const struct tlfs_line_snap *s)
{
	int k;

	for (k = 0; k < 2; k++)
		if (!slot[k] || slot[k]->lineage != s->lineage || slot[k]->version == s->version)
			return k;
	return slot[0]->version > slot[1]->version;
}

static void snap_keep(struct inode *inode, struct tlfs_line_snap *s)
{
	struct tlfs_inode *ti = TLFS_I(inode);
	struct tlfs_line_snap *gone;
	int k;

	if (atomic64_read(&s->fs->line_cache) > TLFS_LINE_CACHE)
		return;
	refcount_inc(&s->ref);
	spin_lock(&ti->snap_lock);
	k = victim(ti->snap, s);
	gone = ti->snap[k];
	ti->snap[k] = s;
	spin_unlock(&ti->snap_lock);
	tlfs_snap_put(gone);
}

static struct tlfs_line_snap *snap_find(struct tlfs_inode *ti, u64 lineage, u64 version)
{
	struct tlfs_line_snap *s = NULL;
	int k;

	spin_lock(&ti->snap_lock);
	for (k = 0; k < 2 && !s; k++)
		if (ti->snap[k] && ti->snap[k]->lineage == lineage && ti->snap[k]->version == version)
			s = ti->snap[k];
	if (s)
		refcount_inc(&s->ref);
	spin_unlock(&ti->snap_lock);
	return s;
}

int tlfs_snap_get(struct inode *inode, u64 lineage, u64 version, u64 size, struct tlfs_line_snap **out)
{
	struct tlfs_line_snap *s = snap_find(TLFS_I(inode), lineage, version);
	int err;

	*out = s;
	if (s)
		return 0;
	s = snap_new(inode, lineage, version);
	if (!s)
		return -ENOMEM;
	err = tlfs_load_order(TLFS_BR(inode), NULL, lineage, version, &s->o) ?:
	      tlfs_fill_text(TLFS_BR(inode), lineage, &s->o, &s->t, size);
	snap_count(s);
	if (err) {
		tlfs_snap_put(s);
		return err;
	}
	snap_keep(inode, s);
	*out = s;
	return 0;
}

static void *copy_array(const void *src, u32 n, size_t size)
{
	void *dst = kvmalloc_array(n + 1, size, GFP_KERNEL);

	if (dst && n)
		memcpy(dst, src, n * size);
	return dst;
}

int tlfs_snap_order(const struct tlfs_line_snap *s, struct tlfs_order *o)
{
	u32 n = s->o.n;

	*o = (struct tlfs_order){ .n = n, .cap = n + 1, .flags = s->o.flags };
	o->rec = copy_array(s->o.rec, n, sizeof(u64));
	o->line_id = copy_array(s->o.line_id, n, sizeof(u32));
	o->hash = copy_array(s->o.hash, n, sizeof(u64));
	if (o->rec && o->line_id && o->hash)
		return 0;
	tlfs_free_order(o);
	return -ENOMEM;
}

void tlfs_snap_plan(struct inode *inode, u64 lineage, u64 version, struct tlfs_plan *p)
{
	struct tlfs_line_snap *s = snap_new(inode, lineage, version);

	if (!s)
		return;
	s->o = (struct tlfs_order){ p->t.n, p->t.n, p->out_rec, p->out_id, p->t.hash, p->t.flags };
	s->t = (struct tlfs_text){ p->t.buf, p->t.len, p->t.n, p->t.start, p->t.size, NULL, p->t.flags };
	p->out_rec = NULL;
	p->out_id = NULL;
	p->t = (struct tlfs_text){ 0 };
	snap_count(s);
	snap_keep(inode, s);
	tlfs_snap_put(s);
}

void tlfs_snap_drop(struct inode *inode)
{
	struct tlfs_inode *ti = TLFS_I(inode);

	tlfs_snap_put(ti->snap[0]);
	tlfs_snap_put(ti->snap[1]);
	ti->snap[0] = ti->snap[1] = NULL;
}
