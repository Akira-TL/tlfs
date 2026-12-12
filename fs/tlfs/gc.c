// SPDX-License-Identifier: GPL-2.0
#include <linux/capability.h>
#include <linux/uaccess.h>

#include <tlfs/ioctl.h>

#include "tlfs.h"

#define PERCENT_MAX 90

static void fill(struct tlfs_fs *fs, struct tlfs_history_arg *arg)
{
	arg->percent = le64_to_cpu(fs->super.history_percent) ?: TLFS_HISTORY_PERCENT;
	arg->keep_versions = READ_ONCE(fs->keep_versions);
	arg->lines_max = READ_ONCE(fs->lines_max);
	arg->total_blocks = fs->total_blocks;
	arg->free_blocks = tlfs_space_disk_free(fs);
	arg->history_blocks = atomic64_read(&fs->totals[TLFS_TALLY_HISTORY]);
	arg->line_bytes = atomic64_read(&fs->totals[TLFS_TALLY_LINES]);
	arg->limit_blocks = READ_ONCE(fs->history_limit);
	arg->snapshots = tlfs_snapshot_count(fs);
}

static int set_rules(struct tlfs_fs *fs, const struct tlfs_history_arg *arg)
{
	struct tlfs_op op;
	int err;

	if (!arg->percent || arg->percent > PERCENT_MAX || arg->lines_max < TLFS_LINES_FILE_MIN ||
	    arg->lines_max > TLFS_LINES_FILE_MAX)
		return -EINVAL;
	err = tlfs_op_begin(&fs->main, &op, TLFS_RSV_ITEMS(1));
	if (err)
		return err;
	fs->super.history_percent = cpu_to_le64(arg->percent);
	WRITE_ONCE(fs->keep_versions, arg->keep_versions);
	fs->super.lines_max = cpu_to_le64(arg->lines_max);
	WRITE_ONCE(fs->lines_max, arg->lines_max);
	WRITE_ONCE(fs->history_limit, fs->total_blocks * arg->percent / 100);
	fs->changed = true;
	err = tlfs_op_end(&op, 0);
	if (!err)
		err = tlfs_commit(fs);
	if (!err)
		tlfs_history_check(fs);
	return err;
}

static int collect(struct tlfs_fs *fs, u32 flags, u64 *freed)
{
	*freed = tlfs_history_trim(fs, flags & TLFS_HISTORY_GC_ALL ? U64_MAX : 0, false);
	return tlfs_commit(fs);
}

long tlfs_history_ioctl(struct file *file, struct tlfs_history_arg __user *uarg)
{
	struct tlfs_fs *fs = TLFS_FS(file_inode(file)->i_sb);
	struct tlfs_history_arg arg;
	int err = 0;

	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	if (arg.op != TLFS_HISTORY_GET && !capable(CAP_SYS_ADMIN))
		return -EPERM;
	arg.freed_blocks = 0;
	if (arg.op == TLFS_HISTORY_SET || arg.op == TLFS_HISTORY_GC) {
		err = mnt_want_write_file(file);
		if (err)
			return err;
		err = arg.op == TLFS_HISTORY_SET ? set_rules(fs, &arg) : collect(fs, arg.flags, &arg.freed_blocks);
		mnt_drop_write_file(file);
	} else if (arg.op != TLFS_HISTORY_GET) {
		err = -EINVAL;
	}
	if (err)
		return err;
	fill(fs, &arg);
	return copy_to_user(uarg, &arg, sizeof(arg)) ? -EFAULT : 0;
}
