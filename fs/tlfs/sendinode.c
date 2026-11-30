// SPDX-License-Identifier: GPL-2.0
#include <linux/slab.h>
#include <linux/xattr.h>

#include "send.h"

#define CHUNK_BLOCKS (TLFS_STREAM_DATA_MAX / TLFS_BLOCK_SIZE)

static bool sendable(const struct tlfs_inode_item *it)
{
	return !(le64_to_cpu(it->state) & (TLFS_INODE_ENCRYPTED | TLFS_INODE_VERITY));
}

static void path_cmd(struct sender *s, u16 cmd, const char *path)
{
	tlfs_stream_cmd(&s->out, cmd);
	tlfs_stream_path(&s->out, TLFS_ATTR_PATH, path);
}

int tlfs_send_create(struct sender *s, u64 ino, const struct tlfs_inode_item *it, const char *path)
{
	umode_t mode = le32_to_cpu(it->mode);
	char *target;
	int err;

	if (!sendable(it))
		return -EOPNOTSUPP;
	if (S_ISREG(mode) || S_ISDIR(mode)) {
		path_cmd(s, S_ISREG(mode) ? TLFS_CMD_MKFILE : TLFS_CMD_MKDIR, path);
		tlfs_stream_u32(&s->out, TLFS_ATTR_MODE, mode & 07777);
	} else if (S_ISLNK(mode)) {
		err = tlfs_view_link(&s->new, ino, le64_to_cpu(it->size), &target);
		if (err)
			return err;
		path_cmd(s, TLFS_CMD_SYMLINK, path);
		tlfs_stream_path(&s->out, TLFS_ATTR_PATH2, target);
		kfree(target);
	} else {
		path_cmd(s, TLFS_CMD_MKNOD, path);
		tlfs_stream_u32(&s->out, TLFS_ATTR_MODE, mode);
		tlfs_stream_u64(&s->out, TLFS_ATTR_RDEV, le32_to_cpu(it->rdev));
	}
	return s->out.err;
}

static bool same_run(const struct tlfs_ext *a, const struct tlfs_ext *b)
{
	return a->first == b->first && a->count == b->count && a->bytenr == b->bytenr && a->disk == b->disk &&
	       a->ram == b->ram && a->skip == b->skip && a->algo == b->algo &&
	       !((a->flags ^ b->flags) & TLFS_EXTENT_FLAG_MASK);
}

static bool kept(const struct tlfs_runs *r, const struct tlfs_ext *x)
{
	u32 lo = 0, hi = r->n;

	while (lo < hi) {
		u32 mid = (lo + hi) / 2;

		if (r->runs[mid].first < x->first)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo < r->n && same_run(&r->runs[lo], x);
}

static void range_cmd(struct sender *s, u16 cmd, const char *path, u64 off, u64 len)
{
	path_cmd(s, cmd, path);
	tlfs_stream_u64(&s->out, TLFS_ATTR_OFFSET, off);
	tlfs_stream_u64(&s->out, TLFS_ATTR_SIZE, len);
}

static void write_cmd(struct sender *s, const char *path, u64 off, const void *data, u32 len)
{
	path_cmd(s, TLFS_CMD_WRITE, path);
	tlfs_stream_u64(&s->out, TLFS_ATTR_OFFSET, off);
	tlfs_stream_attr(&s->out, TLFS_ATTR_DATA, data, len);
}

static int write_run(struct sender *s, const char *path, const struct tlfs_ext *x, u64 size)
{
	u64 b, end = x->first + x->count;

	for (b = x->first; b < end && b * TLFS_BLOCK_SIZE < size && !s->out.err; b += CHUNK_BLOCKS) {
		unsigned int n = min_t(u64, CHUNK_BLOCKS, end - b);
		int err = tlfs_ext_read(s->fs, x, b, n, s->data);

		if (err)
			return err;
		write_cmd(s, path, b * TLFS_BLOCK_SIZE, s->data,
			  min_t(u64, (u64)n * TLFS_BLOCK_SIZE, size - b * TLFS_BLOCK_SIZE));
	}
	return s->out.err;
}

static void punch_gone(struct sender *s, const char *path, const struct tlfs_runs *old, const struct tlfs_runs *new,
		       u64 size)
{
	u32 i;

	for (i = 0; i < old->n; i++) {
		const struct tlfs_ext *x = &old->runs[i];
		u64 off = x->first * TLFS_BLOCK_SIZE;

		if (!(x->flags & TLFS_EXTENT_UNWRITTEN) && off < size && !kept(new, x))
			range_cmd(s, TLFS_CMD_PUNCH, path, off, min_t(u64, x->count * TLFS_BLOCK_SIZE, size - off));
	}
}

static int send_data(struct sender *s, u64 ino, const char *path, const struct tlfs_inode_item *o,
		     const struct tlfs_inode_item *n)
{
	struct tlfs_runs nr = { 0 }, orr = { 0 };
	u64 size = le64_to_cpu(n->size);
	u32 i;
	int err = tlfs_view_runs(&s->new, ino, size, &nr);

	if (!err && o)
		err = tlfs_view_runs(&s->old, ino, le64_to_cpu(o->size), &orr);
	if (!err && (!o || o->size != n->size)) {
		path_cmd(s, TLFS_CMD_TRUNCATE, path);
		tlfs_stream_u64(&s->out, TLFS_ATTR_SIZE, size);
	}
	if (!err && o)
		punch_gone(s, path, &orr, &nr, size);
	if (!err && nr.inl && (!orr.inl || orr.inl_len != nr.inl_len || memcmp(orr.inl, nr.inl, nr.inl_len)))
		write_cmd(s, path, 0, nr.inl, min_t(u64, nr.inl_len, size));
	for (i = 0; !err && i < nr.n; i++)
		if (!(nr.runs[i].flags & TLFS_EXTENT_UNWRITTEN) && !kept(&orr, &nr.runs[i]))
			err = write_run(s, path, &nr.runs[i], size);
	kvfree(nr.runs);
	kfree(nr.inl);
	kvfree(orr.runs);
	kfree(orr.inl);
	return err ?: s->out.err;
}

struct names {
	struct sender *s;
	const char *path;
	char *list;
	u32 len;
	u32 cap;
};

static int note_name(void *arg, const char *name, const void *value, u32 len)
{
	struct names *x = arg;
	u32 need = strlen(name) + 1;

	if (x->len + need > x->cap) {
		u32 cap = max(2 * x->cap, x->len + need + 256);
		char *more = kvmalloc(cap, GFP_KERNEL);

		if (!more)
			return -ENOMEM;
		if (x->len)
			memcpy(more, x->list, x->len);
		kvfree(x->list);
		x->list = more;
		x->cap = cap;
	}
	memcpy(x->list + x->len, name, need);
	x->len += need;
	return 0;
}

static bool listed(const struct names *x, const char *name)
{
	u32 at;

	for (at = 0; at < x->len; at += strlen(x->list + at) + 1)
		if (!strcmp(x->list + at, name))
			return true;
	return false;
}

static int drop_missing(void *arg, const char *name, const void *value, u32 len)
{
	struct names *x = arg;

	if (!listed(x, name)) {
		path_cmd(x->s, TLFS_CMD_RMXATTR, x->path);
		tlfs_stream_path(&x->s->out, TLFS_ATTR_XNAME, name);
	}
	return x->s->out.err;
}

static int set_xattr(void *arg, const char *name, const void *value, u32 len)
{
	struct names *x = arg;

	path_cmd(x->s, TLFS_CMD_SETXATTR, x->path);
	tlfs_stream_path(&x->s->out, TLFS_ATTR_XNAME, name);
	tlfs_stream_attr(&x->s->out, TLFS_ATTR_DATA, value, len);
	return x->s->out.err;
}

static int send_xattrs(struct sender *s, u64 ino, const char *path, bool had)
{
	struct names x = { .s = s, .path = path };
	int err = had ? tlfs_view_xattrs(&s->new, ino, note_name, &x) : 0;

	if (!err && had)
		err = tlfs_view_xattrs(&s->old, ino, drop_missing, &x);
	if (!err)
		err = tlfs_view_xattrs(&s->new, ino, set_xattr, &x);
	kvfree(x.list);
	return err;
}

static bool same_time(const struct tlfs_timespec *a, const struct tlfs_timespec *b)
{
	return a->sec == b->sec && a->nsec == b->nsec;
}

static void send_attrs(struct sender *s, const char *path, const struct tlfs_inode_item *o,
		       const struct tlfs_inode_item *n)
{
	if (!o || o->uid != n->uid || o->gid != n->gid) {
		path_cmd(s, TLFS_CMD_CHOWN, path);
		tlfs_stream_u32(&s->out, TLFS_ATTR_UID, le32_to_cpu(n->uid));
		tlfs_stream_u32(&s->out, TLFS_ATTR_GID, le32_to_cpu(n->gid));
	}
	if (!S_ISLNK(le32_to_cpu(n->mode)) && (!o || o->mode != n->mode || o->uid != n->uid || o->gid != n->gid)) {
		path_cmd(s, TLFS_CMD_CHMOD, path);
		tlfs_stream_u32(&s->out, TLFS_ATTR_MODE, le32_to_cpu(n->mode) & 07777);
	}
	if (!o || !same_time(&o->atime, &n->atime) || !same_time(&o->mtime, &n->mtime)) {
		path_cmd(s, TLFS_CMD_UTIMES, path);
		tlfs_stream_time(&s->out, TLFS_ATTR_ATIME, &n->atime);
		tlfs_stream_time(&s->out, TLFS_ATTR_MTIME, &n->mtime);
	}
}

int tlfs_send_content(struct sender *s, u64 ino, const char *path, const struct tlfs_inode_item *o,
		      const struct tlfs_inode_item *n)
{
	unsigned long bits = xa_to_value(xa_load(&s->changed, ino) ?: xa_mk_value(0));
	int err = 0;

	if (!sendable(n))
		return -EOPNOTSUPP;
	if (S_ISREG(le32_to_cpu(n->mode)) && (!o || (bits & (CH_DATA | CH_INODE))))
		err = send_data(s, ino, path, o, n);
	if (!err && (!o || (bits & CH_XATTR)))
		err = send_xattrs(s, ino, path, o);
	if (!err)
		send_attrs(s, path, o, n);
	return err ?: s->out.err;
}
