// SPDX-License-Identifier: GPL-2.0
#include <linux/buffer_head.h>
#include <linux/quotaops.h>
#include <linux/slab.h>
#include <linux/statfs.h>

#include "tlfs.h"

#define QUOTA_V2_BLOCK 1024
#define QUOTA_TREE_OFF 1
#define QUOTA_GRACE (7 * 24 * 60 * 60)

struct dquot __rcu **tlfs_get_dquots(struct inode *inode)
{
	return TLFS_I(inode)->i_dquot;
}

static qsize_t *tlfs_get_reserved_space(struct inode *inode)
{
	return &TLFS_I(inode)->reserved_quota;
}

static int tlfs_get_projid(struct inode *inode, kprojid_t *projid)
{
	*projid = make_kprojid(&init_user_ns, TLFS_I(inode)->projid);
	return 0;
}

static const struct dquot_operations tlfs_dquot_ops = {
	.write_dquot = dquot_commit,
	.acquire_dquot = dquot_acquire,
	.release_dquot = dquot_release,
	.mark_dirty = dquot_mark_dquot_dirty,
	.write_info = dquot_commit_info,
	.alloc_dquot = dquot_alloc,
	.destroy_dquot = dquot_destroy,
	.get_next_id = dquot_get_next_id,
	.get_projid = tlfs_get_projid,
	.get_reserved_space = tlfs_get_reserved_space,
};

static struct inode *quota_inode(struct super_block *sb, int type)
{
	return sb_dqopt(sb)->files[type];
}

ssize_t tlfs_quota_read(struct super_block *sb, int type, char *data, size_t len, loff_t off)
{
	struct inode *inode = quota_inode(sb, type);
	size_t done = 0;

	if (!inode)
		return -ESRCH;
	if (off >= i_size_read(inode))
		return 0;
	len = min_t(size_t, len, i_size_read(inode) - off);
	while (done < len) {
		u64 block = (off + done) >> TLFS_BLOCK_SHIFT;
		u32 at = (off + done) & (TLFS_BLOCK_SIZE - 1), n = min_t(size_t, len - done, TLFS_BLOCK_SIZE - at);
		struct buffer_head *bh;
		struct tlfs_ext x;
		int err = tlfs_file_extent(inode, block, &x);

		if (err && err != -ENOENT)
			return err;
		if (err || x.first > block || (x.flags & TLFS_EXTENT_UNWRITTEN)) {
			memset(data + done, 0, n);
		} else {
			bh = sb_bread(sb, x.bytenr + block - x.first);
			if (!bh)
				return -EIO;
			memcpy(data + done, bh->b_data + at, n);
			brelse(bh);
		}
		done += n;
	}
	return len;
}

static int write_block(struct tlfs_op *op, struct inode *inode, u64 block, const char *data, u32 at, u32 n)
{
	struct super_block *sb = inode->i_sb;
	struct buffer_head *old = NULL, *bh;
	struct tlfs_ext x;
	u64 start, got;
	int err = tlfs_find_extent(op->br, op, inode->i_ino, block, &x);

	if (err && err != -ENOENT)
		return err;
	if (!err && x.first <= block && !(x.flags & TLFS_EXTENT_UNWRITTEN)) {
		old = sb_bread(sb, x.bytenr + block - x.first);
		if (!old)
			return -EIO;
	}
	err = tlfs_reserve(op->fs, 0, 1, &start, &got);
	if (err) {
		brelse(old);
		return err;
	}
	bh = sb_getblk(sb, start);
	if (!bh) {
		brelse(old);
		tlfs_unreserve(op->fs, start, got);
		return -ENOMEM;
	}
	lock_buffer(bh);
	if (old)
		memcpy(bh->b_data, old->b_data, TLFS_BLOCK_SIZE);
	else
		memset(bh->b_data, 0, TLFS_BLOCK_SIZE);
	memcpy(bh->b_data + at, data, n);
	set_buffer_uptodate(bh);
	mark_buffer_dirty(bh);
	unlock_buffer(bh);
	brelse(bh);
	brelse(old);
	tlfs_claim(op->fs, start, 1);
	op->changed = true;
	return tlfs_set_range(op, inode, block, block + 1, start, tlfs_stamp(inode, 0));
}

static int write_range(struct tlfs_op *op, struct inode *inode, const char *data, size_t len, loff_t off)
{
	size_t done = 0;
	int err = 0;

	while (!err && done < len) {
		u64 block = (off + done) >> TLFS_BLOCK_SHIFT;
		u32 at = (off + done) & (TLFS_BLOCK_SIZE - 1), n = min_t(size_t, len - done, TLFS_BLOCK_SIZE - at);

		err = write_block(op, inode, block, data + done, at, n);
		done += n;
	}
	if (!err && off + len > i_size_read(inode)) {
		i_size_write(inode, off + len);
		TLFS_I(inode)->disk_size = off + len;
	}
	return err;
}

ssize_t tlfs_quota_write(struct super_block *sb, int type, const char *data, size_t len, loff_t off)
{
	struct inode *inode = quota_inode(sb, type);
	struct tlfs_op op;
	int err;

	if (!inode)
		return -ESRCH;
	err = tlfs_op_begin(TLFS_BR(inode), &op, TLFS_RSV_ITEMS(4));
	if (err)
		return err;
	err = write_range(&op, inode, data, len, off);
	if (!err) {
		inode_set_mtime_to_ts(inode, inode_set_ctime_current(inode));
		err = tlfs_op_write_inode(&op, inode, false);
	}
	err = tlfs_op_end(&op, err);
	return err ? err : len;
}

struct quota_head {
	__le32 magic;
	__le32 version;
	__le32 bgrace;
	__le32 igrace;
	__le32 flags;
	__le32 blocks;
	__le32 free_blk;
	__le32 free_entry;
};

static int write_empty_quota_file(struct tlfs_op *op, struct inode *inode, int type)
{
	static const u32 magic[MAXQUOTAS] = { 0xd9c01f11, 0xd9c01927, 0xd9c03f14 };
	char *buf = kzalloc((QUOTA_TREE_OFF + 1) * QUOTA_V2_BLOCK, GFP_KERNEL);
	struct quota_head *h = (struct quota_head *)buf;
	int err;

	if (!buf)
		return -ENOMEM;
	*h = (struct quota_head){ cpu_to_le32(magic[type]), cpu_to_le32(1), cpu_to_le32(QUOTA_GRACE),
				  cpu_to_le32(QUOTA_GRACE), 0, cpu_to_le32(QUOTA_TREE_OFF + 1), 0, 0 };
	err = write_range(op, inode, buf, (QUOTA_TREE_OFF + 1) * QUOTA_V2_BLOCK, 0);
	kfree(buf);
	return err;
}

static int make_quota_inode(struct tlfs_fs *fs, int type)
{
	struct tlfs_inode_item it = { 0 };
	struct inode *inode;
	struct tlfs_op op;
	u64 ino;
	int err;

	mutex_lock(&fs->alloc_lock);
	ino = tlfs_take_id(fs, &fs->next_ino);
	mutex_unlock(&fs->alloc_lock);
	it.mode = cpu_to_le32(S_IFREG | 0600);
	it.flags = cpu_to_le64(FS_IMMUTABLE_FL | FS_NODUMP_FL);
	it.policy = cpu_to_le64(TLFS_POLICY_NO_HISTORY | TLFS_POLICY_IN_PLACE_BIT | TLFS_POLICY_LOCAL |
				TLFS_POLICY_PINNED);
	it.state = cpu_to_le64(TLFS_INODE_SYSTEM);
	inode = tlfs_clone_inode(&fs->main, ino, &it, TLFS_ROOT_INO);
	if (IS_ERR(inode))
		return PTR_ERR(inode);
	set_nlink(inode, 1);
	err = tlfs_op_begin(&fs->main, &op, TLFS_RSV_ITEMS(4));
	if (!err) {
		op.changed = true;
		err = tlfs_op_write_inode(&op, inode, true);
		if (!err)
			err = write_empty_quota_file(&op, inode, type);
		if (!err)
			err = tlfs_op_write_inode(&op, inode, false);
		if (!err)
			tlfs_br_add(&fs->main, &fs->main.inode_count, 1);
		err = tlfs_op_end(&op, err);
	}
	if (err)
		make_bad_inode(inode);
	unlock_new_inode(inode);
	iput(inode);
	if (!err)
		fs->quota_ino[type] = ino;
	return err;
}

static void adjust(struct super_block *sb, struct kqid id, s64 inodes, s64 bytes)
{
	struct dquot *dq;

	if (!sb_has_quota_active(sb, id.type))
		return;
	dq = dqget(sb, id);
	if (IS_ERR_OR_NULL(dq))
		return;
	spin_lock(&dq->dq_dqb_lock);
	dq->dq_dqb.dqb_curinodes = max_t(s64, 0, (s64)dq->dq_dqb.dqb_curinodes + inodes);
	dq->dq_dqb.dqb_curspace = max_t(s64, 0, (s64)dq->dq_dqb.dqb_curspace + bytes);
	spin_unlock(&dq->dq_dqb_lock);
	dquot_mark_dquot_dirty(dq);
	dqput(dq);
}

static int charge_branch(struct tlfs_branch *br, int sign)
{
	struct super_block *sb = br->fs->sb;
	struct tlfs_key after = { TLFS_ROOT_INO - 1, 0xff, ~0ULL }, key;
	struct tlfs_inode_item it;
	u16 size;
	int err;

	for (;;) {
		s64 bytes;

		err = tlfs_br_next(br, &after, &key, &it, sizeof(it), &size);
		if (err == -ENOENT)
			return 0;
		if (err && err != -EOVERFLOW)
			return err;
		after = key;
		if (key.type != TLFS_INODE_KEY || size != sizeof(it) || !le32_to_cpu(it.nlink) ||
		    (le64_to_cpu(it.state) & TLFS_INODE_SYSTEM))
			continue;
		bytes = sign * (s64)(le64_to_cpu(it.blocks) << TLFS_BLOCK_SHIFT);
		adjust(sb, make_kqid_uid(make_kuid(&init_user_ns, le32_to_cpu(it.uid))), sign, bytes);
		adjust(sb, make_kqid_gid(make_kgid(&init_user_ns, le32_to_cpu(it.gid))), sign, bytes);
		adjust(sb, make_kqid_projid(make_kprojid(&init_user_ns, le32_to_cpu(it.projid))), sign, bytes);
	}
}

static void reset_usage(struct super_block *sb, int type)
{
	struct kqid qid = make_kqid(&init_user_ns, type, 0);

	while (!dquot_get_next_id(sb, &qid)) {
		struct dquot *dq = dqget(sb, qid);
		qid_t next = from_kqid(&init_user_ns, qid) + 1;

		if (!IS_ERR_OR_NULL(dq)) {
			spin_lock(&dq->dq_dqb_lock);
			dq->dq_dqb.dqb_curinodes = 0;
			dq->dq_dqb.dqb_curspace = 0;
			spin_unlock(&dq->dq_dqb_lock);
			dquot_mark_dquot_dirty(dq);
			dqput(dq);
		}
		if (!next)
			break;
		qid = make_kqid(&init_user_ns, type, next);
	}
}

static int count_usage(struct tlfs_fs *fs)
{
	struct tlfs_branch *br;
	unsigned long id;
	int type, err = 0;

	for (type = 0; type < MAXQUOTAS; type++)
		if (sb_has_quota_active(fs->sb, type))
			reset_usage(fs->sb, type);
	xa_for_each(&fs->branches, id, br)
		if (!err)
			err = charge_branch(br, 1);
	return err;
}

void tlfs_quota_setup(struct super_block *sb)
{
	sb->dq_op = &tlfs_dquot_ops;
	sb->s_qcop = &dquot_quotactl_sysfile_ops;
	sb->s_quota_types = QTYPE_MASK_USR | QTYPE_MASK_GRP | QTYPE_MASK_PRJ;
}

int tlfs_quota_branch(struct tlfs_branch *br, bool add)
{
	return sb_any_quota_loaded(br->fs->sb) ? charge_branch(br, add ? 1 : -1) : 0;
}

int tlfs_quota_on_mount(struct tlfs_fs *fs, unsigned int types)
{
	struct super_block *sb = fs->sb;
	int type, err = 0;

	if (!types)
		return 0;
	sb_dqopt(sb)->flags |= DQUOT_QUOTA_SYS_FILE;
	for (type = 0; !err && type < MAXQUOTAS; type++) {
		struct inode *inode;

		if (!(types & (1 << type)))
			continue;
		if (!fs->quota_ino[type])
			err = make_quota_inode(fs, type);
		if (err)
			break;
		inode = tlfs_iget(sb, fs->quota_ino[type]);
		if (IS_ERR(inode)) {
			err = PTR_ERR(inode);
			break;
		}
		inode->i_flags |= S_NOQUOTA;
		err = dquot_load_quota_inode(inode, type, QFMT_VFS_V1, DQUOT_USAGE_ENABLED | DQUOT_LIMITS_ENABLED);
		iput(inode);
	}
	if (!err)
		err = count_usage(fs);
	if (err)
		dquot_disable(sb, -1, DQUOT_USAGE_ENABLED | DQUOT_LIMITS_ENABLED);
	return err;
}

void tlfs_quota_off(struct tlfs_fs *fs)
{
	if (sb_any_quota_loaded(fs->sb))
		dquot_disable(fs->sb, -1, DQUOT_USAGE_ENABLED | DQUOT_LIMITS_ENABLED);
}

static u64 left(u64 limit, u64 used)
{
	return limit > used ? limit - used : 0;
}

void tlfs_statfs_project(struct inode *inode, struct kstatfs *buf)
{
	struct super_block *sb = inode->i_sb;
	struct dquot *dq;
	u64 limit;

	if (!(TLFS_I(inode)->flags & FS_PROJINHERIT_FL) || !sb_has_quota_limits_enabled(sb, PRJQUOTA))
		return;
	dq = dqget(sb, make_kqid_projid(make_kprojid(&init_user_ns, TLFS_I(inode)->projid)));
	if (IS_ERR_OR_NULL(dq))
		return;
	spin_lock(&dq->dq_dqb_lock);
	limit = min_not_zero(dq->dq_dqb.dqb_bsoftlimit, dq->dq_dqb.dqb_bhardlimit) >> TLFS_BLOCK_SHIFT;
	if (limit) {
		u64 free = left(limit, (dq->dq_dqb.dqb_curspace + dq->dq_dqb.dqb_rsvspace) >> TLFS_BLOCK_SHIFT);

		buf->f_blocks = min(buf->f_blocks, limit);
		buf->f_bfree = min(buf->f_bfree, free);
		buf->f_bavail = min(buf->f_bavail, free);
	}
	limit = min_not_zero(dq->dq_dqb.dqb_isoftlimit, dq->dq_dqb.dqb_ihardlimit);
	if (limit) {
		buf->f_files = min(buf->f_files, limit);
		buf->f_ffree = min(buf->f_ffree, left(limit, dq->dq_dqb.dqb_curinodes));
	}
	spin_unlock(&dq->dq_dqb_lock);
	dqput(dq);
}
