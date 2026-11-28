// SPDX-License-Identifier: GPL-2.0
#include <linux/mount.h>

#include "tlfs.h"

#define POLICY_DEPTH_MAX 4096

static u32 nearest(struct inode *inode)
{
	struct tlfs_branch *br = TLFS_BR(inode);
	u32 policy = READ_ONCE(TLFS_I(inode)->policy);
	int depth;

	rcu_read_lock();
	for (depth = 0; inode && !(policy & TLFS_POLICY_LOCAL) && depth < POLICY_DEPTH_MAX; depth++) {
		u64 up = READ_ONCE(TLFS_I(inode)->parent);

		inode = up && up != inode->i_ino ? tlfs_ilookup_rcu(br, up) : NULL;
		policy = inode ? READ_ONCE(TLFS_I(inode)->policy) : 0;
	}
	rcu_read_unlock();
	return policy & TLFS_POLICY_LOCAL ? policy : 0;
}

u8 tlfs_tier(struct inode *inode)
{
	return nearest(inode) & TLFS_POLICY_TIER;
}

static int store(struct inode *inode, u32 policy)
{
	struct tlfs_inode *ti = TLFS_I(inode);
	struct tlfs_op op;
	bool was_auto;
	int err;

	inode_lock(inode);
	err = tlfs_version_seal(inode);
	if (!err)
		err = tlfs_op_begin(TLFS_BR(inode), &op);
	if (!err) {
		was_auto = ti->policy & TLFS_POLICY_AUTO;
		ti->policy = policy;
		inode_set_ctime_current(inode);
		err = was_auto ? tlfs_op_drop_auto(&op, inode->i_ino) : 0;
		err = tlfs_op_end(&op, err ?: tlfs_op_write_inode(&op, inode, false));
	}
	inode_unlock(inode);
	return err;
}

static int set_policy(struct file *file, const struct tlfs_policy_arg *arg)
{
	struct inode *inode = file_inode(file);
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	bool inherit = arg->flags & TLFS_POLICY_INHERIT;
	int err;

	if (arg->tier > TLFS_POLICY_VOLATILE || (arg->flags & ~TLFS_POLICY_INHERIT) || (inherit && arg->tier))
		return -EINVAL;
	if (arg->tier == TLFS_POLICY_VOLATILE && !READ_ONCE(fs->allow_volatile))
		return -EOPNOTSUPP;
	if (!inode_owner_or_capable(file_mnt_idmap(file), inode))
		return -EPERM;
	err = mnt_want_write_file(file);
	if (err)
		return err;
	tlfs_set_feature(fs, &fs->super.feature_compat, TLFS_FEATURE_COMPAT_POLICY);
	err = store(inode, TLFS_POLICY_PINNED | (inherit ? 0 : arg->tier | TLFS_POLICY_LOCAL));
	mnt_drop_write_file(file);
	return err;
}

static u32 reason_flag(u32 policy)
{
	return (policy >> TLFS_POLICY_REASON_SHIFT) << 24;
}

long tlfs_policy_ioctl(struct file *file, unsigned int cmd, struct tlfs_policy_arg __user *uarg)
{
	struct inode *inode = file_inode(file);
	struct tlfs_policy_arg arg = { 0 };
	u32 policy = READ_ONCE(TLFS_I(inode)->policy);
	u8 tier = tlfs_tier(inode);

	if (cmd == TLFS_IOC_SET_POLICY)
		return copy_from_user(&arg, uarg, sizeof(arg)) ? -EFAULT : set_policy(file, &arg);
	arg.tier = tier ?: tlfs_no_history(inode) ? TLFS_POLICY_NO_HISTORY : TLFS_POLICY_FULL;
	arg.flags = (policy & TLFS_POLICY_LOCAL ? TLFS_POLICY_SET_HERE : 0) |
		    (policy & TLFS_POLICY_AUTO ? TLFS_POLICY_AUTO_SET | reason_flag(policy) : 0) |
		    (TLFS_I(inode)->flags & FS_NOCOW_FL ? TLFS_POLICY_IN_PLACE : 0) |
		    (tier == TLFS_POLICY_VOLATILE && !tlfs_volatile(inode) ? TLFS_POLICY_INACTIVE : 0);
	return copy_to_user(uarg, &arg, sizeof(arg)) ? -EFAULT : 0;
}
