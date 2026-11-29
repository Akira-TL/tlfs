// SPDX-License-Identifier: GPL-2.0
#include <linux/slab.h>

#include "tlfs.h"

struct entry {
	u64 ino;
	u64 index;
	u8 type;
};

static struct tlfs_key hash_key(struct inode *dir, const struct qstr *name)
{
	return (struct tlfs_key){ dir->i_ino, TLFS_DIRENT_KEY, tlfs_name_hash(name->name, name->len) };
}

static int read_hash_item(struct tlfs_op *op, struct inode *dir, const struct qstr *name, u8 *buf, u16 *size)
{
	struct tlfs_key key = hash_key(dir, name);
	int err;

	if (op)
		err = tlfs_op_lookup(op, &key, buf, TLFS_MAX_ITEM, size);
	else
		err = tlfs_br_lookup(TLFS_BR(dir), &key, buf, TLFS_MAX_ITEM, size);
	return err == -EOVERFLOW ? -EUCLEAN : err;
}

static int find_entry(struct tlfs_op *op, struct inode *dir, const struct qstr *name, u8 *buf, struct entry *e,
		      u16 *size, u16 *at)
{
	const struct tlfs_dirent *de;
	int err = read_hash_item(op, dir, name, buf, size);

	if (!err)
		err = tlfs_dirent_find(buf, *size, name->name, name->len, at);
	if (err)
		return err;
	de = (const struct tlfs_dirent *)(buf + *at);
	e->ino = le64_to_cpu(de->ino);
	e->index = le64_to_cpu(de->index);
	e->type = de->type;
	return 0;
}

static int taken(struct inode *dir, const struct qstr *name, u8 *buf)
{
	struct entry e;
	u16 size, at;
	int err = find_entry(NULL, dir, name, buf, &e, &size, &at);

	return err == -ENOENT ? 0 : err ?: -EEXIST;
}

static void names_changed(struct tlfs_op *op, struct inode *inode)
{
	if (inode && xa_is_err(xa_store(&op->br->name_changed, inode->i_ino, xa_mk_value(1), GFP_NOFS)))
		op->fs->names_lost = true;
}

#define PENDING_BATCH 256
#define PENDING_MAX 8192

struct pending_dir {
	struct xarray entries;
};

struct pending_dirent {
	u16 len;
	u8 data[];
};

static void forget_if_empty(struct tlfs_branch *br, u64 dir, struct pending_dir *pd)
{
	if (!xa_empty(&pd->entries))
		return;
	xa_erase(&br->dir_pending, dir);
	kfree(pd);
}

static int delay_index_locked(struct tlfs_op *op, u64 dir, u64 seq, const u8 *dirent, u16 len)
{
	struct tlfs_branch *br = op->br;
	struct pending_dir *pd = xa_load(&br->dir_pending, dir);
	struct pending_dirent *e;
	int err;

	if (!pd) {
		pd = kmalloc(sizeof(*pd), GFP_NOFS);
		if (!pd)
			return -ENOMEM;
		xa_init(&pd->entries);
		err = xa_err(xa_store(&br->dir_pending, dir, pd, GFP_NOFS));
		if (err) {
			kfree(pd);
			return err;
		}
	}
	e = kmalloc(struct_size(e, data, len), GFP_NOFS);
	err = e ? xa_err(xa_store(&pd->entries, seq, e, GFP_NOFS)) : -ENOMEM;
	if (err) {
		kfree(e);
		forget_if_empty(br, dir, pd);
		return err;
	}
	e->len = len;
	memcpy(e->data, dirent, len);
	op->changed = true;
	if (++br->npending_dirents >= PENDING_MAX)
		mod_delayed_work(system_wq, &op->fs->commit_work, 0);
	return 0;
}

static int delay_index(struct tlfs_op *op, u64 dir, u64 seq, const u8 *dirent, u16 len)
{
	int err;

	mutex_lock(&op->br->pending_lock);
	err = delay_index_locked(op, dir, seq, dirent, len);
	mutex_unlock(&op->br->pending_lock);
	return err;
}

static void drop_pending(struct tlfs_branch *br, u64 dir, struct pending_dir *pd, u64 seq)
{
	kfree(xa_erase(&pd->entries, seq));
	br->npending_dirents--;
	forget_if_empty(br, dir, pd);
}

static bool cancel_index(struct tlfs_op *op, u64 dir, u64 seq)
{
	struct pending_dir *pd;
	bool found;

	mutex_lock(&op->br->pending_lock);
	pd = xa_load(&op->br->dir_pending, dir);
	found = pd && xa_load(&pd->entries, seq);
	if (found)
		drop_pending(op->br, dir, pd, seq);
	mutex_unlock(&op->br->pending_lock);
	return found;
}

static int flush_dir(struct tlfs_op *op, u64 dir, struct tlfs_batch_item *batch)
{
	struct pending_dir *pd;
	int err = 0;

	while (!err && (pd = xa_load(&op->br->dir_pending, dir))) {
		struct pending_dirent *e;
		unsigned long seq;
		unsigned int n = 0, i;

		xa_for_each(&pd->entries, seq, e) {
			batch[n++] = (struct tlfs_batch_item){ { dir, TLFS_DIRINDEX_KEY, seq }, e->data, e->len, false };
			if (n == PENDING_BATCH)
				break;
		}
		err = tlfs_op_batch(op, batch, n);
		for (i = 0; !err && i < n; i++)
			drop_pending(op->br, dir, pd, batch[i].key.offset);
	}
	return err;
}

int tlfs_op_flush_dir_index(struct tlfs_op *op, u64 dir)
{
	struct tlfs_batch_item *batch;
	int err;

	if (!xa_load(&op->br->dir_pending, dir))
		return 0;
	batch = kmalloc_array(PENDING_BATCH, sizeof(*batch), GFP_NOFS);
	if (!batch)
		return -ENOMEM;
	mutex_lock(&op->br->pending_lock);
	err = flush_dir(op, dir, batch);
	mutex_unlock(&op->br->pending_lock);
	kfree(batch);
	return err;
}

int tlfs_op_flush_all_dir_index(struct tlfs_op *op)
{
	struct tlfs_batch_item *batch;
	struct pending_dir *pd;
	unsigned long dir;
	int err = 0;

	if (xa_empty(&op->br->dir_pending))
		return 0;
	batch = kmalloc_array(PENDING_BATCH, sizeof(*batch), GFP_NOFS);
	if (!batch)
		return -ENOMEM;
	mutex_lock(&op->br->pending_lock);
	xa_for_each(&op->br->dir_pending, dir, pd) {
		err = flush_dir(op, dir, batch);
		if (err)
			break;
	}
	mutex_unlock(&op->br->pending_lock);
	kfree(batch);
	return err;
}

int tlfs_dir_settle(struct inode *dir)
{
	struct tlfs_op op;
	int err;

	if (!xa_load(&TLFS_BR(dir)->dir_pending, dir->i_ino))
		return 0;
	err = tlfs_op_begin(TLFS_BR(dir), &op);
	return err ?: tlfs_op_end(&op, tlfs_op_flush_dir_index(&op, dir->i_ino));
}

void tlfs_dir_pending_free(struct tlfs_branch *br)
{
	struct pending_dirent *e;
	struct pending_dir *pd;
	unsigned long dir, seq;

	xa_for_each(&br->dir_pending, dir, pd) {
		xa_for_each(&pd->entries, seq, e)
			kfree(e);
		xa_destroy(&pd->entries);
		kfree(pd);
	}
	xa_destroy(&br->dir_pending);
	br->npending_dirents = 0;
}

static int add_entry(struct tlfs_op *op, struct inode *dir, const struct qstr *name, struct inode *inode, u8 *buf)
{
	struct tlfs_key hkey = hash_key(dir, name);
	struct tlfs_key ikey = { dir->i_ino, TLFS_DIRINDEX_KEY, TLFS_I(dir)->dir_seq };
	u16 len = tlfs_dirent_size(name->len), size = 0;
	int err = read_hash_item(op, dir, name, buf, &size);
	bool exists = !err;

	if (err && err != -ENOENT)
		return err;
	if (!exists)
		size = 0;
	if (size + len > TLFS_MAX_ITEM)
		return -ENOSPC;
	tlfs_dirent_fill(buf + size, inode->i_ino, ikey.offset, fs_umode_to_dtype(inode->i_mode), name->name,
			 name->len);
	err = tlfs_op_put(op, &hkey, buf, size + len, exists);
	if (!err)
		err = delay_index(op, ikey.objectid, ikey.offset, buf + size, len);
	if (err)
		return err;
	tlfs_namelog_dirent(op, TLFS_DIR_OP_ADD, dir, buf + size, len,
			    S_ISDIR(inode->i_mode) && (inode_state_read_once(inode) & I_NEW) ? inode : NULL);
	TLFS_I(dir)->dir_seq++;
	dir->i_size += name->len;
	return 0;
}

static int remove_entry(struct tlfs_op *op, struct inode *dir, const struct qstr *name, u8 *buf)
{
	struct tlfs_key hkey = hash_key(dir, name), ikey = { dir->i_ino, TLFS_DIRINDEX_KEY, 0 };
	struct entry e;
	u16 size, at, len;
	int err = find_entry(op, dir, name, buf, &e, &size, &at);

	if (err)
		return err == -ENOENT ? -EUCLEAN : err;
	len = tlfs_dirent_size(name->len);
	tlfs_namelog_dirent(op, TLFS_DIR_OP_DEL, dir, buf + at, len, NULL);
	memmove(buf + at, buf + at + len, size - at - len);
	size -= len;
	err = size ? tlfs_op_put(op, &hkey, buf, size, true) : tlfs_op_delete(op, &hkey);
	ikey.offset = e.index;
	if (!err && !cancel_index(op, ikey.objectid, ikey.offset))
		err = tlfs_op_delete(op, &ikey);
	if (!err)
		dir->i_size -= name->len;
	return err;
}

static void touch(struct inode *dir)
{
	inode_set_mtime_to_ts(dir, inode_set_ctime_current(dir));
}

static struct dentry *tlfs_lookup(struct inode *dir, struct dentry *dentry, unsigned int flags)
{
	struct inode *inode = NULL;
	struct tlfs_fname n;
	struct entry e;
	u16 size, at;
	u8 *buf;
	int err;

	if (dentry->d_name.len > TLFS_NAME_LEN)
		return ERR_PTR(-ENAMETOOLONG);
	err = tlfs_fname_lookup(dir, dentry, &n);
	if (err)
		return err == -ENOENT ? d_splice_alias(NULL, dentry) : ERR_PTR(err);
	buf = kmalloc(TLFS_MAX_ITEM, GFP_NOFS);
	err = buf ? find_entry(NULL, dir, &n.q, buf, &e, &size, &at) : -ENOMEM;
	kfree(buf);
	tlfs_fname_free(&n);
	if (!err)
		inode = tlfs_iget_br(TLFS_BR(dir), e.ino);
	else if (err != -ENOENT)
		inode = ERR_PTR(err);
	if (!IS_ERR_OR_NULL(inode) && TLFS_I(inode)->worktree)
		inode = tlfs_worktree_enter(inode);
	if (!IS_ERR_OR_NULL(inode))
		tlfs_auto_lookup(dentry, inode);
	return d_splice_alias(inode, dentry);
}

struct dir_batch {
	u64 dir;
	u64 last;
	u8 *buf;
	unsigned int used;
};

static int batch_entry(void *arg, const struct tlfs_key *key, const void *data, u16 size)
{
	struct dir_batch *b = arg;

	if (key->objectid != b->dir || key->type != TLFS_DIRINDEX_KEY || key->offset >= b->last)
		return 1;
	if (b->used + sizeof(size) + size > PAGE_SIZE)
		return b->used ? 1 : -EUCLEAN;
	memcpy(b->buf + b->used, &size, sizeof(size));
	memcpy(b->buf + b->used + sizeof(size), data, size);
	b->used += sizeof(size) + size;
	return 0;
}

static int emit_batch(struct inode *dir, struct dir_context *ctx, const struct dir_batch *b,
		      struct fscrypt_str *shown, u32 room, bool *full)
{
	unsigned int at = 0;

	while (at < b->used) {
		const struct tlfs_dirent *de;
		const char *name;
		u16 size, pos = 0;
		int err;

		memcpy(&size, b->buf + at, sizeof(size));
		if (tlfs_dirent_next(b->buf + at + sizeof(size), size, &pos, &de, &name) != 1)
			return -EUCLEAN;
		at += sizeof(size) + size;
		shown->len = room;
		if (shown->name) {
			err = tlfs_fname_show(dir, name, le16_to_cpu(de->name_len), shown);
			if (err)
				return err;
		}
		if (!dir_emit(ctx, shown->name ? (const char *)shown->name : name,
			      shown->name ? shown->len : le16_to_cpu(de->name_len), le64_to_cpu(de->ino), de->type)) {
			*full = true;
			return 0;
		}
		ctx->pos = le64_to_cpu(de->index) + 1;
	}
	return 0;
}

static int tlfs_readdir(struct file *file, struct dir_context *ctx)
{
	struct inode *dir = file_inode(file);
	struct dir_batch b = { dir->i_ino, *(u64 *)file->private_data };
	struct fscrypt_str shown = FSTR_INIT(NULL, 0);
	bool full = false;
	u32 room = 0;
	int err = fscrypt_prepare_readdir(dir) ?: tlfs_dir_settle(dir);

	if (err)
		return err;
	if (!dir_emit_dots(file, ctx))
		return 0;
	if (IS_ENCRYPTED(dir)) {
		err = fscrypt_fname_alloc_buffer(TLFS_NAME_LEN, &shown);
		if (err)
			return err;
		room = shown.len;
	}
	b.buf = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (!b.buf) {
		fscrypt_fname_free_buffer(&shown);
		return -ENOMEM;
	}
	do {
		struct tlfs_key after = { dir->i_ino, TLFS_DIRINDEX_KEY, ctx->pos - 1 };

		b.used = 0;
		err = tlfs_br_scan(TLFS_BR(dir), &after, batch_entry, &b);
		if (!err || err == -ENOENT)
			err = emit_batch(dir, ctx, &b, &shown, room, &full);
	} while (!err && !full && b.used);
	fscrypt_fname_free_buffer(&shown);
	kfree(b.buf);
	return err;
}

static int tlfs_dir_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
	return tlfs_volatile(file_inode(file)) ? 0 : tlfs_commit(TLFS_FS(file_inode(file)->i_sb));
}

static int tlfs_dir_open(struct inode *inode, struct file *file)
{
	u64 *last = kmalloc(sizeof(*last), GFP_KERNEL);

	if (!last)
		return -ENOMEM;
	*last = READ_ONCE(TLFS_I(inode)->dir_seq);
	file->private_data = last;
	return 0;
}

static int tlfs_dir_release(struct inode *inode, struct file *file)
{
	kfree(file->private_data);
	return 0;
}

static loff_t tlfs_dir_llseek(struct file *file, loff_t offset, int whence)
{
	loff_t pos = generic_file_llseek(file, offset, whence);

	if (pos == 0)
		*(u64 *)file->private_data = READ_ONCE(TLFS_I(file_inode(file))->dir_seq);
	return pos;
}

static struct inode *moved_source(struct inode *dir, const struct qstr *name)
{
	u64 ino = tlfs_moved_take(TLFS_FS(dir->i_sb), dir->i_ino, name);
	struct inode *src;

	if (!ino)
		return NULL;
	src = tlfs_iget_br(TLFS_BR(dir), ino);
	if (IS_ERR(src))
		return NULL;
	if (!S_ISREG(src->i_mode)) {
		iput(src);
		return NULL;
	}
	inode_lock(src);
	if (!src->i_nlink || tlfs_version_seal(src)) {
		inode_unlock(src);
		iput(src);
		return NULL;
	}
	return src;
}

static void put_source(struct inode *src)
{
	if (!src)
		return;
	inode_unlock(src);
	iput(src);
}

static int inherit(struct tlfs_op *op, struct inode *dir, const struct qstr *name, struct inode *src,
		   struct inode *inode)
{
	struct tlfs_heir h;
	int err;

	if (!src)
		return tlfs_op_inherit_grave(op, dir, name, inode);
	tlfs_heir_of(&h, src);
	err = tlfs_op_take_lineage(op, &h, inode);
	return err ? err : tlfs_op_leave_lineage(op, src);
}

static int make_link(struct inode *inode, const char *symname, unsigned int len, struct fscrypt_str *link)
{
	int err = IS_ENCRYPTED(inode) ? fscrypt_encrypt_symlink(inode, symname, len, link) : 0;

	if (err)
		return err;
	inode->i_size = link->len - 1;
	if (IS_ENCRYPTED(inode))
		return 0;
	inode->i_link = kmemdup_nul(symname, len, GFP_NOFS);
	return inode->i_link ? 0 : -ENOMEM;
}

static void free_link(struct fscrypt_str *link, const char *symname)
{
	if (link->name != (unsigned char *)symname)
		kfree(link->name);
}

static int make(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry, umode_t mode, dev_t rdev,
		const char *symname)
{
	unsigned int len = symname ? strlen(symname) : 0;
	struct fscrypt_str link = FSTR_INIT(NULL, 0);
	struct inode *inode, *src = NULL;
	struct tlfs_fname *n;
	struct tlfs_op op;
	u8 *buf;
	int err;

	buf = kmalloc(TLFS_MAX_ITEM + sizeof(*n), GFP_NOFS);
	if (!buf)
		return -ENOMEM;
	n = (struct tlfs_fname *)(buf + TLFS_MAX_ITEM);
	err = tlfs_meta_space(TLFS_FS(dir->i_sb)) ?: tlfs_fname_setup(dir, &dentry->d_name, 0, n);
	if (!err && symname)
		err = fscrypt_prepare_symlink(dir, symname, len, PATH_MAX, &link);
	if (err) {
		kfree(buf);
		return err;
	}
	inode = tlfs_new_inode(idmap, dir, mode, rdev);
	if (IS_ERR(inode)) {
		tlfs_fname_free(n);
		kfree(buf);
		return PTR_ERR(inode);
	}
	err = taken(dir, &n->q, buf);
	if (err)
		goto fail;
	if (S_ISREG(mode))
		src = moved_source(dir, &n->q);
	if (symname)
		err = make_link(inode, symname, len, &link);
	if (!err)
		err = tlfs_op_begin_shared(TLFS_BR(dir), &op, src, NULL);
	if (err)
		goto fail;
	err = tlfs_op_auto_create(&op, dentry, inode) ?: tlfs_op_write_inode(&op, inode, true);
	if (!err && IS_ENCRYPTED(inode))
		err = fscrypt_set_context(inode, &op);
	if (!err && symname)
		err = tlfs_op_write_symlink(&op, inode, link.name, inode->i_size);
	if (!err)
		err = add_entry(&op, dir, &n->q, inode, buf);
	if (!err)
		err = tlfs_op_note_dir(&op, dir, TLFS_DIR_ADD, &n->q, inode, NULL, NULL, NULL);
	if (!err && S_ISREG(mode))
		err = inherit(&op, dir, &n->q, src, inode);
	if (!err) {
		if (S_ISDIR(mode))
			inc_nlink(dir);
		touch(dir);
		err = tlfs_op_write_inode(&op, dir, false);
	}
	if (!err)
		tlfs_br_add(op.br, &op.br->inode_count, 1);
	err = tlfs_op_end(&op, err);
	if (err)
		goto fail;
	put_source(src);
	free_link(&link, symname);
	tlfs_fname_free(n);
	kfree(buf);
	d_instantiate_new(dentry, inode);
	if (S_ISREG(mode))
		tlfs_auto_created(dentry, dir);
	return 0;
fail:
	put_source(src);
	free_link(&link, symname);
	tlfs_fname_free(n);
	kfree(buf);
	tlfs_discard_inode(inode);
	return err;
}

#if TLFS_NEW_IO
static int tlfs_create(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry, umode_t mode)
#else
static int tlfs_create(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry, umode_t mode, bool excl)
#endif
{
	return make(idmap, dir, dentry, mode | S_IFREG, 0, NULL);
}

static struct dentry *tlfs_mkdir(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry, umode_t mode)
{
	return ERR_PTR(make(idmap, dir, dentry, mode | S_IFDIR, 0, NULL));
}

static int tlfs_mknod(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry, umode_t mode, dev_t rdev)
{
	return make(idmap, dir, dentry, mode, rdev, NULL);
}

static int tlfs_symlink(struct mnt_idmap *idmap, struct inode *dir, struct dentry *dentry, const char *symname)
{
	return make(idmap, dir, dentry, S_IFLNK | 0777, 0, symname);
}

static int tlfs_tmpfile(struct mnt_idmap *idmap, struct inode *dir, struct file *file, umode_t mode)
{
	struct inode *inode;
	struct tlfs_op op;
	int err = tlfs_meta_space(TLFS_FS(dir->i_sb));

	if (err)
		return err;
	inode = tlfs_new_inode(idmap, dir, mode, 0);

	if (IS_ERR(inode))
		return PTR_ERR(inode);
	err = tlfs_op_begin_shared(TLFS_BR(dir), &op, NULL, NULL);
	if (err)
		goto fail;
	clear_nlink(inode);
	err = tlfs_op_write_inode(&op, inode, true);
	if (!err && IS_ENCRYPTED(inode))
		err = fscrypt_set_context(inode, &op);
	if (!err)
		err = tlfs_op_add_orphan(&op, inode);
	if (!err) {
		tlfs_br_add(op.br, &op.br->inode_count, 1);
		names_changed(&op, inode);
	}
	err = tlfs_op_end(&op, err);
	if (err)
		goto fail;
	set_nlink(inode, 1);
	d_tmpfile(file, inode);
	unlock_new_inode(inode);
	return finish_open_simple(file, 0);
fail:
	tlfs_discard_inode(inode);
	return err;
}

static int tlfs_link(struct dentry *old, struct inode *dir, struct dentry *dentry)
{
	struct inode *inode = d_inode(old);
	struct tlfs_fname *n;
	struct tlfs_op op;
	u8 *buf;
	int err;

	if (TLFS_BR(inode) != TLFS_BR(dir))
		return -EXDEV;
	err = tlfs_meta_space(TLFS_FS(dir->i_sb)) ?: fscrypt_prepare_link(old, dir, dentry);
	if (err)
		return err;
	buf = kmalloc(TLFS_MAX_ITEM + sizeof(*n), GFP_NOFS);
	if (!buf)
		return -ENOMEM;
	n = (struct tlfs_fname *)(buf + TLFS_MAX_ITEM);
	err = tlfs_fname_setup(dir, &dentry->d_name, 0, n);
	if (err) {
		kfree(buf);
		return err;
	}
	err = taken(dir, &n->q, buf) ?: tlfs_op_begin_shared(TLFS_BR(dir), &op, inode, NULL);
	if (!err)
		err = tlfs_op_end(&op, tlfs_op_link_name(&op, dir, &n->q, inode, buf));
	tlfs_fname_free(n);
	kfree(buf);
	if (err)
		return err;
	ihold(inode);
	d_instantiate(dentry, inode);
	return 0;
}

int tlfs_dir_find(struct inode *dir, const struct qstr *name, u64 *ino)
{
	u8 *buf = kmalloc(TLFS_MAX_ITEM, GFP_NOFS);
	struct entry e;
	u16 size, at;
	int err = buf ? find_entry(NULL, dir, name, buf, &e, &size, &at) : -ENOMEM;

	if (!err)
		*ino = e.ino;
	kfree(buf);
	return err;
}

int tlfs_op_drop_name(struct tlfs_op *op, struct inode *dir, const struct qstr *name, struct inode *inode, u8 *buf)
{
	int err = remove_entry(op, dir, name, buf);

	if (!err)
		err = tlfs_op_note_dir(op, dir, TLFS_DIR_REMOVE, name, inode, NULL, NULL, inode);
	if (err)
		return err;
	if (S_ISDIR(inode->i_mode)) {
		clear_nlink(inode);
		drop_nlink(dir);
	} else {
		drop_nlink(inode);
	}
	inode_set_ctime_current(inode);
	touch(dir);
	err = tlfs_op_write_inode(op, inode, false);
	if (!err && !inode->i_nlink)
		err = tlfs_op_add_orphan(op, inode);
	if (!err && !inode->i_nlink)
		err = tlfs_op_bury(op, dir, name, inode);
	return err ? err : tlfs_op_write_inode(op, dir, false);
}

int tlfs_op_link_name(struct tlfs_op *op, struct inode *dir, const struct qstr *name, struct inode *inode, u8 *buf)
{
	int err = add_entry(op, dir, name, inode, buf);

	if (!err)
		err = tlfs_op_note_dir(op, dir, TLFS_DIR_ADD, name, inode, NULL, NULL, NULL);
	if (!err && !inode->i_nlink)
		err = tlfs_op_drop_orphan(op, inode->i_ino);
	if (err)
		return err;
	if (inode->i_nlink)
		inc_nlink(inode);
	else
		set_nlink(inode, 1);
	inode_set_ctime_current(inode);
	touch(dir);
	err = tlfs_op_write_inode(op, inode, false);
	return err ? err : tlfs_op_write_inode(op, dir, false);
}

int tlfs_op_merge_add(struct tlfs_op *op, struct inode *dir, const struct qstr *name, struct inode *inode, u8 *buf,
		      bool fresh)
{
	int err = add_entry(op, dir, name, inode, buf);

	if (!err)
		err = tlfs_op_note_dir(op, dir, TLFS_DIR_ADD, name, inode, NULL, NULL, NULL);
	if (err)
		return err;
	if (S_ISDIR(inode->i_mode)) {
		if (fresh)
			set_nlink(inode, 2);
		inc_nlink(dir);
		TLFS_I(inode)->parent = dir->i_ino;
	} else if (fresh) {
		set_nlink(inode, 1);
	} else {
		inc_nlink(inode);
	}
	inode_set_ctime_current(inode);
	touch(dir);
	err = tlfs_op_write_inode(op, inode, false);
	return err ? err : tlfs_op_write_inode(op, dir, false);
}

int tlfs_op_merge_move_out(struct tlfs_op *op, struct inode *dir, const struct qstr *name, struct inode *inode,
			   u8 *buf)
{
	int err = remove_entry(op, dir, name, buf);

	if (!err)
		err = tlfs_op_note_dir(op, dir, TLFS_DIR_REMOVE, name, inode, NULL, NULL, NULL);
	if (err)
		return err;
	if (S_ISDIR(inode->i_mode))
		drop_nlink(dir);
	else
		drop_nlink(inode);
	touch(dir);
	err = tlfs_op_write_inode(op, inode, false);
	return err ? err : tlfs_op_write_inode(op, dir, false);
}

static int drop_entry(struct inode *dir, struct dentry *dentry)
{
	struct tlfs_fname *n;
	struct tlfs_op op;
	u8 *buf;
	int err;

	buf = kmalloc(TLFS_MAX_ITEM + sizeof(*n), GFP_NOFS);
	if (!buf)
		return -ENOMEM;
	n = (struct tlfs_fname *)(buf + TLFS_MAX_ITEM);
	err = tlfs_fname_setup(dir, &dentry->d_name, 1, n);
	if (err) {
		kfree(buf);
		return err;
	}
	err = tlfs_op_begin_shared(TLFS_BR(dir), &op, d_inode(dentry), NULL);
	if (!err)
		err = tlfs_op_end(&op, tlfs_op_drop_name(&op, dir, &n->q, d_inode(dentry), buf));
	tlfs_fname_free(n);
	kfree(buf);
	return err;
}

static int tlfs_unlink(struct inode *dir, struct dentry *dentry)
{
	struct inode *inode = d_inode(dentry);
	int err;

	if (TLFS_BR(inode) != TLFS_BR(dir))
		return -EBUSY;
	if (tlfs_acl_system(inode))
		return -EPERM;
	if (S_ISREG(inode->i_mode) && inode->i_nlink == 1)
		tlfs_version_seal(inode);
	err = drop_entry(dir, dentry);
	if (!err && S_ISREG(inode->i_mode) && !inode->i_nlink)
		tlfs_auto_removed(dir, inode);
	return err;
}

static int tlfs_rmdir(struct inode *dir, struct dentry *dentry)
{
	if (TLFS_BR(d_inode(dentry)) != TLFS_BR(dir))
		return -EBUSY;
	if (tlfs_acl_system(d_inode(dentry)))
		return -EPERM;
	if (d_inode(dentry)->i_size)
		return -ENOTEMPTY;
	return drop_entry(dir, dentry);
}

static void move_child(struct inode *child, struct inode *from, struct inode *to)
{
	if (from == to)
		return;
	TLFS_I(child)->parent = to->i_ino;
	WRITE_ONCE(TLFS_I(child)->policy_cache, 0);
	if (!S_ISDIR(child->i_mode))
		return;
	tlfs_policy_changed(TLFS_FS(child->i_sb));
	drop_nlink(from);
	inc_nlink(to);
}

static int write_all(struct tlfs_op *op, struct inode **inodes, int n)
{
	int i, j, err;

	for (i = 0; i < n; i++) {
		if (!inodes[i])
			continue;
		for (j = 0; j < i && inodes[j] != inodes[i]; j++)
			;
		if (j < i)
			continue;
		err = tlfs_op_write_inode(op, inodes[i], false);
		if (err)
			return err;
	}
	return 0;
}

static int note_rename(struct tlfs_op *op, struct inode *old_dir, const struct qstr *old_name, struct inode *old,
		       struct inode *new_dir, const struct qstr *new_name, struct inode *new, unsigned int flags)
{
	int err;

	if (old_dir == new_dir)
		return tlfs_op_note_dir(op, old_dir, (flags & RENAME_EXCHANGE) ? TLFS_DIR_EXCHANGE : TLFS_DIR_RENAME,
					old_name, old, new_name, new, (flags & RENAME_EXCHANGE) ? NULL : new);
	if (flags & RENAME_EXCHANGE) {
		err = tlfs_op_note_dir(op, old_dir, TLFS_DIR_REPLACE, old_name, new, NULL, old, NULL);
		return err ? err : tlfs_op_note_dir(op, new_dir, TLFS_DIR_REPLACE, new_name, old, NULL, new, NULL);
	}
	err = tlfs_op_note_dir(op, old_dir, TLFS_DIR_MOVE_OUT, old_name, old, NULL, NULL, NULL);
	return err ? err : tlfs_op_note_dir(op, new_dir, TLFS_DIR_MOVE_IN, new_name, old, NULL, new, new);
}

static int do_rename(struct tlfs_op *op, struct inode *old_dir, const struct qstr *old_name, struct inode *old,
		     struct inode *new_dir, const struct qstr *new_name, struct inode *new, unsigned int flags, u8 *buf)
{
	int err;

	err = remove_entry(op, old_dir, old_name, buf);
	if (!err && new)
		err = remove_entry(op, new_dir, new_name, buf);
	if (!err)
		err = add_entry(op, new_dir, new_name, old, buf);
	if (!err && (flags & RENAME_EXCHANGE))
		err = add_entry(op, old_dir, old_name, new, buf);
	if (err)
		return err;
	if (flags & RENAME_EXCHANGE) {
		move_child(old, old_dir, new_dir);
		move_child(new, new_dir, old_dir);
	} else {
		if (new && S_ISDIR(new->i_mode)) {
			clear_nlink(new);
			drop_nlink(new_dir);
		} else if (new) {
			drop_nlink(new);
		}
		move_child(old, old_dir, new_dir);
	}
	inode_set_ctime_current(old);
	if (new)
		inode_set_ctime_current(new);
	touch(old_dir);
	touch(new_dir);
	if (new && !new->i_nlink) {
		err = tlfs_op_add_orphan(op, new);
		if (err)
			return err;
	}
	err = note_rename(op, old_dir, old_name, old, new_dir, new_name, new, flags);
	return err ? err : write_all(op, (struct inode *[]){ old, new, old_dir, new_dir }, 4);
}

static int follow_save(struct tlfs_op *op, struct inode *dir, const struct qstr *name, struct inode *old,
		       struct inode *new, bool fresh)
{
	struct tlfs_heir h;
	int err;

	if (new && (!S_ISREG(new->i_mode) || new->i_nlink))
		return 0;
	if (!new)
		return fresh ? tlfs_op_inherit_grave(op, dir, name, old) : 0;
	if (!fresh)
		return tlfs_op_bury(op, dir, name, new);
	tlfs_heir_of(&h, new);
	err = tlfs_op_take_lineage(op, &h, old);
	return err ? err : tlfs_op_leave_lineage(op, new);
}

static int tlfs_rename(struct mnt_idmap *idmap, struct inode *old_dir, struct dentry *old_dentry,
		       struct inode *new_dir, struct dentry *new_dentry, unsigned int flags)
{
	struct inode *old = d_inode(old_dentry), *new = d_inode(new_dentry);
	bool plain = !(flags & RENAME_EXCHANGE), fresh = plain && tlfs_fresh(old);
	bool backup = plain && old_dir == new_dir && S_ISREG(old->i_mode);
	struct tlfs_fname *n;
	struct tlfs_op op;
	u8 *buf;
	int err;

	if (flags & ~(RENAME_NOREPLACE | RENAME_EXCHANGE))
		return -EINVAL;
	if (TLFS_BR(old_dir) != TLFS_BR(new_dir))
		return -EXDEV;
	if (TLFS_BR(old) != TLFS_BR(old_dir) || (new && TLFS_BR(new) != TLFS_BR(new_dir)))
		return -EBUSY;
	if (tlfs_acl_system(old) || (new && tlfs_acl_system(new)))
		return -EPERM;
	if (!(flags & RENAME_EXCHANGE) && new && S_ISDIR(new->i_mode) && new->i_size)
		return -ENOTEMPTY;
	err = fscrypt_prepare_rename(old_dir, old_dentry, new_dir, new_dentry, flags);
	if (err)
		return err;
	buf = kmalloc(TLFS_MAX_ITEM + 2 * sizeof(*n), GFP_NOFS);
	if (!buf)
		return -ENOMEM;
	n = (struct tlfs_fname *)(buf + TLFS_MAX_ITEM);
	err = tlfs_fname_setup(old_dir, &old_dentry->d_name, 1, &n[0]);
	if (err) {
		kfree(buf);
		return err;
	}
	err = tlfs_fname_setup(new_dir, &new_dentry->d_name, 1, &n[1]);
	if (err) {
		tlfs_fname_free(&n[0]);
		kfree(buf);
		return err;
	}
	err = new ? 0 : taken(new_dir, &n[1].q, buf);
	if (err) {
		tlfs_fname_free(&n[0]);
		tlfs_fname_free(&n[1]);
		kfree(buf);
		return err;
	}
	if (plain && new && S_ISREG(new->i_mode) && new->i_nlink == 1)
		tlfs_version_seal(new);
	if (backup)
		tlfs_version_seal(old);
	err = tlfs_op_begin_shared(TLFS_BR(old_dir), &op, old, new);
	if (!err) {
		err = do_rename(&op, old_dir, &n[0].q, old, new_dir, &n[1].q, new, flags, buf);
		if (!err && plain)
			err = follow_save(&op, new_dir, &n[1].q, old, new, fresh);
		err = tlfs_op_end(&op, err);
	}
	if (!err && backup && TLFS_I(old)->versions)
		tlfs_moved_note(TLFS_FS(old_dir->i_sb), old_dir->i_ino, &n[0].q, old->i_ino);
	tlfs_fname_free(&n[0]);
	tlfs_fname_free(&n[1]);
	kfree(buf);
	if (!err && fresh && TLFS_I(old)->versions)
		tlfs_version_seal(old);
	return err;
}

const struct inode_operations tlfs_dir_inode_operations = {
	.lookup = tlfs_lookup,
	.create = tlfs_create,
	.mkdir = tlfs_mkdir,
	.mknod = tlfs_mknod,
	.symlink = tlfs_symlink,
	.link = tlfs_link,
	.unlink = tlfs_unlink,
	.rmdir = tlfs_rmdir,
	.rename = tlfs_rename,
	.tmpfile = tlfs_tmpfile,
	.permission = tlfs_permission,
	.setattr = tlfs_setattr,
	.getattr = tlfs_getattr,
	.listxattr = tlfs_listxattr,
	.fileattr_get = tlfs_fileattr_get,
	.fileattr_set = tlfs_fileattr_set,
};

const struct file_operations tlfs_dir_operations = {
	.open = tlfs_dir_open,
	.release = tlfs_dir_release,
	.llseek = tlfs_dir_llseek,
	.read = generic_read_dir,
	.iterate_shared = tlfs_readdir,
	.fsync = tlfs_dir_fsync,
	.unlocked_ioctl = tlfs_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};
