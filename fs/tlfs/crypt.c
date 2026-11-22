// SPDX-License-Identifier: GPL-2.0
#include <linux/bio.h>
#include <linux/iomap.h>
#include <linux/pagemap.h>
#include <linux/slab.h>

#include "tlfs.h"

static int __maybe_unused get_context(struct inode *inode, void *ctx, size_t len)
{
	struct tlfs_key key = { inode->i_ino, TLFS_CRYPT_KEY, 0 };
	u16 size;
	int err = tlfs_br_lookup(TLFS_BR(inode), &key, ctx, len, &size);

	if (err == -ENOENT)
		return -ENODATA;
	if (err == -EOVERFLOW)
		return -ERANGE;
	return err ? err : size;
}

static int put_context(struct tlfs_op *op, struct inode *inode, const void *ctx, size_t len)
{
	struct tlfs_key key = { inode->i_ino, TLFS_CRYPT_KEY, 0 };
	int err = tlfs_op_put(op, &key, ctx, len, true);

	if (err)
		return err;
	TLFS_I(inode)->encrypted = true;
	inode_set_flags(inode, S_ENCRYPTED, S_ENCRYPTED);
	return tlfs_op_write_inode(op, inode, false);
}

static int __maybe_unused set_context(struct inode *inode, const void *ctx, size_t len, void *fs_data)
{
	struct tlfs_op op;
	int err;

	if (len > TLFS_CRYPT_CONTEXT_MAX)
		return -EINVAL;
	if (fs_data)
		return put_context(fs_data, inode, ctx, len);
	if (inode->i_ino == TLFS_ROOT_INO || TLFS_I(inode)->worktree)
		return -EPERM;
	err = tlfs_op_begin(TLFS_BR(inode), &op);
	if (err)
		return err;
	op.changed = true;
	return tlfs_op_end(&op, put_context(&op, inode, ctx, len));
}

static bool __maybe_unused empty_dir(struct inode *inode)
{
	return !inode->i_size;
}

static bool __maybe_unused has_stable_inodes(struct super_block *sb)
{
	return true;
}

#ifdef CONFIG_FS_ENCRYPTION
static const struct fscrypt_operations cryptops = {
	.inode_info_offs = (int)offsetof(struct tlfs_inode, crypt_info) - (int)offsetof(struct tlfs_inode, vfs),
	.is_block_based = 1,
	.legacy_key_prefix = "tlfs:",
	.get_context = get_context,
	.set_context = set_context,
	.empty_dir = empty_dir,
	.has_stable_inodes = has_stable_inodes,
};

void tlfs_crypt_setup(struct super_block *sb)
{
	fscrypt_set_ops(sb, &cryptops);
}
#else
void tlfs_crypt_setup(struct super_block *sb)
{
}
#endif

static void submit_read(const struct iomap_iter *iter, struct iomap_read_folio_ctx *ctx)
{
	iomap_bio_read_ops.submit_read(iter, ctx);
}

static int read_range(const struct iomap_iter *iter, struct iomap_read_folio_ctx *ctx, size_t len)
{
	struct bio *bio = ctx->read_ctx;
	int err;

	if (bio && !fscrypt_mergeable_bio(bio, iter->inode, iter->pos)) {
		submit_read(iter, ctx);
		bio = NULL;
	}
	err = iomap_bio_read_folio_range(iter, ctx, len);
	if (!err && ctx->read_ctx && ctx->read_ctx != bio)
		fscrypt_set_bio_crypt_ctx(ctx->read_ctx, iter->inode, iter->pos, GFP_NOFS);
	return err;
}

static const struct iomap_read_ops read_ops = {
	.read_folio_range = read_range,
	.submit_read = submit_read,
};

void tlfs_crypt_read_folio(struct folio *folio, const struct iomap_ops *ops)
{
	struct iomap_read_folio_ctx ctx = { .ops = &read_ops, .cur_folio = folio };

	iomap_read_folio(ops, &ctx, NULL);
}

void tlfs_crypt_readahead(struct readahead_control *rac, const struct iomap_ops *ops)
{
	struct iomap_read_folio_ctx ctx = { .ops = &read_ops, .rac = rac };

	iomap_readahead(ops, &ctx, NULL);
}

static int find_nokey(struct inode *dir, struct tlfs_fname *n)
{
	struct tlfs_key key = { dir->i_ino, TLFS_DIRENT_KEY, ((u64)n->f.hash << 32) | n->f.minor_hash };
	const struct tlfs_dirent *de;
	const char *name;
	u16 size, pos = 0;
	u8 *buf = kmalloc(TLFS_MAX_ITEM, GFP_NOFS);
	int err = buf ? tlfs_br_lookup(TLFS_BR(dir), &key, buf, TLFS_MAX_ITEM, &size) : -ENOMEM;

	while (!err) {
		err = tlfs_dirent_next(buf, size, &pos, &de, &name);
		if (err != 1) {
			err = err ? -EUCLEAN : -ENOENT;
			break;
		}
		err = 0;
		if (fscrypt_match_name(&n->f, name, le16_to_cpu(de->name_len))) {
			memcpy(n->buf, name, le16_to_cpu(de->name_len));
			n->q = (struct qstr)QSTR_INIT(n->buf, le16_to_cpu(de->name_len));
			break;
		}
	}
	kfree(buf);
	return err == -EOVERFLOW ? -EUCLEAN : err;
}

static int disk_name(struct inode *dir, struct tlfs_fname *n)
{
	int err;

	if (n->f.disk_name.name) {
		n->q = (struct qstr)QSTR_INIT(n->f.disk_name.name, n->f.disk_name.len);
		return 0;
	}
	err = find_nokey(dir, n);
	if (err)
		fscrypt_free_filename(&n->f);
	return err;
}

int tlfs_fname_setup(struct inode *dir, const struct qstr *name, int lookup, struct tlfs_fname *n)
{
	int err = fscrypt_setup_filename(dir, name, lookup, &n->f);

	return err ? err : disk_name(dir, n);
}

int tlfs_fname_lookup(struct inode *dir, struct dentry *dentry, struct tlfs_fname *n)
{
	int err = fscrypt_prepare_lookup(dir, dentry, &n->f);

	return err ? err : disk_name(dir, n);
}

void tlfs_fname_free(struct tlfs_fname *n)
{
	fscrypt_free_filename(&n->f);
}

int tlfs_fname_show(struct inode *dir, const char *name, u16 len, struct fscrypt_str *out)
{
	struct fscrypt_str in = FSTR_INIT((char *)name, len);
	u64 hash = tlfs_name_hash(name, len);

	return fscrypt_fname_disk_to_usr(dir, hash >> 32, (u32)hash, &in, out);
}

static const char *get_link(struct dentry *dentry, struct inode *inode, struct delayed_call *done)
{
	const char *link;
	char *raw;
	int err;

	if (!dentry)
		return ERR_PTR(-ECHILD);
	err = tlfs_read_link(inode, &raw);
	if (err)
		return ERR_PTR(err);
	link = fscrypt_get_symlink(inode, raw, inode->i_size + 1, done);
	kfree(raw);
	return link;
}

static int symlink_getattr(struct mnt_idmap *idmap, const struct path *path, struct kstat *stat, u32 mask,
			   unsigned int flags)
{
	int err = tlfs_getattr(idmap, path, stat, mask, flags);

	return err ? err : fscrypt_symlink_getattr(path, stat);
}

const struct inode_operations tlfs_crypt_symlink_inode_operations = {
	.get_link = get_link,
	.setattr = tlfs_setattr,
	.getattr = symlink_getattr,
	.listxattr = tlfs_listxattr,
};

long tlfs_crypt_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *p = (void __user *)arg;

	switch (cmd) {
	case FS_IOC_SET_ENCRYPTION_POLICY:
		return fscrypt_ioctl_set_policy(file, p);
	case FS_IOC_GET_ENCRYPTION_POLICY:
		return fscrypt_ioctl_get_policy(file, p);
	case FS_IOC_GET_ENCRYPTION_POLICY_EX:
		return fscrypt_ioctl_get_policy_ex(file, p);
	case FS_IOC_ADD_ENCRYPTION_KEY:
		return fscrypt_ioctl_add_key(file, p);
	case FS_IOC_REMOVE_ENCRYPTION_KEY:
		return fscrypt_ioctl_remove_key(file, p);
	case FS_IOC_REMOVE_ENCRYPTION_KEY_ALL_USERS:
		return fscrypt_ioctl_remove_key_all_users(file, p);
	case FS_IOC_GET_ENCRYPTION_KEY_STATUS:
		return fscrypt_ioctl_get_key_status(file, p);
	case FS_IOC_GET_ENCRYPTION_NONCE:
		return fscrypt_ioctl_get_nonce(file, p);
	default:
		return -ENOIOCTLCMD;
	}
}
