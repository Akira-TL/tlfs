// SPDX-License-Identifier: GPL-2.0
#include <linux/dcache.h>
#include <linux/file.h>
#include <linux/mount.h>
#include <linux/namei.h>
#include <linux/slab.h>
#include <linux/sort.h>

#include "lines/lines.h"

struct name_ent {
	u64 ino;
	u8 type;
	bool used;
	u16 len;
	char name[TLFS_NAME_LEN];
};

struct names {
	struct name_ent *e;
	u32 n;
	u32 cap;
};

struct action {
	bool add;
	u16 len;
	char name[TLFS_NAME_LEN];
	struct inode *inode;
};

struct content {
	struct inode *inode;
	u64 version;
	bool lines;
	struct tlfs_runs runs;
	struct tlfs_edit_job *job;
};

struct plan_dir {
	struct names cur;
	struct names want;
	struct action *acts;
	u32 nacts;
	struct content *files;
	u32 nfiles;
	struct tlfs_point at;
};

static struct name_ent *find_name(struct names *l, const char *s, u16 len)
{
	u32 i;

	for (i = 0; i < l->n; i++)
		if (l->e[i].used && l->e[i].len == len && !memcmp(l->e[i].name, s, len))
			return &l->e[i];
	return NULL;
}

static int put_name(struct names *l, const char *s, u16 len, u64 ino, u8 type)
{
	struct name_ent *e = find_name(l, s, len);

	if (!ino) {
		if (e)
			e->used = false;
		return 0;
	}
	if (!e) {
		if (l->n == l->cap) {
			struct name_ent *more = kvmalloc_array(l->cap ? l->cap * 2 : 64, sizeof(*more), GFP_KERNEL);

			if (!more)
				return -ENOMEM;
			if (l->n)
				memcpy(more, l->e, l->n * sizeof(*more));
			kvfree(l->e);
			l->e = more;
			l->cap = l->cap ? l->cap * 2 : 64;
		}
		e = &l->e[l->n++];
		memcpy(e->name, s, len);
		e->len = len;
	}
	e->ino = ino;
	e->type = type;
	e->used = true;
	return 0;
}

static int load_current(struct tlfs_fs *fs, struct inode *dir, struct names *l)
{
	struct tlfs_key after = { dir->i_ino, TLFS_DIRINDEX_KEY, 0 }, key;
	u16 room = tlfs_dirent_size(TLFS_NAME_LEN), size;
	u8 *buf = kmalloc(room, GFP_KERNEL);
	int err = buf ? 0 : -ENOMEM;

	while (!err) {
		const struct tlfs_dirent *de;
		const char *name;
		u16 pos = 0;

		err = tlfs_br_next(TLFS_BR(dir), &after, &key, buf, room, &size);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) &&
				       (key.objectid != dir->i_ino || key.type != TLFS_DIRINDEX_KEY))) {
			err = 0;
			break;
		}
		if (!err && tlfs_dirent_next(buf, size, &pos, &de, &name) != 1)
			err = -EUCLEAN;
		if (!err)
			err = put_name(l, name, le16_to_cpu(de->name_len), le64_to_cpu(de->ino), de->type);
		after = key;
	}
	kfree(buf);
	return err;
}

static int undo(struct names *l, const struct tlfs_dir_change *c)
{
	const char *n1 = (const char *)(c + 1), *n2 = n1 + le16_to_cpu(c->len1);
	u16 l1 = le16_to_cpu(c->len1), l2 = le16_to_cpu(c->len2);
	u64 i1 = le64_to_cpu(c->ino1), i2 = le64_to_cpu(c->ino2);
	int err;

	switch (c->op) {
	case TLFS_DIR_ADD:
		return put_name(l, n1, l1, 0, 0);
	case TLFS_DIR_REMOVE:
	case TLFS_DIR_MOVE_OUT:
		return put_name(l, n1, l1, i1, c->type1);
	case TLFS_DIR_REPLACE:
	case TLFS_DIR_MOVE_IN:
		return put_name(l, n1, l1, i2, c->type2);
	case TLFS_DIR_RENAME:
		err = put_name(l, n2, l2, i2, c->type2);
		return err ? err : put_name(l, n1, l1, i1, c->type1);
	case TLFS_DIR_EXCHANGE:
		err = put_name(l, n1, l1, i2, c->type2);
		return err ? err : put_name(l, n2, l2, i1, c->type1);
	default:
		return -EUCLEAN;
	}
}

static int load_target(struct tlfs_fs *fs, struct inode *dir, u32 by, u64 target, const struct tlfs_point *at,
		       struct plan_dir *p)
{
	size_t room = sizeof(struct tlfs_dir_change) + 2 * TLFS_NAME_LEN;
	struct tlfs_key after = { dir->i_ino, TLFS_DIRLOG_KEY, 0 }, key;
	u8 **later = NULL, *buf = kmalloc(room, GFP_KERNEL);
	u32 n = 0, cap = 0, i;
	bool by_version = by == TLFS_REVERT_BY_VERSION, found = !by_version || !target;
	u16 size;
	int err = buf ? 0 : -ENOMEM;

	p->at = by_version ? (struct tlfs_point){ 0 } : *at;
	while (!err) {
		const struct tlfs_dir_change *c = (const struct tlfs_dir_change *)buf;
		bool after_point;

		err = tlfs_br_next(TLFS_BR(dir), &after, &key, buf, room, &size);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) &&
				       (key.objectid != dir->i_ino || key.type != TLFS_DIRLOG_KEY))) {
			err = 0;
			break;
		}
		if (!err && !tlfs_dir_change_ok(c, size))
			err = -EUCLEAN;
		if (err)
			break;
		after = key;
		if (by_version && key.offset == target) {
			found = true;
			p->at.ns = tlfs_ns(&c->time);
		}
		after_point = by_version ? key.offset > target : tlfs_ns(&c->time) > at->ns;
		if (!after_point)
			continue;
		if (n == cap) {
			u8 **more = krealloc(later, (cap ? cap * 2 : 64) * sizeof(*more), GFP_KERNEL);

			if (!more) {
				err = -ENOMEM;
				break;
			}
			later = more;
			cap = cap ? cap * 2 : 64;
		}
		later[n] = kmemdup(buf, size, GFP_KERNEL);
		if (!later[n++])
			err = -ENOMEM;
	}
	if (!err && !found)
		err = -ENOENT;
	if (!err && by_version && !target && n)
		p->at.ns = tlfs_ns(&((struct tlfs_dir_change *)later[0])->time) - 1;
	for (i = 0; !err && i < p->cur.n; i++)
		if (p->cur.e[i].used)
			err = put_name(&p->want, p->cur.e[i].name, p->cur.e[i].len, p->cur.e[i].ino, p->cur.e[i].type);
	for (i = n; !err && i > 0; i--)
		err = undo(&p->want, (const struct tlfs_dir_change *)later[i - 1]);
	for (i = 0; i < n; i++)
		kfree(later[i]);
	kfree(later);
	kfree(buf);
	return err;
}

static bool get_inode_exists(struct tlfs_branch *br, u64 ino);

static int add_action(struct plan_dir *p, bool add, const struct name_ent *e, struct inode *inode)
{
	struct action *more = krealloc(p->acts, (p->nacts + 1) * sizeof(*more), GFP_KERNEL);

	if (!more)
		return -ENOMEM;
	p->acts = more;
	p->acts[p->nacts] = (struct action){ .add = add, .len = e->len, .inode = inode };
	memcpy(p->acts[p->nacts].name, e->name, e->len);
	p->nacts++;
	return 0;
}

static struct inode *get_inode(struct tlfs_branch *br, u64 ino)
{
	struct inode *inode = tlfs_iget_br(br, ino);

	return IS_ERR(inode) ? NULL : inode;
}

static int plan_names(struct mnt_idmap *idmap, struct inode *dir, struct plan_dir *p, struct tlfs_revert_arg *arg)
{
	struct tlfs_branch *br = TLFS_BR(dir);
	u32 i;
	int err = 0;

	for (i = 0; !err && i < p->cur.n; i++) {
		struct name_ent *c = &p->cur.e[i], *w;
		struct inode *inode;

		if (!c->used)
			continue;
		w = find_name(&p->want, c->name, c->len);
		if (w && w->ino == c->ino)
			continue;
		inode = get_inode(br, c->ino);
		if (inode && w && S_ISREG(inode->i_mode) && !get_inode_exists(br, w->ino)) {
			w->ino = c->ino;
			iput(inode);
			continue;
		}
		if (!inode || (S_ISDIR(inode->i_mode) && inode->i_size) || tlfs_may_unlink(idmap, dir, inode)) {
			arg->skipped++;
			if (w)
				w->used = false;
			if (inode)
				iput(inode);
			continue;
		}
		err = add_action(p, false, c, inode);
	}
	for (i = 0; !err && i < p->want.n; i++) {
		struct name_ent *w = &p->want.e[i], *c;
		struct inode *inode;

		if (!w->used)
			continue;
		c = find_name(&p->cur, w->name, w->len);
		if (c && c->ino == w->ino)
			continue;
		inode = get_inode(br, w->ino);
		if (!inode || S_ISDIR(inode->i_mode) || (!inode->i_nlink && !TLFS_I(inode)->retired) ||
		    IS_APPEND(inode) || IS_IMMUTABLE(inode)) {
			arg->skipped++;
			w->used = false;
			if (inode)
				iput(inode);
			continue;
		}
		err = add_action(p, true, w, inode);
	}
	return err;
}

static bool get_inode_exists(struct tlfs_branch *br, u64 ino)
{
	struct tlfs_key key = { ino, TLFS_INODE_KEY, 0 };
	struct tlfs_inode_item it;
	u16 size;

	return !tlfs_br_lookup(br, &key, &it, sizeof(it), &size);
}

int tlfs_version_before(struct tlfs_branch *br, u64 lineage, const struct tlfs_point *at, u64 *version,
			struct tlfs_version_item *out)
{
	struct tlfs_key after = { lineage, TLFS_VERSION_KEY - 1, ~0ULL }, key;
	struct tlfs_version_item item;
	u16 size;
	int err;

	*version = 0;
	for (;;) {
		err = tlfs_br_next(br, &after, &key, &item, sizeof(item), &size);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) &&
				       (key.objectid != lineage || key.type != TLFS_VERSION_KEY)))
			return 0;
		if (err)
			return err;
		after = key;
		if (at->seq ? le64_to_cpu(item.seq) < at->seq : tlfs_ns(&item.time) <= at->ns) {
			*version = key.offset;
			*out = item;
		}
	}
}

static int plan_contents(struct mnt_idmap *idmap, struct tlfs_branch *br, struct plan_dir *p,
			 struct tlfs_revert_arg *arg)
{
	u32 i;
	int err = 0;

	p->files = kvcalloc(p->want.n + 1, sizeof(*p->files), GFP_KERNEL);
	if (!p->files)
		return -ENOMEM;
	for (i = 0; !err && i < p->want.n; i++) {
		struct name_ent *w = &p->want.e[i];
		struct content *c = &p->files[p->nfiles];
		struct tlfs_version_item item;
		struct inode *inode;
		u64 version;

		if (!w->used || w->type != DT_REG)
			continue;
		inode = get_inode(br, w->ino);
		if (!inode)
			continue;
		if (tlfs_may_rewrite(inode) || inode_permission(idmap, inode, MAY_WRITE)) {
			arg->skipped++;
			iput(inode);
			continue;
		}
		inode_lock(inode);
		err = tlfs_version_seal(inode);
		if (!err)
			err = filemap_write_and_wait(inode->i_mapping);
		if (!err)
			tlfs_lines_convert(inode);
		if (!err && !tlfs_no_history(inode) && TLFS_I(inode)->lineage)
			err = tlfs_version_before(br, TLFS_I(inode)->lineage, &p->at, &version, &item);
		else
			version = 0;
		if (!err && version && version < TLFS_I(inode)->versions) {
			c->inode = inode;
			c->version = version;
			c->lines = le64_to_cpu(item.flags) & TLFS_VERSION_LINES;
			if (c->lines) {
				char *text = tlfs_assemble_lines(br, TLFS_I(inode)->lineage, version, le64_to_cpu(item.size));

				err = IS_ERR(text) ? PTR_ERR(text) :
						     tlfs_content_prepare(inode, text, le64_to_cpu(item.size), version,
								      &c->job);
				if (!IS_ERR(text))
					kvfree(text);
			} else {
				err = tlfs_revert_prepare(inode, version, le64_to_cpu(item.size), &c->runs);
			}
			p->nfiles++;
		}
		inode_unlock(inode);
		if (!c->inode)
			iput(inode);
	}
	return err;
}

static int apply(struct tlfs_fs *fs, struct inode *dir, struct plan_dir *p, struct tlfs_revert_arg *arg)
{
	u8 *buf = kmalloc(TLFS_MAX_ITEM, GFP_KERNEL);
	struct tlfs_op op;
	u32 i;
	int err = buf ? tlfs_op_begin(TLFS_BR(dir), &op) : -ENOMEM;

	if (err) {
		kfree(buf);
		return err;
	}
	for (i = 0; !err && i < p->nacts; i++) {
		struct action *a = &p->acts[i];
		struct qstr q = QSTR_INIT(a->name, a->len);

		if (a->add)
			continue;
		err = tlfs_op_drop_name(&op, dir, &q, a->inode, buf);
		arg->removed++;
	}
	for (i = 0; !err && i < p->nacts; i++) {
		struct action *a = &p->acts[i];
		struct qstr q = QSTR_INIT(a->name, a->len);

		if (!a->add)
			continue;
		err = tlfs_op_unretire(&op, dir, a->inode);
		if (!err)
			err = tlfs_op_link_name(&op, dir, &q, a->inode, buf);
		arg->restored++;
	}
	for (i = 0; !err && i < p->nfiles; i++) {
		struct content *c = &p->files[i];

		err = c->lines ? tlfs_op_apply_content(&op, c->job) : tlfs_op_apply_runs(&op, c->inode, &c->runs);
		arg->reverted++;
	}
	kfree(buf);
	return tlfs_op_end(&op, err);
}

static void forget_dentries(struct dentry *parent, struct plan_dir *p)
{
	u32 i;

	for (i = 0; i < p->nacts; i++) {
		struct qstr q = QSTR_INIT(p->acts[i].name, p->acts[i].len);
		struct dentry *child = try_lookup_noperm(&q, parent);

		if (!IS_ERR_OR_NULL(child)) {
			d_invalidate(child);
			dput(child);
		}
	}
}

int tlfs_revert_dir(struct file *file, u32 by, u64 target, const struct tlfs_point *at, struct tlfs_revert_arg *arg)
{
	struct inode *dir = file_inode(file);
	struct tlfs_fs *fs = TLFS_FS(dir->i_sb);
	struct plan_dir p = { 0 };
	struct inode **locked = NULL;
	u32 i, n = 0;
	int err;

	if (!S_ISDIR(dir->i_mode))
		return -ENOTDIR;
	err = inode_permission(file_mnt_idmap(file), dir, MAY_WRITE | MAY_EXEC);
	if (!err)
		err = mnt_want_write_file(file);
	if (err)
		return err;
	inode_lock_nested(dir, I_MUTEX_PARENT);
	err = tlfs_dir_settle(dir) ?: load_current(fs, dir, &p.cur);
	if (!err)
		err = load_target(fs, dir, by, target, at, &p);
	if (!err)
		err = plan_names(file_mnt_idmap(file), dir, &p, arg);
	if (!err)
		err = plan_contents(file_mnt_idmap(file), TLFS_BR(dir), &p, arg);
	if (!err) {
		locked = kvcalloc(p.nacts + p.nfiles + 1, sizeof(*locked), GFP_KERNEL);
		err = locked ? 0 : -ENOMEM;
	}
	if (!err) {
		for (i = 0; i < p.nacts; i++)
			locked[n++] = p.acts[i].inode;
		for (i = 0; i < p.nfiles; i++)
			locked[n++] = p.files[i].inode;
		sort(locked, n, sizeof(*locked), tlfs_lock_order, NULL);
		for (i = 1, n = n ? 1 : 0; i < p.nacts + p.nfiles; i++)
			if (locked[i] != locked[n - 1])
				locked[n++] = locked[i];
		mutex_lock(&fs->edit_lock);
		for (i = 0; i < n; i++)
			down_write_nest_lock(&locked[i]->i_rwsem, &fs->edit_lock);
		for (i = 0; i < p.nfiles; i++)
			down_write_nest_lock(&p.files[i].inode->i_mapping->invalidate_lock, &fs->edit_lock);
		err = apply(fs, dir, &p, arg);
		for (i = 0; i < p.nfiles; i++) {
			truncate_inode_pages(p.files[i].inode->i_mapping, 0);
			up_write(&p.files[i].inode->i_mapping->invalidate_lock);
		}
		while (n)
			up_write(&locked[--n]->i_rwsem);
		mutex_unlock(&fs->edit_lock);
	}
	if (!err)
		forget_dentries(file->f_path.dentry, &p);
	inode_unlock(dir);
	if (!err)
		err = tlfs_commit(fs);
	for (i = 0; i < p.nfiles; i++) {
		if (!err && (!p.files[i].lines || tlfs_lines_convert_as(p.files[i].inode, p.files[i].version)))
			tlfs_lines_queue(p.files[i].inode);
		tlfs_content_done(p.files[i].job);
		tlfs_free_runs(&p.files[i].runs);
		iput(p.files[i].inode);
	}
	for (i = 0; i < p.nacts; i++)
		iput(p.acts[i].inode);
	kvfree(p.files);
	kfree(p.acts);
	kvfree(locked);
	kvfree(p.cur.e);
	kvfree(p.want.e);
	mnt_drop_write_file(file);
	return err;
}
