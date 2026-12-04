// SPDX-License-Identifier: GPL-2.0
#include <linux/llist.h>
#include <linux/slab.h>
#include <linux/timekeeping.h>

#include "tlfs.h"
#include "trace.h"

struct tlfs_behave {
	struct llist_node link;
	struct inode *inode;
	unsigned long queued;
	union {
		struct tlfs_file_behave file;
		struct tlfs_dir_behave dir;
	};
};

static bool collecting(struct tlfs_fs *fs)
{
	return READ_ONCE(fs->auto_policy) || trace_tlfs_file_behave_enabled() || trace_tlfs_dir_behave_enabled();
}

static struct tlfs_behave *get(struct inode *inode)
{
	struct tlfs_inode *ti = TLFS_I(inode);
	struct tlfs_behave *b = READ_ONCE(ti->behave), *old;

	if (b || !collecting(TLFS_FS(inode->i_sb)))
		return b;
	b = kzalloc(sizeof(*b), GFP_NOFS);
	if (!b)
		return NULL;
	b->inode = inode;
	old = cmpxchg(&ti->behave, NULL, b);
	if (old)
		kfree(b);
	return old ?: b;
}

static void activate(struct tlfs_behave *b, bool burst)
{
	struct tlfs_fs *fs = TLFS_FS(b->inode->i_sb);

	if (!test_bit(0, &b->queued) && !test_and_set_bit(0, &b->queued) && llist_add(&b->link, &fs->active))
		queue_delayed_work(system_unbound_wq, &fs->behave_tick, HZ);
	if (burst)
		mod_delayed_work(system_unbound_wq, &fs->behave_tick, 0);
}

void tlfs_behave_file(struct inode *inode, unsigned int kind, s64 offset, u64 len)
{
	struct tlfs_behave *b;
	u64 now;

	trace_tlfs_activity(inode, TLFS_I(inode)->parent, kind, offset, len);
	b = get(inode);
	if (!b)
		return;
	now = ktime_get_ns();
	if (kind == TLFS_ACT_FSYNC)
		tlfs_file_fsync(&b->file, now);
	else
		tlfs_file_truncate(&b->file, now);
	activate(b, false);
}

static void tell_parent(struct file *file, unsigned int shapes)
{
	struct dentry *parent = dget_parent(file->f_path.dentry);
	struct tlfs_behave *b = get(d_inode(parent));

	if (b) {
		tlfs_dir_shapes(&b->dir, shapes);
		activate(b, false);
	}
	dput(parent);
}

void tlfs_behave_write(struct file *file, loff_t pos, size_t len)
{
	struct inode *inode = file_inode(file);
	struct tlfs_behave *b;
	unsigned int shapes;

	trace_tlfs_activity(inode, TLFS_I(inode)->parent, TLFS_ACT_WRITE, pos, len);
	b = get(inode);
	if (!b)
		return;
	shapes = tlfs_file_write(&b->file, ktime_get_ns(), pos, len, i_size_read(inode), tlfs_age_ns(inode));
	activate(b, false);
	if (shapes)
		tell_parent(file, shapes);
}

static void dir_event(struct inode *dir, struct inode *child, unsigned int kind)
{
	enum tlfs_child_kind ck = S_ISDIR(child->i_mode) ? TLFS_CHILD_DIR : TLFS_CHILD_FILE;
	struct tlfs_behave *b = get(dir);
	u64 now = ktime_get_ns();
	bool burst;

	if (!b)
		return;
	if (kind == TLFS_ACT_CREATE || kind == TLFS_ACT_MKDIR)
		burst = tlfs_dir_made(&b->dir, now, ck);
	else
		burst = tlfs_dir_gone(&b->dir, now, ck, tlfs_age_ns(child), i_size_read(child));
	activate(b, burst);
}

void tlfs_behave_child(struct inode *dir, struct inode *child, unsigned int kind)
{
	trace_tlfs_activity(child, dir->i_ino, kind, 0, 0);
	dir_event(dir, child, kind);
}

static void renamed(struct inode *dir, enum tlfs_rename_kind kind)
{
	struct tlfs_behave *b = get(dir);

	if (!b)
		return;
	tlfs_dir_renamed(&b->dir, ktime_get_ns(), kind);
	activate(b, false);
}

void tlfs_behave_rename(struct inode *old_dir, struct inode *new_dir, struct inode *old, struct inode *new)
{
	trace_tlfs_activity(old, new_dir->i_ino, TLFS_ACT_RENAME, old_dir->i_ino, 0);
	if (old_dir == new_dir) {
		renamed(old_dir, TLFS_RENAME_WITHIN);
	} else {
		renamed(old_dir, TLFS_RENAME_OUT);
		renamed(new_dir, TLFS_RENAME_IN);
	}
	if (new && !new->i_nlink)
		tlfs_behave_child(new_dir, new, TLFS_ACT_DELETE);
}

static void tick(struct work_struct *work)
{
	struct tlfs_fs *fs = container_of(to_delayed_work(work), struct tlfs_fs, behave_tick);
	struct llist_node *list = llist_del_all(&fs->active);
	struct tlfs_behave *b, *next;

	llist_for_each_entry_safe(b, next, list, link) {
		struct tlfs_behave snap;
		bool dir = false;
		u64 ino = 0;

		spin_lock(&fs->behave_lock);
		if (b->inode) {
			clear_bit(0, &b->queued);
			snap = *b;
			ino = b->inode->i_ino;
			dir = S_ISDIR(b->inode->i_mode);
			if (dir)
				tlfs_dir_tick(&b->dir);
			else
				tlfs_file_tick(&b->file);
		}
		spin_unlock(&fs->behave_lock);
		if (!ino)
			kfree(b);
		else if (dir)
			trace_tlfs_dir_behave(fs->sb, ino, &snap.dir);
		else
			trace_tlfs_file_behave(fs->sb, ino, &snap.file);
	}
}

void tlfs_behave_release(struct inode *inode)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	struct tlfs_behave *b = TLFS_I(inode)->behave;
	bool queued;

	if (!b)
		return;
	TLFS_I(inode)->behave = NULL;
	spin_lock(&fs->behave_lock);
	queued = test_bit(0, &b->queued);
	if (queued)
		b->inode = NULL;
	spin_unlock(&fs->behave_lock);
	if (!queued)
		kfree(b);
}

void tlfs_behave_init(struct tlfs_fs *fs)
{
	spin_lock_init(&fs->behave_lock);
	init_llist_head(&fs->active);
	INIT_DELAYED_WORK(&fs->behave_tick, tick);
}

void tlfs_behave_free(struct tlfs_fs *fs)
{
	struct tlfs_behave *b, *next;

	cancel_delayed_work_sync(&fs->behave_tick);
	llist_for_each_entry_safe(b, next, llist_del_all(&fs->active), link)
		kfree(b);
}
