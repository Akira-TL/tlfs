// SPDX-License-Identifier: GPL-2.0
#include <linux/dcache.h>
#include <linux/slab.h>

#include "tlfs.h"
#include "trace.h"

struct advice {
	struct list_head link;
	struct inode *inode;
	u8 reason;
	char path[];
};

static u32 auto_policy(u8 reason)
{
	return TLFS_POLICY_NO_HISTORY | TLFS_POLICY_LOCAL | TLFS_POLICY_AUTO |
	       (reason == TLFS_AUTO_GATE_IN_PLACE ? TLFS_POLICY_IN_PLACE_BIT : 0) |
	       ((u32)reason << TLFS_POLICY_REASON_SHIFT);
}

static bool automatic(u32 policy)
{
	return !(policy & TLFS_POLICY_PINNED) && (!(policy & TLFS_POLICY_LOCAL) || (policy & TLFS_POLICY_AUTO));
}

static int write_index(struct tlfs_op *op, struct inode *inode, u8 reason, const char *path)
{
	struct tlfs_key key = { TLFS_AUTO_OBJECTID, TLFS_AUTO_KEY, inode->i_ino };
	u16 len = strnlen(path, TLFS_AUTO_PATH_MAX - 1);
	u8 *item = kmalloc(1 + len, GFP_NOFS);
	int err;

	if (!item)
		return -ENOMEM;
	item[0] = reason;
	memcpy(item + 1, path, len);
	err = tlfs_op_put(op, &key, item, 1 + len, true);
	kfree(item);
	return err;
}

int tlfs_op_drop_auto(struct tlfs_op *op, u64 ino)
{
	struct tlfs_key key = { TLFS_AUTO_OBJECTID, TLFS_AUTO_KEY, ino };
	int err = tlfs_op_delete(op, &key);

	return err == -ENOENT ? 0 : err;
}

bool tlfs_auto_wants(struct inode *inode, bool in_place)
{
	u32 eff;

	if (!READ_ONCE(TLFS_FS(inode->i_sb)->auto_policy) || !automatic(READ_ONCE(TLFS_I(inode)->policy)))
		return false;
	eff = tlfs_effective_policy(inode, NULL);
	if ((eff & (TLFS_POLICY_FORCE | TLFS_POLICY_PINNED)) || ((eff & TLFS_POLICY_TIER) && !(eff & TLFS_POLICY_AUTO)))
		return false;
	return in_place ? !(eff & TLFS_POLICY_IN_PLACE_BIT) : !(eff & TLFS_POLICY_TIER);
}

void tlfs_auto_suggest(struct dentry *dentry, struct inode *inode, u8 reason)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	char *buf = kmalloc(TLFS_AUTO_PATH_MAX, GFP_NOFS), *path;
	struct advice *a = NULL;
	bool queued = false;
	size_t len = 0;

	path = buf ? dentry_path_raw(dentry, buf, TLFS_AUTO_PATH_MAX) : ERR_PTR(-ENOMEM);
	if (!IS_ERR(path)) {
		len = strlen(path) + 1;
		a = kmalloc(struct_size(a, path, len), GFP_NOFS);
	}
	if (a) {
		memcpy(a->path, path, len);
		a->reason = reason;
		a->inode = igrab(inode);
		spin_lock(&fs->advice_lock);
		queued = a->inode && !fs->advice_closed;
		if (queued) {
			list_add_tail(&a->link, &fs->advice_list);
			queue_work(system_unbound_wq, &fs->advice_work);
		}
		spin_unlock(&fs->advice_lock);
	}
	if (a && !queued) {
		iput(a->inode);
		kfree(a);
	}
	kfree(buf);
}

static void apply(struct advice *a)
{
	struct inode *inode = a->inode;
	struct tlfs_inode *ti = TLFS_I(inode);
	struct tlfs_op op;

	inode_lock(inode);
	if (inode->i_nlink && automatic(ti->policy) && !tlfs_meta_space(TLFS_FS(inode->i_sb)) &&
	    !tlfs_version_seal(inode) && !tlfs_op_begin(TLFS_BR(inode), &op)) {
		ti->policy = auto_policy(a->reason);
		tlfs_policy_changed(TLFS_FS(inode->i_sb));
		if (!tlfs_op_end(&op, write_index(&op, inode, a->reason, a->path) ?:
					   tlfs_op_write_inode(&op, inode, false)))
			trace_tlfs_auto_apply(inode, a->reason);
	}
	inode_unlock(inode);
}

void tlfs_auto_work(struct work_struct *work)
{
	struct tlfs_fs *fs = container_of(work, struct tlfs_fs, advice_work);
	struct advice *a;

	for (;;) {
		spin_lock(&fs->advice_lock);
		a = list_first_entry_or_null(&fs->advice_list, struct advice, link);
		if (a)
			list_del(&a->link);
		spin_unlock(&fs->advice_lock);
		if (!a)
			return;
		apply(a);
		iput(a->inode);
		kfree(a);
	}
}

void tlfs_auto_init(struct tlfs_fs *fs)
{
	spin_lock_init(&fs->advice_lock);
	INIT_LIST_HEAD(&fs->advice_list);
	INIT_WORK(&fs->advice_work, tlfs_auto_work);
}

void tlfs_auto_flush(struct tlfs_fs *fs)
{
	flush_work(&fs->advice_work);
}

void tlfs_auto_close(struct tlfs_fs *fs)
{
	spin_lock(&fs->advice_lock);
	fs->advice_closed = true;
	spin_unlock(&fs->advice_lock);
	flush_work(&fs->advice_work);
}

static bool visible(struct tlfs_branch *br, u64 ino)
{
	struct tlfs_key key = { ino, TLFS_INODE_KEY, 0 };
	struct tlfs_inode_item it;

	return capable(CAP_SYS_ADMIN) ||
	       (!tlfs_br_lookup_item(br, &key, &it, sizeof(it)) &&
		uid_eq(current_fsuid(), make_kuid(&init_user_ns, le32_to_cpu(it.uid))));
}

long tlfs_auto_ioctl(struct file *file, struct tlfs_auto_arg __user *uarg)
{
	struct tlfs_key after = { TLFS_AUTO_OBJECTID, TLFS_AUTO_KEY, 0 }, key;
	struct tlfs_branch *br = TLFS_BR(file_inode(file));
	struct tlfs_auto_arg *arg = kzalloc(sizeof(*arg), GFP_KERNEL);
	u8 *item = kmalloc(TLFS_AUTO_PATH_MAX + 1, GFP_KERNEL);
	u16 size;
	int err = arg && item ? 0 : -ENOMEM;

	if (!err && get_user(after.offset, &uarg->ino))
		err = -EFAULT;
	while (!err) {
		err = tlfs_br_next(br, &after, &key, item, TLFS_AUTO_PATH_MAX + 1, &size);
		if (!err && (key.objectid != TLFS_AUTO_OBJECTID || key.type != TLFS_AUTO_KEY))
			err = -ENOENT;
		if (err || visible(br, key.offset))
			break;
		after = key;
	}
	if (!err && !size)
		err = -EUCLEAN;
	if (!err) {
		arg->ino = key.offset;
		arg->reason = item[0];
		arg->len = size - 1;
		memcpy(arg->path, item + 1, size - 1);
		if (copy_to_user(uarg, arg, sizeof(*arg)))
			err = -EFAULT;
	}
	kfree(item);
	kfree(arg);
	return err;
}
