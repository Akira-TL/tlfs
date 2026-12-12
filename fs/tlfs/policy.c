// SPDX-License-Identifier: GPL-2.0
#include <linux/mount.h>

#include "tlfs.h"

#define POLICY_DEPTH_MAX 4096
#define POLICY_HOPS 16

struct hop {
	u32 own;
	u64 ino;
	struct inode *mem;
	bool same;
};

static u32 own_policy(u32 policy)
{
	return policy & TLFS_POLICY_LOCAL ? policy : 0;
}

static u32 for_owner(u32 own, kuid_t owner, kuid_t uid)
{
	if (!(own & TLFS_POLICY_FORCE) || (own & TLFS_POLICY_FORCE_ALL) || uid_eq(owner, uid))
		return own;
	return own & ~TLFS_POLICY_FORCE;
}

static bool takes(u32 own, u32 up)
{
	return (own & TLFS_POLICY_FORCE) || (own && !(up & TLFS_POLICY_FORCE));
}

static int read_node(struct tlfs_branch *br, struct tlfs_op *op, u64 ino, u32 *own, u64 *parent, kuid_t *owner)
{
	struct tlfs_key key = { ino, TLFS_INODE_KEY, 0 };
	struct tlfs_inode_item it;
	u16 size;
	int err = op ? tlfs_op_lookup(op, &key, &it, sizeof(it), &size) :
		       tlfs_br_lookup(br, &key, &it, sizeof(it), &size);

	if (!err && size != sizeof(it))
		err = -EUCLEAN;
	if (!err) {
		*own = own_policy(le64_to_cpu(it.policy));
		*parent = le64_to_cpu(it.parent);
		*owner = make_kuid(&init_user_ns, le32_to_cpu(it.uid));
	}
	return err;
}

static u32 cached(struct inode *inode, u32 gen, bool *hit)
{
	u64 c = READ_ONCE(TLFS_I(inode)->policy_cache);

	*hit = c >> 32 == gen;
	return (u32)c;
}

static u32 resolve(struct inode *inode, struct tlfs_op *op, u64 *src)
{
	struct tlfs_branch *br = TLFS_BR(inode);
	u32 gen = tlfs_policy_gen(TLFS_FS(inode->i_sb)), own, top = 0, forced = 0, direct = 0;
	u64 ino = inode->i_ino, up, top_src = 0, forced_src = 0, direct_src = 0;
	struct hop path[POLICY_HOPS];
	struct inode *mem = inode;
	kuid_t uid = inode->i_uid, owner = uid;
	unsigned int n = 0, depth;
	bool hit, rcu = true;
	u32 eff;

	smp_rmb();
	eff = cached(inode, gen, &hit);
	if (hit && !src)
		return eff;
	rcu_read_lock();
	own = own_policy(READ_ONCE(TLFS_I(inode)->policy));
	up = READ_ONCE(TLFS_I(inode)->parent);
	for (depth = 0; depth < POLICY_DEPTH_MAX; depth++) {
		if (n < POLICY_HOPS) {
			path[n++] = (struct hop){ own, ino, mem, uid_eq(owner, uid) };
		} else {
			if ((own & TLFS_POLICY_FORCE) && !forced) {
				forced = own;
				forced_src = ino;
			}
			if (own && !direct) {
				direct = own;
				direct_src = ino;
			}
		}
		if (!up || up == ino)
			break;
		ino = up;
		mem = rcu ? tlfs_ilookup_rcu(br, ino) : NULL;
		if (mem) {
			owner = mem->i_uid;
			top = cached(mem, gen, &hit);
			if (hit && !src && uid_eq(owner, uid))
				break;
			top = 0;
			own = for_owner(own_policy(READ_ONCE(TLFS_I(mem)->policy)), owner, uid);
			up = READ_ONCE(TLFS_I(mem)->parent);
			continue;
		}
		if (rcu) {
			rcu_read_unlock();
			rcu = false;
		}
		if (read_node(br, op, ino, &own, &up, &owner))
			break;
		own = for_owner(own, owner, uid);
	}
	if (forced) {
		top = forced;
		top_src = forced_src;
	} else if (direct && !(top & TLFS_POLICY_FORCE)) {
		top = direct;
		top_src = direct_src;
	}
	while (n--) {
		if (takes(path[n].own, top)) {
			top = path[n].own;
			top_src = path[n].ino;
		}
		if (path[n].mem && path[n].same && (rcu || !n))
			WRITE_ONCE(TLFS_I(path[n].mem)->policy_cache, (u64)gen << 32 | top);
	}
	if (rcu)
		rcu_read_unlock();
	if (src)
		*src = top_src;
	return top;
}

u32 tlfs_policy_gen(struct tlfs_fs *fs)
{
	return atomic_read(&fs->policy_gen);
}

void tlfs_policy_changed(struct tlfs_fs *fs)
{
	if (!atomic_inc_return(&fs->policy_gen))
		atomic_inc(&fs->policy_gen);
}

u32 tlfs_effective_policy(struct inode *inode, struct tlfs_op *op)
{
	return resolve(inode, op, NULL);
}

u8 tlfs_tier(struct inode *inode)
{
	return resolve(inode, NULL, NULL) & TLFS_POLICY_TIER;
}

bool tlfs_op_no_history(struct tlfs_op *op, struct inode *inode)
{
	return resolve(inode, op, NULL) & TLFS_POLICY_TIER;
}

bool tlfs_in_place_set(struct tlfs_op *op, struct inode *inode)
{
	return resolve(inode, op, NULL) & TLFS_POLICY_IN_PLACE_BIT;
}

bool tlfs_compress_set(struct inode *inode)
{
	return !IS_ENCRYPTED(inode) && !IS_VERITY(inode) && (resolve(inode, NULL, NULL) & TLFS_POLICY_COMPRESS_BIT);
}

bool tlfs_op_in_place(struct tlfs_op *op, struct inode *inode)
{
	u32 policy = resolve(inode, op, NULL);

	return (policy & TLFS_POLICY_IN_PLACE_BIT) && (policy & TLFS_POLICY_TIER) &&
	       READ_ONCE(TLFS_FS(inode->i_sb)->allow_in_place);
}

bool tlfs_in_place(struct inode *inode)
{
	return tlfs_op_in_place(NULL, inode);
}

int tlfs_op_set_nocow(struct tlfs_op *op, struct inode *inode, bool on)
{
	struct tlfs_inode *ti = TLFS_I(inode);
	u32 own = ti->policy, effective = resolve(inode, op, NULL), tier;
	int err = own & TLFS_POLICY_AUTO ? tlfs_op_drop_auto(op, inode->i_ino) : 0;

	if (on) {
		tier = (own & TLFS_POLICY_LOCAL ? own : effective) & TLFS_POLICY_TIER;
		ti->policy = (tier ?: TLFS_POLICY_NO_HISTORY) | TLFS_POLICY_IN_PLACE_BIT | TLFS_POLICY_LOCAL |
			     TLFS_POLICY_PINNED | (own & (TLFS_POLICY_FORCE | TLFS_POLICY_FORCE_ALL));
	} else {
		ti->policy = own & TLFS_POLICY_IN_PLACE_BIT ? TLFS_POLICY_PINNED : own;
		tlfs_policy_changed(op->fs);
		effective = resolve(inode, op, NULL);
		if (effective & TLFS_POLICY_IN_PLACE_BIT)
			ti->policy = (effective & TLFS_POLICY_TIER) | TLFS_POLICY_LOCAL | TLFS_POLICY_PINNED;
	}
	tlfs_policy_changed(op->fs);
	tlfs_set_feature(op->fs, &op->fs->super.feature_compat, TLFS_FEATURE_COMPAT_POLICY);
	return err;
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
		err = tlfs_op_begin(TLFS_BR(inode), &op, TLFS_RSV_ITEMS(2));
	if (!err) {
		was_auto = ti->policy & TLFS_POLICY_AUTO;
		ti->policy = policy;
		tlfs_policy_changed(TLFS_FS(inode->i_sb));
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
	bool inherit = arg->flags & TLFS_POLICY_INHERIT, forced = arg->flags & TLFS_POLICY_RECURSIVE;
	bool in_place = arg->flags & TLFS_POLICY_SET_IN_PLACE, compress = arg->flags & TLFS_POLICY_SET_COMPRESS;
	u32 forced_all = 0;
	int err;

	if (arg->tier > TLFS_POLICY_VOLATILE ||
	    (arg->flags & ~(TLFS_POLICY_INHERIT | TLFS_POLICY_RECURSIVE | TLFS_POLICY_SET_IN_PLACE |
			    TLFS_POLICY_SET_COMPRESS)) ||
	    (inherit && (arg->tier || forced || in_place || compress)) || (in_place && arg->tier == TLFS_POLICY_FULL) ||
	    (in_place && compress))
		return -EINVAL;
	if (compress && !IS_ENABLED(CONFIG_ZSTD_COMPRESS))
		return -EOPNOTSUPP;
	if (in_place && !READ_ONCE(fs->allow_in_place))
		return -EOPNOTSUPP;
	if (arg->tier == TLFS_POLICY_VOLATILE && !READ_ONCE(fs->allow_volatile))
		return -EOPNOTSUPP;
	if (!inode_owner_or_capable(file_mnt_idmap(file), inode))
		return -EPERM;
	err = mnt_want_write_file(file);
	if (err)
		return err;
	tlfs_set_feature(fs, &fs->super.feature_compat, TLFS_FEATURE_COMPAT_POLICY);
	if (forced && capable_wrt_inode_uidgid(file_mnt_idmap(file), inode, CAP_FOWNER))
		forced_all = TLFS_POLICY_FORCE_ALL;
	err = store(inode, TLFS_POLICY_PINNED | (inherit ? 0 : arg->tier | TLFS_POLICY_LOCAL) |
			   (forced ? TLFS_POLICY_FORCE | forced_all : 0) | (in_place ? TLFS_POLICY_IN_PLACE_BIT : 0) |
			   (compress ? TLFS_POLICY_COMPRESS_BIT : 0));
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
	u64 source;
	u32 policy;
	u8 tier;

	if (cmd == TLFS_IOC_SET_POLICY)
		return copy_from_user(&arg, uarg, sizeof(arg)) ? -EFAULT : set_policy(file, &arg);
	policy = resolve(inode, NULL, &source);
	tier = policy & TLFS_POLICY_TIER;
	arg.source = source;
	arg.tier = tier;
	arg.flags = (source == inode->i_ino ? TLFS_POLICY_SET_HERE : 0) |
		    (policy & TLFS_POLICY_FORCE ? TLFS_POLICY_FORCED : 0) |
		    (policy & TLFS_POLICY_AUTO ? TLFS_POLICY_AUTO_SET | reason_flag(policy) : 0) |
		    (policy & TLFS_POLICY_IN_PLACE_BIT ? TLFS_POLICY_IN_PLACE : 0) |
		    (policy & TLFS_POLICY_COMPRESS_BIT ? TLFS_POLICY_COMPRESS : 0) |
		    ((policy & TLFS_POLICY_IN_PLACE_BIT) && !tlfs_in_place(inode) ? TLFS_POLICY_IN_PLACE_INACTIVE : 0) |
		    (tier == TLFS_POLICY_VOLATILE && !tlfs_volatile(inode) ? TLFS_POLICY_INACTIVE : 0);
	return copy_to_user(uarg, &arg, sizeof(arg)) ? -EFAULT : 0;
}
