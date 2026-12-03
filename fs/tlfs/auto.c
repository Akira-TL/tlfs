// SPDX-License-Identifier: GPL-2.0
#include <linux/dcache.h>
#include <linux/slab.h>

#include "tlfs.h"

struct tlfs_names {
	struct rcu_head rcu;
	u16 len;
	char text[];
};

struct advice {
	struct list_head link;
	struct inode *inode;
	u8 reason;
	char path[];
};

#define NAMES_ROOM 2048
#define SHORT_SAMPLE 256
#define SHORT_AGE_SECS 120
#define SMALL_FILE (64 << 10)
#define RANDOM_FILE_MIN (64ULL << 20)
#define RANDOM_WRITE_MAX (64 << 10)
#define RANDOM_WINDOW (60 * HZ)
#define RANDOM_HITS 256
#define TEXT_PROBE 4096
#define NAMES_KEY ((struct tlfs_key){ TLFS_AUTO_OBJECTID, TLFS_AUTO_NAMES_KEY, 0 })

static const char default_names[] = "target\nnode_modules\n__pycache__\nbuild";

static struct tlfs_branch *main_branch(struct tlfs_fs *fs)
{
	return TLFS_BR(d_inode(fs->sb->s_root));
}

static u32 auto_policy(u8 reason)
{
	return TLFS_POLICY_NO_HISTORY | TLFS_POLICY_LOCAL | TLFS_POLICY_AUTO |
	       ((u32)reason << TLFS_POLICY_REASON_SHIFT);
}

static struct tlfs_names *make_names(const char *text, u16 len)
{
	struct tlfs_names *n = kmalloc(sizeof(*n) + len + 1, GFP_KERNEL);

	if (!n)
		return NULL;
	n->len = len;
	memcpy(n->text, text, len);
	n->text[len] = 0;
	return n;
}

static void set_names(struct tlfs_fs *fs, struct tlfs_names *n)
{
	struct tlfs_names *old = rcu_replace_pointer(fs->auto_names, n, true);

	if (old)
		kfree_rcu(old, rcu);
}

static bool listed(struct tlfs_fs *fs, const struct qstr *name)
{
	const struct tlfs_names *n;
	const char *p, *end;
	bool hit = false;

	rcu_read_lock();
	n = rcu_dereference(fs->auto_names);
	for (p = n ? n->text : ""; *p && !hit; p = *end ? end + 1 : end) {
		end = strchrnul(p, '\n');
		hit = end - p == name->len && !memcmp(p, name->name, name->len);
	}
	rcu_read_unlock();
	return hit;
}

static int write_index(struct tlfs_op *op, struct inode *inode, u8 reason, const char *path)
{
	struct tlfs_key key = { TLFS_AUTO_OBJECTID, TLFS_AUTO_KEY, inode->i_ino };
	u16 len = strnlen(path, TLFS_AUTO_PATH_MAX - 1);
	u8 *item = kmalloc(1 + len, GFP_NOFS);
	int err;

	if (!item)
		return -ENOMEM;
	item[0] = reason;
	memcpy(item + 1, path, len);
	err = tlfs_op_put(op, &key, item, 1 + len, true);
	kfree(item);
	return err;
}

int tlfs_op_drop_auto(struct tlfs_op *op, u64 ino)
{
	struct tlfs_key key = { TLFS_AUTO_OBJECTID, TLFS_AUTO_KEY, ino };
	int err = tlfs_op_delete(op, &key);

	return err == -ENOENT ? 0 : err;
}

static bool watching(struct inode *inode, struct tlfs_op *op)
{
	return READ_ONCE(TLFS_FS(inode->i_sb)->auto_policy) &&
	       !(READ_ONCE(TLFS_I(inode)->policy) & (TLFS_POLICY_LOCAL | TLFS_POLICY_PINNED)) &&
	       !(tlfs_effective_policy(inode, op) & (TLFS_POLICY_TIER | TLFS_POLICY_FORCE));
}

int tlfs_op_auto_create(struct tlfs_op *op, struct dentry *dentry, struct inode *inode)
{
	char *buf, *path;
	int err;

	if (!S_ISDIR(inode->i_mode) || !watching(inode, op) || !listed(op->fs, &dentry->d_name))
		return 0;
	buf = kmalloc(TLFS_AUTO_PATH_MAX, GFP_NOFS);
	if (!buf)
		return -ENOMEM;
	path = dentry_path_raw(dentry, buf, TLFS_AUTO_PATH_MAX);
	TLFS_I(inode)->policy = auto_policy(TLFS_AUTO_NAME_LIST);
	err = write_index(op, inode, TLFS_AUTO_NAME_LIST, IS_ERR(path) ? "" : path);
	kfree(buf);
	return err;
}

static void suggest(struct dentry *dentry, struct inode *inode, u8 reason)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	char *buf = kmalloc(TLFS_AUTO_PATH_MAX, GFP_NOFS), *path;
	struct advice *a = NULL;
	bool queued = false;

	path = buf ? dentry_path_raw(dentry, buf, TLFS_AUTO_PATH_MAX) : ERR_PTR(-ENOMEM);
	if (!IS_ERR(path))
		a = kmalloc(struct_size(a, path, strlen(path) + 1), GFP_NOFS);
	if (a) {
		strcpy(a->path, path);
		a->reason = reason;
		a->inode = igrab(inode);
		spin_lock(&fs->advice_lock);
		queued = a->inode && !fs->advice_closed;
		if (queued) {
			list_add_tail(&a->link, &fs->advice_list);
			queue_work(system_unbound_wq, &fs->advice_work);
		}
		spin_unlock(&fs->advice_lock);
	}
	if (a && !queued) {
		iput(a->inode);
		kfree(a);
	}
	kfree(buf);
}

void tlfs_auto_lookup(struct dentry *dentry, struct inode *inode)
{
	if (S_ISDIR(inode->i_mode) && watching(inode, NULL) && listed(TLFS_FS(inode->i_sb), &dentry->d_name))
		suggest(dentry, inode, TLFS_AUTO_NAME_LIST);
}

void tlfs_auto_created(struct dentry *dentry, struct inode *dir)
{
	struct tlfs_inode *td = TLFS_I(dir);

	if (!watching(dir, NULL) || ++td->auto_seen < SHORT_SAMPLE)
		return;
	if (td->auto_hits * 2 >= td->auto_seen)
		suggest(dentry->d_parent, dir, TLFS_AUTO_SHORT_LIVED);
	td->auto_seen = 0;
	td->auto_hits = 0;
}

void tlfs_auto_removed(struct inode *dir, struct inode *inode)
{
	if (watching(dir, NULL) && i_size_read(inode) <= SMALL_FILE &&
	    ktime_get_real_seconds() - TLFS_I(inode)->btime.tv_sec <= SHORT_AGE_SECS)
		TLFS_I(dir)->auto_hits++;
}

void tlfs_auto_written(struct file *file, loff_t pos, size_t len)
{
	struct inode *inode = file_inode(file);
	struct tlfs_inode *ti = TLFS_I(inode);
	bool scattered = pos != ti->auto_last_end && pos + len <= i_size_read(inode);

	ti->auto_last_end = pos + len;
	if (scattered && len <= RANDOM_WRITE_MAX)
		tlfs_defrag_queue(inode, pos, len);
	if (!scattered || len > RANDOM_WRITE_MAX || i_size_read(inode) < RANDOM_FILE_MIN || !watching(inode, NULL))
		return;
	if (time_after(jiffies, ti->auto_since + RANDOM_WINDOW)) {
		ti->auto_since = jiffies;
		ti->auto_hits = 0;
	}
	if (++ti->auto_hits < RANDOM_HITS)
		return;
	ti->auto_hits = 0;
	suggest(file->f_path.dentry, inode, TLFS_AUTO_RANDOM_WRITES);
}

static bool looks_text(struct inode *inode)
{
	struct folio *folio = read_mapping_folio(inode->i_mapping, 0, NULL);
	size_t n;
	void *p;
	bool text;

	if (IS_ERR(folio))
		return true;
	n = min3((size_t)i_size_read(inode), folio_size(folio), (size_t)TEXT_PROBE);
	p = kmap_local_folio(folio, 0);
	text = !memchr(p, 0, n);
	kunmap_local(p);
	folio_put(folio);
	return text;
}

static void apply(struct advice *a)
{
	struct inode *inode = a->inode;
	struct tlfs_inode *ti = TLFS_I(inode);
	struct tlfs_op op;

	if (a->reason == TLFS_AUTO_RANDOM_WRITES && looks_text(inode))
		return;
	inode_lock(inode);
	if (inode->i_nlink && !(ti->policy & (TLFS_POLICY_LOCAL | TLFS_POLICY_PINNED)) && !tlfs_version_seal(inode) &&
	    !tlfs_op_begin(TLFS_BR(inode), &op)) {
		ti->policy = auto_policy(a->reason);
		tlfs_policy_changed(TLFS_FS(inode->i_sb));
		tlfs_op_end(&op, write_index(&op, inode, a->reason, a->path) ?: tlfs_op_write_inode(&op, inode, false));
	}
	inode_unlock(inode);
}

void tlfs_auto_work(struct work_struct *work)
{
	struct tlfs_fs *fs = container_of(work, struct tlfs_fs, advice_work);
	struct advice *a;

	for (;;) {
		spin_lock(&fs->advice_lock);
		a = list_first_entry_or_null(&fs->advice_list, struct advice, link);
		if (a)
			list_del(&a->link);
		spin_unlock(&fs->advice_lock);
		if (!a)
			return;
		apply(a);
		iput(a->inode);
		kfree(a);
	}
}

void tlfs_auto_init(struct tlfs_fs *fs)
{
	spin_lock_init(&fs->advice_lock);
	INIT_LIST_HEAD(&fs->advice_list);
	INIT_WORK(&fs->advice_work, tlfs_auto_work);
}

int tlfs_auto_load(struct tlfs_fs *fs)
{
	struct tlfs_key key = NAMES_KEY;
	char *item = kmalloc(NAMES_ROOM + 1, GFP_KERNEL);
	struct tlfs_names *n;
	u16 len;
	int err = item ? tlfs_br_lookup(main_branch(fs), &key, item, NAMES_ROOM + 1, &len) : -ENOMEM;

	if (!err && !len)
		err = -EUCLEAN;
	if (err == -ENOENT)
		n = make_names(default_names, sizeof(default_names) - 1);
	else
		n = err ? NULL : make_names(item + 1, len - 1);
	kfree(item);
	if (!n)
		return err && err != -ENOENT ? err : -ENOMEM;
	set_names(fs, n);
	return 0;
}

void tlfs_auto_flush(struct tlfs_fs *fs)
{
	flush_work(&fs->advice_work);
}

void tlfs_auto_close(struct tlfs_fs *fs)
{
	spin_lock(&fs->advice_lock);
	fs->advice_closed = true;
	spin_unlock(&fs->advice_lock);
	flush_work(&fs->advice_work);
}

void tlfs_auto_free(struct tlfs_fs *fs)
{
	kfree(rcu_access_pointer(fs->auto_names));
}

ssize_t tlfs_auto_names_show(struct tlfs_fs *fs, char *buf)
{
	const struct tlfs_names *n;
	ssize_t len;

	rcu_read_lock();
	n = rcu_dereference(fs->auto_names);
	len = n && n->len ? sysfs_emit(buf, "%s\n", n->text) : 0;
	rcu_read_unlock();
	return len;
}

static bool valid_names(const char *text, size_t len)
{
	const char *p = text, *end = text + len, *nl;

	for (; p < end; p = nl + 1) {
		nl = memchr(p, '\n', end - p) ?: end;
		if (nl == p || nl - p > TLFS_NAME_LEN || memchr(p, '/', nl - p) || memchr(p, 0, nl - p) ||
		    (nl - p == 1 && *p == '.') || (nl - p == 2 && !memcmp(p, "..", 2)))
			return false;
	}
	return true;
}

ssize_t tlfs_auto_names_store(struct tlfs_fs *fs, const char *buf, size_t len)
{
	struct tlfs_key key = NAMES_KEY;
	size_t given = len;
	struct tlfs_names *n;
	struct tlfs_op op;
	u8 *item;
	int err;

	if (len && buf[len - 1] == '\n')
		len--;
	if (len >= NAMES_ROOM || !valid_names(buf, len))
		return -EINVAL;
	if (sb_rdonly(fs->sb))
		return -EROFS;
	n = make_names(buf, len);
	item = kmalloc(len + 1, GFP_KERNEL);
	err = n && item ? tlfs_op_begin(main_branch(fs), &op) : -ENOMEM;
	if (!err) {
		item[0] = 0;
		memcpy(item + 1, buf, len);
		err = tlfs_op_end(&op, tlfs_op_put(&op, &key, item, len + 1, true));
	}
	kfree(item);
	if (err) {
		kfree(n);
		return err;
	}
	set_names(fs, n);
	return given;
}

long tlfs_auto_ioctl(struct file *file, struct tlfs_auto_arg __user *uarg)
{
	struct tlfs_key after = { TLFS_AUTO_OBJECTID, TLFS_AUTO_KEY, 0 }, key;
	struct tlfs_auto_arg *arg = kzalloc(sizeof(*arg), GFP_KERNEL);
	u8 *item = kmalloc(TLFS_AUTO_PATH_MAX + 1, GFP_KERNEL);
	u16 size;
	int err = arg && item ? 0 : -ENOMEM;

	if (!err && get_user(after.offset, &uarg->ino))
		err = -EFAULT;
	if (!err)
		err = tlfs_br_next(TLFS_BR(file_inode(file)), &after, &key, item, TLFS_AUTO_PATH_MAX + 1, &size);
	if (!err && (key.objectid != TLFS_AUTO_OBJECTID || key.type != TLFS_AUTO_KEY))
		err = -ENOENT;
	if (!err && !size)
		err = -EUCLEAN;
	if (!err) {
		arg->ino = key.offset;
		arg->reason = item[0];
		arg->len = size - 1;
		memcpy(arg->path, item + 1, size - 1);
		if (copy_to_user(uarg, arg, sizeof(*arg)))
			err = -EFAULT;
	}
	kfree(item);
	kfree(arg);
	return err;
}
