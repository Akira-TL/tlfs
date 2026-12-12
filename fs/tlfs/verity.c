// SPDX-License-Identifier: GPL-2.0
#include <linux/fsverity.h>
#include <linux/pagemap.h>
#include <linux/slab.h>

#include "tlfs.h"

#define CHUNK TLFS_INLINE_CHUNK

static int drop(struct tlfs_op *op, u64 ino, u8 type)
{
	struct tlfs_key after = { ino, type - 1, ~0ULL }, key;
	u8 head[16];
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

static int put_chunks(struct tlfs_op *op, u64 ino, u8 type, u64 pos, const u8 *buf, size_t len)
{
	size_t done;
	int err = 0;

	for (done = 0; !err && done < len; done += CHUNK) {
		struct tlfs_key key = { ino, type, pos + done };

		err = tlfs_op_put(op, &key, buf + done, min_t(size_t, CHUNK, len - done), true);
	}
	return err;
}

static int drop_all(struct inode *inode)
{
	struct tlfs_op op;
	int err = tlfs_op_begin(TLFS_BR(inode), &op, TLFS_RSV_DELETE | 4);

	if (err)
		return err;
	op.changed = true;
	err = drop(&op, inode->i_ino, TLFS_VERITY_KEY);
	if (!err)
		err = drop(&op, inode->i_ino, TLFS_VERITY_DESC_KEY);
	return tlfs_op_end(&op, err);
}

static __maybe_unused int begin_enable(struct file *file)
{
	struct inode *inode = file_inode(file);
	int err;

	if (TLFS_I(inode)->verity_building)
		return -EBUSY;
	if (tlfs_in_place_set(NULL, inode))
		return -EOPNOTSUPP;
	err = filemap_write_and_wait(inode->i_mapping);
	if (!err)
		err = tlfs_unline(inode);
	if (!err)
		err = drop_all(inode);
	if (!err)
		TLFS_I(inode)->verity_building = true;
	return err;
}

static __maybe_unused int write_block(struct file *file, const void *buf, u64 pos, unsigned int size)
{
	struct inode *inode = file_inode(file);
	struct tlfs_op op;
	int err = tlfs_op_begin(TLFS_BR(inode), &op, TLFS_RSV_ITEMS(2));

	if (err)
		return err;
	op.changed = true;
	return tlfs_op_end(&op, put_chunks(&op, inode->i_ino, TLFS_VERITY_KEY, pos, buf, size));
}

static __maybe_unused int end_enable(struct file *file, const void *desc, size_t desc_size, u64 tree_size)
{
	struct inode *inode = file_inode(file);
	struct tlfs_op op;
	int err;

	TLFS_I(inode)->verity_building = false;
	if (!desc)
		return drop_all(inode);
	err = tlfs_op_begin(TLFS_BR(inode), &op, TLFS_RSV_ITEMS(2));
	if (err)
		return err;
	op.changed = true;
	err = put_chunks(&op, inode->i_ino, TLFS_VERITY_DESC_KEY, 0, desc, desc_size);
	if (!err) {
		TLFS_I(inode)->verity = true;
		inode_set_ctime_current(inode);
		err = tlfs_op_write_inode(&op, inode, false);
	}
	err = tlfs_op_end(&op, err);
	if (err) {
		TLFS_I(inode)->verity = false;
		drop_all(inode);
		return err;
	}
	inode_set_flags(inode, S_VERITY, S_VERITY);
	return 0;
}

static __maybe_unused int get_descriptor(struct inode *inode, void *buf, size_t bufsize)
{
	struct tlfs_key after = { inode->i_ino, TLFS_VERITY_DESC_KEY - 1, ~0ULL }, key;
	u8 chunk[CHUNK];
	size_t total = 0;
	u16 size;
	int err;

	for (;;) {
		err = tlfs_br_next(TLFS_BR(inode), &after, &key, chunk, sizeof(chunk), &size);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) &&
				       (key.objectid != inode->i_ino || key.type != TLFS_VERITY_DESC_KEY)))
			break;
		if (err)
			return err == -EOVERFLOW ? -EUCLEAN : err;
		if (key.offset != total)
			return -EUCLEAN;
		if (bufsize && total + size > bufsize)
			return -ERANGE;
		if (bufsize)
			memcpy(buf + total, chunk, size);
		total += size;
		after = key;
	}
	return total ? total : -ENODATA;
}

static __maybe_unused struct page *read_page(struct inode *inode, pgoff_t index)
{
	struct page *page = alloc_page(GFP_NOFS);
	u32 off;

	if (!page)
		return ERR_PTR(-ENOMEM);
	for (off = 0; off < PAGE_SIZE; off += CHUNK) {
		struct tlfs_key key = { inode->i_ino, TLFS_VERITY_KEY, ((u64)index << PAGE_SHIFT) + off };
		u16 size;
		int err = tlfs_br_lookup(TLFS_BR(inode), &key, page_address(page) + off, CHUNK, &size);

		if (err == -ENOENT)
			size = 0;
		else if (err) {
			__free_page(page);
			return ERR_PTR(err == -EOVERFLOW ? -EUCLEAN : err);
		}
		memset(page_address(page) + off + size, 0, CHUNK - size);
	}
	SetPageUptodate(page);
	return page;
}

#if defined(CONFIG_FS_VERITY) && TLFS_NEW_IO
static const struct fsverity_operations verityops = {
	.begin_enable_verity = begin_enable,
	.end_enable_verity = end_enable,
	.get_verity_descriptor = get_descriptor,
	.read_merkle_tree_page = read_page,
	.write_merkle_tree_block = write_block,
};

void tlfs_verity_setup(struct super_block *sb)
{
	sb->s_vop = &verityops;
}
#else
void tlfs_verity_setup(struct super_block *sb)
{
}
#endif

long tlfs_verity_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *p = (void __user *)arg;

	switch (cmd) {
	case FS_IOC_ENABLE_VERITY:
		return fsverity_ioctl_enable(file, p);
	case FS_IOC_MEASURE_VERITY:
		return fsverity_ioctl_measure(file, p);
	case FS_IOC_READ_VERITY_METADATA:
		return fsverity_ioctl_read_metadata(file, p);
	default:
		return -ENOIOCTLCMD;
	}
}
