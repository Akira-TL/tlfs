// SPDX-License-Identifier: GPL-2.0
#include <linux/file.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/uaccess.h>

#include <tlfs/ioctl.h>

#include "send.h"

#define STAGED_LIVE 1UL
#define STAGED_DEAD 2UL

static int mark(struct xarray *x, u64 ino, unsigned long bits)
{
	bits |= xa_to_value(xa_load(x, ino) ?: xa_mk_value(0));
	return xa_err(xa_store(x, ino, xa_mk_value(bits), GFP_KERNEL));
}

static unsigned long bits_of(struct xarray *x, u64 ino)
{
	return xa_to_value(xa_load(x, ino) ?: xa_mk_value(0));
}

static const struct tlfs_view *view(struct sender *s, bool new)
{
	return new ? &s->new : &s->old;
}

static struct tlfs_dir_names *listing(struct sender *s, bool new, u64 dir)
{
	struct tlfs_dir_names *l = xa_load(&s->lists[new], dir);
	int err;

	if (l)
		return l;
	l = kzalloc(sizeof(*l), GFP_KERNEL);
	if (!l)
		return ERR_PTR(-ENOMEM);
	err = tlfs_view_names(view(s, new), dir, l);
	if (!err)
		err = xa_err(xa_store(&s->lists[new], dir, l, GFP_KERNEL));
	if (err) {
		kvfree(l->e);
		kfree(l);
		return ERR_PTR(err);
	}
	return l;
}

static const struct tlfs_dir_name *name_of(struct sender *s, bool new, u64 dir, u64 ino)
{
	struct tlfs_dir_names *l = listing(s, new, dir);
	u32 i;

	if (IS_ERR(l))
		return ERR_CAST(l);
	for (i = 0; i < l->n; i++)
		if (l->e[i].ino == ino)
			return &l->e[i];
	return ERR_PTR(-ENOENT);
}

static int prepend(char *buf, char **p, const char *s, u32 len)
{
	if (*p - buf < len + 1)
		return -ENAMETOOLONG;
	*p -= len;
	memcpy(*p, s, len);
	*--*p = '/';
	return 0;
}

static int dir_path(struct sender *s, bool new, bool staging, u64 dir, char *buf)
{
	char *p = buf + PATH_MAX - 1, stage[TLFS_NAME_LEN + 24];
	u32 depth;
	int err = 0;

	*p = 0;
	for (depth = 0; !err && dir != s->root; depth++) {
		struct tlfs_inode_item it;
		const struct tlfs_dir_name *n;
		u64 up;

		if (staging && xa_load(&s->staged, dir)) {
			err = prepend(buf, &p, stage, snprintf(stage, sizeof(stage), "%s/%llu", s->stage, dir));
			break;
		}
		err = depth > PATH_MAX / 2 ? -ELOOP : tlfs_view_inode(view(s, new), dir, &it);
		up = err ? 0 : le64_to_cpu(it.parent);
		if (!err && (!up || up == dir))
			err = -ENOENT;
		n = err ? NULL : name_of(s, new, up, dir);
		if (!err && IS_ERR(n))
			err = PTR_ERR(n);
		if (!err)
			err = prepend(buf, &p, n->name, n->len);
		dir = up;
	}
	if (!err)
		memmove(buf, p + (*p == '/'), buf + PATH_MAX - p - (*p == '/'));
	return err;
}

static int entry_path(struct sender *s, bool new, bool staging, u64 dir, const char *name, u16 len, char *buf)
{
	int err = dir_path(s, new, staging, dir, buf);
	size_t at = strlen(buf);

	if (err)
		return err;
	if (at + len + 2 > PATH_MAX)
		return -ENAMETOOLONG;
	if (at)
		buf[at++] = '/';
	memcpy(buf + at, name, len);
	buf[at + len] = 0;
	return 0;
}

static void stage_path(struct sender *s, u64 ino, char *buf)
{
	snprintf(buf, PATH_MAX, "%s/%llu", s->stage, ino);
}

static bool dir_in(struct sender *s, bool new, u64 dir)
{
	struct tlfs_inode_item it;

	return tlfs_view_has(view(s, new), dir, &it) && S_ISDIR(le32_to_cpu(it.mode)) &&
	       !dir_path(s, new, false, dir, s->path2);
}

static int add_entry(struct entries *l, u64 dir, u64 ino, const char *name, u16 len)
{
	if (l->n == l->cap) {
		u32 cap = l->cap ? 2 * l->cap : 64;
		struct entry *more = kvmalloc_array(cap, sizeof(*more), GFP_KERNEL);

		if (!more)
			return -ENOMEM;
		if (l->n)
			memcpy(more, l->e, l->n * sizeof(*more));
		kvfree(l->e);
		l->e = more;
		l->cap = cap;
	}
	l->e[l->n] = (struct entry){ .dir = dir, .ino = ino, .len = len };
	memcpy(l->e[l->n++].name, name, len);
	return 0;
}

static bool has_pair(const struct tlfs_dir_names *l, const struct tlfs_dir_name *e)
{
	u32 i;

	for (i = 0; l && i < l->n; i++)
		if (l->e[i].ino == e->ino && l->e[i].len == e->len && !memcmp(l->e[i].name, e->name, e->len))
			return true;
	return false;
}

static int diff_names(struct sender *s, u64 dir)
{
	struct tlfs_dir_names *ol = dir_in(s, false, dir) ? listing(s, false, dir) : NULL;
	struct tlfs_dir_names *nl = dir_in(s, true, dir) ? listing(s, true, dir) : NULL;
	u32 i;
	int err = PTR_ERR_OR_ZERO(ol) ?: PTR_ERR_OR_ZERO(nl);

	for (i = 0; !err && ol && i < ol->n; i++)
		if (!has_pair(nl, &ol->e[i]))
			err = add_entry(&s->gone, dir, ol->e[i].ino, ol->e[i].name, ol->e[i].len);
	for (i = 0; !err && nl && i < nl->n; i++)
		if (!has_pair(ol, &nl->e[i]))
			err = add_entry(&s->added, dir, nl->e[i].ino, nl->e[i].name, nl->e[i].len);
	return err;
}

static int note(void *arg, const struct tlfs_key *key, const void *a, u16 asize, const void *b, u16 bsize)
{
	struct sender *s = arg;
	unsigned long bit;

	switch (key->type) {
	case TLFS_INODE_KEY:
		bit = CH_INODE;
		break;
	case TLFS_EXTENT_KEY:
		if (a && b && asize == bsize && !tlfs_extent_problem(key, a, asize) && tlfs_same_extent(a, b, asize))
			return 0;
		fallthrough;
	case TLFS_INLINE_KEY:
		bit = CH_DATA;
		break;
	case TLFS_XATTR_KEY:
		bit = CH_XATTR;
		break;
	case TLFS_DIRENT_KEY:
	case TLFS_DIRINDEX_KEY:
		bit = CH_NAMES;
		break;
	default:
		return 0;
	}
	return mark(&s->changed, key->objectid, bit);
}

static int collect(struct sender *s)
{
	unsigned long ino;
	void *entry;
	int err = tlfs_tree_diff(&tlfs_node_ops, s->fs, s->old.root.bnr, s->old.root.level, s->new.root.bnr,
				 s->new.root.level, note, s);

	xa_for_each(&s->changed, ino, entry)
		if (!err && (xa_to_value(entry) & CH_NAMES))
			err = diff_names(s, ino);
	return err;
}

static int depth_of(struct sender *s, u64 dir, u32 *depth)
{
	struct tlfs_inode_item it;

	for (*depth = 0; dir != s->root; (*depth)++) {
		int err = *depth > PATH_MAX / 2 ? -ELOOP : tlfs_view_inode(&s->new, dir, &it);

		if (err)
			return err;
		dir = le64_to_cpu(it.parent);
	}
	return 0;
}

static int by_depth(const void *a, const void *b)
{
	const struct entry *x = a, *y = b;

	return x->depth < y->depth ? -1 : x->depth > y->depth;
}

static void path_cmd2(struct sender *s, u16 cmd, const char *path, const char *path2)
{
	tlfs_stream_cmd(&s->out, cmd);
	tlfs_stream_path(&s->out, TLFS_ATTR_PATH, path);
	if (path2)
		tlfs_stream_path(&s->out, TLFS_ATTR_PATH2, path2);
}

static bool same_inode(struct sender *s, u64 ino, struct tlfs_inode_item *o, struct tlfs_inode_item *n)
{
	return s->incremental && tlfs_view_has(&s->old, ino, o) && tlfs_view_has(&s->new, ino, n) &&
	       o->generation == n->generation && ((le32_to_cpu(o->mode) ^ le32_to_cpu(n->mode)) & S_IFMT) == 0;
}

static int detach(struct sender *s)
{
	struct tlfs_inode_item o, n;
	u32 i;
	int err = 0;

	for (i = 0; !err && i < s->gone.n; i++) {
		const struct entry *e = &s->gone.e[i];

		err = entry_path(s, false, true, e->dir, e->name, e->len, s->path);
		if (err)
			break;
		if (xa_load(&s->staged, e->ino)) {
			path_cmd2(s, TLFS_CMD_UNLINK, s->path, NULL);
			continue;
		}
		stage_path(s, e->ino, s->path2);
		path_cmd2(s, TLFS_CMD_RENAME, s->path, s->path2);
		err = xa_err(xa_store(&s->staged, e->ino,
				      xa_mk_value(same_inode(s, e->ino, &o, &n) ? STAGED_LIVE : STAGED_DEAD), GFP_KERNEL));
	}
	return err ?: s->out.err;
}

static int remember(struct sender *s, u64 ino, const char *path)
{
	char *copy = kstrdup(path, GFP_KERNEL);
	int err = copy ? xa_err(xa_store(&s->made, ino, copy, GFP_KERNEL)) : -ENOMEM;

	if (err)
		kfree(copy);
	return err;
}

struct todo {
	u64 ino;
	char *path;
};

static int push(struct todo **q, u32 *n, u32 *cap, u64 ino, const char *path)
{
	if (*n == *cap) {
		u32 more = *cap ? 2 * *cap : 64;
		struct todo *bigger = kvmalloc_array(more, sizeof(**q), GFP_KERNEL);

		if (!bigger)
			return -ENOMEM;
		if (*n)
			memcpy(bigger, *q, *n * sizeof(**q));
		kvfree(*q);
		*q = bigger;
		*cap = more;
	}
	(*q)[*n].ino = ino;
	(*q)[*n].path = kstrdup(path, GFP_KERNEL);
	return (*q)[(*n)++].path ? 0 : -ENOMEM;
}

static int whole_one(struct sender *s, u64 ino, const char *path, struct todo **q, u32 *n, u32 *cap)
{
	struct tlfs_inode_item it;
	struct tlfs_dir_names *l;
	const char *before = xa_load(&s->made, ino);
	u32 i;
	int err;

	if (before) {
		path_cmd2(s, TLFS_CMD_LINK, path, before);
		return s->out.err;
	}
	err = tlfs_view_inode(&s->new, ino, &it) ?: tlfs_send_create(s, ino, &it, path) ?: remember(s, ino, path);
	if (err || !S_ISDIR(le32_to_cpu(it.mode)))
		return err ?: tlfs_send_content(s, ino, path, NULL, &it);
	err = mark(&s->whole, ino, 1) ?: mark(&s->finish, ino, 1);
	l = err ? NULL : listing(s, true, ino);
	if (IS_ERR(l))
		return PTR_ERR(l);
	for (i = 0; !err && i < l->n; i++)
		err = snprintf(s->path2, PATH_MAX, "%s/%.*s", path, l->e[i].len, l->e[i].name) >= PATH_MAX ?
			      -ENAMETOOLONG : push(q, n, cap, l->e[i].ino, s->path2);
	return err;
}

static int send_whole(struct sender *s, u64 ino, const char *path)
{
	struct todo *q = NULL;
	u32 n = 0, cap = 0, i;
	int err = push(&q, &n, &cap, ino, path);

	for (i = 0; !err && i < n; i++)
		err = whole_one(s, q[i].ino, q[i].path, &q, &n, &cap);
	for (i = 0; i < n; i++)
		kfree(q[i].path);
	kvfree(q);
	return err;
}

static bool linked_before(struct sender *s, u64 ino, const struct tlfs_inode_item *o)
{
	u64 up = le64_to_cpu(o->parent);

	return !S_ISDIR(le32_to_cpu(o->mode)) && !IS_ERR(name_of(s, false, up, ino)) && dir_in(s, false, up);
}

static int attach_one(struct sender *s, const struct entry *e)
{
	struct tlfs_inode_item o, n;
	unsigned long st = xa_to_value(xa_load(&s->staged, e->ino) ?: xa_mk_value(0));
	int err = entry_path(s, true, false, e->dir, e->name, e->len, s->path);

	if (err)
		return err;
	if (xa_load(&s->made, e->ino))
		return add_entry(&s->links, e->dir, e->ino, e->name, e->len);
	if (st == STAGED_LIVE) {
		stage_path(s, e->ino, s->path2);
		path_cmd2(s, TLFS_CMD_RENAME, s->path2, s->path);
		xa_erase(&s->staged, e->ino);
		return remember(s, e->ino, s->path);
	}
	if (!st && same_inode(s, e->ino, &o, &n))
		return linked_before(s, e->ino, &o) ? add_entry(&s->links, e->dir, e->ino, e->name, e->len) :
						      send_whole(s, e->ino, s->path);
	err = tlfs_view_inode(&s->new, e->ino, &n) ?: tlfs_send_create(s, e->ino, &n, s->path) ?:
	      remember(s, e->ino, s->path) ?: mark(&s->changed, e->ino, CH_NEW);
	if (!err && S_ISDIR(le32_to_cpu(n.mode)))
		err = mark(&s->finish, e->ino, 1);
	return err;
}

static int new_path(struct sender *s, u64 ino, const struct tlfs_inode_item *n, char *buf)
{
	const char *made = xa_load(&s->made, ino);
	const struct tlfs_dir_name *e;
	u64 up = le64_to_cpu(n->parent);

	if (made) {
		strscpy(buf, made, PATH_MAX);
		return 0;
	}
	if (ino == s->root) {
		buf[0] = 0;
		return 0;
	}
	if (S_ISDIR(le32_to_cpu(n->mode)))
		return dir_path(s, true, false, ino, buf);
	e = name_of(s, true, up, ino);
	return IS_ERR(e) ? PTR_ERR(e) : entry_path(s, true, false, up, e->name, e->len, buf);
}

static int attach(struct sender *s)
{
	struct tlfs_inode_item n;
	u32 i;
	int err = 0;

	for (i = 0; !err && i < s->added.n; i++)
		err = depth_of(s, s->added.e[i].dir, &s->added.e[i].depth);
	if (!err)
		sort(s->added.e, s->added.n, sizeof(*s->added.e), by_depth, NULL);
	for (i = 0; !err && i < s->added.n; i++)
		if (!xa_load(&s->whole, s->added.e[i].dir))
			err = attach_one(s, &s->added.e[i]);
	for (i = 0; !err && i < s->links.n; i++) {
		const struct entry *e = &s->links.e[i];

		err = entry_path(s, true, false, e->dir, e->name, e->len, s->path) ?:
		      tlfs_view_inode(&s->new, e->ino, &n) ?: new_path(s, e->ino, &n, s->path2);
		if (!err)
			path_cmd2(s, TLFS_CMD_LINK, s->path, s->path2);
	}
	return err ?: s->out.err;
}

static int update(struct sender *s)
{
	struct tlfs_inode_item o, n;
	unsigned long ino;
	void *entry;
	int err = 0;

	xa_for_each(&s->changed, ino, entry) {
		bool fresh = xa_to_value(entry) & CH_NEW, same = !fresh && same_inode(s, ino, &o, &n);

		if (fresh)
			err = tlfs_view_inode(&s->new, ino, &n);
		if (err || (!fresh && !same) || xa_load(&s->whole, ino))
			continue;
		if (S_ISDIR(le32_to_cpu(n.mode))) {
			err = mark(&s->finish, ino, 1);
			continue;
		}
		err = new_path(s, ino, &n, s->path);
		if (err == -ENOENT) {
			err = 0;
			continue;
		}
		err = err ?: tlfs_send_content(s, ino, s->path, fresh ? NULL : &o, &n);
		if (err)
			break;
	}
	return err;
}

static int finish_dirs(struct sender *s)
{
	struct tlfs_inode_item o, n;
	unsigned long ino;
	void *entry;
	int err = mark(&s->finish, s->root, 1);

	xa_for_each(&s->finish, ino, entry) {
		bool same = same_inode(s, ino, &o, &n) && !xa_load(&s->whole, ino) &&
			    !(bits_of(&s->changed, ino) & CH_NEW);

		err = err ?: (same ? 0 : tlfs_view_inode(&s->new, ino, &n)) ?: new_path(s, ino, &n, s->path);
		if (err == -ENOENT) {
			err = 0;
			continue;
		}
		if (!err && !*s->path)
			strscpy(s->path, ".", PATH_MAX);
		err = err ?: tlfs_send_content(s, ino, s->path, same ? &o : NULL, &n);
		if (err)
			break;
	}
	return err;
}

static int pick_stage(struct sender *s, u64 snap)
{
	struct tlfs_dir_names *nl = listing(s, true, s->root), *ol = s->incremental ? listing(s, false, s->root) : NULL;
	u32 i, k;

	if (IS_ERR(nl) || IS_ERR(ol))
		return IS_ERR(nl) ? PTR_ERR(nl) : PTR_ERR(ol);
	for (k = 0;; k++) {
		u16 len = snprintf(s->stage, sizeof(s->stage), ".tlfs-recv-%llu-%u", snap, k);
		bool used = false;

		for (i = 0; i < nl->n && !used; i++)
			used = nl->e[i].len == len && !memcmp(nl->e[i].name, s->stage, len);
		for (i = 0; ol && i < ol->n && !used; i++)
			used = ol->e[i].len == len && !memcmp(ol->e[i].name, s->stage, len);
		if (!used)
			return 0;
	}
}

static int send_incremental(struct sender *s, u64 snap)
{
	int err = pick_stage(s, snap) ?: collect(s);

	if (err)
		return err;
	path_cmd2(s, TLFS_CMD_MKDIR, s->stage, NULL);
	tlfs_stream_u32(&s->out, TLFS_ATTR_MODE, 0700);
	err = detach(s) ?: attach(s) ?: update(s);
	if (!err)
		path_cmd2(s, TLFS_CMD_RMTREE, s->stage, NULL);
	return err ?: finish_dirs(s);
}

static int send_full(struct sender *s)
{
	struct tlfs_dir_names *l = listing(s, true, s->root);
	u32 i;
	int err = PTR_ERR_OR_ZERO(l);

	for (i = 0; !err && i < l->n; i++) {
		snprintf(s->path, PATH_MAX, "%.*s", l->e[i].len, l->e[i].name);
		err = send_whole(s, l->e[i].ino, s->path);
	}
	return err ?: finish_dirs(s);
}

static void free_sender(struct sender *s)
{
	unsigned long id;
	void *p;
	int i;

	xa_for_each(&s->made, id, p)
		kfree(p);
	for (i = 0; i < 2; i++) {
		xa_for_each(&s->lists[i], id, p) {
			kvfree(((struct tlfs_dir_names *)p)->e);
			kfree(p);
		}
		xa_destroy(&s->lists[i]);
	}
	xa_destroy(&s->made);
	xa_destroy(&s->changed);
	xa_destroy(&s->staged);
	xa_destroy(&s->whole);
	xa_destroy(&s->finish);
	kvfree(s->gone.e);
	kvfree(s->added.e);
	kvfree(s->links.e);
	kfree(s->path);
	kfree(s->path2);
	kvfree(s->data);
}

static int run(struct sender *s, struct file *out, struct tlfs_branch *snap, struct tlfs_branch *parent)
{
	struct tlfs_inode_item it;
	int i, err;

	s->new = (struct tlfs_view){ s->fs, snap->tree.root };
	if (parent)
		s->old = (struct tlfs_view){ s->fs, parent->tree.root };
	s->incremental = parent;
	xa_init(&s->changed);
	xa_init(&s->staged);
	xa_init(&s->made);
	xa_init(&s->whole);
	xa_init(&s->finish);
	for (i = 0; i < 2; i++)
		xa_init(&s->lists[i]);
	s->path = kmalloc(PATH_MAX, GFP_KERNEL);
	s->path2 = kmalloc(PATH_MAX, GFP_KERNEL);
	s->data = kvmalloc(TLFS_STREAM_DATA_MAX, GFP_KERNEL);
	err = s->path && s->path2 && s->data ? 0 : -ENOMEM;
	if (!err && (!tlfs_view_has(&s->new, s->root, &it) || !S_ISDIR(le32_to_cpu(it.mode)) ||
		     (parent && !tlfs_view_has(&s->old, s->root, &it))))
		err = -ENOENT;
	if (!err)
		err = tlfs_stream_open(&s->out, out, parent, snap->name, snap->name_len, parent ? parent->name : "",
				       parent ? parent->name_len : 0);
	if (!err)
		err = parent ? send_incremental(s, snap->id) : send_full(s);
	if (s->out.buf)
		err = tlfs_stream_close(&s->out) ?: err;
	free_sender(s);
	return err;
}

static struct tlfs_branch *pin(struct tlfs_fs *fs, u64 id)
{
	struct tlfs_branch *br = id ? xa_load(&fs->branches, id) : NULL;

	if (!br || !READ_ONCE(br->readonly))
		return NULL;
	atomic_inc(&br->inodes);
	return br;
}

long tlfs_send_ioctl(struct file *file, struct tlfs_send_arg __user *uarg)
{
	struct tlfs_fs *fs = TLFS_FS(file_inode(file)->i_sb);
	struct tlfs_branch *snap, *parent = NULL;
	struct sender *s;
	struct tlfs_send_arg arg;
	struct file *out;
	int err;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	if (arg.flags || !S_ISDIR(file_inode(file)->i_mode))
		return -EINVAL;
	out = fget(arg.out_fd);
	if (!out)
		return -EBADF;
	mutex_lock(&fs->branch_lock);
	snap = pin(fs, arg.snap);
	parent = snap && arg.parent ? pin(fs, arg.parent) : NULL;
	if (arg.parent && snap && !parent) {
		atomic_dec(&snap->inodes);
		snap = NULL;
	}
	mutex_unlock(&fs->branch_lock);
	s = kzalloc(sizeof(*s), GFP_KERNEL);
	if (s) {
		s->fs = fs;
		s->root = file_inode(file)->i_ino;
	}
	err = !(out->f_mode & FMODE_WRITE) ? -EBADF : !snap ? -EINVAL : !s ? -ENOMEM : run(s, out, snap, parent);
	kfree(s);
	if (snap)
		atomic_dec(&snap->inodes);
	if (parent)
		atomic_dec(&parent->inodes);
	fput(out);
	return err;
}
