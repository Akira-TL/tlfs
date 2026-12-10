// SPDX-License-Identifier: GPL-2.0
#include <linux/cred.h>
#include <linux/fs.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include <tlfs/ioctl.h>

#include "tlfs.h"

#define CHANGE_ROOM (sizeof(struct tlfs_dir_change) + 2 * TLFS_NAME_LEN)
#define LIST_LIMIT 256

static u8 type_of(struct inode *inode)
{
	return inode ? fs_umode_to_dtype(inode->i_mode) : 0;
}

static void put_name(u8 *to, __le16 *len, const struct qstr *name)
{
	*len = cpu_to_le16(name ? name->len : 0);
	if (name)
		memcpy(to, name->name, name->len);
}

int tlfs_op_note_dir(struct tlfs_op *op, struct inode *dir, u8 kind, const struct qstr *n1, struct inode *i1,
		     const struct qstr *n2, struct inode *i2, struct inode *removed)
{
	struct tlfs_inode *td = TLFS_I(dir);
	struct tlfs_dir_change *c;
	struct timespec64 now;
	u64 change;
	u16 size;
	int err;

	if (tlfs_op_no_history(op, dir))
		return 0;
	c = kzalloc(CHANGE_ROOM, GFP_NOFS);
	if (!c)
		return -ENOMEM;
	ktime_get_real_ts64(&now);
	c->op = kind;
	c->type1 = type_of(i1);
	c->type2 = type_of(i2);
	c->uid = cpu_to_le32(from_kuid(&init_user_ns, current_fsuid()));
	c->pid = cpu_to_le32(task_tgid_nr(current));
	c->time.sec = cpu_to_le64(now.tv_sec);
	c->time.nsec = cpu_to_le32(now.tv_nsec);
	strscpy_pad(c->comm, current->comm);
	c->ino1 = cpu_to_le64(i1 ? i1->i_ino : 0);
	c->ino2 = cpu_to_le64(i2 ? i2->i_ino : 0);
	if (removed && S_ISREG(removed->i_mode)) {
		c->lineage = cpu_to_le64(TLFS_I(removed)->lineage);
		c->version = cpu_to_le64(TLFS_I(removed)->versions);
	}
	put_name((u8 *)(c + 1), &c->len1, n1);
	put_name((u8 *)(c + 1) + le16_to_cpu(c->len1), &c->len2, n2);
	size = sizeof(*c) + le16_to_cpu(c->len1) + le16_to_cpu(c->len2);
	change = td->changes + 1;
	err = tlfs_dir_delay_change(op, dir->i_ino, change, c, size,
				    change > TLFS_DIR_CHANGES_KEPT ? change - TLFS_DIR_CHANGES_KEPT : 0);
	if (!err)
		tlfs_namelog_note(op, dir, change, c, size, i1 ? i1->i_ino : 0, i2 ? i2->i_ino : 0,
				  removed ? removed->i_ino : 0);
	kfree(c);
	if (!err)
		td->changes = change;
	return err;
}

bool tlfs_dir_change_ok(const struct tlfs_dir_change *c, u16 size)
{
	u16 len1 = le16_to_cpu(c->len1), len2 = le16_to_cpu(c->len2);

	return size >= sizeof(*c) && len1 <= TLFS_NAME_LEN && len2 <= TLFS_NAME_LEN && size == sizeof(*c) + len1 + len2;
}

bool tlfs_dir_had(struct inode *dir, struct inode *inode)
{
	struct tlfs_key after = { dir->i_ino, TLFS_DIRLOG_KEY, 0 }, key;
	bool had = TLFS_I(inode)->parent == dir->i_ino;
	struct tlfs_dir_change *c = had ? NULL : kmalloc(CHANGE_ROOM, GFP_KERNEL);
	u16 size;

	while (c && !had) {
		int err = tlfs_br_next(TLFS_BR(dir), &after, &key, c, CHANGE_ROOM, &size);

		if (err || key.objectid != dir->i_ino || key.type != TLFS_DIRLOG_KEY)
			break;
		after = key;
		had = le64_to_cpu(c->ino1) == inode->i_ino || le64_to_cpu(c->ino2) == inode->i_ino;
	}
	kfree(c);
	return had;
}

static int read_change(struct tlfs_branch *br, u64 dir, u64 change, struct tlfs_dir_change *c)
{
	struct tlfs_key key = { dir, TLFS_DIRLOG_KEY, change };
	u16 size;
	int err = tlfs_br_lookup(br, &key, c, CHANGE_ROOM, &size);

	return !err && !tlfs_dir_change_ok(c, size) ? -EUCLEAN : err;
}

static void fill_info(struct tlfs_dir_change_info *info, u64 change, const struct tlfs_dir_change *c)
{
	const char *names = (const char *)(c + 1);

	memset(info, 0, sizeof(*info));
	info->change = change;
	info->time_sec = le64_to_cpu(c->time.sec);
	info->time_nsec = le32_to_cpu(c->time.nsec);
	info->uid = le32_to_cpu(c->uid);
	info->pid = le32_to_cpu(c->pid);
	info->op = c->op;
	info->type1 = c->type1;
	info->type2 = c->type2;
	memcpy(info->comm, c->comm, sizeof(info->comm));
	info->ino1 = le64_to_cpu(c->ino1);
	info->ino2 = le64_to_cpu(c->ino2);
	info->lineage = le64_to_cpu(c->lineage);
	info->version = le64_to_cpu(c->version);
	info->len1 = le16_to_cpu(c->len1);
	info->len2 = le16_to_cpu(c->len2);
	memcpy(info->name1, names, info->len1);
	memcpy(info->name2, names + info->len1, info->len2);
}

static long list_changes(struct inode *dir, struct tlfs_dir_changes_arg __user *uarg)
{
	struct tlfs_dir_changes_arg arg;
	struct tlfs_dir_change_info *info;
	struct tlfs_dir_change *c;
	struct tlfs_key after, key;
	u16 size;
	int err = 0;

	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	arg.count = min_t(u32, arg.count, LIST_LIMIT);
	arg.filled = 0;
	c = kmalloc(CHANGE_ROOM, GFP_KERNEL);
	info = kmalloc(sizeof(*info), GFP_KERNEL);
	if (!c || !info) {
		err = -ENOMEM;
		goto out;
	}
	after = (struct tlfs_key){ dir->i_ino, TLFS_DIRLOG_KEY, arg.start ? arg.start - 1 : 0 };
	while (arg.filled < arg.count) {
		err = tlfs_br_next(TLFS_BR(dir), &after, &key, c, CHANGE_ROOM, &size);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) &&
				       (key.objectid != dir->i_ino || key.type != TLFS_DIRLOG_KEY))) {
			err = 0;
			break;
		}
		if (!err && !tlfs_dir_change_ok(c, size))
			err = -EUCLEAN;
		if (err)
			break;
		after = key;
		fill_info(info, key.offset, c);
		if (copy_to_user(u64_to_user_ptr(arg.buf + (u64)arg.filled * sizeof(*info)), info, sizeof(*info))) {
			err = -EFAULT;
			break;
		}
		arg.filled++;
	}
	arg.latest = READ_ONCE(TLFS_I(dir)->changes);
	if (!err && copy_to_user(uarg, &arg, sizeof(arg)))
		err = -EFAULT;
out:
	kfree(c);
	kfree(info);
	return err;
}

static struct inode *owner_of(struct tlfs_branch *br, u64 lineage)
{
	struct tlfs_key key = { lineage, TLFS_LINEAGE_KEY, 0 };
	struct tlfs_lineage_item li;
	struct inode *inode;
	u16 size;
	int err = tlfs_br_lookup(br, &key, &li, sizeof(li), &size);

	if (err)
		return ERR_PTR(err);
	inode = tlfs_iget_br(br, le64_to_cpu(li.owner));
	if (!IS_ERR(inode) && TLFS_I(inode)->lineage != lineage) {
		iput(inode);
		return ERR_PTR(-ENOENT);
	}
	return inode;
}

static long read_removed(struct file *file, struct tlfs_read_removed_arg __user *uarg)
{
	struct inode *dir = file_inode(file), *owner;
	struct tlfs_read_removed_arg arg;
	struct tlfs_read_version_arg va;
	struct tlfs_dir_change *c;
	long ret;

	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	c = kmalloc(CHANGE_ROOM, GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	ret = read_change(TLFS_BR(dir), dir->i_ino, arg.change, c);
	if (!ret && (!c->lineage || !c->version))
		ret = -ENOENT;
	owner = ret ? ERR_PTR(ret) : owner_of(TLFS_BR(dir), le64_to_cpu(c->lineage));
	va = (struct tlfs_read_version_arg){ le64_to_cpu(c->version), arg.offset, arg.len, arg.buf };
	kfree(c);
	if (IS_ERR(owner))
		return PTR_ERR(owner);
	ret = inode_permission(file_mnt_idmap(file), owner, MAY_READ);
	if (!ret)
		ret = tlfs_read_inode_version(owner, &va);
	iput(owner);
	return ret;
}

long tlfs_dir_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct inode *dir = file_inode(file);
	int err = S_ISDIR(dir->i_mode) ? tlfs_dir_settle(dir) : -ENOTTY;

	if (err)
		return err;
	switch (cmd) {
	case TLFS_IOC_DIR_CHANGES:
		return list_changes(dir, (struct tlfs_dir_changes_arg __user *)arg);
	case TLFS_IOC_READ_REMOVED:
		return read_removed(file, (struct tlfs_read_removed_arg __user *)arg);
	default:
		return -ENOTTY;
	}
}
