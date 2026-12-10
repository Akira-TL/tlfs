// SPDX-License-Identifier: GPL-2.0
#include <linux/slab.h>
#include <linux/xattr.h>

#include "tlfs.h"

int tlfs_view_lookup(const struct tlfs_view *v, const struct tlfs_key *key, void *out, u16 room, u16 *size)
{
	if (v->live)
		return tlfs_br_lookup(v->live, key, out, room, size);
	return tlfs_tree_lookup(&tlfs_node_ops, v->fs, v->root.bnr, v->root.level, key, out, room, size);
}

int tlfs_view_next(const struct tlfs_view *v, const struct tlfs_key *after, struct tlfs_key *key, void *out, u16 room,
		     u16 *size)
{
	if (v->live)
		return tlfs_br_next(v->live, after, key, out, room, size);
	return tlfs_tree_next(&tlfs_node_ops, v->fs, v->root.bnr, v->root.level, after, key, out, room, size);
}

int tlfs_view_inode(const struct tlfs_view *v, u64 ino, struct tlfs_inode_item *it)
{
	struct tlfs_key key = { ino, TLFS_INODE_KEY, 0 };
	u16 size;
	int err = tlfs_view_lookup(v, &key, it, sizeof(*it), &size);

	return !err && size != sizeof(*it) ? -EUCLEAN : err;
}

bool tlfs_view_has(const struct tlfs_view *v, u64 ino, struct tlfs_inode_item *it)
{
	return !tlfs_view_inode(v, ino, it) && le32_to_cpu(it->nlink);
}

static int add_name(struct tlfs_dir_names *l, const char *name, u16 len, u64 ino)
{
	if (l->n == l->cap) {
		struct tlfs_dir_name *more = kvmalloc_array(l->cap ? l->cap * 2 : 32, sizeof(*more), GFP_KERNEL);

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

int tlfs_view_names(const struct tlfs_view *v, u64 dir, struct tlfs_dir_names *l)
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

		err = tlfs_view_next(v, &after, &key, buf, room, &size);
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

u64 tlfs_dir_names_find(const struct tlfs_dir_names *l, const char *name, u16 len)
{
	u32 i;

	for (i = 0; i < l->n; i++)
		if (l->e[i].len == len && !memcmp(l->e[i].name, name, len))
			return l->e[i].ino;
	return 0;
}

static int view_get(const void *src, const struct tlfs_key *key, void *out, u16 room, u16 *size)
{
	return tlfs_view_lookup(src, key, out, room, size);
}

int tlfs_view_runs(const struct tlfs_view *v, u64 ino, u64 size, struct tlfs_runs *r)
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
		err = tlfs_view_next(v, &after, &key, &ext, sizeof(ext), &sz);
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

int tlfs_view_link(const struct tlfs_view *v, u64 ino, u64 len, char **out)
{
	char *target = kmalloc(len + 1, GFP_KERNEL);
	u64 done = 0, chunk;
	int err = target ? 0 : -ENOMEM;

	for (chunk = 0; !err && done < len; chunk++) {
		struct tlfs_key key = { ino, TLFS_INLINE_KEY, chunk };
		u16 size;

		err = tlfs_view_lookup(v, &key, target + done, min_t(u64, len - done, TLFS_INLINE_CHUNK), &size);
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

static int read_value(const struct tlfs_view *v, u64 ino, u64 hash, u8 *value, u32 len)
{
	u32 done = 0, part;

	for (part = 1; done < len; part++) {
		struct tlfs_key key = { ino, TLFS_XATTR_KEY, hash | part };
		u16 got;
		int err = tlfs_view_lookup(v, &key, value + done, min_t(u32, len - done, TLFS_XATTR_PART), &got);

		if (err)
			return err == -ENOENT ? -EUCLEAN : err;
		done += got;
	}
	return 0;
}

int tlfs_view_xattrs(const struct tlfs_view *v, u64 ino, tlfs_xattr_fn fn, void *arg)
{
	struct tlfs_key after = { ino, TLFS_XATTR_KEY - 1, ~0ULL }, key;
	u8 head[sizeof(struct tlfs_xattr) + XATTR_NAME_MAX];
	const struct tlfs_xattr *x = (const struct tlfs_xattr *)head;
	char name[XATTR_NAME_MAX + 1];
	int err;

	for (;;) {
		const char *prefix;
		u32 len;
		u8 *value;
		u16 got;

		err = tlfs_view_next(v, &after, &key, head, sizeof(head), &got);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) &&
				       (key.objectid != ino || key.type != TLFS_XATTR_KEY)))
			return 0;
		if (err && err != -EOVERFLOW)
			return err;
		after = key;
		if (key.offset & 0xff)
			continue;
		prefix = tlfs_xattr_prefix(x->index);
		if (err || got != sizeof(*x) + x->name_len || !prefix || strlen(prefix) + x->name_len > XATTR_NAME_MAX)
			return -EUCLEAN;
		scnprintf(name, sizeof(name), "%s%.*s", prefix, x->name_len, (const char *)(x + 1));
		len = le32_to_cpu(x->value_len);
		value = kvmalloc(len ?: 1, GFP_KERNEL);
		err = value ? read_value(v, ino, key.offset, value, len) : -ENOMEM;
		if (!err)
			err = fn(arg, name, value, len);
		kvfree(value);
		if (err)
			return err;
	}
}

bool tlfs_same_extent(const struct tlfs_zextent *x, const struct tlfs_zextent *y, u16 size)
{
	return x->ext.bytenr == y->ext.bytenr && x->ext.blocks == y->ext.blocks &&
	       ((le64_to_cpu(x->ext.flags) ^ le64_to_cpu(y->ext.flags)) & TLFS_EXTENT_FLAG_MASK) == 0 &&
	       (size == sizeof(x->ext) || !memcmp(&x->disk_blocks, &y->disk_blocks, size - sizeof(x->ext)));
}
