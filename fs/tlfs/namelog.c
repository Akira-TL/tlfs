// SPDX-License-Identifier: GPL-2.0
#include <linux/slab.h>

#include "log.h"

#define NAME_OPS_MAX 4096
#define CLOSURE_OPS_MAX 512
#define CLOSURE_INODES_MAX 64
#define PENDING XA_MARK_0

enum { REF_DIR, REF_INO, REF_INO2, REF_REMOVED, REFS };

struct name_ref {
	struct list_head link;
	struct name_op *op;
};

struct name_op {
	struct list_head link;
	struct name_ref refs[REFS];
	u64 id;
	u8 kind;
	bool birth;
	bool logged;
	u64 dir;
	u64 ino;
	u64 ino2;
	u64 removed;
	u64 index;
	u16 len;
	u8 data[];
};

static int index_ref(struct xarray *index, u64 key, struct name_op *n, struct name_ref *r)
{
	struct list_head *bucket;

	INIT_LIST_HEAD(&r->link);
	r->op = n;
	if (!key)
		return 0;
	bucket = xa_load(index, key);
	if (!bucket) {
		bucket = kmalloc(sizeof(*bucket), GFP_NOFS);
		if (!bucket)
			return -ENOMEM;
		INIT_LIST_HEAD(bucket);
		if (xa_err(xa_store(index, key, bucket, GFP_NOFS))) {
			kfree(bucket);
			return -ENOMEM;
		}
	}
	list_add_tail(&r->link, bucket);
	return 0;
}

static int index_op(struct tlfs_branch *br, struct name_op *n)
{
	return index_ref(&br->name_by_dir, n->dir, n, &n->refs[REF_DIR]) ?:
	       index_ref(&br->name_by_ino, n->ino, n, &n->refs[REF_INO]) ?:
	       index_ref(&br->name_by_ino, n->ino2, n, &n->refs[REF_INO2]) ?:
	       index_ref(&br->name_by_ino, n->removed, n, &n->refs[REF_REMOVED]);
}

static void record(struct tlfs_op *op, struct name_op *n)
{
	struct tlfs_branch *br = op->br;

	mutex_lock(&br->names_lock);
	n->id = atomic64_inc_return(&op->fs->next_name_op);
	list_add_tail(&n->link, &br->name_ops);
	if (++br->nname_ops > NAME_OPS_MAX || index_op(br, n))
		op->fs->names_lost = true;
	mutex_unlock(&br->names_lock);
}

static void drop_index(struct xarray *index)
{
	struct list_head *bucket;
	unsigned long key;

	xa_for_each(index, key, bucket)
		kfree(bucket);
	xa_destroy(index);
}

static struct name_op *new_op(struct tlfs_op *op, u8 kind, u64 dir, u16 len)
{
	struct name_op *n = kzalloc(struct_size(n, data, len), GFP_NOFS);

	if (!n) {
		op->fs->names_lost = true;
		return NULL;
	}
	n->kind = kind;
	n->dir = dir;
	n->len = len;
	return n;
}

void tlfs_namelog_dirent(struct tlfs_op *op, u8 kind, struct inode *dir, const void *dirent, u16 len,
			 struct inode *born)
{
	const struct tlfs_dirent *de = dirent;
	struct name_op *n = new_op(op, kind, dir->i_ino, len + (born ? sizeof(struct tlfs_inode_item) : 0));

	if (!n)
		return;
	memcpy(n->data, dirent, len);
	n->ino = le64_to_cpu(de->ino);
	n->index = le64_to_cpu(de->index);
	n->birth = born;
	if (born) {
		struct tlfs_inode_item *it = (struct tlfs_inode_item *)(n->data + len);

		tlfs_fill_item(it, born);
		it->size = 0;
		it->nlink = cpu_to_le32(2);
	}
	record(op, n);
}

void tlfs_namelog_note(struct tlfs_op *op, struct inode *dir, u64 change, const void *item, u16 size, u64 ino1,
		       u64 ino2, u64 removed)
{
	struct name_op *n = new_op(op, TLFS_DIR_OP_NOTE, dir->i_ino, size);

	if (!n)
		return;
	memcpy(n->data, item, size);
	n->ino = ino1;
	n->ino2 = ino2;
	n->removed = removed;
	n->index = change;
	record(op, n);
}

void tlfs_namelog_reset(struct tlfs_branch *br)
{
	struct name_op *n, *next;

	mutex_lock(&br->names_lock);
	list_for_each_entry_safe(n, next, &br->name_ops, link)
		kfree(n);
	INIT_LIST_HEAD(&br->name_ops);
	drop_index(&br->name_by_ino);
	drop_index(&br->name_by_dir);
	br->nname_ops = 0;
	mutex_unlock(&br->names_lock);
}

struct closure {
	struct xarray inodes;
	struct xarray dirs;
	struct xarray ops;
	unsigned int ninodes;
	unsigned int nops;
};

static bool in(struct closure *c, u64 ino)
{
	return ino && xa_load(&c->inodes, ino);
}

static int add(struct closure *c, struct xarray *set, u64 key)
{
	int err;

	if (!key || xa_load(set, key))
		return 0;
	if (set == &c->inodes && ++c->ninodes > CLOSURE_INODES_MAX)
		return -EAGAIN;
	err = xa_err(xa_store(set, key, xa_mk_value(1), GFP_NOFS));
	if (!err)
		xa_set_mark(set, key, PENDING);
	return err;
}

static bool new_dir(struct tlfs_branch *br, u64 dir)
{
	struct list_head *bucket = xa_load(&br->name_by_ino, dir);
	struct name_ref *r;

	if (bucket)
		list_for_each_entry(r, bucket, link)
			if (r->op->birth && r->op->ino == dir)
				return true;
	return false;
}

static int take(struct tlfs_branch *br, struct closure *c, struct name_op *n)
{
	int err;

	if (++c->nops > CLOSURE_OPS_MAX)
		return -EAGAIN;
	err = xa_err(xa_store(&c->ops, n->id, n, GFP_NOFS)) ?: add(c, &c->dirs, n->dir);
	if (!err && n->kind != TLFS_DIR_OP_NOTE)
		err = add(c, &c->inodes, n->ino);
	if (!err && new_dir(br, n->dir))
		err = add(c, &c->inodes, n->dir);
	return err;
}

static bool involves(struct closure *c, const struct name_op *n)
{
	return !n->logged && (in(c, n->ino) || xa_load(&c->dirs, n->dir) ||
	       (n->kind == TLFS_DIR_OP_NOTE && (in(c, n->ino2) || in(c, n->removed))));
}

static int visit(struct tlfs_branch *br, struct closure *c, struct list_head *bucket)
{
	struct name_ref *r;
	int err;

	if (!bucket)
		return 0;
	list_for_each_entry(r, bucket, link) {
		if (xa_load(&c->ops, r->op->id) || !involves(c, r->op))
			continue;
		err = take(br, c, r->op);
		if (err)
			return err;
	}
	return 0;
}

static bool pending(struct xarray *set, unsigned long *key)
{
	*key = 0;
	if (!xa_find(set, key, ULONG_MAX, PENDING))
		return false;
	xa_clear_mark(set, *key, PENDING);
	return true;
}

static int close_over(struct tlfs_branch *br, struct closure *c, u64 ino)
{
	int err = add(c, &c->inodes, ino);
	unsigned long key;

	while (!err) {
		if (pending(&c->inodes, &key))
			err = visit(br, c, xa_load(&br->name_by_ino, key));
		else if (pending(&c->dirs, &key))
			err = visit(br, c, xa_load(&br->name_by_dir, key));
		else
			break;
	}
	return err;
}

static int read_inode_item(struct tlfs_fs *fs, struct tlfs_branch *br, u64 ino, struct tlfs_inode_item *it)
{
	struct tlfs_key key = { ino, TLFS_INODE_KEY, 0 };
	struct tlfs_inode_item *d;
	u16 size;
	int err;

	if (tlfs_evicted(br, ino))
		return -ENOENT;
	mutex_lock(&br->delayed_lock);
	d = xa_load(&br->delayed, ino);
	if (d)
		*it = *d;
	mutex_unlock(&br->delayed_lock);
	if (d)
		return 0;
	err = tlfs_tree_lookup_at(&tlfs_node_ops, fs, &br->tree.root, &key, it, sizeof(*it), &size);
	return !err && size != sizeof(*it) ? -EUCLEAN : err;
}

static bool dir_content(u8 type)
{
	return type == TLFS_DIRENT_KEY || type == TLFS_DIRINDEX_KEY || type == TLFS_DIRLOG_KEY;
}

static int log_item(struct log_writer *w, const struct tlfs_key *key, const void *data, u16 size)
{
	struct tlfs_log_item *rec = tlfs_log_add(w, TLFS_LOG_ITEM, key->objectid, sizeof(*rec) + size);

	if (!rec)
		return w->err;
	rec->key = (struct tlfs_disk_key){ cpu_to_le64(key->objectid), key->type, cpu_to_le64(key->offset) };
	memcpy(rec + 1, data, size);
	return 0;
}

static int log_state(struct tlfs_fs *fs, struct log_writer *w, u64 ino, struct inode *inode,
		     const struct tlfs_inode_item *it)
{
	if (inode)
		return tlfs_log_inode_state(fs, w, inode);
	if (xa_load(&w->br->vers_changed, ino))
		return -EAGAIN;
	if (log_item(w, &(struct tlfs_key){ ino, TLFS_INODE_KEY, 0 }, it, sizeof(*it)) ||
	    !tlfs_log_add(w, TLFS_LOG_DROP_EXTENTS, ino, 0))
		return w->err;
	return S_ISREG(le32_to_cpu(it->mode)) ? tlfs_log_extents(fs, w, ino, 0, U64_MAX) : 0;
}

static int log_items(struct tlfs_fs *fs, struct log_writer *w, u64 ino, u64 target)
{
	struct inode *inode = ino == target ? NULL : tlfs_ilookup_nowait(w->br, ino);
	struct tlfs_key after = { ino, 0, 0 }, key;
	struct tlfs_log_drop_items *drop;
	struct tlfs_inode_item it;
	bool dir;
	u8 *buf;
	u16 size;
	int err;

	if (inode)
		w->held[w->nheld++] = inode;
	if (xa_load(&w->br->name_changed, ino))
		return -EAGAIN;
	err = read_inode_item(fs, w->br, ino, &it);
	if (err && err != -ENOENT)
		return err;
	if (err == -ENOENT && !inode)
		return -EAGAIN;
	dir = inode ? S_ISDIR(inode->i_mode) : S_ISDIR(le32_to_cpu(it.mode));
	drop = tlfs_log_add(w, TLFS_LOG_DROP_ITEMS, ino, sizeof(*drop));
	if (!drop)
		return w->err;
	drop->flags = cpu_to_le32(dir ? TLFS_DROP_KEEP_DIR : 0);
	buf = kmalloc(TLFS_MAX_ITEM, GFP_NOFS);
	if (!buf)
		return -ENOMEM;
	for (err = 0; !err;) {
		err = tlfs_tree_next_at(&tlfs_node_ops, fs, &w->br->tree.root, &after, &key, buf,
				     TLFS_MAX_ITEM, &size);
		if (err == -ENOENT || (!err && key.objectid != ino)) {
			err = 0;
			break;
		}
		after = key;
		if (!err && key.type != TLFS_INODE_KEY && key.type != TLFS_EXTENT_KEY && !(dir && dir_content(key.type)))
			err = log_item(w, &key, buf, size);
	}
	kfree(buf);
	if (!err && !dir && ino != target)
		err = log_state(fs, w, ino, inode, &it);
	return err;
}

static int log_op(struct tlfs_fs *fs, struct log_writer *w, const struct name_op *n)
{
	struct tlfs_log_dir_op *rec;
	struct tlfs_inode_item dir;
	int err = read_inode_item(fs, w->br, n->dir, &dir);

	if (err)
		return err == -ENOENT ? -EAGAIN : err;
	rec = tlfs_log_add(w, TLFS_LOG_DIR_OP, n->ino, sizeof(*rec) + n->len);
	if (!rec)
		return w->err;
	rec->id = cpu_to_le64(n->id);
	rec->dir = cpu_to_le64(n->dir);
	rec->index = cpu_to_le64(n->index);
	rec->dir_seq = dir.dir_seq;
	rec->changes = dir.changes;
	rec->mtime = dir.mtime;
	rec->ctime = dir.ctime;
	rec->kind = n->kind;
	rec->birth = n->birth;
	rec->len = cpu_to_le16(n->len);
	memcpy(rec + 1, n->data, n->len);
	return 0;
}

int tlfs_namelog_write(struct tlfs_fs *fs, struct log_writer *w, struct inode *inode)
{
	struct closure c = { 0 };
	struct name_op *n;
	unsigned long id;
	void *entry;
	int err;

	xa_init(&c.inodes);
	xa_init(&c.dirs);
	xa_init(&c.ops);
	mutex_lock(&w->br->names_lock);
	err = close_over(w->br, &c, inode->i_ino);
	mutex_unlock(&w->br->names_lock);

	if (!err && c.nops && tlfs_set_feature(fs, &fs->super.feature_incompat, TLFS_FEATURE_INCOMPAT_NAME_LOG))
		err = -EAGAIN;
	if (!err && c.nops) {
		w->held = kcalloc(CLOSURE_INODES_MAX, sizeof(*w->held), GFP_NOFS);
		w->ops = kcalloc(c.nops, sizeof(*w->ops), GFP_NOFS);
		if (!w->held || !w->ops)
			err = -ENOMEM;
	}
	xa_for_each(&c.inodes, id, entry)
		if (!err && c.nops)
			err = log_items(fs, w, id, inode->i_ino);
	xa_for_each(&c.ops, id, n) {
		if (!err)
			err = log_op(fs, w, n);
		if (!err)
			w->ops[w->nops++] = n;
	}
	xa_destroy(&c.inodes);
	xa_destroy(&c.dirs);
	xa_destroy(&c.ops);
	return err;
}

#define EXISTED 1

static bool inode_present(struct tlfs_op *op, u64 ino, struct tlfs_inode_item *it)
{
	struct tlfs_key key = { ino, TLFS_INODE_KEY, 0 };
	u16 size;

	return !tlfs_op_lookup(op, &key, it, sizeof(*it), &size) && size == sizeof(*it);
}

static int track(struct tlfs_op *op, struct namelog_replay *r, u64 ino)
{
	struct tlfs_inode_item it;

	if (xa_load(&r->inodes, ino))
		return 0;
	return xa_err(xa_store(&r->inodes, ino, xa_mk_value(inode_present(op, ino, &it) ? EXISTED : 0), GFP_NOFS));
}

static int drop_items(struct tlfs_op *op, u64 ino, u32 flags, struct namelog_replay *r)
{
	struct tlfs_key after = { ino, 0, 0 }, key;
	bool keep_dir = flags & TLFS_DROP_KEEP_DIR;
	u8 buf[1];
	u16 size;
	int err = track(op, r, ino);

	while (!err) {
		err = tlfs_op_next(op, &after, &key, buf, 0, &size);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) && key.objectid != ino))
			return 0;
		if (err && err != -EOVERFLOW)
			return err;
		err = 0;
		after = key;
		if (key.type == TLFS_EXTENT_KEY || (keep_dir && (key.type == TLFS_INODE_KEY || dir_content(key.type))))
			continue;
		err = tlfs_op_delete(op, &key);
	}
	return err;
}

static int put_item(struct tlfs_op *op, const struct tlfs_log_item *rec, u16 len, struct namelog_replay *r)
{
	struct tlfs_key key = { le64_to_cpu(rec->key.objectid), rec->key.type, le64_to_cpu(rec->key.offset) };

	if (len < sizeof(*rec) || len - sizeof(*rec) > TLFS_MAX_ITEM)
		return -EUCLEAN;
	if (key.type == TLFS_INODE_KEY) {
		int err = track(op, r, key.objectid);

		if (err)
			return err;
	}
	return tlfs_op_put(op, &key, rec + 1, len - sizeof(*rec), true);
}

static int merge_name(struct tlfs_op *op, u64 dir, const struct tlfs_dirent *de, u16 len, bool add)
{
	const char *name = (const char *)(de + 1);
	struct tlfs_key key = { dir, TLFS_DIRENT_KEY, tlfs_name_hash(name, le16_to_cpu(de->name_len)) };
	u8 *buf = kmalloc(TLFS_MAX_ITEM, GFP_NOFS);
	u16 size = 0, at = 0;
	int err;

	if (!buf)
		return -ENOMEM;
	err = tlfs_op_lookup(op, &key, buf, TLFS_MAX_ITEM, &size);
	if (err == -ENOENT)
		size = 0, err = 0;
	while (!err && at < size) {
		const struct tlfs_dirent *e = (const struct tlfs_dirent *)(buf + at);
		u16 elen = tlfs_dirent_size(le16_to_cpu(e->name_len));

		if (at + elen > size)
			err = -EUCLEAN;
		else if (e->name_len == de->name_len && !memcmp(e + 1, name, le16_to_cpu(de->name_len)))
			break;
		else
			at += elen;
	}
	if (!err && add && at == size && size + len <= TLFS_MAX_ITEM) {
		memcpy(buf + size, de, len);
		err = tlfs_op_put(op, &key, buf, size + len, true);
	} else if (!err && !add && at < size) {
		u16 elen = tlfs_dirent_size(le16_to_cpu(de->name_len));

		memmove(buf + at, buf + at + elen, size - at - elen);
		size -= elen;
		err = size ? tlfs_op_put(op, &key, buf, size, true) : tlfs_op_delete(op, &key);
	} else if (!err && add && at == size) {
		err = -EUCLEAN;
	}
	kfree(buf);
	return err;
}

static int update_dir(struct tlfs_op *op, const struct tlfs_log_dir_op *rec, s64 size, int nlink, int files)
{
	u64 dir = le64_to_cpu(rec->dir);
	struct tlfs_key key = { dir, TLFS_INODE_KEY, 0 };
	struct tlfs_inode_item it;

	if (!inode_present(op, dir, &it))
		return -EUCLEAN;
	it.size = cpu_to_le64(le64_to_cpu(it.size) + size);
	it.nlink = cpu_to_le32(le32_to_cpu(it.nlink) + nlink);
	it.files = cpu_to_le32(le32_to_cpu(it.files) + files);
	it.dir_seq = cpu_to_le64(max(le64_to_cpu(it.dir_seq), le64_to_cpu(rec->dir_seq)));
	it.changes = cpu_to_le64(max(le64_to_cpu(it.changes), le64_to_cpu(rec->changes)));
	it.mtime = rec->mtime;
	it.ctime = rec->ctime;
	return tlfs_op_put(op, &key, &it, sizeof(it), true);
}

static int set_parent(struct tlfs_op *op, u64 ino, u64 dir)
{
	struct tlfs_key key = { ino, TLFS_INODE_KEY, 0 };
	struct tlfs_inode_item it;

	if (!inode_present(op, ino, &it))
		return 0;
	it.parent = cpu_to_le64(dir);
	return tlfs_op_put(op, &key, &it, sizeof(it), true);
}

static int apply_name(struct tlfs_op *op, const struct tlfs_log_dir_op *rec, u64 ino, u16 len, struct namelog_replay *r)
{
	const struct tlfs_dirent *de = (const void *)(rec + 1);
	u64 dir = le64_to_cpu(rec->dir);
	bool add = rec->kind == TLFS_DIR_OP_ADD, subdir = de->type == DT_DIR;
	u16 dlen = len - (rec->birth ? sizeof(struct tlfs_inode_item) : 0);
	struct tlfs_key index = { dir, TLFS_DIRINDEX_KEY, le64_to_cpu(rec->index) };
	int err;

	if (dlen < sizeof(*de) || dlen != tlfs_dirent_size(le16_to_cpu(de->name_len)) || (rec->birth && !add))
		return -EUCLEAN;
	if (rec->birth) {
		struct tlfs_key key = { ino, TLFS_INODE_KEY, 0 };

		err = track(op, r, ino) ?: tlfs_op_put(op, &key, (const u8 *)de + dlen,
								  sizeof(struct tlfs_inode_item), true);
		if (err)
			return err;
	}
	err = merge_name(op, dir, de, dlen, add);
	if (!err)
		err = add ? tlfs_op_put(op, &index, de, dlen, true) : tlfs_op_delete(op, &index);
	if (err == -ENOENT && !add)
		err = 0;
	if (!err)
		err = update_dir(op, rec, add ? le16_to_cpu(de->name_len) : -(s64)le16_to_cpu(de->name_len),
				 subdir ? (add ? 1 : -1) : 0, subdir ? 0 : (add ? 1 : -1));
	if (!err && add && subdir)
		err = set_parent(op, ino, dir);
	return err;
}

static int apply_note(struct tlfs_op *op, const struct tlfs_log_dir_op *rec, u16 len)
{
	u64 dir = le64_to_cpu(rec->dir), change = le64_to_cpu(rec->index);
	struct tlfs_key key = { dir, TLFS_DIRLOG_KEY, change };
	int err = tlfs_op_put(op, &key, rec + 1, len, true);

	if (!err && change > TLFS_DIR_CHANGES_KEPT) {
		key.offset = change - TLFS_DIR_CHANGES_KEPT;
		err = tlfs_op_delete(op, &key);
		if (err == -ENOENT)
			err = 0;
	}
	return err ?: update_dir(op, rec, 0, 0, 0);
}

static int apply_dir_op(struct tlfs_op *op, const struct tlfs_log_record *hdr, struct namelog_replay *r)
{
	const struct tlfs_log_dir_op *rec = (const void *)(hdr + 1);
	u16 len = le16_to_cpu(hdr->len);
	u64 id;
	int err;

	if (len < sizeof(*rec) || len - sizeof(*rec) != le16_to_cpu(rec->len))
		return -EUCLEAN;
	id = le64_to_cpu(rec->id);
	if (xa_load(&r->ops, id))
		return 0;
	err = xa_err(xa_store(&r->ops, id, xa_mk_value(1), GFP_NOFS));
	if (err)
		return err;
	len -= sizeof(*rec);
	if (rec->kind == TLFS_DIR_OP_NOTE)
		return apply_note(op, rec, len);
	if (rec->kind != TLFS_DIR_OP_ADD && rec->kind != TLFS_DIR_OP_DEL)
		return -EUCLEAN;
	return apply_name(op, rec, le64_to_cpu(hdr->ino), len, r);
}

int tlfs_namelog_apply(struct tlfs_op *op, const struct tlfs_log_record *rec, struct namelog_replay *r)
{
	u16 len = le16_to_cpu(rec->len);

	switch (le16_to_cpu(rec->type)) {
	case TLFS_LOG_DROP_ITEMS:
		if (len != sizeof(struct tlfs_log_drop_items))
			return -EUCLEAN;
		return drop_items(op, le64_to_cpu(rec->ino),
				  le32_to_cpu(((const struct tlfs_log_drop_items *)(rec + 1))->flags), r);
	case TLFS_LOG_ITEM:
		return put_item(op, (const void *)(rec + 1), len, r);
	case TLFS_LOG_DIR_OP:
		return apply_dir_op(op, rec, r);
	default:
		return -EUCLEAN;
	}
}

int tlfs_namelog_settle(struct tlfs_op *op, struct namelog_replay *r)
{
	struct tlfs_inode_item it;
	unsigned long ino;
	void *entry;
	int err = 0;

	xa_for_each(&r->inodes, ino, entry) {
		bool existed = xa_to_value(entry) & EXISTED, present = inode_present(op, ino, &it);

		if (present && !existed)
			tlfs_br_add(op->br, &op->br->inode_count, 1);
		if (!present && existed)
			tlfs_br_add(op->br, &op->br->inode_count, -1);
		if (ino >= op->fs->next_ino)
			op->fs->next_ino = ino + 1;
		if (present && !le32_to_cpu(it.nlink))
			err = tlfs_op_put_orphan(op, ino);
		else if (present)
			err = tlfs_op_drop_orphan(op, ino);
		if (err == -ENOENT || err == -EEXIST)
			err = 0;
		if (err)
			break;
	}
	return err;
}

void tlfs_namelog_logged(struct log_writer *w)
{
	unsigned int i;

	mutex_lock(&w->br->names_lock);
	for (i = 0; i < w->nops; i++)
		((struct name_op *)w->ops[i])->logged = true;
	mutex_unlock(&w->br->names_lock);
}
