// SPDX-License-Identifier: GPL-2.0
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/cred.h>
#include <linux/pagemap.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include <tlfs/ioctl.h>

#include "tlfs.h"

#define READ_LIMIT (1U << 20)
#define LIST_LIMIT 1024
#define TRIM_BATCH 64
#define TRIM_AMORTIZE 8
#define HISTORY_START ((struct tlfs_key){ TLFS_HISTORY_OBJECTID, TLFS_HISTORY_KEY - 1, ~0ULL })

u64 tlfs_born(u64 flags)
{
	return flags >> TLFS_EXTENT_BORN_SHIFT;
}

u64 tlfs_stamp(struct inode *inode, u64 flags)
{
	return (flags & TLFS_EXTENT_FLAG_MASK) | ((TLFS_I(inode)->versions + 1) << TLFS_EXTENT_BORN_SHIFT);
}

void tlfs_mark_unsealed(struct inode *inode)
{
	set_bit(TLFS_UNSEALED, &TLFS_I(inode)->state);
}

static void note_change(struct tlfs_branch *br, u64 ino, u64 version)
{
	void *old = xa_load(&br->vers_changed, ino);

	while (!old || xa_to_value(old) > version) {
		void *cur = xa_cmpxchg(&br->vers_changed, ino, old, xa_mk_value(version), GFP_NOFS);

		if (xa_is_err(cur))
			br->fs->names_lost = true;
		if (cur == old || xa_is_err(cur))
			return;
		old = cur;
	}
}

bool tlfs_kept(struct inode *inode, u64 flags)
{
	struct tlfs_inode *ti = TLFS_I(inode);

	return ti->versions && tlfs_born(flags) <= ti->versions;
}

int tlfs_keep_old(struct tlfs_op *op, struct inode *inode, const struct tlfs_ext *x, u64 lo, u64 hi)
{
	int err;

	if (!tlfs_kept(inode, x->flags))
		return 0;
	err = tlfs_ext_hold(op->fs, x, lo, hi, 1);
	if (!err)
		err = tlfs_put_piece(op, TLFS_I(inode)->history, x, lo, hi);
	if (!err)
		tlfs_note_kept(op, inode, hi - lo);
	return err;
}

void tlfs_note_kept(struct tlfs_op *op, struct inode *inode, u64 blocks)
{
	note_change(op->br, inode->i_ino, TLFS_I(inode)->versions);
	tlfs_br_add(op->br, &op->br->history_blocks, blocks);
	tlfs_history_check(op->fs);
}

u64 tlfs_new_oid(struct tlfs_fs *fs)
{
	u64 oid;

	mutex_lock(&fs->alloc_lock);
	oid = tlfs_take_id(fs, &fs->next_ino);
	mutex_unlock(&fs->alloc_lock);
	return oid;
}

u64 tlfs_new_seq(struct tlfs_fs *fs)
{
	u64 seq;

	mutex_lock(&fs->alloc_lock);
	seq = tlfs_take_id(fs, &fs->next_seq);
	mutex_unlock(&fs->alloc_lock);
	return seq;
}

int tlfs_op_put_lineage(struct tlfs_op *op, u64 lineage, u64 owner, u64 born)
{
	struct tlfs_key key = { lineage, TLFS_LINEAGE_KEY, 0 };
	struct tlfs_lineage_item li = { 0 };
	u16 size;
	int err = tlfs_op_lookup(op, &key, &li, sizeof(li), &size);

	if (err && err != -ENOENT)
		return err;
	if (owner)
		li.owner = cpu_to_le64(owner);
	if (born)
		li.born = cpu_to_le64(born);
	return tlfs_op_put(op, &key, &li, sizeof(li), true);
}

static int ensure_lineage(struct tlfs_op *op, struct inode *inode, u64 seq)
{
	struct tlfs_inode *ti = TLFS_I(inode);

	if (ti->lineage)
		return 0;
	ti->lineage = tlfs_new_oid(op->fs);
	return tlfs_op_put_lineage(op, ti->lineage, inode->i_ino, seq);
}

static int put_index(struct tlfs_op *op, u64 lineage, u64 version, u64 seq)
{
	struct tlfs_key key = { TLFS_HISTORY_OBJECTID, TLFS_HISTORY_KEY, seq };
	struct tlfs_history_item hi = { cpu_to_le64(lineage), cpu_to_le64(version) };

	return tlfs_op_put(op, &key, &hi, sizeof(hi), false);
}

static void author_now(struct tlfs_author *by)
{
	by->uid = current_fsuid();
	by->gid = current_fsgid();
	by->pid = task_tgid_nr(current);
	ktime_get_real_ts64(&by->time);
	strscpy_pad(by->comm, current->comm);
}

static int put_version(struct tlfs_op *op, struct inode *inode, u64 group, const struct tlfs_author *by)
{
	struct tlfs_fs *fs = op->fs;
	struct tlfs_inode *ti = TLFS_I(inode);
	struct tlfs_version_item item;
	struct tlfs_key key;
	u64 history, seq = tlfs_new_seq(fs);
	int err = ensure_lineage(op, inode, seq);

	if (err)
		return err;
	history = tlfs_new_oid(fs);
	memset(&item, 0, sizeof(item));
	item.size = cpu_to_le64(i_size_read(inode));
	item.history = cpu_to_le64(history);
	item.time.sec = cpu_to_le64(by->time.tv_sec);
	item.time.nsec = cpu_to_le32(by->time.tv_nsec);
	item.uid = cpu_to_le32(from_kuid(&init_user_ns, by->uid));
	item.gid = cpu_to_le32(from_kgid(&init_user_ns, by->gid));
	item.pid = cpu_to_le32(by->pid);
	strscpy_pad(item.comm, by->comm);
	item.seq = cpu_to_le64(seq);
	item.group = cpu_to_le64(group);
	key = (struct tlfs_key){ ti->lineage, TLFS_VERSION_KEY, ti->versions + 1 };
	err = tlfs_op_put(op, &key, &item, sizeof(item), false);
	if (!err)
		err = put_index(op, ti->lineage, ti->versions + 1, seq);
	if (err)
		return err;
	ti->versions++;
	ti->history = history;
	note_change(TLFS_BR(inode), inode->i_ino, ti->versions);
	return tlfs_op_write_inode(op, inode, false);
}

int tlfs_op_seal(struct tlfs_op *op, struct inode *inode, u64 group)
{
	struct tlfs_author by;

	author_now(&by);
	return put_version(op, inode, group, &by);
}

static int seal(struct inode *inode, const struct tlfs_author *by)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	struct tlfs_inode *ti = TLFS_I(inode);
	struct tlfs_op op;
	int err;

	if (!S_ISREG(inode->i_mode) || !test_and_clear_bit(TLFS_UNSEALED, &ti->state) || tlfs_no_history(inode))
		return 0;
	err = filemap_write_and_wait(inode->i_mapping);
	if (!err)
		err = tlfs_op_begin_shared(TLFS_BR(inode), &op, inode, NULL);
	if (err) {
		tlfs_mark_unsealed(inode);
		return err;
	}
	err = tlfs_op_end(&op, put_version(&op, inode, 0, by));
	if (err)
		tlfs_mark_unsealed(inode);
	if (!err) {
		tlfs_history_check(fs);
		tlfs_lines_queue(inode);
	}
	return err;
}

int tlfs_version_seal(struct inode *inode)
{
	struct tlfs_inode *ti = TLFS_I(inode);
	struct tlfs_author by;
	int err;

	author_now(&by);
	mutex_lock(&ti->seal_mutex);
	err = seal(inode, &by);
	mutex_unlock(&ti->seal_mutex);
	return err;
}

void tlfs_seal_later(struct inode *inode)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	struct tlfs_inode *ti = TLFS_I(inode);
	bool queued;

	if (!S_ISREG(inode->i_mode) || !test_bit(TLFS_UNSEALED, &ti->state) || tlfs_no_history(inode))
		return;
	mutex_lock(&ti->seal_mutex);
	author_now(&ti->closer);
	queued = test_and_set_bit(TLFS_SEAL_QUEUED, &ti->state);
	mutex_unlock(&ti->seal_mutex);
	if (queued)
		return;
	filemap_fdatawrite(inode->i_mapping);
	spin_lock(&fs->seal_lock);
	if (list_empty(&ti->seal_link)) {
		ihold(inode);
		list_add_tail(&ti->seal_link, &fs->seal_list);
	}
	spin_unlock(&fs->seal_lock);
	queue_work(system_unbound_wq, &fs->seal_work);
}

void tlfs_seal_settle(struct inode *inode)
{
	struct tlfs_inode *ti = TLFS_I(inode);

	if (!test_bit(TLFS_SEAL_QUEUED, &ti->state))
		return;
	mutex_lock(&ti->seal_mutex);
	if (test_bit(TLFS_SEAL_QUEUED, &ti->state)) {
		seal(inode, &ti->closer);
		clear_bit(TLFS_SEAL_QUEUED, &ti->state);
	}
	mutex_unlock(&ti->seal_mutex);
}

void tlfs_seal_work(struct work_struct *work)
{
	struct tlfs_fs *fs = container_of(work, struct tlfs_fs, seal_work);
	struct tlfs_inode *ti;

	for (;;) {
		spin_lock(&fs->seal_lock);
		ti = list_first_entry_or_null(&fs->seal_list, struct tlfs_inode, seal_link);
		if (ti)
			list_del_init(&ti->seal_link);
		spin_unlock(&fs->seal_lock);
		if (!ti)
			return;
		tlfs_seal_settle(&ti->vfs);
		iput(&ti->vfs);
	}
}

void tlfs_seal_flush(struct tlfs_fs *fs)
{
	flush_work(&fs->seal_work);
}

int tlfs_op_delete_object(struct tlfs_op *op, u64 oid, u64 *blocks)
{
	struct tlfs_key after = { oid, 0, 0 }, key;
	struct tlfs_zextent ext;
	u16 size;
	int err;

	for (;;) {
		err = tlfs_op_next(op, &after, &key, &ext, sizeof(ext), &size);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) && key.objectid != oid))
			return 0;
		if (!err && key.type == TLFS_EXTENT_KEY && !tlfs_extent_problem(&key, &ext, size))
			*blocks += le64_to_cpu(ext.ext.blocks);
		if (!err || err == -EOVERFLOW)
			err = tlfs_op_delete(op, &key);
		if (err)
			return err;
	}
}

int tlfs_op_drop_version(struct tlfs_op *op, u64 lineage, u64 version, const struct tlfs_version_item *item)
{
	struct tlfs_key key = { TLFS_HISTORY_OBJECTID, TLFS_HISTORY_KEY, le64_to_cpu(item->seq) };
	u64 blocks = 0;
	int err = item->history ? tlfs_op_delete_object(op, le64_to_cpu(item->history), &blocks) : 0;

	tlfs_br_add(op->br, &op->br->history_blocks, -blocks);
	if (!err)
		err = tlfs_op_delete(op, &key);
	if (err == -ENOENT)
		err = 0;
	key = (struct tlfs_key){ lineage, TLFS_VERSION_KEY, version };
	return err ? err : tlfs_op_delete(op, &key);
}

int tlfs_op_drop_lineage(struct tlfs_op *op, u64 lineage)
{
	struct tlfs_key after = { lineage, TLFS_VERSION_KEY - 1, ~0ULL }, key;
	struct tlfs_version_item item;
	u16 size;
	int err;

	for (;;) {
		err = tlfs_op_next(op, &after, &key, &item, sizeof(item), &size);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) && key.objectid != lineage))
			return 0;
		if (!err && key.type == TLFS_VERSION_KEY && size == sizeof(item))
			err = tlfs_op_drop_version(op, lineage, key.offset, &item);
		else if (!err || err == -EOVERFLOW)
			err = tlfs_op_delete(op, &key);
		if (!err && key.type != TLFS_VERSION_KEY)
			tlfs_op_count_line_item(op, &key, size, -1);
		if (err)
			return err;
	}
}

static int restamp(struct tlfs_op *op, u64 ino, u64 born)
{
	struct tlfs_key after = { ino, TLFS_EXTENT_KEY - 1, ~0ULL }, key;
	struct tlfs_zextent ext;
	u16 size;
	int err;

	for (;;) {
		u64 flags, bnr, n, shift;

		err = tlfs_op_next(op, &after, &key, &ext, sizeof(ext), &size);
		if (err == -ENOENT ||
		    ((!err || err == -EOVERFLOW) && (key.objectid != ino || key.type != TLFS_EXTENT_KEY)))
			return 0;
		if (!err && tlfs_extent_problem(&key, &ext, size))
			err = -EUCLEAN;
		if (err)
			return err;
		after = key;
		flags = (le64_to_cpu(ext.ext.flags) & TLFS_EXTENT_FLAG_MASK) | (born << TLFS_EXTENT_BORN_SHIFT);
		if (flags == le64_to_cpu(ext.ext.flags))
			continue;
		ext.ext.flags = cpu_to_le64(flags);
		if (!tlfs_extent_disk(&key, &ext, size, &bnr, &n, &shift))
			err = tlfs_ref_range(op->fs, bnr, n, 1);
		if (!err)
			err = tlfs_op_put(op, &key, &ext, size, true);
		if (err)
			return err;
	}
}

static int copy_extents(struct tlfs_op *op, u64 ino, u64 oid, u64 version)
{
	struct tlfs_key after = { ino, TLFS_EXTENT_KEY - 1, ~0ULL }, key;
	struct tlfs_zextent ext;
	struct tlfs_ext x;
	u16 size;
	int err;

	for (;;) {
		u64 count;

		err = tlfs_op_next(op, &after, &key, &ext, sizeof(ext), &size);
		if (err == -ENOENT ||
		    ((!err || err == -EOVERFLOW) && (key.objectid != ino || key.type != TLFS_EXTENT_KEY)))
			return 0;
		if (err)
			return err;
		after = key;
		if (!ext.ext.bytenr)
			continue;
		err = tlfs_ext_decode(&key, &ext, size, &x);
		if (err)
			return err;
		count = x.count;
		if (tlfs_born(x.flags) > version)
			continue;
		err = tlfs_ext_hold(op->fs, &x, x.first, x.first + count, 1) ?:
		      tlfs_put_piece(op, oid, &x, x.first, x.first + count);
		if (err)
			return err;
		tlfs_br_add(op->br, &op->br->history_blocks, count);
	}
}

static void need_commit(struct tlfs_op *op, struct inode *inode)
{
	if (xa_is_err(xa_store(&op->br->name_changed, inode->i_ino, xa_mk_value(1), GFP_NOFS)))
		op->fs->names_lost = true;
}

void tlfs_heir_of(struct tlfs_heir *h, struct inode *inode)
{
	struct tlfs_inode *ti = TLFS_I(inode);

	*h = (struct tlfs_heir){ inode->i_ino, ti->lineage, ti->versions, ti->history };
}

int tlfs_op_take_lineage(struct tlfs_op *op, const struct tlfs_heir *from, struct inode *to)
{
	struct tlfs_inode *ti = TLFS_I(to);
	int err = 0;

	if (!from->lineage || !from->versions || !S_ISREG(to->i_mode))
		return 0;
	if (ti->lineage)
		err = tlfs_op_drop_lineage(op, ti->lineage);
	if (!err)
		err = copy_extents(op, from->ino, from->history, from->versions);
	if (!err)
		err = tlfs_op_copy_inline(op, from->ino, from->history, from->versions);
	if (!err)
		err = restamp(op, to->i_ino, from->versions + 1);
	if (!err)
		err = tlfs_op_restamp_inline(op, to->i_ino, from->versions + 1);
	if (!err)
		err = tlfs_op_put_lineage(op, from->lineage, to->i_ino, 0);
	if (err)
		return err;
	ti->lineage = from->lineage;
	ti->versions = from->versions;
	ti->history = from->history;
	need_commit(op, to);
	if (i_size_read(to) || to->i_blocks)
		tlfs_mark_unsealed(to);
	tlfs_history_check(op->fs);
	return tlfs_op_write_inode(op, to, false);
}

int tlfs_op_leave_lineage(struct tlfs_op *op, struct inode *inode)
{
	struct tlfs_inode *ti = TLFS_I(inode);
	int err = inode->i_nlink ? restamp(op, inode->i_ino, 1) : 0;

	if (!err && inode->i_nlink)
		err = tlfs_op_restamp_inline(op, inode->i_ino, 1);
	if (err)
		return err;
	ti->lineage = 0;
	ti->versions = 0;
	ti->history = 0;
	need_commit(op, inode);
	return tlfs_op_write_inode(op, inode, false);
}

void tlfs_volume_counts(struct tlfs_fs *fs, u64 *inodes, u64 *history, u64 *lines)
{
	struct tlfs_branch *br;
	unsigned long id;

	*inodes = *history = *lines = 0;
	rcu_read_lock();
	xa_for_each(&fs->branches, id, br) {
		*inodes += READ_ONCE(br->inode_count) - min(READ_ONCE(br->inode_count), READ_ONCE(br->inherited_inodes));
		*history += READ_ONCE(br->history_blocks) -
			    min(READ_ONCE(br->history_blocks), READ_ONCE(br->inherited_history));
		*lines += READ_ONCE(br->line_bytes) - min(READ_ONCE(br->line_bytes), READ_ONCE(br->inherited_lines));
	}
	rcu_read_unlock();
}

u64 tlfs_history_used(struct tlfs_fs *fs)
{
	u64 inodes, history, lines;

	tlfs_volume_counts(fs, &inodes, &history, &lines);
	return history + lines / TLFS_BLOCK_SIZE;
}

static bool want_trim(struct tlfs_fs *fs)
{
	return tlfs_history_used(fs) > fs->history_limit ||
	       (tlfs_history_used(fs) && tlfs_avail_blocks(fs) < (s64)(fs->total_blocks / 20));
}

static bool trim_due(struct tlfs_fs *fs, bool urgent)
{
	return (u64)atomic64_read(&fs->history_events) >= READ_ONCE(fs->trim_resume[urgent]);
}

void tlfs_history_check(struct tlfs_fs *fs)
{
	atomic64_inc(&fs->history_events);
	if (trim_due(fs, false) && want_trim(fs))
		queue_work(system_unbound_wq, &fs->history_work);
}

static bool protected(struct tlfs_op *op, u64 lineage, u64 version, u64 seq, const u64 *snaps, u32 n)
{
	struct tlfs_key k = { lineage, TLFS_VERSION_KEY, version + 1 };
	struct tlfs_version_item next;
	u64 next_seq = U64_MAX;
	u16 size;
	u32 i;

	if (!tlfs_op_lookup(op, &k, &next, sizeof(next), &size))
		next_seq = le64_to_cpu(next.seq);
	for (i = 0; i < n; i++)
		if (seq < snaps[i] && next_seq >= snaps[i])
			return true;
	return false;
}

struct trim_rules {
	u64 *snaps;
	u32 nsnaps;
	u64 keep;
	bool urgent;
	u8 *buf;
};

static bool held_by_conflict(struct tlfs_op *op, u64 lineage, u64 version, u8 *buf)
{
	struct tlfs_key after = { lineage, TLFS_CONFLICT_KEY - 1, ~0ULL }, key;
	const struct tlfs_conflict *c = (const struct tlfs_conflict *)buf;
	u16 size;
	int err;

	for (;;) {
		err = tlfs_op_next(op, &after, &key, buf, TLFS_CONFLICT_PART, &size);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) &&
				       (key.objectid != lineage || key.type != TLFS_CONFLICT_KEY)))
			return false;
		if (err)
			return true;
		after = key;
		if ((key.offset & 0xff) || size < sizeof(*c) || c->state != TLFS_CONFLICT_OPEN)
			continue;
		if (min3(le64_to_cpu(c->base) ?: U64_MAX, le64_to_cpu(c->theirs) ?: U64_MAX,
			 le64_to_cpu(c->ours) ?: U64_MAX) <= version)
			return true;
	}
}

static int trim_one(struct tlfs_op *op, const struct tlfs_history_item *hi, bool *dropped,
		    const struct trim_rules *r)
{
	u64 lineage = le64_to_cpu(hi->lineage), version = le64_to_cpu(hi->version), owner;
	struct tlfs_key k = { lineage, TLFS_LINEAGE_KEY, 0 };
	struct tlfs_version_item item;
	struct tlfs_lineage_item li;
	struct tlfs_inode_item it;
	bool retired;
	u16 size;
	int err;

	*dropped = false;
	err = tlfs_op_lookup(op, &k, &li, sizeof(li), &size);
	if (err)
		return err == -ENOENT ? 0 : err;
	owner = le64_to_cpu(li.owner);
	k = (struct tlfs_key){ owner, TLFS_INODE_KEY, 0 };
	err = tlfs_op_lookup(op, &k, &it, sizeof(it), &size);
	if (err)
		return err == -ENOENT ? 0 : err;
	retired = le64_to_cpu(it.state) & TLFS_INODE_RETIRED;
	if (retired && tlfs_orphaned(op->br, op, owner))
		return 0;
	if (le64_to_cpu(it.lineage) != lineage || (version >= le64_to_cpu(it.versions) && !retired))
		return 0;
	k = (struct tlfs_key){ lineage, TLFS_VERSION_KEY, version - 1 };
	if (version > 1 && !tlfs_op_lookup(op, &k, &item, sizeof(item), &size))
		return 0;
	if (!r->urgent && r->keep && !retired && version + r->keep > le64_to_cpu(it.versions))
		return 0;
	k = (struct tlfs_key){ lineage, TLFS_VERSION_KEY, version };
	err = tlfs_op_lookup(op, &k, &item, sizeof(item), &size);
	if (!err && protected(op, lineage, version, le64_to_cpu(item.seq), r->snaps, r->nsnaps))
		return 0;
	if (!err && held_by_conflict(op, lineage, version, r->buf))
		return 0;
	if (!err && !(retired && version >= le64_to_cpu(it.versions)))
		err = tlfs_op_trim_lines(op, lineage, version);
	if (!err)
		err = tlfs_op_drop_version(op, lineage, version, &item);
	if (!err && retired && version >= le64_to_cpu(it.versions))
		err = tlfs_op_delete_inode(op, owner, lineage, true);
	*dropped = !err;
	return err;
}

static void forget_inherited(struct tlfs_branch *br, u64 seq, u64 history, u64 lines)
{
	if (seq >= br->fork_seq)
		return;
	br->inherited_history -= min(br->inherited_history, history - min(history, br->history_blocks));
	br->inherited_lines -= min(br->inherited_lines, lines - min(lines, br->line_bytes));
}

struct trim_pass {
	u64 want;
	bool urgent;
	u64 freed;
	u64 scanned;
};

static bool need_more(struct tlfs_fs *fs, const struct trim_pass *p)
{
	u64 limit = READ_ONCE(fs->history_limit);

	return tlfs_history_used(fs) > limit - limit / 10 || p->freed < p->want || want_trim(fs);
}

static int trim_batch(struct tlfs_branch *br, struct tlfs_key *after, struct trim_pass *p, bool *more)
{
	struct tlfs_fs *fs = br->fs;
	struct trim_rules r = { .keep = READ_ONCE(fs->keep_versions), .urgent = p->urgent };
	unsigned int n = 0;
	struct tlfs_key key;
	struct tlfs_op op;
	int err;

	r.buf = kmalloc(TLFS_CONFLICT_PART, GFP_NOFS);
	if (!r.buf)
		return -ENOMEM;
	err = tlfs_op_begin(br, &op);
	if (err) {
		kfree(r.buf);
		return err;
	}
	err = tlfs_op_snapshot_seqs(&op, &r.snaps, &r.nsnaps);
	while (!err && n < TRIM_BATCH && need_more(fs, p)) {
		struct tlfs_history_item hi;
		u64 before = tlfs_history_used(fs), history = br->history_blocks, lines = br->line_bytes;
		bool dropped;
		u16 size;

		err = tlfs_op_next(&op, after, &key, &hi, sizeof(hi), &size);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) &&
				       (key.objectid != TLFS_HISTORY_OBJECTID || key.type != TLFS_HISTORY_KEY))) {
			err = 0;
			break;
		}
		if (err)
			break;
		*after = key;
		n++;
		err = trim_one(&op, &hi, &dropped, &r);
		if (err)
			break;
		if (!dropped)
			continue;
		forget_inherited(br, key.offset, history, lines);
		p->freed += before - min(before, tlfs_history_used(fs));
	}
	p->scanned += n;
	*more = n == TRIM_BATCH;
	kfree(r.snaps);
	kfree(r.buf);
	return tlfs_op_end(&op, err);
}

static u64 oldest_seq(struct tlfs_branch *br)
{
	struct tlfs_key after = HISTORY_START, key;
	struct tlfs_history_item hi;
	u16 size;
	int err = tlfs_br_next(br, &after, &key, &hi, sizeof(hi), &size);

	if (err == -ENOENT || ((!err || err == -EOVERFLOW) &&
			       (key.objectid != TLFS_HISTORY_OBJECTID || key.type != TLFS_HISTORY_KEY)))
		return U64_MAX;
	return err ? U64_MAX : key.offset;
}

static struct tlfs_branch *pick_branch(struct tlfs_fs *fs, struct xarray *done)
{
	struct tlfs_branch *br, *best = NULL;
	u64 best_seq = U64_MAX, seq;
	unsigned long id;

	mutex_lock(&fs->branch_lock);
	xa_for_each(&fs->branches, id, br) {
		if (br->readonly || xa_load(done, id))
			continue;
		seq = oldest_seq(br);
		if (seq < best_seq) {
			best = br;
			best_seq = seq;
		}
	}
	if (best)
		atomic_inc(&best->inodes);
	mutex_unlock(&fs->branch_lock);
	return best;
}

static int trim_branch(struct tlfs_branch *br, struct trim_pass *p)
{
	struct tlfs_key after = HISTORY_START;
	bool more = true;
	int err = 0;

	while (!err && more && need_more(br->fs, p))
		err = trim_batch(br, &after, p, &more);
	return err;
}

u64 tlfs_history_trim(struct tlfs_fs *fs, u64 want, bool urgent)
{
	struct trim_pass p = { .want = want, .urgent = urgent };
	u64 events = atomic64_read(&fs->history_events);
	struct tlfs_branch *br;
	struct xarray done;
	int err = 0;

	if (urgent && !trim_due(fs, true))
		return 0;
	xa_init(&done);
	while (!err && need_more(fs, &p) && (br = pick_branch(fs, &done))) {
		err = trim_branch(br, &p);
		if (!err)
			err = xa_err(xa_store(&done, br->id, xa_mk_value(1), GFP_NOFS));
		atomic_dec(&br->inodes);
	}
	xa_destroy(&done);
	if (!err && !p.freed && p.scanned)
		WRITE_ONCE(fs->trim_resume[urgent], events + p.scanned / TRIM_AMORTIZE + 1);
	return p.freed;
}

void tlfs_history_work(struct work_struct *work)
{
	struct tlfs_fs *fs = container_of(work, struct tlfs_fs, history_work);

	if (!sb_start_write_trylock(fs->sb))
		return;
	if (tlfs_history_trim(fs, 0, false))
		tlfs_commit(fs);
	sb_end_write(fs->sb);
}

int tlfs_lookup_version(struct tlfs_branch *br, u64 lineage, u64 version, struct tlfs_version_item *item)
{
	struct tlfs_key key = { lineage, TLFS_VERSION_KEY, version };
	u16 size;
	int err = tlfs_br_lookup(br, &key, item, sizeof(*item), &size);

	if (!err && size != sizeof(*item))
		err = -EUCLEAN;
	return err;
}

static void fill_info(struct tlfs_version_info *info, u64 version, const struct tlfs_version_item *item)
{
	memset(info, 0, sizeof(*info));
	info->version = version;
	info->size = le64_to_cpu(item->size);
	info->time_sec = le64_to_cpu(item->time.sec);
	info->time_nsec = le32_to_cpu(item->time.nsec);
	info->uid = le32_to_cpu(item->uid);
	info->gid = le32_to_cpu(item->gid);
	info->pid = le32_to_cpu(item->pid);
	memcpy(info->comm, item->comm, sizeof(info->comm));
	if (le64_to_cpu(item->flags) & TLFS_VERSION_LINES)
		info->flags = TLFS_VERSION_INFO_LINES;
	info->group = le64_to_cpu(item->group);
}

static long list_versions(struct inode *inode, struct tlfs_versions_arg __user *uarg)
{
	struct tlfs_versions_arg arg;
	struct tlfs_version_item item;
	struct tlfs_version_info info;
	struct tlfs_key after, key;
	u64 lineage;
	u16 size;
	int err = 0;

	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	arg.count = min_t(u32, arg.count, LIST_LIMIT);
	arg.filled = 0;
	lineage = READ_ONCE(TLFS_I(inode)->lineage);
	after = (struct tlfs_key){ lineage, TLFS_VERSION_KEY, arg.start ? arg.start - 1 : 0 };
	while (lineage && arg.filled < arg.count) {
		err = tlfs_br_next(TLFS_BR(inode), &after, &key, &item, sizeof(item), &size);
		if (err == -ENOENT || ((!err || err == -EOVERFLOW) &&
				       (key.objectid != lineage || key.type != TLFS_VERSION_KEY))) {
			err = 0;
			break;
		}
		if (!err && size != sizeof(item))
			err = -EUCLEAN;
		if (err)
			break;
		after = key;
		fill_info(&info, key.offset, &item);
		if (copy_to_user(u64_to_user_ptr(arg.buf + (u64)arg.filled * sizeof(info)), &info, sizeof(info))) {
			err = -EFAULT;
			break;
		}
		arg.filled++;
	}
	arg.latest = TLFS_I(inode)->versions;
	if (!err && copy_to_user(uarg, &arg, sizeof(arg)))
		err = -EFAULT;
	return err;
}

struct version_view {
	struct tlfs_branch *br;
	u64 ino;
	u64 lineage;
	u64 version;
	u64 latest;
	u64 *history;
};

static int load_view(struct version_view *v, struct inode *inode)
{
	u64 j;

	kvfree(v->history);
	v->latest = READ_ONCE(TLFS_I(inode)->versions);
	v->history = kvmalloc_array(v->latest - v->version + 1, sizeof(u64), GFP_KERNEL);
	if (!v->history)
		return -ENOMEM;
	for (j = v->version; j <= v->latest; j++) {
		struct tlfs_version_item item;
		int err = tlfs_lookup_version(v->br, v->lineage, j, &item);

		if (err)
			return err;
		v->history[j - v->version] = le64_to_cpu(item.history);
	}
	return 0;
}

static int find_inline(struct version_view *v, u64 oid)
{
	struct tlfs_key key = { oid, TLFS_INLINE_KEY, TLFS_INLINE_BORN };
	__le64 born;
	u16 size;
	int err = tlfs_tree_lookup_at(&tlfs_bh_ops, v->br->fs, &v->br->tree.root, &key, &born, sizeof(born), &size);

	if (err)
		return err == -EOVERFLOW ? -EUCLEAN : err;
	return le64_to_cpu(born) > v->version ? -ENOENT : 1;
}

static int find_in(struct version_view *v, u64 oid, u64 block, struct tlfs_ext *x)
{
	int err = tlfs_find_extent(v->br, NULL, oid, block, x);

	if (!err && (x->first > block || tlfs_born(x->flags) > v->version))
		err = -ENOENT;
	if (err == -ENOENT && !block) {
		x->key.objectid = oid;
		err = find_inline(v, oid);
	}
	return err;
}

static int map_block(struct version_view *v, u64 block, struct tlfs_ext *x)
{
	u64 j;
	int err = find_in(v, v->ino, block, x);

	for (j = v->version; err == -ENOENT && j <= v->latest; j++)
		err = find_in(v, v->history[j - v->version], block, x);
	return err;
}

static int read_disk_block(struct inode *inode, u64 bnr, u64 block, struct page *page)
{
	return tlfs_read_sync(inode, inode->i_sb->s_bdev, bnr << (TLFS_BLOCK_SHIFT - SECTOR_SHIFT), page_folio(page), 0,
			      TLFS_BLOCK_SIZE, block << TLFS_BLOCK_SHIFT);
}

static int fetch_block(struct version_view *v, struct inode *inode, u64 block, struct page *page)
{
	struct tlfs_ext x;
	int err;

	tlfs_file_lock(inode);
	err = map_block(v, block, &x);
	tlfs_file_unlock(inode);
	if (err == -ENOENT && READ_ONCE(TLFS_I(inode)->versions) != v->latest) {
		err = load_view(v, inode);
		tlfs_file_lock(inode);
		if (!err)
			err = map_block(v, block, &x);
		tlfs_file_unlock(inode);
	}
	if (err == 1) {
		memset(page_address(page), 0, TLFS_BLOCK_SIZE);
		return min(tlfs_inline_load(v->br, NULL, x.key.objectid, page_address(page), NULL), 0);
	}
	if (err == -ENOENT || (!err && (x.flags & TLFS_EXTENT_UNWRITTEN))) {
		memset(page_address(page), 0, TLFS_BLOCK_SIZE);
		return 0;
	}
	if (!err && tlfs_packed(&x))
		return tlfs_ext_read_block(TLFS_FS(inode->i_sb), &x, block, page_address(page));
	return err ? err : read_disk_block(inode, x.bytenr + block - x.first, block, page);
}

static long read_extents(struct inode *inode, u64 version, u64 offset, u64 end, void __user *ubuf, void *kbuf)
{
	struct version_view v = { TLFS_BR(inode), inode->i_ino, READ_ONCE(TLFS_I(inode)->lineage) };
	struct page *page = NULL;
	long done = 0;
	u64 pos;
	int err;

	v.version = version;
	err = load_view(&v, inode);
	if (!err) {
		page = alloc_page(GFP_KERNEL);
		err = page ? 0 : -ENOMEM;
	}
	for (pos = offset; !err && pos < end;) {
		u64 in = pos & (TLFS_BLOCK_SIZE - 1), n = min_t(u64, TLFS_BLOCK_SIZE - in, end - pos);

		err = fetch_block(&v, inode, pos >> TLFS_BLOCK_SHIFT, page);
		if (!err && kbuf)
			memcpy(kbuf + (pos - offset), page_address(page) + in, n);
		else if (!err && copy_to_user(ubuf + (pos - offset), page_address(page) + in, n))
			err = -EFAULT;
		if (!err) {
			pos += n;
			done += n;
		}
	}
	if (page)
		__free_page(page);
	kvfree(v.history);
	return done ? done : err;
}

int tlfs_read_version_kernel(struct inode *inode, u64 version, void *buf, u64 size)
{
	long got = size ? read_extents(inode, version, 0, size, NULL, buf) : 0;

	return got < 0 ? got : got == size ? 0 : -EIO;
}

long tlfs_read_inode_version(struct inode *inode, const struct tlfs_read_version_arg *arg)
{
	struct tlfs_inode *ti = TLFS_I(inode);
	struct tlfs_version_item item;
	u64 lineage = READ_ONCE(ti->lineage), size;
	int err;

	if (!arg->version || arg->version > READ_ONCE(ti->versions))
		return -ENOENT;
	err = tlfs_lookup_version(TLFS_BR(inode), lineage, arg->version, &item);
	if (err)
		return err;
	size = le64_to_cpu(item.size);
	if (arg->offset >= size)
		return 0;
	if (le64_to_cpu(item.flags) & TLFS_VERSION_LINES)
		return tlfs_read_lines(TLFS_BR(inode), lineage, arg->version, size, arg);
	return read_extents(inode, arg->version, arg->offset, arg->offset + min3(arg->len, size - arg->offset,
		(u64)READ_LIMIT), u64_to_user_ptr(arg->buf), NULL);
}

static long read_version(struct file *file, struct tlfs_read_version_arg __user *uarg)
{
	struct tlfs_read_version_arg arg;

	if (!(file->f_mode & FMODE_READ))
		return -EBADF;
	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	return tlfs_read_inode_version(file_inode(file), &arg);
}

long tlfs_version_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct inode *inode = file_inode(file);

	if (!S_ISREG(inode->i_mode))
		return -ENOTTY;
	switch (cmd) {
	case TLFS_IOC_VERSIONS:
		return list_versions(inode, (struct tlfs_versions_arg __user *)arg);
	case TLFS_IOC_READ_VERSION:
		return read_version(file, (struct tlfs_read_version_arg __user *)arg);
	case TLFS_IOC_LINES:
		return tlfs_lines_ioctl(file, (struct tlfs_lines_arg __user *)arg);
	case TLFS_IOC_CONFLICTS:
		return tlfs_conflicts_ioctl(file, (struct tlfs_conflicts_arg __user *)arg);
	case TLFS_IOC_RESOLVE:
		return tlfs_resolve_ioctl(file, (struct tlfs_resolve_arg __user *)arg);
	default:
		return -ENOTTY;
	}
}

static int collect_runs(struct inode *inode, u64 version, struct tlfs_runs *r)
{
	struct version_view v = { TLFS_BR(inode), inode->i_ino, READ_ONCE(TLFS_I(inode)->lineage), version };
	u64 b, nb = DIV_ROUND_UP(r->size, TLFS_BLOCK_SIZE);
	struct tlfs_ext **out = &r->runs;
	u32 cap = 0, *n = &r->n;
	int err = load_view(&v, inode);

	for (b = 0; !err && b < nb; b++) {
		struct tlfs_ext x, *last = *n ? &(*out)[*n - 1] : NULL;

		err = map_block(&v, b, &x);
		if (err == 1) {
			err = tlfs_runs_inline(tlfs_br_get, v.br, x.key.objectid, r);
			continue;
		}
		if (err == -ENOENT) {
			err = 0;
			continue;
		}
		if (err)
			break;
		if (tlfs_packed(&x))
			x.skip += b - x.first;
		else
			x.bytenr += b - x.first;
		x.first = b;
		x.count = 1;
		x.flags &= TLFS_EXTENT_UNWRITTEN | TLFS_EXTENT_COMPRESSED;
		if (last && last->first + last->count == b && last->flags == x.flags &&
		    (tlfs_packed(&x) ? last->bytenr == x.bytenr && last->skip + last->count == x.skip :
				       last->bytenr + last->count == x.bytenr)) {
			last->count++;
			continue;
		}
		if (*n == cap) {
			struct tlfs_ext *more = kvmalloc_array(cap ? cap * 2 : 64, sizeof(*more), GFP_KERNEL);

			if (!more) {
				err = -ENOMEM;
				break;
			}
			if (*n)
				memcpy(more, *out, *n * sizeof(*more));
			kvfree(*out);
			*out = more;
			cap = cap ? cap * 2 : 64;
		}
		(*out)[(*n)++] = x;
	}
	kvfree(v.history);
	return err;
}

int tlfs_revert_prepare(struct inode *inode, u64 version, u64 size, struct tlfs_runs *r)
{
	memset(r, 0, sizeof(*r));
	r->size = size;
	return collect_runs(inode, version, r);
}

int tlfs_op_apply_runs(struct tlfs_op *op, struct inode *inode, struct tlfs_runs *r)
{
	struct tlfs_inode *ti = TLFS_I(inode);
	u32 i;
	int err;

	op->changed = true;
	err = tlfs_set_range(op, inode, 0, U64_MAX, 0, 0);
	for (i = 0; !err && i < r->n; i++) {
		struct tlfs_ext x = r->runs[i];
		u64 end = x.first + x.count;

		x.flags = tlfs_stamp(inode, x.flags);
		err = tlfs_ext_hold(op->fs, &x, x.first, end, 1) ?: tlfs_set_ext(op, inode, x.first, end, &x);
	}
	if (!err && r->inl)
		err = tlfs_op_set_inline(op, inode, r->inl, r->inl_len);
	if (err)
		return err;
	i_size_write(inode, r->size);
	ti->disk_size = r->size;
	inode_set_mtime_to_ts(inode, inode_set_ctime_current(inode));
	return tlfs_op_seal(op, inode, 0);
}

void tlfs_free_runs(struct tlfs_runs *r)
{
	kvfree(r->runs);
	kfree(r->inl);
	r->runs = NULL;
	r->inl = NULL;
}

int tlfs_revert_extents(struct inode *inode, u64 version, u64 size)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	struct tlfs_runs r;
	struct tlfs_op op;
	int err = tlfs_revert_prepare(inode, version, size, &r);

	if (err)
		return err;
	filemap_invalidate_lock(inode->i_mapping);
	err = tlfs_op_begin(TLFS_BR(inode), &op);
	if (!err)
		err = tlfs_op_end(&op, tlfs_op_apply_runs(&op, inode, &r));
	truncate_inode_pages(inode->i_mapping, 0);
	filemap_invalidate_unlock(inode->i_mapping);
	tlfs_free_runs(&r);
	if (!err)
		err = tlfs_commit(fs);
	if (!err)
		tlfs_lines_queue(inode);
	return err;
}
