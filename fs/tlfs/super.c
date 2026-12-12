// SPDX-License-Identifier: GPL-2.0
#include <linux/blkdev.h>
#include <linux/fs_context.h>
#include <linux/fs_parser.h>
#include <linux/module.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/statfs.h>
#include <linux/uaccess.h>

#include <tlfs/ioctl.h>

#include <linux/quotaops.h>

#include "tlfs.h"
#define CREATE_TRACE_POINTS
#include "trace.h"

struct tlfs_mount_opts {
	bool discard;
	bool allow_volatile;
	bool auto_policy;
	bool norecovery;
	bool allow_in_place;
	unsigned int commit_secs;
	unsigned int quota;
};

static int read_super(struct super_block *sb, struct tlfs_fs *fs)
{
	struct tlfs_super best;
	bool found = false;
	unsigned int slot, i;

	for (slot = 0; slot < TLFS_SB_SLOTS; slot++) {
		struct buffer_head *bh = sb_bread(sb, TLFS_SB_FIRST + slot);
		const struct tlfs_super *disk;
		const char *problem;

		if (!bh)
			continue;
		disk = (const struct tlfs_super *)bh->b_data;
		problem = tlfs_super_problem(disk);
		if (problem && le32_to_cpu(disk->magic) == TLFS_SUPER_MAGIC)
			tlfs_err(sb, "superblock slot %u: %s", slot, problem);
		if (!problem && (!found || le64_to_cpu(disk->generation) > le64_to_cpu(best.generation))) {
			memcpy(&best, disk, sizeof(best));
			found = true;
		}
		brelse(bh);
	}
	if (!found) {
		tlfs_err(sb, "no valid superblock");
		return -EINVAL;
	}
	if (tlfs_unknown_incompat(&best)) {
		tlfs_err(sb, "unknown incompatible features 0x%llx", tlfs_unknown_incompat(&best));
		return -EINVAL;
	}
	if (tlfs_unknown_ro_compat(&best) && !sb_rdonly(sb)) {
		tlfs_err(sb, "unknown read-only compatible features 0x%llx, mount read-only", tlfs_unknown_ro_compat(&best));
		return -EINVAL;
	}
	fs->super = best;
	fs->committed = le64_to_cpu(best.generation);
	fs->fsid = tlfs_fsid(&best);
	fs->generation = fs->committed + 1;
	fs->total_blocks = le64_to_cpu(best.total_blocks);
	fs->rc_pages = le64_to_cpu(best.rc_pages);
	fs->data_start = TLFS_DATA_START(fs->rc_pages);
	fs->next_ino = le64_to_cpu(best.next_ino);
	fs->main.inode_count = le64_to_cpu(best.inode_count);
	fs->main.history_blocks = le64_to_cpu(best.history_blocks);
	fs->main.line_bytes = le64_to_cpu(best.line_bytes);
	tlfs_br_recount(&fs->main);
	fs->next_group = le64_to_cpu(best.next_group) ?: 1;
	fs->next_conflict = le64_to_cpu(best.next_conflict) ?: 1;
	fs->next_snapshot = le64_to_cpu(best.next_snapshot) ?: 1;
	fs->next_seq = le64_to_cpu(best.next_seq);
	fs->keep_versions = le64_to_cpu(best.keep_versions);
	fs->lines_max = clamp_val(le64_to_cpu(best.lines_max) ?: TLFS_LINES_FILE_MAX, TLFS_LINES_FILE_MIN,
				  TLFS_LINES_FILE_MAX);
	for (i = 0; i < MAXQUOTAS; i++)
		fs->quota_ino[i] = le64_to_cpu(best.quota_ino[i]);
	fs->history_limit = fs->total_blocks * (le64_to_cpu(best.history_percent) ?: TLFS_HISTORY_PERCENT) / 100;
	fs->roots.root = (struct tlfs_root){ .bnr = le64_to_cpu(best.root_tree), .level = best.root_level,
					     .owner = TLFS_ROOT_TREE };
	if (fs->total_blocks > sb_bdev_nr_blocks(sb)) {
		tlfs_err(sb, "file system is larger than the device");
		return -EINVAL;
	}
	return 0;
}

static int tlfs_statfs(struct dentry *dentry, struct kstatfs *buf)
{
	struct super_block *sb = dentry->d_sb;
	struct tlfs_fs *fs = TLFS_FS(sb);
	u64 history = tlfs_history_used(fs);

	buf->f_type = TLFS_SUPER_MAGIC;
	buf->f_bsize = TLFS_BLOCK_SIZE;
	buf->f_blocks = fs->total_blocks;
	buf->f_bfree = fs->free_blocks + history;
	buf->f_bavail = max_t(s64, tlfs_avail_blocks(fs), 0) + history;
	buf->f_ffree = buf->f_bavail;
	buf->f_files = atomic64_read(&fs->totals[TLFS_TALLY_INODES]) + buf->f_ffree;
	buf->f_namelen = TLFS_NAME_LEN;
	buf->f_fsid = u64_to_fsid(huge_encode_dev(sb->s_bdev->bd_dev));
	tlfs_statfs_project(d_inode(dentry), buf);
	return 0;
}

static int tlfs_sync_fs(struct super_block *sb, int wait)
{
	tlfs_seal_flush(TLFS_FS(sb));
	tlfs_auto_flush(TLFS_FS(sb));
	if (sb_any_quota_loaded(sb))
		dquot_writeback_dquots(sb, -1);
	return tlfs_commit(TLFS_FS(sb));
}

static void free_fs(struct tlfs_fs *fs)
{
	tlfs_moved_free(fs);
	tlfs_behave_free(fs);
	tlfs_csum_free(fs);
	tlfs_backref_free(fs);
	tlfs_pack_exit(fs);
	tlfs_endio_exit(fs);
	tlfs_tx_free(fs);
	tlfs_nodes_exit(fs);
	tlfs_node_locks_free(fs);
	tlfs_branches_free(fs);
	xa_destroy(&fs->goals);
	xa_destroy(&fs->owed_groups);
	kfree(fs);
}

static void tlfs_kill_sb(struct super_block *sb)
{
	struct tlfs_fs *fs = TLFS_FS(sb);

	if (fs) {
		tlfs_seal_flush(fs);
		tlfs_auto_close(fs);
		tlfs_defrag_close(fs);
		WRITE_ONCE(fs->stopping, true);
		cancel_delayed_work_sync(&fs->lines_work);
		tlfs_watch_detach(fs);
		tlfs_sysfs_del(fs);
	}
	kill_block_super(sb);
}

static void tlfs_put_super(struct super_block *sb)
{
	struct tlfs_fs *fs = TLFS_FS(sb);

	cancel_work_sync(&fs->history_work);
	cancel_delayed_work_sync(&fs->lines_work);
	tlfs_quota_off(fs);
	cancel_delayed_work_sync(&fs->commit_work);
	if (!sb_rdonly(sb))
		tlfs_commit(fs);
	WARN_ON(atomic64_read(&fs->line_cache));
	WARN_ON(atomic64_read(&fs->charged));
	tlfs_space_audit(fs);
	if (atomic64_read(&fs->commit_overdraft))
		pr_info("tlfs (%s): %lld blocks allocated by commits beyond their debt\n", sb->s_id,
			(long long)atomic64_read(&fs->commit_overdraft));
	if (atomic64_read(&fs->rsv_overdraft))
		pr_info("tlfs (%s): %lld blocks allocated beyond reservations\n", sb->s_id,
			(long long)atomic64_read(&fs->rsv_overdraft));
	free_fs(fs);
	sb->s_fs_info = NULL;
}

static void mark_shutdown(struct tlfs_fs *fs, const char *how)
{
	if (READ_ONCE(fs->shutdown))
		return;
	WRITE_ONCE(fs->shutdown, true);
	pr_alert("tlfs (%s): shut down (%s)\n", fs->sb->s_id, how);
}

static int shutdown_fs(struct super_block *sb, u32 flags)
{
	struct tlfs_fs *fs = TLFS_FS(sb);
	int err;

	switch (flags) {
	case FS_SHUTDOWN_FLAGS_DEFAULT:
		err = bdev_freeze(sb->s_bdev);
		if (err)
			return err;
		mark_shutdown(fs, "after flushing data and metadata");
		bdev_thaw(sb->s_bdev);
		return 0;
	case FS_SHUTDOWN_FLAGS_LOGFLUSH:
		tlfs_commit(fs);
		mark_shutdown(fs, "after committing metadata");
		return 0;
	case FS_SHUTDOWN_FLAGS_NOLOGFLUSH:
		mark_shutdown(fs, "without flushing");
		return 0;
	default:
		return -EINVAL;
	}
}

static int trim_fs(struct super_block *sb, struct fstrim_range __user *uarg)
{
	struct tlfs_fs *fs = TLFS_FS(sb);
	u64 size = fs->total_blocks << TLFS_BLOCK_SHIFT, gran, first, end, trimmed;
	struct fstrim_range r;
	int err;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!bdev_max_discard_sectors(sb->s_bdev))
		return -EOPNOTSUPP;
	if (sb_rdonly(sb))
		return -EROFS;
	if (copy_from_user(&r, uarg, sizeof(r)))
		return -EFAULT;
	if (r.start >= size || r.minlen > size || r.len < TLFS_BLOCK_SIZE)
		return -EINVAL;
	gran = max_t(u64, bdev_discard_granularity(sb->s_bdev), TLFS_BLOCK_SIZE);
	first = DIV_ROUND_UP(r.start, TLFS_BLOCK_SIZE);
	end = (r.start + min(r.len, size - r.start)) >> TLFS_BLOCK_SHIFT;
	err = tlfs_commit(fs) ?: tlfs_space_trim(fs, first, end, DIV_ROUND_UP(max(r.minlen, gran), TLFS_BLOCK_SIZE),
					     &trimmed);
	if (err)
		return err;
	r.len = trimmed << TLFS_BLOCK_SHIFT;
	return copy_to_user(uarg, &r, sizeof(r)) ? -EFAULT : 0;
}

long tlfs_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct super_block *sb = file_inode(file)->i_sb;
	u32 flags;

	if (cmd != FS_IOC_SHUTDOWN)
		tlfs_seal_flush(TLFS_FS(sb));
	switch (cmd) {
	case FITRIM:
		return trim_fs(sb, (struct fstrim_range __user *)arg);
	case FS_IOC_SHUTDOWN:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		if (get_user(flags, (u32 __user *)arg))
			return -EFAULT;
		return shutdown_fs(sb, flags);
	case TLFS_IOC_EDIT:
		return tlfs_edit_ioctl(file, (struct tlfs_edit_arg __user *)arg);
	case TLFS_IOC_GROUP:
		return tlfs_group_ioctl(file, (struct tlfs_group_info __user *)arg);
	case TLFS_IOC_WATCH:
		return tlfs_watch_ioctl(file);
	case TLFS_IOC_SNAPSHOT:
		return tlfs_snapshot_ioctl(file, (struct tlfs_snapshot_arg __user *)arg);
	case TLFS_IOC_READ_AT:
		return tlfs_read_at_ioctl(file, (struct tlfs_read_at_arg __user *)arg);
	case TLFS_IOC_MERGE:
		return tlfs_merge_ioctl(file, (struct tlfs_merge_arg __user *)arg);
	case TLFS_IOC_WORKTREE:
		return tlfs_worktree_ioctl(file, (struct tlfs_worktree_arg __user *)arg);
	case TLFS_IOC_BRANCH:
		return tlfs_branch_ioctl(file, (struct tlfs_branch_arg __user *)arg);
	case TLFS_IOC_SEND:
		return tlfs_send_ioctl(file, (struct tlfs_send_arg __user *)arg);
	case TLFS_IOC_HISTORY:
		return tlfs_history_ioctl(file, (struct tlfs_history_arg __user *)arg);
	case TLFS_IOC_REVERT:
		return tlfs_revert_ioctl(file, (struct tlfs_revert_arg __user *)arg);
	case TLFS_IOC_ACL:
		return tlfs_acl_ioctl(file, (struct tlfs_acl_arg __user *)arg);
	case TLFS_IOC_GET_POLICY:
	case TLFS_IOC_SET_POLICY:
		return tlfs_policy_ioctl(file, cmd, (struct tlfs_policy_arg __user *)arg);
	case TLFS_IOC_DEFRAG:
		return tlfs_defrag_ioctl(file);
	case TLFS_IOC_RESIZE:
		return tlfs_resize_ioctl(file, (void __user *)arg);
	case TLFS_IOC_SCRUB:
		return tlfs_scrub_ioctl(file, (struct tlfs_scrub_arg __user *)arg);
	case TLFS_IOC_CHANGES:
		return tlfs_changes_ioctl(file, (struct tlfs_changes_arg __user *)arg);
	case TLFS_IOC_OWNERS:
		return tlfs_owners_ioctl(file, (struct tlfs_owners_arg __user *)arg);
	case TLFS_IOC_AUTO_NEXT:
		return tlfs_auto_ioctl(file, (struct tlfs_auto_arg __user *)arg);
	case FS_IOC_SET_ENCRYPTION_POLICY:
	case FS_IOC_GET_ENCRYPTION_POLICY:
	case FS_IOC_GET_ENCRYPTION_POLICY_EX:
	case FS_IOC_ADD_ENCRYPTION_KEY:
	case FS_IOC_REMOVE_ENCRYPTION_KEY:
	case FS_IOC_REMOVE_ENCRYPTION_KEY_ALL_USERS:
	case FS_IOC_GET_ENCRYPTION_KEY_STATUS:
	case FS_IOC_GET_ENCRYPTION_NONCE:
		return tlfs_crypt_ioctl(file, cmd, arg);
	case FS_IOC_ENABLE_VERITY:
	case FS_IOC_MEASURE_VERITY:
	case FS_IOC_READ_VERITY_METADATA:
		return tlfs_verity_ioctl(file, cmd, arg);
	default:
		if (S_ISDIR(file_inode(file)->i_mode))
			return tlfs_dir_ioctl(file, cmd, arg);
		return tlfs_version_ioctl(file, cmd, arg);
	}
}

static void tlfs_shutdown(struct super_block *sb)
{
	mark_shutdown(TLFS_FS(sb), "device went away");
}

static int tlfs_freeze_fs(struct super_block *sb)
{
	struct tlfs_fs *fs = TLFS_FS(sb);
	int err = tlfs_commit(fs);

	if (err && err != -EIO)
		return err;
	WRITE_ONCE(fs->frozen, true);
	cancel_delayed_work_sync(&fs->commit_work);
	return 0;
}

static int tlfs_unfreeze_fs(struct super_block *sb)
{
	struct tlfs_fs *fs = TLFS_FS(sb);

	WRITE_ONCE(fs->frozen, false);
	queue_work(system_unbound_wq, &fs->seal_work);
	if (!sb_rdonly(sb) && !READ_ONCE(fs->shutdown) && !fs->error)
		schedule_delayed_work(&fs->commit_work, fs->commit_secs * HZ);
	return 0;
}

static int tlfs_drop_inode(struct inode *inode)
{
	if (TLFS_BR(inode) != &TLFS_FS(inode->i_sb)->main)
		inode_state_set(inode, I_DONTCACHE);
	return inode_generic_drop(inode) || fscrypt_drop_inode(inode);
}

static int tlfs_show_options(struct seq_file *m, struct dentry *root)
{
	struct super_block *sb = root->d_sb;
	struct tlfs_fs *fs = TLFS_FS(sb);

	if (fs->discard)
		seq_puts(m, ",discard");
	if (fs->commit_secs != TLFS_COMMIT_SECS)
		seq_printf(m, ",commit=%u", fs->commit_secs);
	if (sb_has_quota_loaded(sb, USRQUOTA))
		seq_puts(m, ",usrquota");
	if (sb_has_quota_loaded(sb, GRPQUOTA))
		seq_puts(m, ",grpquota");
	if (sb_has_quota_loaded(sb, PRJQUOTA))
		seq_puts(m, ",prjquota");
	if (READ_ONCE(fs->allow_volatile))
		seq_puts(m, ",volatile");
	if (!READ_ONCE(fs->auto_policy))
		seq_puts(m, ",noautopolicy");
	if (fs->norecovery)
		seq_puts(m, ",norecovery");
	if (READ_ONCE(fs->allow_in_place))
		seq_puts(m, ",inplace");
	return 0;
}

static const struct super_operations tlfs_super_ops = {
	.alloc_inode = tlfs_alloc_inode,
	.drop_inode = tlfs_drop_inode,
	.destroy_inode = tlfs_destroy_inode,
	.free_inode = tlfs_free_inode,
	.get_dquots = tlfs_get_dquots,
	.quota_read = tlfs_quota_read,
	.quota_write = tlfs_quota_write,
	.evict_inode = tlfs_evict_inode,
	.write_inode = tlfs_write_inode,
	.statfs = tlfs_statfs,
	.show_options = tlfs_show_options,
	.sync_fs = tlfs_sync_fs,
	.put_super = tlfs_put_super,
	.freeze_fs = tlfs_freeze_fs,
	.unfreeze_fs = tlfs_unfreeze_fs,
	.shutdown = tlfs_shutdown,
};

static void cleanup_orphans(struct tlfs_branch *br)
{
	struct tlfs_key after = { TLFS_ORPHAN_OBJECTID, TLFS_ORPHAN_KEY - 1, ~0ULL }, key;
	struct super_block *sb = br->fs->sb;
	unsigned int n = 0;
	__le64 value;
	u16 size;

	while (!tlfs_br_next(br, &after, &key, &value, sizeof(value), &size) &&
	       key.objectid == TLFS_ORPHAN_OBJECTID && key.type == TLFS_ORPHAN_KEY) {
		struct inode *inode = tlfs_iget_br(br, key.offset);

		after = key;
		if (IS_ERR(inode)) {
			tlfs_err(sb, "orphan %llu: cannot load (%ld)", key.offset, PTR_ERR(inode));
			continue;
		}
		if (inode->i_nlink)
			tlfs_err(sb, "orphan %llu is still linked", key.offset);
		iput(inode);
		n++;
	}
	if (n)
		pr_info("tlfs (%s): reclaimed %u orphan inode(s)\n", sb->s_id, n);
}

int tlfs_sync_volume(struct super_block *sb)
{
	int err;

	down_read(&sb->s_umount);
	err = sync_filesystem(sb);
	up_read(&sb->s_umount);
	return err;
}

u64 tlfs_take_id(struct tlfs_fs *fs, u64 *counter)
{
	u64 id;

	spin_lock(&fs->id_lock);
	id = (*counter)++;
	spin_unlock(&fs->id_lock);
	return id;
}

bool tlfs_set_feature(struct tlfs_fs *fs, __le64 *word, u64 bit)
{
	bool fresh;

	mutex_lock(&fs->alloc_lock);
	fresh = !(le64_to_cpu(*word) & bit);
	if (fresh)
		*word |= cpu_to_le64(bit);
	mutex_unlock(&fs->alloc_lock);
	return fresh;
}

static struct tlfs_fs *alloc_fs(struct super_block *sb, const struct tlfs_mount_opts *opts)
{
	struct tlfs_fs *fs = kzalloc(sizeof(*fs), GFP_KERNEL);
	int err;

	if (!fs)
		return ERR_PTR(-ENOMEM);
	fs->sb = sb;
	fs->discard = opts->discard;
	fs->allow_volatile = opts->allow_volatile;
	fs->auto_policy = opts->auto_policy;
	fs->allow_in_place = opts->allow_in_place;
	fs->commit_secs = opts->commit_secs ?: TLFS_COMMIT_SECS;
	fs->zeroout_blocks = TLFS_ZEROOUT_BLOCKS;
	mutex_init(&fs->log_lock);
	spin_lock_init(&fs->moved_lock);
	INIT_LIST_HEAD(&fs->moved);
	INIT_LIST_HEAD(&fs->watchers);
	init_rwsem(&fs->commit_lock);
	mutex_init(&fs->commit_mutex);
	mutex_init(&fs->grow_lock);
	init_waitqueue_head(&fs->writeout_wait);
	init_rwsem(&fs->roots.lock);
	tlfs_branch_init(fs, &fs->main, TLFS_MAIN_BRANCH);
	xa_init(&fs->branches);
	xa_init(&fs->gone);
	mutex_init(&fs->branch_lock);
	mutex_init(&fs->merge_lock);
	init_waitqueue_head(&fs->merge_wait);
	mutex_init(&fs->alloc_lock);
	xa_init(&fs->dirty);
	tlfs_node_locks_init(fs);
	xa_init(&fs->rc_cache);
	xa_init_flags(&fs->rc_full, XA_FLAGS_ALLOC);
	xa_init(&fs->goals);
	xa_init(&fs->owed_groups);
	INIT_DELAYED_WORK(&fs->commit_work, tlfs_commit_work);
	INIT_WORK(&fs->history_work, tlfs_history_work);
	INIT_DELAYED_WORK(&fs->lines_work, tlfs_lines_work);
	INIT_WORK(&fs->seal_work, tlfs_seal_work);
	spin_lock_init(&fs->seal_lock);
	INIT_LIST_HEAD(&fs->seal_list);
	tlfs_auto_init(fs);
	tlfs_behave_init(fs);
	tlfs_defrag_init(fs);
	xa_init(&fs->csums);
	xa_init(&fs->backrefs[0]);
	xa_init(&fs->backrefs[1]);
	mutex_init(&fs->backref_lock);
	spin_lock_init(&fs->id_lock);
	atomic_set(&fs->policy_gen, 1);
	err = tlfs_endio_init(fs) ?: tlfs_pack_init(fs);
	if (err) {
		free_fs(fs);
		return ERR_PTR(err);
	}
	return fs;
}

static void read_features(struct tlfs_fs *fs)
{
	u64 incompat = le64_to_cpu(fs->super.feature_incompat), ro = le64_to_cpu(fs->super.feature_ro_compat);

	fs->data_csum = incompat & TLFS_FEATURE_INCOMPAT_DATA_CSUM;
	fs->packed = incompat & TLFS_FEATURE_INCOMPAT_COMPRESSED;
	fs->node_blocks = TLFS_NODE_BLOCKS(incompat);
	fs->backrefs_on = ro & TLFS_FEATURE_RO_COMPAT_BACKREFS;
	fs->acl_marked = ro & TLFS_FEATURE_RO_COMPAT_ACL_MARK;
}

static int tlfs_fill_super(struct super_block *sb, struct fs_context *fc)
{
	const struct tlfs_mount_opts *opts = fc->fs_private;
	struct tlfs_fs *fs;
	struct inode *root;
	int err;

	if (!sb_set_blocksize(sb, TLFS_BLOCK_SIZE)) {
		tlfs_err(sb, "device does not support %u-byte blocks", TLFS_BLOCK_SIZE);
		return -EINVAL;
	}
	fs = alloc_fs(sb, opts);
	if (IS_ERR(fs))
		return PTR_ERR(fs);
	sb->s_fs_info = fs;
	sb->s_magic = TLFS_SUPER_MAGIC;
	sb->s_op = &tlfs_super_ops;
	sb->s_export_op = &tlfs_export_ops;
	sb->s_xattr = tlfs_xattr_handlers;
	sb->s_flags |= SB_NOSEC;
	tlfs_quota_setup(sb);
	tlfs_crypt_setup(sb);
	tlfs_verity_setup(sb);
	generic_set_sb_d_ops(sb);
	sb->s_maxbytes = MAX_LFS_FILESIZE;
	sb->s_time_gran = 1;
	err = tlfs_nodes_init(fs) ?: read_super(sb, fs);
	read_features(fs);
	if (!err)
		err = tlfs_tx_load(fs);
	if (!err) {
		err = tlfs_branches_load(fs);
		if (err)
			tlfs_err(sb, "root tree at block %llu: cannot read the branches (%d)", fs->roots.root.bnr, err);
	}
	fs->norecovery = opts->norecovery;
	if (!err && fs->norecovery && !sb_rdonly(sb)) {
		tlfs_err(sb, "norecovery needs a read-only mount");
		err = -EINVAL;
	}
	if (!err && !fs->norecovery)
		err = tlfs_log_replay(fs);
	if (err)
		goto fail;
	root = tlfs_iget(sb, TLFS_ROOT_INO);
	if (IS_ERR(root)) {
		err = PTR_ERR(root);
		goto fail;
	}
	sb->s_root = d_make_root(root);
	if (!sb->s_root) {
		err = -ENOMEM;
		goto fail;
	}
	tlfs_snapshot_load(fs);
	if (!sb_rdonly(sb)) {
		struct tlfs_branch *br;
		unsigned long id;

		tlfs_set_feature(fs, &fs->super.feature_compat, TLFS_FEATURE_COMPAT_TRANSID);
		xa_for_each(&fs->branches, id, br)
			cleanup_orphans(br);
		err = tlfs_quota_on_mount(fs, opts->quota);
		if (err) {
			tlfs_err(sb, "cannot turn quotas on (%d)", err);
			return err;
		}
		schedule_delayed_work(&fs->commit_work, fs->commit_secs * HZ);
	}
	if (tlfs_sysfs_add(fs))
		tlfs_err(sb, "cannot add the volume to sysfs");
	return 0;
fail:
	free_fs(fs);
	sb->s_fs_info = NULL;
	return err;
}

static int tlfs_get_tree(struct fs_context *fc)
{
	return get_tree_bdev(fc, tlfs_fill_super);
}

enum {
	OPT_DISCARD,
	OPT_NODISCARD,
	OPT_COMMIT,
	OPT_USRQUOTA,
	OPT_GRPQUOTA,
	OPT_PRJQUOTA,
	OPT_VOLATILE,
	OPT_AUTOPOLICY,
	OPT_NOAUTOPOLICY,
	OPT_NORECOVERY,
	OPT_INPLACE,
};

static const struct fs_parameter_spec tlfs_param_spec[] = {
	fsparam_flag("discard", OPT_DISCARD),
	fsparam_flag("nodiscard", OPT_NODISCARD),
	fsparam_u32("commit", OPT_COMMIT),
	fsparam_flag("usrquota", OPT_USRQUOTA),
	fsparam_flag("quota", OPT_USRQUOTA),
	fsparam_flag("grpquota", OPT_GRPQUOTA),
	fsparam_flag("prjquota", OPT_PRJQUOTA),
	fsparam_flag("volatile", OPT_VOLATILE),
	fsparam_flag("autopolicy", OPT_AUTOPOLICY),
	fsparam_flag("noautopolicy", OPT_NOAUTOPOLICY),
	fsparam_flag("norecovery", OPT_NORECOVERY),
	fsparam_flag("inplace", OPT_INPLACE),
	{}
};

static int tlfs_parse_param(struct fs_context *fc, struct fs_parameter *param)
{
	struct tlfs_mount_opts *opts = fc->fs_private;
	struct fs_parse_result result;
	int opt = fs_parse(fc, tlfs_param_spec, param, &result);

	if (opt < 0)
		return opt;
	if (opt == OPT_COMMIT)
		opts->commit_secs = result.uint_32;
	else if (opt == OPT_USRQUOTA)
		opts->quota |= 1 << USRQUOTA;
	else if (opt == OPT_GRPQUOTA)
		opts->quota |= 1 << GRPQUOTA;
	else if (opt == OPT_PRJQUOTA)
		opts->quota |= 1 << PRJQUOTA;
	else if (opt == OPT_VOLATILE)
		opts->allow_volatile = true;
	else if (opt == OPT_AUTOPOLICY || opt == OPT_NOAUTOPOLICY)
		opts->auto_policy = opt == OPT_AUTOPOLICY;
	else if (opt == OPT_NORECOVERY)
		opts->norecovery = true;
	else if (opt == OPT_INPLACE)
		opts->allow_in_place = true;
	else
		opts->discard = opt == OPT_DISCARD;
	return 0;
}

static int tlfs_reconfigure(struct fs_context *fc)
{
	struct super_block *sb = fc->root->d_sb;
	struct tlfs_fs *fs = TLFS_FS(sb);
	struct tlfs_mount_opts *opts = fc->fs_private;
	bool to_ro = fc->sb_flags & SB_RDONLY;
	int err = 0;

	sync_filesystem(sb);
	if (to_ro && !sb_rdonly(sb)) {
		err = tlfs_commit(fs);
		cancel_delayed_work_sync(&fs->commit_work);
	} else if (!to_ro && sb_rdonly(sb)) {
		if (fs->error || READ_ONCE(fs->shutdown) || fs->norecovery)
			return -EROFS;
		if (tlfs_unknown_ro_compat(&fs->super)) {
			tlfs_err(sb, "unknown read-only compatible features 0x%llx, staying read-only",
				 tlfs_unknown_ro_compat(&fs->super));
			return -EROFS;
		}
		schedule_delayed_work(&fs->commit_work, fs->commit_secs * HZ);
	}
	if (opts->commit_secs)
		fs->commit_secs = opts->commit_secs;
	fs->discard = opts->discard;
	WRITE_ONCE(fs->allow_volatile, opts->allow_volatile);
	WRITE_ONCE(fs->auto_policy, opts->auto_policy);
	WRITE_ONCE(fs->allow_in_place, opts->allow_in_place);
	return err;
}

static void tlfs_free_fc(struct fs_context *fc)
{
	kfree(fc->fs_private);
}

static const struct fs_context_operations tlfs_context_ops = {
	.get_tree = tlfs_get_tree,
	.parse_param = tlfs_parse_param,
	.reconfigure = tlfs_reconfigure,
	.free = tlfs_free_fc,
};

static int tlfs_init_fs_context(struct fs_context *fc)
{
	struct tlfs_mount_opts *opts = kzalloc_obj(struct tlfs_mount_opts);

	if (!opts)
		return -ENOMEM;
	opts->auto_policy = true;
	if (fc->purpose == FS_CONTEXT_FOR_RECONFIGURE) {
		struct tlfs_fs *fs = TLFS_FS(fc->root->d_sb);

		*opts = (struct tlfs_mount_opts){
			.discard = fs->discard, .allow_volatile = READ_ONCE(fs->allow_volatile),
			.auto_policy = READ_ONCE(fs->auto_policy), .norecovery = fs->norecovery,
			.allow_in_place = READ_ONCE(fs->allow_in_place), .commit_secs = fs->commit_secs,
		};
	}
	fc->fs_private = opts;
	fc->ops = &tlfs_context_ops;
	return 0;
}

static struct file_system_type tlfs_fs_type = {
	.owner = THIS_MODULE,
	.name = "tlfs",
	.init_fs_context = tlfs_init_fs_context,
	.kill_sb = tlfs_kill_sb,
	.parameters = tlfs_param_spec,
	.fs_flags = FS_REQUIRES_DEV,
};
MODULE_ALIAS_FS("tlfs");

static int __init tlfs_init(void)
{
	int err = tlfs_inode_cache_init();

	if (err)
		return err;
	err = tlfs_read_init();
	if (err) {
		tlfs_inode_cache_exit();
		return err;
	}
	err = tlfs_sysfs_init();
	if (err) {
		tlfs_read_exit();
		tlfs_inode_cache_exit();
		return err;
	}
	tlfs_perm_init();
	err = register_filesystem(&tlfs_fs_type);
	if (err) {
		tlfs_perm_exit();
		tlfs_sysfs_exit();
		tlfs_read_exit();
		tlfs_inode_cache_exit();
	}
	return err;
}

static void __exit tlfs_exit(void)
{
	unregister_filesystem(&tlfs_fs_type);
	tlfs_perm_exit();
	tlfs_sysfs_exit();
	tlfs_read_exit();
	tlfs_inode_cache_exit();
}

module_init(tlfs_init);
module_exit(tlfs_exit);
MODULE_DESCRIPTION("tlfs: a file system with per-file versions, line management and system worktrees");
MODULE_LICENSE("GPL");
