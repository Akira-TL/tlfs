// SPDX-License-Identifier: GPL-2.0
#include <linux/mount.h>
#include <linux/slab.h>

#include "tlfs.h"

struct walk {
	struct file *file;
	struct tlfs_branch *br;
	u16 tier;
	u64 *dirs;
	size_t n;
	size_t cap;
};

static int store(struct inode *inode, u16 policy)
{
	struct tlfs_op op;
	int err;

	inode_lock(inode);
	err = tlfs_version_seal(inode);
	if (!err)
		err = tlfs_op_begin(TLFS_BR(inode), &op);
	if (!err) {
		TLFS_I(inode)->policy = policy;
		inode_set_ctime_current(inode);
		err = tlfs_op_end(&op, tlfs_op_write_inode(&op, inode, false));
	}
	inode_unlock(inode);
	return err;
}

static int push(struct walk *w, u64 ino)
{
	if (w->n == w->cap) {
		size_t cap = w->cap ? w->cap * 2 : 64;
		u64 *dirs = kvrealloc(w->dirs, cap * sizeof(*dirs), GFP_KERNEL);

		if (!dirs)
			return -ENOMEM;
		w->dirs = dirs;
		w->cap = cap;
	}
	w->dirs[w->n++] = ino;
	return 0;
}

static int inherit(struct walk *w, u64 ino)
{
	struct inode *inode = tlfs_iget_br(w->br, ino);
	struct tlfs_inode *ti;
	int err = 0;

	if (IS_ERR(inode))
		return PTR_ERR(inode);
	ti = TLFS_I(inode);
	if (!(ti->policy & TLFS_POLICY_LOCAL) && !ti->worktree &&
	    inode_owner_or_capable(file_mnt_idmap(w->file), inode)) {
		if (ti->policy != w->tier)
			err = store(inode, w->tier);
		if (!err && S_ISDIR(inode->i_mode))
			err = push(w, ino);
	}
	iput(inode);
	return err;
}

static bool past_dir(int err, const struct tlfs_key *key, u64 dir)
{
	return err == -ENOENT ||
	       ((!err || err == -EOVERFLOW) && (key->objectid != dir || key->type != TLFS_DIRINDEX_KEY));
}

static int visit(struct walk *w, struct inode *dir)
{
	struct tlfs_key after = { dir->i_ino, TLFS_DIRINDEX_KEY, 0 }, key;
	u16 room = tlfs_dirent_size(TLFS_NAME_LEN), size;
	u8 *buf = kmalloc(room, GFP_KERNEL);
	int err = buf ? tlfs_dir_settle(dir) : -ENOMEM;

	while (!err) {
		const struct tlfs_dirent *de;
		const char *name;
		u16 pos = 0;

		err = tlfs_br_next(w->br, &after, &key, buf, room, &size);
		if (past_dir(err, &key, dir->i_ino)) {
			err = 0;
			break;
		}
		if (!err && tlfs_dirent_next(buf, size, &pos, &de, &name) != 1)
			err = -EUCLEAN;
		if (!err)
			err = inherit(w, le64_to_cpu(de->ino));
		if (!err && fatal_signal_pending(current))
			err = -EINTR;
		after = key;
		cond_resched();
	}
	kfree(buf);
	return err;
}

static int set_policy(struct file *file, const struct tlfs_policy_arg *arg)
{
	struct inode *inode = file_inode(file);
	struct walk w = { file, TLFS_BR(inode), arg->tier };
	int err;

	if (arg->tier > TLFS_POLICY_VOLATILE || arg->flags)
		return -EINVAL;
	if (arg->tier == TLFS_POLICY_VOLATILE && !READ_ONCE(w.br->fs->allow_volatile))
		return -EOPNOTSUPP;
	if (!inode_owner_or_capable(file_mnt_idmap(file), inode))
		return -EPERM;
	err = mnt_want_write_file(file);
	if (err)
		return err;
	tlfs_set_feature(w.br->fs, &w.br->fs->super.feature_compat, TLFS_FEATURE_COMPAT_POLICY);
	err = store(inode, arg->tier | TLFS_POLICY_LOCAL);
	if (!err && S_ISDIR(inode->i_mode))
		err = push(&w, inode->i_ino);
	while (!err && w.n) {
		struct inode *dir = tlfs_iget_br(w.br, w.dirs[--w.n]);

		err = PTR_ERR_OR_ZERO(dir);
		if (!err) {
			err = visit(&w, dir);
			iput(dir);
		}
	}
	kvfree(w.dirs);
	mnt_drop_write_file(file);
	return err;
}

long tlfs_policy_ioctl(struct file *file, unsigned int cmd, struct tlfs_policy_arg __user *uarg)
{
	struct inode *inode = file_inode(file);
	struct tlfs_policy_arg arg = { 0 };
	u16 policy = READ_ONCE(TLFS_I(inode)->policy), tier = policy & TLFS_POLICY_TIER;

	if (cmd == TLFS_IOC_SET_POLICY)
		return copy_from_user(&arg, uarg, sizeof(arg)) ? -EFAULT : set_policy(file, &arg);
	arg.tier = tier ?: tlfs_no_history(inode) ? TLFS_POLICY_NO_HISTORY : TLFS_POLICY_FULL;
	arg.flags = (policy & TLFS_POLICY_LOCAL ? TLFS_POLICY_SET_HERE : 0) |
		    (TLFS_I(inode)->flags & FS_NOCOW_FL ? TLFS_POLICY_IN_PLACE : 0) |
		    (tier == TLFS_POLICY_VOLATILE && !tlfs_volatile(inode) ? TLFS_POLICY_INACTIVE : 0);
	return copy_to_user(uarg, &arg, sizeof(arg)) ? -EFAULT : 0;
}
