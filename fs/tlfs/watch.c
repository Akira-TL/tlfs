// SPDX-License-Identifier: GPL-2.0
#include <linux/anon_inodes.h>
#include <linux/cred.h>
#include <linux/dcache.h>
#include <linux/file.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include "lines/lines.h"

#define WATCH_EVENTS 256
#define WATCH_BYTES (1U << 20)
#define EVENT_TEXT (256U << 10)

struct queued {
	struct list_head link;
	u32 size;
	u8 data[];
};

struct watcher {
	struct list_head link;
	struct tlfs_fs *fs;
	kuid_t uid;
	struct list_head events;
	u32 nevents;
	u32 bytes;
	u64 lost;
	wait_queue_head_t wait;
};

static DEFINE_SPINLOCK(watch_lock);

static bool ready(struct watcher *w)
{
	bool yes;

	spin_lock(&watch_lock);
	yes = w->lost || !list_empty(&w->events) || !w->fs;
	spin_unlock(&watch_lock);
	return yes;
}

static ssize_t watch_read(struct file *file, char __user *buf, size_t len, loff_t *pos)
{
	struct watcher *w = file->private_data;
	struct tlfs_event lost = { sizeof(lost), TLFS_EVENT_LOST };
	struct queued *q = NULL;
	ssize_t ret;

	for (;;) {
		spin_lock(&watch_lock);
		if (w->lost) {
			if (len < sizeof(lost)) {
				spin_unlock(&watch_lock);
				return -EINVAL;
			}
			lost.lost = w->lost;
			w->lost = 0;
			spin_unlock(&watch_lock);
			return copy_to_user(buf, &lost, sizeof(lost)) ? -EFAULT : sizeof(lost);
		}
		if (!list_empty(&w->events)) {
			q = list_first_entry(&w->events, struct queued, link);
			if (q->size > len) {
				spin_unlock(&watch_lock);
				return -EINVAL;
			}
			list_del(&q->link);
			w->nevents--;
			w->bytes -= q->size;
			spin_unlock(&watch_lock);
			break;
		}
		spin_unlock(&watch_lock);
		if (!w->fs)
			return 0;
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (wait_event_interruptible(w->wait, ready(w)))
			return -ERESTARTSYS;
	}
	ret = copy_to_user(buf, q->data, q->size) ? -EFAULT : q->size;
	kfree(q);
	return ret;
}

static __poll_t watch_poll(struct file *file, struct poll_table_struct *pt)
{
	struct watcher *w = file->private_data;

	poll_wait(file, &w->wait, pt);
	return ready(w) ? EPOLLIN | EPOLLRDNORM : 0;
}

static void drop_events(struct watcher *w)
{
	struct queued *q, *next;

	list_for_each_entry_safe(q, next, &w->events, link) {
		list_del(&q->link);
		kfree(q);
	}
	w->nevents = 0;
	w->bytes = 0;
}

static int watch_release(struct inode *inode, struct file *file)
{
	struct watcher *w = file->private_data;

	spin_lock(&watch_lock);
	if (w->fs)
		list_del(&w->link);
	drop_events(w);
	spin_unlock(&watch_lock);
	kfree(w);
	return 0;
}

static const struct file_operations watch_fops = {
	.read = watch_read,
	.poll = watch_poll,
	.release = watch_release,
	.llseek = noop_llseek,
};

long tlfs_watch_ioctl(struct file *file)
{
	struct tlfs_fs *fs = TLFS_FS(file_inode(file)->i_sb);
	struct watcher *w = kzalloc(sizeof(*w), GFP_KERNEL);
	int fd;

	if (!w)
		return -ENOMEM;
	w->fs = fs;
	w->uid = current_fsuid();
	INIT_LIST_HEAD(&w->events);
	init_waitqueue_head(&w->wait);
	spin_lock(&watch_lock);
	list_add_tail(&w->link, &fs->watchers);
	spin_unlock(&watch_lock);
	fd = anon_inode_getfd("[tlfs-watch]", &watch_fops, w, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		spin_lock(&watch_lock);
		list_del(&w->link);
		spin_unlock(&watch_lock);
		kfree(w);
	}
	return fd;
}

void tlfs_watch_detach(struct tlfs_fs *fs)
{
	struct watcher *w, *next;

	spin_lock(&watch_lock);
	list_for_each_entry_safe(w, next, &fs->watchers, link) {
		list_del(&w->link);
		w->fs = NULL;
		wake_up_interruptible(&w->wait);
	}
	spin_unlock(&watch_lock);
}

static void deliver(struct tlfs_fs *fs, const struct tlfs_event *ev, kuid_t ours, kuid_t theirs)
{
	struct watcher *w;

	spin_lock(&watch_lock);
	list_for_each_entry(w, &fs->watchers, link) {
		struct queued *q;

		if (!uid_eq(w->uid, ours) && !uid_eq(w->uid, theirs))
			continue;
		if (w->nevents >= WATCH_EVENTS || w->bytes + ev->size > WATCH_BYTES) {
			w->lost++;
			wake_up_interruptible(&w->wait);
			continue;
		}
		q = kmalloc(sizeof(*q) + ev->size, GFP_ATOMIC);
		if (!q) {
			w->lost++;
			continue;
		}
		q->size = ev->size;
		memcpy(q->data, ev, ev->size);
		list_add_tail(&q->link, &w->events);
		w->nevents++;
		w->bytes += ev->size;
		wake_up_interruptible(&w->wait);
	}
	spin_unlock(&watch_lock);
}

static bool has_watchers(struct tlfs_fs *fs)
{
	bool any;

	spin_lock(&watch_lock);
	any = !list_empty(&fs->watchers);
	spin_unlock(&watch_lock);
	return any;
}

static u32 group_agent(struct tlfs_op *op, u64 group, char *out)
{
	size_t room = sizeof(struct tlfs_group) + TLFS_GROUP_FILES * sizeof(struct tlfs_group_file) + TLFS_GROUP_AGENT;
	struct tlfs_key key = { TLFS_GROUP_OBJECTID, TLFS_GROUP_KEY, group };
	struct tlfs_group *g = kmalloc(room, GFP_NOFS);
	u32 len = 0;
	u16 size;

	if (g && group && !tlfs_op_lookup(op, &key, g, room, &size) && size >= sizeof(*g) &&
	    le16_to_cpu(g->nfiles) <= TLFS_GROUP_FILES && le16_to_cpu(g->agent_len) <= TLFS_GROUP_AGENT &&
	    size == sizeof(*g) + le16_to_cpu(g->nfiles) * sizeof(struct tlfs_group_file) + le16_to_cpu(g->agent_len)) {
		len = le16_to_cpu(g->agent_len);
		memcpy(out, (u8 *)(g + 1) + le16_to_cpu(g->nfiles) * sizeof(struct tlfs_group_file), len);
	}
	kfree(g);
	return len;
}

void tlfs_conflict_event(struct tlfs_op *op, struct inode *inode, u16 type, u64 id, const u8 *blob)
{
	const struct tlfs_conflict *h = (const struct tlfs_conflict *)blob;
	u32 ours_len = min(le32_to_cpu(h->ours_len), EVENT_TEXT), theirs_len = min(le32_to_cpu(h->theirs_len), EVENT_TEXT);
	const u8 *ours = blob + sizeof(*h) + le32_to_cpu(h->nrecs) * 8ULL;
	const u8 *theirs = ours + le32_to_cpu(h->ours_len);
	struct tlfs_version_item item = { 0 };
	struct tlfs_key key = { TLFS_I(inode)->lineage, TLFS_VERSION_KEY, le64_to_cpu(h->theirs) };
	char agent[TLFS_GROUP_AGENT], *pathbuf, *path = "";
	struct dentry *dentry;
	struct tlfs_event *ev;
	u32 path_len, agent_len;
	u16 size;

	if (h->kind != TLFS_CONFLICT_CONFLICT || !has_watchers(op->fs))
		return;
	tlfs_op_lookup(op, &key, &item, sizeof(item), &size);
	agent_len = group_agent(op, le64_to_cpu(h->group), agent);
	pathbuf = kmalloc(PATH_MAX, GFP_NOFS);
	dentry = d_find_alias(inode);
	if (pathbuf && dentry) {
		char *p = dentry_path_raw(dentry, pathbuf, PATH_MAX);

		if (!IS_ERR(p))
			path = p;
	}
	path_len = strlen(path);
	ev = kvzalloc(sizeof(*ev) + path_len + agent_len + ours_len + theirs_len, GFP_NOFS);
	if (ev) {
		u8 *p = (u8 *)(ev + 1);

		*ev = (struct tlfs_event){
			.size = sizeof(*ev) + path_len + agent_len + ours_len + theirs_len, .type = type,
			.kind = h->kind, .conflict = id, .ino = inode->i_ino, .base = le64_to_cpu(h->base),
			.theirs = le64_to_cpu(h->theirs), .ours = le64_to_cpu(h->ours), .our_uid = le32_to_cpu(h->uid),
			.our_pid = le32_to_cpu(h->pid), .their_uid = le32_to_cpu(item.uid),
			.their_pid = le32_to_cpu(item.pid), .base_start = le32_to_cpu(h->base_start),
			.base_count = le32_to_cpu(h->base_count), .path_len = path_len, .agent_len = agent_len,
			.ours_len = ours_len, .theirs_len = theirs_len,
		};
		memcpy(ev->our_comm, h->comm, sizeof(ev->our_comm));
		memcpy(ev->their_comm, item.comm, sizeof(ev->their_comm));
		memcpy(p, path, path_len);
		memcpy(p + path_len, agent, agent_len);
		memcpy(p + path_len + agent_len, ours, ours_len);
		memcpy(p + path_len + agent_len + ours_len, theirs, theirs_len);
		deliver(op->fs, ev, make_kuid(&init_user_ns, le32_to_cpu(h->uid)),
			make_kuid(&init_user_ns, le32_to_cpu(item.uid)));
		kvfree(ev);
	}
	dput(dentry);
	kfree(pathbuf);
}
