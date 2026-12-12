// SPDX-License-Identifier: GPL-2.0
#include <linux/file.h>
#include <linux/namei.h>
#include <linux/dcache.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include <tlfs/ioctl.h>

#include "tlfs.h"

#define LINK_ROOM (sizeof(struct tlfs_worktree) + TLFS_WORKTREE_PATH)
#define LIST_LIMIT 64

static struct tlfs_key link_key(u64 ino)
{
	return (struct tlfs_key){ TLFS_WORKTREE_OBJECTID, TLFS_WORKTREE_KEY, ino };
}

static int read_link(struct tlfs_branch *br, u64 ino, struct tlfs_worktree *wt)
{
	struct tlfs_key key = link_key(ino);
	u8 buf[LINK_ROOM];
	u16 size;
	int err = tlfs_br_lookup(br, &key, buf, sizeof(buf), &size);

	if (!err && (size < sizeof(*wt) || size != sizeof(*wt) + le16_to_cpu(((struct tlfs_worktree *)buf)->path_len)))
		err = -EUCLEAN;
	if (!err)
		memcpy(wt, buf, sizeof(*wt));
	return err;
}

struct inode *tlfs_worktree_enter(struct inode *link)
{
	struct tlfs_fs *fs = TLFS_FS(link->i_sb);
	struct tlfs_worktree wt;
	struct tlfs_branch *br;
	struct inode *inode;
	int err = read_link(TLFS_BR(link), link->i_ino, &wt);

	iput(link);
	if (err)
		return ERR_PTR(err == -ENOENT ? -EUCLEAN : err);
	mutex_lock(&fs->branch_lock);
	br = xa_load(&fs->branches, le64_to_cpu(wt.branch));
	inode = br ? tlfs_iget_br(br, le64_to_cpu(wt.root)) : ERR_PTR(-ENOENT);
	if (!IS_ERR(inode))
		WRITE_ONCE(br->view, inode->i_ino);
	mutex_unlock(&fs->branch_lock);
	if (!IS_ERR(inode) && !S_ISDIR(inode->i_mode)) {
		iput(inode);
		inode = ERR_PTR(-EUCLEAN);
	}
	return inode;
}

static bool next_link(struct tlfs_branch *br, struct tlfs_key *after, struct tlfs_key *key, u8 *buf, u16 *size)
{
	for (;;) {
		int err = tlfs_br_next(br, after, key, buf, LINK_ROOM, size);

		if (err || key->objectid != TLFS_WORKTREE_OBJECTID || key->type != TLFS_WORKTREE_KEY)
			return false;
		*after = *key;
		if (*size >= sizeof(struct tlfs_worktree) && le64_to_cpu(((struct tlfs_worktree *)buf)->home) == br->id)
			return true;
	}
}

static int has_dir(struct tlfs_branch *br, u64 ino)
{
	struct tlfs_key key = { ino, TLFS_INODE_KEY, 0 };
	struct tlfs_inode_item it;
	u16 size;
	int err = tlfs_br_lookup(br, &key, &it, sizeof(it), &size);

	if (!err && (size != sizeof(it) || !S_ISDIR(le32_to_cpu(it.mode)) || !le32_to_cpu(it.nlink)))
		err = -ENOENT;
	return err;
}

bool tlfs_worktree_uses(struct tlfs_fs *fs, u64 branch)
{
	struct tlfs_key after, key;
	struct tlfs_branch *br;
	u8 buf[LINK_ROOM];
	unsigned long id;
	u16 size;

	xa_for_each(&fs->branches, id, br) {
		after = (struct tlfs_key){ TLFS_WORKTREE_OBJECTID, TLFS_WORKTREE_KEY - 1, ~0ULL };
		while (next_link(br, &after, &key, buf, &size))
			if (le64_to_cpu(((struct tlfs_worktree *)buf)->branch) == branch)
				return true;
	}
	return false;
}

static bool has_git(struct inode *src)
{
	u64 ino;

	return !tlfs_dir_find(src, &QSTR(".git"), &ino);
}

static int add(struct file *file, struct tlfs_worktree_arg *arg)
{
	struct inode *link = file_inode(file);
	struct tlfs_fs *fs = TLFS_FS(link->i_sb);
	u8 buf[LINK_ROOM];
	struct tlfs_worktree *wt = (struct tlfs_worktree *)buf;
	char name[TLFS_BRANCH_NAME_LEN];
	struct tlfs_key key = link_key(link->i_ino);
	struct tlfs_branch *from;
	struct inode *src;
	struct tlfs_op op;
	u32 len = arg->name_len;
	CLASS(fd, f)(arg->src_fd);
	int err;

	if (fd_empty(f))
		return -EBADF;
	src = file_inode(fd_file(f));
	if (src->i_sb != link->i_sb || !S_ISDIR(src->i_mode) || !S_ISDIR(link->i_mode))
		return -EXDEV;
	if (link->i_size || link == link->i_sb->s_root->d_inode || TLFS_I(link)->worktree)
		return -ENOTEMPTY;
	if (arg->path_len > TLFS_WORKTREE_PATH || len > TLFS_BRANCH_NAME_LEN)
		return -ENAMETOOLONG;
	err = inode_permission(file_mnt_idmap(fd_file(f)), src, MAY_READ | MAY_EXEC);
	if (!err)
		err = inode_permission(file_mnt_idmap(file), link, MAY_WRITE);
	if (err)
		return err;
	if (len && copy_from_user(name, u64_to_user_ptr(arg->name), len))
		return -EFAULT;
	if (!len)
		len = snprintf(name, sizeof(name), "wt-%llu", (unsigned long long)link->i_ino);
	memset(wt, 0, sizeof(*wt));
	wt->root = cpu_to_le64(src->i_ino);
	wt->home = cpu_to_le64(TLFS_BR(link)->id);
	wt->path_len = cpu_to_le16(arg->path_len);
	if (copy_from_user(wt + 1, u64_to_user_ptr(arg->path), arg->path_len))
		return -EFAULT;
	arg->flags = has_git(src) ? TLFS_WORKTREE_GIT : 0;
	err = mnt_want_write_file(file);
	if (err)
		return err;
	inode_lock(link);
	mutex_lock(&fs->branch_lock);
	from = arg->branch ? xa_load(&fs->branches, arg->branch) : TLFS_BR(src);
	err = link->i_size ? -ENOTEMPTY : !from ? -ENOENT : has_dir(from, src->i_ino);
	if (!err)
		err = tlfs_branch_create(fs, from, name, len, &arg->branch);
	if (!err)
		err = tlfs_op_begin(TLFS_BR(link), &op, TLFS_RSV_ITEMS(4));
	if (!err) {
		wt->branch = cpu_to_le64(arg->branch);
		err = tlfs_op_put(&op, &key, buf, sizeof(*wt) + arg->path_len, false);
		if (!err) {
			TLFS_I(link)->worktree = true;
			err = tlfs_op_write_inode(&op, link, false);
		}
		err = tlfs_op_end(&op, err);
	}
	mutex_unlock(&fs->branch_lock);
	inode_unlock(link);
	if (!err)
		d_invalidate(file->f_path.dentry);
	mnt_drop_write_file(file);
	return err ? err : tlfs_commit(fs);
}

static int remove(struct file *file, struct tlfs_worktree_arg *arg)
{
	struct inode *dir = file_inode(file), *link = NULL;
	struct tlfs_fs *fs = TLFS_FS(dir->i_sb);
	char name[TLFS_NAME_LEN];
	struct dentry *dentry;
	struct tlfs_key key;
	struct tlfs_op op;
	struct qstr q;
	u64 ino, branch = 0;
	u16 size;
	u8 *buf;
	int err;

	if (!arg->name_len || arg->name_len > TLFS_NAME_LEN || (arg->flags & ~TLFS_WORKTREE_DELETE_BRANCH))
		return -EINVAL;
	if (copy_from_user(name, u64_to_user_ptr(arg->name), arg->name_len))
		return -EFAULT;
	q = (struct qstr)QSTR_INIT(name, arg->name_len);
	err = inode_permission(file_mnt_idmap(file), dir, MAY_WRITE | MAY_EXEC);
	if (!err)
		err = mnt_want_write_file(file);
	if (err)
		return err;
	buf = kmalloc(TLFS_MAX_ITEM, GFP_KERNEL);
	inode_lock_nested(dir, I_MUTEX_PARENT);
	err = buf ? tlfs_dir_find(dir, &q, &ino) : -ENOMEM;
	if (!err) {
		link = tlfs_iget_br(TLFS_BR(dir), ino);
		err = IS_ERR(link) ? PTR_ERR(link) : TLFS_I(link)->worktree ? 0 : -ENOTDIR;
	}
	if (!err)
		err = tlfs_may_unlink(file_mnt_idmap(file), dir, link);
	if (!err && (arg->flags & TLFS_WORKTREE_DELETE_BRANCH) && !inode_owner_or_capable(file_mnt_idmap(file), link))
		err = -EPERM;
	if (!err)
		err = tlfs_op_begin(TLFS_BR(dir), &op, TLFS_RSV_DELETE | 4);
	if (!err) {
		key = link_key(ino);
		err = tlfs_op_lookup(&op, &key, buf, TLFS_MAX_ITEM, &size);
		if (!err && size >= sizeof(struct tlfs_worktree))
			branch = le64_to_cpu(((struct tlfs_worktree *)buf)->branch);
		if (!err)
			err = tlfs_op_delete(&op, &key);
		if (!err)
			err = tlfs_op_drop_name(&op, dir, &q, link, buf);
		err = tlfs_op_end(&op, err);
	}
	dentry = err ? NULL : try_lookup_noperm(&q, file->f_path.dentry);
	inode_unlock(dir);
	if (!IS_ERR_OR_NULL(dentry)) {
		d_invalidate(dentry);
		dput(dentry);
	}
	if (!IS_ERR_OR_NULL(link))
		iput(link);
	kfree(buf);
	err = err ?: tlfs_commit(fs);
	if (!err && branch && (arg->flags & TLFS_WORKTREE_DELETE_BRANCH))
		err = tlfs_branch_drop(fs, branch);
	mnt_drop_write_file(file);
	return err;
}

static int list(struct tlfs_fs *fs, struct tlfs_worktree_arg *arg)
{
	struct tlfs_worktree_info *info = kmalloc(sizeof(*info), GFP_KERNEL);
	struct tlfs_key after, key;
	struct tlfs_branch *br;
	u8 buf[LINK_ROOM];
	unsigned long id;
	u16 size;
	int err = info ? 0 : -ENOMEM;

	arg->count = min_t(u32, arg->count, LIST_LIMIT);
	arg->filled = 0;
	mutex_lock(&fs->branch_lock);
	xa_for_each(&fs->branches, id, br) {
		after = (struct tlfs_key){ TLFS_WORKTREE_OBJECTID, TLFS_WORKTREE_KEY, arg->start ? arg->start - 1 : 0 };
		while (!err && arg->filled < arg->count && next_link(br, &after, &key, buf, &size)) {
			const struct tlfs_worktree *wt = (const struct tlfs_worktree *)buf;

			memset(info, 0, sizeof(*info));
			info->ino = key.offset;
			info->branch = le64_to_cpu(wt->branch);
			info->root = le64_to_cpu(wt->root);
			info->link_branch = br->id;
			info->path_len = min_t(u32, le16_to_cpu(wt->path_len), sizeof(info->path));
			memcpy(info->path, wt + 1, info->path_len);
			if (copy_to_user(u64_to_user_ptr(arg->list + (u64)arg->filled * sizeof(*info)), info, sizeof(*info)))
				err = -EFAULT;
			else
				arg->filled++;
		}
	}
	mutex_unlock(&fs->branch_lock);
	kfree(info);
	return err;
}

long tlfs_worktree_ioctl(struct file *file, struct tlfs_worktree_arg __user *uarg)
{
	struct tlfs_worktree_arg arg;
	int err;

	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	if (arg.op == TLFS_WORKTREE_ADD)
		err = add(file, &arg);
	else if (arg.op == TLFS_WORKTREE_REMOVE)
		err = remove(file, &arg);
	else if (arg.op == TLFS_WORKTREE_LIST)
		err = list(TLFS_FS(file_inode(file)->i_sb), &arg);
	else
		err = -EINVAL;
	if (!err && copy_to_user(uarg, &arg, sizeof(arg)))
		err = -EFAULT;
	return err;
}
