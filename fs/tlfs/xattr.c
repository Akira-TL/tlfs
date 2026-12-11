// SPDX-License-Identifier: GPL-2.0
#include <linux/capability.h>
#include <linux/slab.h>
#include <linux/xattr.h>
#include <linux/unaligned.h>

#include "tlfs.h"

#define HEAD_ROOM (sizeof(struct tlfs_xattr) + XATTR_NAME_MAX)

static u64 xattr_hash(u8 index, const char *name, u8 len)
{
	char buf[XATTR_NAME_MAX + 1];

	buf[0] = index;
	memcpy(buf + 1, name, len);
	return tlfs_name_hash(buf, len + 1) & ~0xffULL;
}

static struct tlfs_key part_key(u64 ino, u64 hash, u32 part)
{
	return (struct tlfs_key){ ino, TLFS_XATTR_KEY, hash | part };
}

static bool same_name(const u8 *head, u16 size, u8 index, const char *name, u8 len)
{
	const struct tlfs_xattr *x = (const struct tlfs_xattr *)head;

	return size == sizeof(*x) + x->name_len && x->index == index && x->name_len == len &&
	       !memcmp(x + 1, name, len);
}

static int read_value(const struct xattr_handler *handler, struct inode *inode, const char *name, void *buffer,
		      size_t size)
{
	struct tlfs_branch *br = TLFS_BR(inode);
	u8 index = handler->flags, len = strlen(name);
	u64 hash = xattr_hash(index, name, len);
	struct tlfs_key key = part_key(inode->i_ino, hash, 0);
	u8 head[HEAD_ROOM];
	u32 value_len, done = 0, part;
	u16 got;
	int err = tlfs_bare(br, inode->i_ino, TLFS_LACKS_XATTRS) ? -ENOENT :
		  tlfs_br_lookup(br, &key, head, sizeof(head), &got);

	if (err == -ENOENT || (!err && !same_name(head, got, index, name, len)))
		return -ENODATA;
	if (err)
		return err;
	value_len = le32_to_cpu(((struct tlfs_xattr *)head)->value_len);
	if (!size)
		return value_len;
	if (size < value_len)
		return -ERANGE;
	for (part = 1; done < value_len; part++) {
		key = part_key(inode->i_ino, hash, part);
		err = tlfs_br_lookup(br, &key, buffer + done, min_t(u32, value_len - done, TLFS_XATTR_PART), &got);
		if (err)
			return err == -ENOENT ? -EUCLEAN : err;
		done += got;
	}
	return value_len;
}

static bool lines_value(const char *v, size_t n, bool *on)
{
	if (n == 1 && (*v == '0' || *v == '1'))
		*on = *v == '1';
	else if ((n == 2 && !memcmp(v, "on", 2)) || (n == 3 && !memcmp(v, "off", 3)))
		*on = n == 2;
	else
		return false;
	return true;
}

static int xattr_get(const struct xattr_handler *handler, struct dentry *dentry, struct inode *inode,
		     const char *name, void *buffer, size_t size)
{
	int ret;

	down_read(&TLFS_I(inode)->xattr_sem);
	ret = read_value(handler, inode, name, buffer, size);
	up_read(&TLFS_I(inode)->xattr_sem);
	return ret;
}

static int drop_parts(struct tlfs_op *op, u64 ino, u64 hash, u32 value_len)
{
	u32 part, parts = DIV_ROUND_UP(value_len, TLFS_XATTR_PART);
	int err = 0;

	for (part = 0; !err && part <= parts; part++) {
		struct tlfs_key key = part_key(ino, hash, part);

		err = tlfs_op_delete(op, &key);
		if (err == -ENOENT)
			err = 0;
	}
	return err;
}

static int put_parts(struct tlfs_op *op, u64 ino, u64 hash, u8 index, const char *name, u8 len, const void *value,
		     u32 value_len)
{
	u8 head[HEAD_ROOM];
	struct tlfs_xattr *x = (struct tlfs_xattr *)head;
	struct tlfs_key key = part_key(ino, hash, 0);
	u32 done, part;
	int err;

	*x = (struct tlfs_xattr){ .index = index, .name_len = len, .value_len = cpu_to_le32(value_len) };
	memcpy(x + 1, name, len);
	err = tlfs_op_put(op, &key, head, sizeof(*x) + len, false);
	for (done = 0, part = 1; !err && done < value_len; part++) {
		u32 n = min_t(u32, value_len - done, TLFS_XATTR_PART);

		key = part_key(ino, hash, part);
		err = tlfs_op_put(op, &key, value + done, n, false);
		done += n;
	}
	return err;
}

static int xattr_set(const struct xattr_handler *handler, struct mnt_idmap *idmap, struct dentry *dentry,
		     struct inode *inode, const char *name, const void *value, size_t size, int flags)
{
	u8 index = handler->flags, len = strlen(name);
	u64 hash = xattr_hash(index, name, len);
	struct tlfs_key key = part_key(inode->i_ino, hash, 0);
	u8 head[HEAD_ROOM];
	struct tlfs_op op;
	bool exists, on;
	u16 got;
	int err;

	if (value) {
		err = tlfs_meta_space(TLFS_FS(inode->i_sb));
		if (err)
			return err;
	}
	if (len == 0 || size > XATTR_SIZE_MAX)
		return len ? -E2BIG : -EINVAL;
	if (index == TLFS_XATTR_USER && !strcmp(name, TLFS_LINES_XATTR) && value && !lines_value(value, size, &on))
		return -EINVAL;
	down_write(&TLFS_I(inode)->xattr_sem);
	err = tlfs_op_begin(TLFS_BR(inode), &op);
	if (err) {
		up_write(&TLFS_I(inode)->xattr_sem);
		return err;
	}
	err = tlfs_op_lookup(&op, &key, head, sizeof(head), &got);
	exists = !err;
	if (err == -ENOENT)
		err = 0;
	if (!err && exists && !same_name(head, got, index, name, len))
		err = -ENOSPC;
	else if (!err && exists && (flags & XATTR_CREATE))
		err = -EEXIST;
	else if (!err && !exists && ((flags & XATTR_REPLACE) || !value))
		err = -ENODATA;
	if (!err && exists)
		err = drop_parts(&op, inode->i_ino, hash, le32_to_cpu(((struct tlfs_xattr *)head)->value_len));
	if (!err && value)
		err = put_parts(&op, inode->i_ino, hash, index, name, len, value, size);
	if (!err) {
		tlfs_log_needs_commit(op.br, inode);
		inode->i_flags &= ~S_NOSEC;
		inode_set_ctime_current(inode);
		err = tlfs_op_write_inode(&op, inode, false);
	}
	err = tlfs_op_end(&op, err);
	up_write(&TLFS_I(inode)->xattr_sem);
	return err;
}

static const char *const prefixes[] = { NULL, XATTR_USER_PREFIX, XATTR_TRUSTED_PREFIX, XATTR_SECURITY_PREFIX };

const char *tlfs_xattr_prefix(u8 index)
{
	return index && index < ARRAY_SIZE(prefixes) ? prefixes[index] : NULL;
}

static ssize_t list_names(struct inode *inode, char *buffer, size_t size)
{
	struct tlfs_key after = { inode->i_ino, TLFS_XATTR_KEY - 1, ~0ULL }, key;
	u8 head[HEAD_ROOM];
	size_t total = 0;
	u16 got;
	int err;

	for (;;) {
		const struct tlfs_xattr *x = (const struct tlfs_xattr *)head;
		size_t plen, need;

		err = tlfs_br_next(TLFS_BR(inode), &after, &key, head, sizeof(head), &got);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) &&
				       (key.objectid != inode->i_ino || key.type != TLFS_XATTR_KEY)))
			break;
		if (err && err != -EOVERFLOW)
			return err;
		after = key;
		if ((key.offset & 0xff) || err == -EOVERFLOW)
			continue;
		if (got < sizeof(*x) || got != sizeof(*x) + x->name_len || !x->index || x->index > 3)
			return -EUCLEAN;
		if (x->index == TLFS_XATTR_TRUSTED && !capable(CAP_SYS_ADMIN))
			continue;
		plen = strlen(prefixes[x->index]);
		need = plen + x->name_len + 1;
		if (buffer) {
			if (total + need > size)
				return -ERANGE;
			memcpy(buffer + total, prefixes[x->index], plen);
			memcpy(buffer + total + plen, x + 1, x->name_len);
			buffer[total + plen + x->name_len] = 0;
		}
		total += need;
	}
	return total;
}

ssize_t tlfs_listxattr(struct dentry *dentry, char *buffer, size_t size)
{
	struct inode *inode = d_inode(dentry);
	ssize_t ret;

	down_read(&TLFS_I(inode)->xattr_sem);
	ret = list_names(inode, buffer, size);
	up_read(&TLFS_I(inode)->xattr_sem);
	return ret;
}

static bool trusted_list(struct dentry *dentry)
{
	return capable(CAP_SYS_ADMIN);
}

static const struct xattr_handler user_handler = {
	.prefix = XATTR_USER_PREFIX, .flags = TLFS_XATTR_USER, .get = xattr_get, .set = xattr_set,
};

static const struct xattr_handler trusted_handler = {
	.prefix = XATTR_TRUSTED_PREFIX, .flags = TLFS_XATTR_TRUSTED, .list = trusted_list,
	.get = xattr_get, .set = xattr_set,
};

static const struct xattr_handler security_handler = {
	.prefix = XATTR_SECURITY_PREFIX, .flags = TLFS_XATTR_SECURITY, .get = xattr_get, .set = xattr_set,
};

const struct xattr_handler * const tlfs_xattr_handlers[] = {
	&user_handler, &trusted_handler, &security_handler, NULL,
};

bool tlfs_lines_off(struct inode *inode)
{
	char v[4];
	ssize_t n;
	bool on;

	down_read(&TLFS_I(inode)->xattr_sem);
	n = read_value(&user_handler, inode, TLFS_LINES_XATTR, v, sizeof(v));
	up_read(&TLFS_I(inode)->xattr_sem);
	return n > 0 && lines_value(v, n, &on) && !on;
}

const u8 tlfs_side_item_types[TLFS_SIDE_TYPES] = { TLFS_XATTR_KEY, TLFS_VERITY_KEY, TLFS_VERITY_DESC_KEY };

static int drop_type(struct tlfs_op *op, u64 ino, u8 type)
{
	struct tlfs_key after = { ino, type - 1, ~0ULL }, key;
	u8 head[HEAD_ROOM];
	u16 got;
	int err;

	for (;;) {
		err = tlfs_op_next(op, &after, &key, head, sizeof(head), &got);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) && (key.objectid != ino || key.type != type)))
			return 0;
		if (err && err != -EOVERFLOW)
			return err;
		err = tlfs_op_delete(op, &key);
		if (err)
			return err;
	}
}

int tlfs_op_replace_side_items(struct tlfs_op *op, u64 ino, const u8 *packed, u32 len)
{
	u32 pos = 0;
	int i, err = 0;

	for (i = 0; !err && i < TLFS_SIDE_TYPES; i++)
		err = drop_type(op, ino, tlfs_side_item_types[i]);
	while (!err && pos + 11 <= len) {
		struct tlfs_key key = { ino, packed[pos], get_unaligned_le64(packed + pos + 1) };
		u16 size = get_unaligned_le16(packed + pos + 9);

		err = pos + 11 + size > len ? -EUCLEAN : tlfs_op_put(op, &key, packed + pos + 11, size, false);
		pos += 11 + size;
	}
	return err;
}
