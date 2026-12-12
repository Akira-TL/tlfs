// SPDX-License-Identifier: GPL-2.0
#include <linux/highmem.h>
#include <linux/pagemap.h>
#include "tlfs.h"

#define INLINE_CHUNKS (TLFS_INLINE_MAX / TLFS_INLINE_CHUNK)

int tlfs_br_get(const void *src, const struct tlfs_key *key, void *out, u16 room, u16 *size)
{
	return tlfs_br_lookup((struct tlfs_branch *)src, key, out, room, size);
}

static int op_get(const void *src, const struct tlfs_key *key, void *out, u16 room, u16 *size)
{
	return tlfs_op_lookup((struct tlfs_op *)src, key, out, room, size);
}

int tlfs_inline_read(tlfs_lookup_fn get, const void *src, u64 oid, void *buf, u64 *born)
{
	struct tlfs_key key = { oid, TLFS_INLINE_KEY, TLFS_INLINE_BORN };
	u16 size, len = 0;
	__le64 b;
	int err = get(src, &key, &b, sizeof(b), &size);

	if (!err && size != sizeof(b))
		err = -EUCLEAN;
	if (err)
		return err == -EOVERFLOW ? -EUCLEAN : err;
	if (born)
		*born = le64_to_cpu(b);
	for (key.offset = 0; key.offset < INLINE_CHUNKS; key.offset++) {
		err = get(src, &key, buf + len, TLFS_INLINE_CHUNK, &size);
		if (err == -ENOENT)
			break;
		if (err)
			return err == -EOVERFLOW ? -EUCLEAN : err;
		len += size;
		if (size < TLFS_INLINE_CHUNK)
			break;
	}
	return len;
}

int tlfs_inline_load(struct tlfs_branch *br, struct tlfs_op *op, u64 oid, void *buf, u64 *born)
{
	return op ? tlfs_inline_read(op_get, op, oid, buf, born) : tlfs_inline_read(tlfs_br_get, br, oid, buf, born);
}

int tlfs_runs_inline(tlfs_lookup_fn get, const void *src, u64 oid, struct tlfs_runs *r)
{
	int len;

	r->inl = kmalloc(TLFS_INLINE_MAX, GFP_KERNEL);
	if (!r->inl)
		return -ENOMEM;
	len = tlfs_inline_read(get, src, oid, r->inl, NULL);
	if (len >= 0) {
		r->inl_len = len;
		return 0;
	}
	kfree(r->inl);
	r->inl = NULL;
	return len == -ENOENT ? 0 : len;
}

int tlfs_op_drop_inline(struct tlfs_op *op, u64 oid)
{
	struct tlfs_key key = { oid, TLFS_INLINE_KEY, TLFS_INLINE_BORN };
	int err = tlfs_op_delete(op, &key);

	for (key.offset = 0; !err && key.offset < INLINE_CHUNKS; key.offset++)
		err = tlfs_op_delete(op, &key);
	return err == -ENOENT ? 0 : err;
}

int tlfs_op_put_inline(struct tlfs_op *op, u64 oid, const void *data, u16 len, u64 born)
{
	struct tlfs_batch_item items[INLINE_CHUNKS + 1];
	__le64 b = cpu_to_le64(born);
	unsigned int n = 0;
	u16 done;

	for (done = 0; done < len; done += TLFS_INLINE_CHUNK, n++)
		items[n] = (struct tlfs_batch_item){ .key = { oid, TLFS_INLINE_KEY, n }, .data = data + done,
						     .size = min_t(u16, len - done, TLFS_INLINE_CHUNK) };
	items[n++] = (struct tlfs_batch_item){ .key = { oid, TLFS_INLINE_KEY, TLFS_INLINE_BORN }, .data = &b,
					       .size = sizeof(b) };
	return tlfs_op_batch(op, items, n);
}

static int with_buffer(struct tlfs_op *op, u64 oid, int (*fn)(struct tlfs_op *op, void *buf, int len, u64 born,
							       void *arg), void *arg)
{
	void *buf = kmalloc(TLFS_INLINE_MAX, GFP_NOFS);
	u64 born;
	int len, err;

	if (!buf)
		return -ENOMEM;
	len = tlfs_inline_load(op->br, op, oid, buf, &born);
	err = len < 0 ? len : fn(op, buf, len, born, arg);
	kfree(buf);
	return err == -ENOENT ? 0 : err;
}

static int keep(struct tlfs_op *op, void *buf, int len, u64 born, void *arg)
{
	struct inode *inode = arg;
	struct tlfs_inode *ti = TLFS_I(inode);
	int err;

	if (!ti->versions || born > ti->versions)
		return 0;
	err = tlfs_op_put_inline(op, ti->history, buf, len, born);
	if (!err)
		tlfs_note_kept(op, inode, 0);
	return err;
}

int tlfs_op_clear_inline(struct tlfs_op *op, struct inode *inode)
{
	struct tlfs_inode *ti = TLFS_I(inode);
	int err;

	if (!ti->inlined)
		return 0;
	err = with_buffer(op, inode->i_ino, keep, inode);
	if (!err)
		err = tlfs_op_drop_inline(op, inode->i_ino);
	if (err)
		return err;
	ti->inlined = false;
	atomic64_inc(&ti->map_seq);
	return 0;
}

int tlfs_op_set_inline(struct tlfs_op *op, struct inode *inode, const void *data, u16 len)
{
	struct tlfs_inode *ti = TLFS_I(inode);
	int err = tlfs_set_range(op, inode, 0, 1, 0, 0);

	if (!err)
		err = tlfs_op_put_inline(op, inode->i_ino, data, len, ti->versions + 1);
	if (err)
		return err;
	ti->inlined = true;
	atomic64_inc(&ti->map_seq);
	if (tlfs_set_feature(op->fs, &op->fs->super.feature_incompat, TLFS_FEATURE_INCOMPAT_INLINE))
		op->fs->names_lost = true;
	return 0;
}

static int trim(struct tlfs_op *op, void *buf, int len, u64 born, void *arg)
{
	struct inode *inode = arg;
	u64 size = i_size_read(inode);

	return len > size ? tlfs_op_set_inline(op, inode, buf, size) : 0;
}

int tlfs_op_trim_inline(struct tlfs_op *op, struct inode *inode, u64 size)
{
	if (!TLFS_I(inode)->inlined)
		return 0;
	return size ? with_buffer(op, inode->i_ino, trim, inode) : tlfs_op_clear_inline(op, inode);
}

struct copy_arg {
	u64 to;
	u64 version;
};

static int copy(struct tlfs_op *op, void *buf, int len, u64 born, void *arg)
{
	const struct copy_arg *c = arg;

	return born > c->version ? 0 : tlfs_op_put_inline(op, c->to, buf, len, born);
}

int tlfs_op_copy_inline(struct tlfs_op *op, u64 from, u64 to, u64 version)
{
	struct copy_arg c = { to, version };

	return with_buffer(op, from, copy, &c);
}

int tlfs_op_restamp_inline(struct tlfs_op *op, u64 oid, u64 born)
{
	struct tlfs_key key = { oid, TLFS_INLINE_KEY, TLFS_INLINE_BORN };
	__le64 b = cpu_to_le64(born), old;
	u16 size;
	int err = tlfs_op_lookup(op, &key, &old, sizeof(old), &size);

	if (err == -ENOENT)
		return 0;
	return err ? err : tlfs_op_put(op, &key, &b, sizeof(b), true);
}

bool tlfs_may_inline(struct inode *inode, u64 pos, u64 end_pos)
{
	struct tlfs_inode *ti = TLFS_I(inode);

	return !pos && end_pos <= TLFS_INLINE_MAX && S_ISREG(inode->i_mode) && !IS_ENCRYPTED(inode) &&
	       !IS_VERITY(inode) && !tlfs_in_place_set(NULL, inode) && !test_bit(TLFS_NO_INLINE, &ti->state);
}

int tlfs_writeback_inline(struct inode *inode, struct folio *folio, u64 size)
{
	struct tlfs_inode *ti = TLFS_I(inode);
	void *buf = kmalloc(size, GFP_NOFS);
	struct tlfs_op op;
	int err = buf ? tlfs_op_begin_shared(TLFS_BR(inode), &op, TLFS_RSV_FORCE | 2, inode, NULL) : -ENOMEM;

	if (!err) {
		memcpy_from_folio(buf, folio, 0, size);
		err = tlfs_op_set_inline(&op, inode, buf, size);
		if (!err) {
			ti->disk_size = max(ti->disk_size, size);
			err = tlfs_op_write_inode(&op, inode, false);
		}
		err = tlfs_op_end(&op, err);
	}
	kfree(buf);
	tlfs_unpend(inode, 0, 1);
	return err;
}

int tlfs_unline(struct inode *inode)
{
	struct tlfs_inode *ti = TLFS_I(inode);
	struct folio *folio;
	int err;

	set_bit(TLFS_NO_INLINE, &ti->state);
	smp_mb__after_atomic();
	folio = filemap_lock_folio(inode->i_mapping, 0);
	if (!IS_ERR(folio)) {
		folio_unlock(folio);
		folio_put(folio);
	}
	if (!READ_ONCE(ti->inlined))
		return 0;
	folio = read_mapping_folio(inode->i_mapping, 0, NULL);
	err = PTR_ERR_OR_ZERO(folio);
	if (!err) {
		folio_lock(folio);
		folio_mark_dirty(folio);
		folio_unlock(folio);
		folio_put(folio);
		err = filemap_write_and_wait_range(inode->i_mapping, 0, TLFS_BLOCK_SIZE - 1);
	}
	return !err && READ_ONCE(ti->inlined) ? -EIO : err;
}
