// SPDX-License-Identifier: GPL-2.0
#include <linux/capability.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include <tlfs/ioctl.h>

#include "tlfs.h"

#define LIST_LIMIT 256

void tlfs_branch_init(struct tlfs_fs *fs, struct tlfs_branch *br, u64 id)
{
	br->fs = fs;
	br->id = id;
	init_rwsem(&br->tree.lock);
	spin_lock_init(&br->count_lock);
	xa_init(&br->name_changed);
	xa_init(&br->vers_changed);
	xa_init(&br->ext_changed);
	xa_init(&br->lines_pending);
	xa_init(&br->delayed);
	xa_init(&br->dir_pending);
	mutex_init(&br->pending_lock);
	INIT_LIST_HEAD(&br->name_ops);
	xa_init(&br->name_by_ino);
	xa_init(&br->name_by_dir);
	mutex_init(&br->names_lock);
	xa_init(&br->orphans);
	xa_init(&br->released);
	mutex_init(&br->delayed_lock);
	xa_init(&br->bare);
	xa_init(&br->maps);
	atomic_set(&br->inodes, 0);
}

static u64 own(u64 count, u64 inherited)
{
	return count - min(count, inherited);
}

static void recount(struct tlfs_branch *br)
{
	u64 now[TLFS_TALLIES] = {
		[TLFS_TALLY_INODES] = own(br->inode_count, br->inherited_inodes),
		[TLFS_TALLY_HISTORY] = own(br->history_blocks, br->inherited_history),
		[TLFS_TALLY_LINES] = own(br->line_bytes, br->inherited_lines),
	};
	unsigned int i;

	for (i = 0; i < TLFS_TALLIES; i++) {
		atomic64_add(now[i] - br->counted[i], &br->fs->totals[i]);
		br->counted[i] = now[i];
	}
}

void tlfs_br_add(struct tlfs_branch *br, u64 *count, s64 delta)
{
	spin_lock(&br->count_lock);
	*count = delta < 0 ? *count - min_t(u64, *count, -delta) : *count + delta;
	recount(br);
	spin_unlock(&br->count_lock);
}

void tlfs_br_recount(struct tlfs_branch *br)
{
	spin_lock(&br->count_lock);
	recount(br);
	spin_unlock(&br->count_lock);
}

static void uncount(struct tlfs_branch *br)
{
	unsigned int i;

	spin_lock(&br->count_lock);
	for (i = 0; i < TLFS_TALLIES; i++) {
		atomic64_sub(br->counted[i], &br->fs->totals[i]);
		br->counted[i] = 0;
	}
	spin_unlock(&br->count_lock);
}

static void branch_free(struct tlfs_branch *br)
{
	uncount(br);
	xa_destroy(&br->name_changed);
	xa_destroy(&br->vers_changed);
	tlfs_log_forget_extents(br);
	xa_destroy(&br->lines_pending);
	tlfs_delayed_free(br);
	xa_destroy(&br->orphans);
	xa_destroy(&br->released);
	xa_destroy(&br->bare);
	xa_destroy(&br->maps);
	if (br->dev)
		free_anon_bdev(br->dev);
	if (br != &br->fs->main)
		kfree_rcu(br, rcu);
}

static void from_item(struct tlfs_branch *br, const struct tlfs_branch_item *it)
{
	br->tree.root = (struct tlfs_root){ .bnr = le64_to_cpu(it->root), .level = it->level, .owner = br->id };
	br->base = (struct tlfs_root){ .bnr = le64_to_cpu(it->base_root), .level = it->base_level, .owner = br->id };
	br->parent = le64_to_cpu(it->parent);
	br->ctime.tv_sec = le64_to_cpu(it->ctime.sec);
	br->ctime.tv_nsec = le32_to_cpu(it->ctime.nsec);
	br->readonly = le64_to_cpu(it->flags) & TLFS_BRANCH_READONLY;
	br->name_len = min_t(u8, it->name_len, TLFS_BRANCH_NAME_LEN);
	memcpy(br->name, it->name, br->name_len);
	if (br == &br->fs->main)
		return;
	br->inode_count = le64_to_cpu(it->inode_count);
	br->history_blocks = le64_to_cpu(it->history_blocks);
	br->line_bytes = le64_to_cpu(it->line_bytes);
	br->fork_seq = le64_to_cpu(it->fork_seq);
	br->inherited_inodes = le64_to_cpu(it->inherited_inodes);
	br->inherited_history = le64_to_cpu(it->inherited_history);
	br->inherited_lines = le64_to_cpu(it->inherited_lines);
}

static void to_item(const struct tlfs_branch *br, struct tlfs_branch_item *it)
{
	memset(it, 0, sizeof(*it));
	it->root = cpu_to_le64(br->tree.root.bnr);
	it->level = br->tree.root.level;
	it->base_root = cpu_to_le64(br->base.bnr);
	it->base_level = br->base.level;
	it->parent = cpu_to_le64(br->parent);
	it->flags = cpu_to_le64(br->readonly ? TLFS_BRANCH_READONLY : 0);
	it->generation = cpu_to_le64(br->fs->generation);
	it->ctime.sec = cpu_to_le64(br->ctime.tv_sec);
	it->ctime.nsec = cpu_to_le32(br->ctime.tv_nsec);
	it->name_len = br->name_len;
	memcpy(it->name, br->name, br->name_len);
	it->inode_count = cpu_to_le64(br->inode_count);
	it->history_blocks = cpu_to_le64(br->history_blocks);
	it->line_bytes = cpu_to_le64(br->line_bytes);
	it->fork_seq = cpu_to_le64(br->fork_seq);
	it->inherited_inodes = cpu_to_le64(br->inherited_inodes);
	it->inherited_history = cpu_to_le64(br->inherited_history);
	it->inherited_lines = cpu_to_le64(br->inherited_lines);
}

int tlfs_branches_load(struct tlfs_fs *fs)
{
	struct tlfs_key after = { 0, 0, 0 }, key;
	struct tlfs_branch_item it;
	bool main = false;
	u16 size;
	int err;

	while (!(err = tlfs_tree_next(&tlfs_node_ops, fs, fs->roots.root.bnr, fs->roots.root.level, &after, &key,
				      &it, sizeof(it), &size)) || err == -EOVERFLOW) {
		struct tlfs_branch *br = &fs->main;

		after = key;
		if (key.type != TLFS_BRANCH_KEY)
			continue;
		if (err || size != sizeof(it))
			return -EUCLEAN;
		if (key.objectid != TLFS_MAIN_BRANCH) {
			br = kzalloc(sizeof(*br), GFP_KERNEL);
			if (!br)
				return -ENOMEM;
			tlfs_branch_init(fs, br, key.objectid);
			err = get_anon_bdev(&br->dev);
			if (err) {
				kfree(br);
				return err;
			}
		}
		main |= br == &fs->main;
		from_item(br, &it);
		tlfs_br_recount(br);
		err = xa_err(xa_store(&fs->branches, key.objectid, br, GFP_KERNEL));
		if (err) {
			branch_free(br);
			return err;
		}
		if (key.objectid >= fs->next_branch)
			fs->next_branch = key.objectid + 1;
	}
	if (err != -ENOENT)
		return err;
	return main ? 0 : -EUCLEAN;
}

int tlfs_branches_save(struct tlfs_fs *fs)
{
	struct tlfs_branch_item it;
	struct tlfs_branch *br;
	unsigned long id;
	void *entry;
	int err = 0;

	xa_for_each(&fs->gone, id, entry) {
		struct tlfs_key key = { id, TLFS_BRANCH_KEY, 0 };

		err = tlfs_tree_delete(&tlfs_tx_ops, fs, fs->generation, &fs->roots.root, &key);
		if (err && err != -ENOENT)
			return err;
		xa_erase(&fs->gone, id);
	}
	xa_for_each(&fs->branches, id, br) {
		struct tlfs_key key = { id, TLFS_BRANCH_KEY, 0 };

		if (!br->tree.moved && !br->fresh)
			continue;
		to_item(br, &it);
		err = tlfs_tree_put(&tlfs_tx_ops, fs, fs->generation, &fs->roots.root, &key, &it, sizeof(it), true);
		if (err)
			return err;
		br->tree.moved = false;
		br->fresh = false;
	}
	return 0;
}

void tlfs_branches_free(struct tlfs_fs *fs)
{
	struct tlfs_branch *br;
	unsigned long id;

	xa_for_each(&fs->branches, id, br)
		branch_free(br);
	xa_destroy(&fs->branches);
	xa_destroy(&fs->gone);
}

static struct tlfs_branch *by_name(struct tlfs_fs *fs, const char *name, u32 len)
{
	struct tlfs_branch *br;
	unsigned long id;

	xa_for_each(&fs->branches, id, br)
		if (br->name_len == len && !memcmp(br->name, name, len))
			return br;
	return NULL;
}

int tlfs_branch_create(struct tlfs_fs *fs, struct tlfs_branch *parent, const char *name, u32 len, u64 *id)
{
	struct tlfs_branch *br;
	struct tlfs_op op;
	struct tlfs_root snap;
	int err;

	if (by_name(fs, name, len))
		return -EEXIST;
	br = kzalloc(sizeof(*br), GFP_KERNEL);
	if (!br)
		return -ENOMEM;
	err = get_anon_bdev(&br->dev) ?: tlfs_tx_begin(fs);
	if (!err)
		tlfs_op_enter(parent, &op);
	if (err) {
		if (br->dev)
			free_anon_bdev(br->dev);
		kfree(br);
		return err;
	}
	tlfs_branch_init(fs, br, fs->next_branch);
	err = tlfs_op_flush_delayed(&op);
	snap = tlfs_root_snapshot(&parent->tree.root);
	if (!err)
		err = tlfs_ref_node(fs, snap.bnr, 1);
	if (!err)
		err = tlfs_ref_node(fs, snap.bnr, 1);
	op.changed = true;
	if (!err) {
		br->tree.root = (struct tlfs_root){ .bnr = snap.bnr, .level = snap.level, .owner = br->id };
		br->base = br->tree.root;
		br->parent = parent->id;
		ktime_get_real_ts64(&br->ctime);
		br->name_len = len;
		memcpy(br->name, name, len);
		br->inode_count = parent->inode_count;
		br->history_blocks = parent->history_blocks;
		br->line_bytes = parent->line_bytes;
		br->fork_seq = fs->next_seq;
		br->inherited_inodes = parent->inode_count;
		br->inherited_history = parent->history_blocks;
		br->inherited_lines = parent->line_bytes;
		tlfs_br_recount(br);
		br->fresh = true;
		fs->changed = true;
		err = xa_err(xa_store(&fs->branches, br->id, br, GFP_NOFS));
	}
	if (!err)
		*id = fs->next_branch++;
	err = tlfs_op_end(&op, err);
	if (err) {
		xa_erase(&fs->branches, br->id);
		branch_free(br);
		return err;
	}
	return tlfs_quota_branch(br, true);
}

static int delete(struct tlfs_fs *fs, struct tlfs_branch *br)
{
	int err;

	if (br == &fs->main)
		return -EINVAL;
	if (atomic_read(&br->inodes))
		shrink_dcache_sb(fs->sb);
	if (atomic_read(&br->inodes) || tlfs_worktree_uses(fs, br->id))
		return -EBUSY;
	err = tlfs_quota_branch(br, false);
	if (err)
		return err;
	err = tlfs_tx_begin(fs);
	if (err)
		return err;
	down_write(&br->tree.lock);
	err = tlfs_tree_drop(&tlfs_tx_ops, fs, &br->tree.root);
	if (!err && br->base.bnr)
		err = tlfs_tree_drop(&tlfs_tx_ops, fs, &br->base);
	if (!err)
		err = xa_err(xa_store(&fs->gone, br->id, xa_mk_value(1), GFP_NOFS));
	fs->changed = true;
	if (err)
		tlfs_abort(fs, err);
	else
		xa_erase(&fs->branches, br->id);
	up_write(&br->tree.lock);
	tlfs_tx_end(fs);
	if (!err)
		branch_free(br);
	return err;
}

static int list(struct tlfs_fs *fs, struct tlfs_branch_arg *arg)
{
	struct tlfs_branch *br;
	unsigned long id;

	arg->count = min_t(u32, arg->count, LIST_LIMIT);
	arg->filled = 0;
	mutex_lock(&fs->branch_lock);
	xa_for_each_start(&fs->branches, id, br, arg->id) {
		struct tlfs_branch_info info = {
			.id = br->id, .parent = br->parent, .ctime_sec = br->ctime.tv_sec, .name_len = br->name_len,
			.flags = br->readonly ? TLFS_BRANCH_INFO_READONLY : 0,
		};

		if (arg->filled == arg->count)
			break;
		memcpy(info.name, br->name, br->name_len);
		if (copy_to_user(u64_to_user_ptr(arg->list + (u64)arg->filled * sizeof(info)), &info, sizeof(info))) {
			mutex_unlock(&fs->branch_lock);
			return -EFAULT;
		}
		arg->filled++;
	}
	mutex_unlock(&fs->branch_lock);
	return 0;
}

static int freeze(struct tlfs_fs *fs, struct tlfs_branch *br)
{
	if (br == &fs->main)
		return -EINVAL;
	if (atomic_read(&br->inodes))
		shrink_dcache_sb(fs->sb);
	if (atomic_read(&br->inodes))
		return -EBUSY;
	WRITE_ONCE(br->readonly, true);
	xa_destroy(&br->lines_pending);
	br->fresh = true;
	fs->changed = true;
	return 0;
}

int tlfs_branch_drop(struct tlfs_fs *fs, u64 id)
{
	struct tlfs_branch *br;
	int err;

	mutex_lock(&fs->branch_lock);
	br = xa_load(&fs->branches, id);
	err = br ? delete(fs, br) : -ENOENT;
	mutex_unlock(&fs->branch_lock);
	return err ? err : tlfs_commit(fs);
}

static int change(struct file *file, struct tlfs_branch_arg *arg)
{
	struct tlfs_fs *fs = TLFS_FS(file_inode(file)->i_sb);
	char name[TLFS_BRANCH_NAME_LEN];
	struct tlfs_branch *br;
	int err;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!arg->name_len || arg->name_len > TLFS_BRANCH_NAME_LEN)
		return -EINVAL;
	if (copy_from_user(name, u64_to_user_ptr(arg->name), arg->name_len))
		return -EFAULT;
	err = mnt_want_write_file(file);
	if (err)
		return err;
	mutex_lock(&fs->branch_lock);
	if (arg->op == TLFS_BRANCH_CREATE) {
		br = arg->parent ? xa_load(&fs->branches, arg->parent) : TLFS_BR(file_inode(file));
		err = br ? tlfs_branch_create(fs, br, name, arg->name_len, &arg->id) : -ENOENT;
	} else {
		br = by_name(fs, name, arg->name_len);
		err = !br ? -ENOENT : arg->op == TLFS_BRANCH_FREEZE ? freeze(fs, br) : delete(fs, br);
	}
	mutex_unlock(&fs->branch_lock);
	mnt_drop_write_file(file);
	return err ? err : tlfs_commit(fs);
}

long tlfs_branch_ioctl(struct file *file, struct tlfs_branch_arg __user *uarg)
{
	struct tlfs_branch_arg arg;
	int err;

	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	if (arg.op == TLFS_BRANCH_LIST)
		err = list(TLFS_FS(file_inode(file)->i_sb), &arg);
	else if (arg.op == TLFS_BRANCH_CREATE || arg.op == TLFS_BRANCH_DELETE || arg.op == TLFS_BRANCH_FREEZE)
		err = change(file, &arg);
	else
		err = -EINVAL;
	if (!err && copy_to_user(uarg, &arg, sizeof(arg)))
		err = -EFAULT;
	return err;
}
