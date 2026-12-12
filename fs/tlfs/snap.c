// SPDX-License-Identifier: GPL-2.0
#include <linux/cred.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include <tlfs/ioctl.h>

#include "tlfs.h"

#define SNAP_ROOM (sizeof(struct tlfs_snapshot) + TLFS_SNAP_NAME)
#define LIST_LIMIT 256

static int next_snap(struct tlfs_fs *fs, struct tlfs_op *op, struct tlfs_key *after, struct tlfs_key *key, u8 *buf,
		     u16 *size)
{
	int err;

	if (op && op->br == &fs->main)
		err = tlfs_op_next(op, after, key, buf, SNAP_ROOM, size);
	else if (op)
		err = tlfs_br_next_nested(&fs->main, after, key, buf, SNAP_ROOM, size);
	else
		err = tlfs_br_next(&fs->main, after, key, buf, SNAP_ROOM, size);

	if (err == -ENOENT || ((!err || err == -EOVERFLOW) &&
			       (key->objectid != TLFS_SNAP_OBJECTID || key->type != TLFS_SNAP_KEY)))
		return -ENOENT;
	if (!err && (*size < sizeof(struct tlfs_snapshot) ||
		     *size != sizeof(struct tlfs_snapshot) + le16_to_cpu(((struct tlfs_snapshot *)buf)->name_len)))
		err = -EUCLEAN;
	*after = *key;
	return err;
}

int tlfs_op_snapshot_seqs(struct tlfs_op *op, u64 **seqs, u32 *n)
{
	struct tlfs_key after = { TLFS_SNAP_OBJECTID, TLFS_SNAP_KEY - 1, ~0ULL }, key;
	u8 buf[SNAP_ROOM];
	u32 cap = 0;
	u16 size;
	int err;

	*seqs = NULL;
	*n = 0;
	while (!(err = next_snap(op->fs, op, &after, &key, buf, &size))) {
		if (*n == cap) {
			u64 *more = krealloc(*seqs, (cap ? cap * 2 : 16) * sizeof(u64), GFP_NOFS);

			if (!more)
				return -ENOMEM;
			*seqs = more;
			cap = cap ? cap * 2 : 16;
		}
		(*seqs)[(*n)++] = le64_to_cpu(((struct tlfs_snapshot *)buf)->seq);
	}
	return err == -ENOENT ? 0 : err;
}

static int find_snap(struct tlfs_fs *fs, struct tlfs_op *op, const char *name, u32 len, struct tlfs_key *found,
		     kuid_t *maker)
{
	struct tlfs_key after = { TLFS_SNAP_OBJECTID, TLFS_SNAP_KEY - 1, ~0ULL }, key;
	u8 buf[SNAP_ROOM];
	u16 size;
	int err;

	while (!(err = next_snap(fs, op, &after, &key, buf, &size))) {
		struct tlfs_snapshot *s = (struct tlfs_snapshot *)buf;

		if (le16_to_cpu(s->name_len) == len && !memcmp(s + 1, name, len)) {
			*found = key;
			*maker = make_kuid(&init_user_ns, le32_to_cpu(s->uid));
			return 0;
		}
	}
	return err;
}

void tlfs_snapshot_load(struct tlfs_fs *fs)
{
	struct tlfs_key after = { TLFS_SNAP_OBJECTID, TLFS_SNAP_KEY - 1, ~0ULL }, key;
	u8 buf[SNAP_ROOM];
	u32 n = 0;
	u16 size;

	while (!next_snap(fs, NULL, &after, &key, buf, &size))
		n++;
	fs->snapshots = n;
}

u32 tlfs_snapshot_count(struct tlfs_fs *fs)
{
	return READ_ONCE(fs->snapshots);
}

int tlfs_snapshot_point(struct tlfs_fs *fs, u64 id, struct tlfs_point *at)
{
	struct tlfs_key key = { TLFS_SNAP_OBJECTID, TLFS_SNAP_KEY, id };
	u8 buf[SNAP_ROOM];
	struct tlfs_snapshot *s = (struct tlfs_snapshot *)buf;
	u16 size;
	int err = tlfs_br_lookup(&fs->main, &key, buf, SNAP_ROOM, &size);

	if (err)
		return err;
	at->ns = tlfs_ns(&s->time);
	at->seq = le64_to_cpu(s->seq);
	return 0;
}

static int create(struct file *file, const char *name, u32 len, u64 *id)
{
	struct inode *dir = file_inode(file);
	struct tlfs_fs *fs = TLFS_FS(dir->i_sb);
	u8 buf[SNAP_ROOM];
	struct tlfs_snapshot *s = (struct tlfs_snapshot *)buf;
	struct timespec64 now;
	struct tlfs_key key;
	struct tlfs_op op;
	kuid_t maker;
	int err;

	if (!S_ISDIR(dir->i_mode))
		return -ENOTDIR;
	err = inode_permission(file_mnt_idmap(file), dir, MAY_WRITE);
	if (!err)
		err = tlfs_op_begin(&fs->main, &op, TLFS_RSV_ITEMS(4));
	if (err)
		return err;
	err = find_snap(fs, &op, name, len, &key, &maker);
	if (!err)
		err = -EEXIST;
	else if (err == -ENOENT)
		err = 0;
	if (!err) {
		ktime_get_real_ts64(&now);
		memset(s, 0, sizeof(*s));
		s->seq = cpu_to_le64(fs->next_seq);
		s->time.sec = cpu_to_le64(now.tv_sec);
		s->time.nsec = cpu_to_le32(now.tv_nsec);
		s->scope = cpu_to_le64(dir->i_ino);
		s->uid = cpu_to_le32(from_kuid(&init_user_ns, current_fsuid()));
		s->name_len = cpu_to_le16(len);
		memcpy(s + 1, name, len);
		*id = fs->next_snapshot;
		key = (struct tlfs_key){ TLFS_SNAP_OBJECTID, TLFS_SNAP_KEY, *id };
		err = tlfs_op_put(&op, &key, buf, sizeof(*s) + len, false);
	}
	if (!err) {
		fs->next_snapshot++;
		WRITE_ONCE(fs->snapshots, fs->snapshots + 1);
	}
	err = tlfs_op_end(&op, err);
	return err ? err : tlfs_commit(fs);
}

static int delete(struct file *file, const char *name, u32 len)
{
	struct inode *dir = file_inode(file);
	struct tlfs_fs *fs = TLFS_FS(dir->i_sb);
	struct tlfs_key key;
	struct tlfs_op op;
	kuid_t maker;
	int err = inode_permission(file_mnt_idmap(file), dir, MAY_WRITE);

	if (!err)
		err = tlfs_op_begin(&fs->main, &op, TLFS_RSV_DELETE | 4);
	if (err)
		return err;
	err = find_snap(fs, &op, name, len, &key, &maker);
	if (!err && !uid_eq(current_fsuid(), maker) && !capable(CAP_SYS_ADMIN))
		err = -EPERM;
	if (!err)
		err = tlfs_op_delete(&op, &key);
	if (!err)
		WRITE_ONCE(fs->snapshots, fs->snapshots - 1);
	err = tlfs_op_end(&op, err);
	if (!err)
		tlfs_history_check(fs);
	return err;
}

static int list(struct tlfs_fs *fs, struct tlfs_snapshot_arg *arg)
{
	struct tlfs_key after = { TLFS_SNAP_OBJECTID, TLFS_SNAP_KEY, arg->id ? arg->id - 1 : 0 }, key;
	u8 buf[SNAP_ROOM];
	u16 size;
	int err = 0;

	arg->count = min_t(u32, arg->count, LIST_LIMIT);
	arg->filled = 0;
	while (arg->filled < arg->count && !(err = next_snap(fs, NULL, &after, &key, buf, &size))) {
		struct tlfs_snapshot *s = (struct tlfs_snapshot *)buf;
		struct tlfs_snapshot_info info = {
			.id = key.offset, .time_sec = le64_to_cpu(s->time.sec), .time_nsec = le32_to_cpu(s->time.nsec),
			.scope = le64_to_cpu(s->scope),
			.seq = le64_to_cpu(s->seq), .uid = le32_to_cpu(s->uid), .name_len = le16_to_cpu(s->name_len),
		};

		memcpy(info.name, s + 1, info.name_len);
		if (copy_to_user(u64_to_user_ptr(arg->list + (u64)arg->filled * sizeof(info)), &info, sizeof(info)))
			return -EFAULT;
		arg->filled++;
	}
	return err == -ENOENT ? 0 : err;
}

long tlfs_snapshot_ioctl(struct file *file, struct tlfs_snapshot_arg __user *uarg)
{
	struct tlfs_snapshot_arg arg;
	char name[TLFS_SNAP_NAME];
	int err;

	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	if (arg.op == TLFS_SNAPSHOT_LIST) {
		err = list(TLFS_FS(file_inode(file)->i_sb), &arg);
	} else {
		if (!arg.name_len || arg.name_len > TLFS_SNAP_NAME)
			return -EINVAL;
		if (copy_from_user(name, u64_to_user_ptr(arg.name), arg.name_len))
			return -EFAULT;
		err = mnt_want_write_file(file);
		if (err)
			return err;
		if (arg.op == TLFS_SNAPSHOT_CREATE)
			err = create(file, name, arg.name_len, &arg.id);
		else if (arg.op == TLFS_SNAPSHOT_DELETE)
			err = delete(file, name, arg.name_len);
		else
			err = -EINVAL;
		mnt_drop_write_file(file);
	}
	if (!err && copy_to_user(uarg, &arg, sizeof(arg)))
		err = -EFAULT;
	return err;
}

long tlfs_read_at_ioctl(struct file *file, struct tlfs_read_at_arg __user *uarg)
{
	struct super_block *sb = file_inode(file)->i_sb;
	struct tlfs_read_version_arg va;
	struct tlfs_version_item item;
	struct tlfs_read_at_arg arg;
	struct tlfs_point at;
	struct inode *inode;
	u64 version;
	long ret;

	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	ret = tlfs_snapshot_point(TLFS_FS(sb), arg.snapshot, &at);
	if (ret)
		return ret;
	inode = tlfs_iget_br(TLFS_BR(file_inode(file)), arg.ino);
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	ret = S_ISREG(inode->i_mode) ? inode_permission(file_mnt_idmap(file), inode, MAY_READ) : -EINVAL;
	if (!ret && !tlfs_dir_had(file_inode(file), inode))
		ret = -ENOENT;
	if (!ret)
		ret = tlfs_version_before(TLFS_BR(inode), READ_ONCE(TLFS_I(inode)->lineage), &at, &version, &item);
	if (!ret && !version)
		ret = -ENOENT;
	if (!ret) {
		va = (struct tlfs_read_version_arg){ version, arg.offset, arg.len, arg.buf };
		ret = tlfs_read_inode_version(inode, &va);
	}
	iput(inode);
	return ret;
}
