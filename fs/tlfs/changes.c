// SPDX-License-Identifier: GPL-2.0
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "tlfs.h"

#define CHANGES_MAX 4096

struct collect {
	u64 since;
	struct tlfs_change *out;
	u32 room;
	u32 n;
	u64 last;
};

static int take(void *arg, const struct tlfs_key *key, const void *data, u16 size)
{
	const struct tlfs_inode_item *it = data;
	struct collect *c = arg;
	u64 transid;

	if (key->type != TLFS_INODE_KEY || size != sizeof(*it))
		return 0;
	transid = le64_to_cpu(it->transid);
	if (c->since && transid && transid <= c->since)
		return 0;
	c->out[c->n++] = (struct tlfs_change){ key->objectid, le64_to_cpu(it->parent), le64_to_cpu(it->size), transid,
					       le32_to_cpu(it->mode), le32_to_cpu(it->nlink) };
	c->last = key->objectid;
	return c->n == c->room;
}

static int sync_volume(struct super_block *sb)
{
	int err;

	down_read(&sb->s_umount);
	err = sync_filesystem(sb);
	up_read(&sb->s_umount);
	return err;
}

long tlfs_changes_ioctl(struct file *file, struct tlfs_changes_arg __user *uarg)
{
	struct tlfs_branch *br = TLFS_BR(file_inode(file));
	struct tlfs_fs *fs = br->fs;
	struct tlfs_changes_arg arg;
	struct tlfs_key after;
	struct collect c;
	int err;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	if (!arg.count)
		return -EINVAL;
	c = (struct collect){ arg.since, NULL, min_t(u32, arg.count, CHANGES_MAX), 0, arg.after };
	c.out = kvmalloc_array(c.room, sizeof(*c.out), GFP_KERNEL);
	if (!c.out)
		return -ENOMEM;
	err = arg.after ? 0 : sync_volume(fs->sb);
	arg.generation = READ_ONCE(fs->committed);
	after = (struct tlfs_key){ arg.after, TLFS_INODE_KEY, 0 };
	if (!err) {
		down_read(&br->tree.lock);
		err = tlfs_tree_scan_since(&tlfs_bh_ops, fs, br->tree.root.bnr, br->tree.root.level, &after, arg.since,
					   take, &c);
		up_read(&br->tree.lock);
	}
	arg.done = err == -ENOENT;
	if (arg.done)
		err = 0;
	arg.count = c.n;
	arg.after = c.last;
	if (!err && (copy_to_user(u64_to_user_ptr(arg.entries), c.out, c.n * sizeof(*c.out)) ||
		     copy_to_user(uarg, &arg, sizeof(arg))))
		err = -EFAULT;
	kvfree(c.out);
	return err;
}
