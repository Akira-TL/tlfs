// SPDX-License-Identifier: GPL-2.0
#include <linux/random.h>
#include <linux/slab.h>
#include <linux/sort.h>

#include <linux/quotaops.h>

#include "tlfs.h"
#include <linux/fileattr.h>

static void apply_flags(struct inode *inode);

static struct kmem_cache *tlfs_inode_cache;

struct inode *tlfs_alloc_inode(struct super_block *sb)
{
	struct tlfs_inode *ti = alloc_inode_sb(sb, tlfs_inode_cache, GFP_KERNEL);

	if (!ti)
		return NULL;
	xa_init(&ti->pending);
	atomic_long_set(&ti->npending, 0);
	ti->br = NULL;
	ti->state = 0;
	ti->seen = NULL;
	ti->goal = 0;
	ti->logged.gen = 0;
	ti->versions = 0;
	ti->history = 0;
	ti->lineage = 0;
	ti->retired = false;
	ti->worktree = false;
	ti->system = false;
	ti->projid = 0;
	memset(ti->i_dquot, 0, sizeof(ti->i_dquot));
	ti->reserved_quota = 0;
	ti->changes = 0;
	ti->policy = 0;
	ti->policy_cache = 0;
	INIT_LIST_HEAD(&ti->defrag_link);
	xa_init(&ti->defrag_spans);
	ti->defrag_done = jiffies;
	ti->defrag_backoff = 0;
	ti->defrag_end = 0;
	ti->defrag_last = 0;
	ti->files = 0;
	ti->behave = NULL;
	RCU_INIT_POINTER(ti->acl, NULL);
	ti->crypt_info = NULL;
	ti->encrypted = false;
	ti->inlined = false;
	ti->verity = false;
	ti->verity_building = false;
	atomic64_set(&ti->map_seq, 0);
	mt_init(&ti->map.tree);
	INIT_LIST_HEAD(&ti->map.op_link);
	atomic_set(&ti->map.pins, 0);
	ti->map.loaded = false;
	spin_lock_init(&ti->snap_lock);
	ti->snap[0] = ti->snap[1] = NULL;
	return &ti->vfs;
}

void tlfs_destroy_inode(struct inode *inode)
{
	tlfs_snap_drop(inode);
	if (TLFS_BR(inode))
		atomic_dec(&TLFS_BR(inode)->inodes);
}

void tlfs_free_inode(struct inode *inode)
{
	kfree(TLFS_I(inode)->seen);
	fscrypt_free_inode(inode);
	if (S_ISLNK(inode->i_mode))
		kfree(inode->i_link);
	tlfs_free_acl(inode);
	kmem_cache_free(tlfs_inode_cache, TLFS_I(inode));
}

static void tlfs_inode_once(void *p)
{
	struct tlfs_inode *ti = p;

	inode_init_once(&ti->vfs);
	init_rwsem(&ti->xattr_sem);
	init_rwsem(&ti->zero_sem);
	mutex_init(&ti->map.lock);
	mutex_init(&ti->seal_mutex);
	mutex_init(&ti->obj_lock);
	INIT_LIST_HEAD(&ti->seal_link);
}

int tlfs_inode_cache_init(void)
{
	tlfs_inode_cache = kmem_cache_create("tlfs_inode", sizeof(struct tlfs_inode), 0,
					     SLAB_RECLAIM_ACCOUNT | SLAB_ACCOUNT, tlfs_inode_once);
	return tlfs_inode_cache ? 0 : -ENOMEM;
}

void tlfs_inode_cache_exit(void)
{
	rcu_barrier();
	kmem_cache_destroy(tlfs_inode_cache);
}

static const struct inode_operations tlfs_file_inode_operations = {
	.permission = tlfs_permission,
	.setattr = tlfs_setattr,
	.getattr = tlfs_getattr,
	.listxattr = tlfs_listxattr,
	.fiemap = tlfs_fiemap,
	.fileattr_get = tlfs_fileattr_get,
	.fileattr_set = tlfs_fileattr_set,
};

static const struct inode_operations tlfs_symlink_inode_operations = {
	.get_link = simple_get_link,
	.setattr = tlfs_setattr,
	.getattr = tlfs_getattr,
	.listxattr = tlfs_listxattr,
};

static const struct inode_operations tlfs_special_inode_operations = {
	.permission = tlfs_permission,
	.setattr = tlfs_setattr,
	.getattr = tlfs_getattr,
	.listxattr = tlfs_listxattr,
};

static void set_ops(struct inode *inode)
{
	switch (inode->i_mode & S_IFMT) {
	case S_IFDIR:
		inode->i_op = &tlfs_dir_inode_operations;
		inode->i_fop = &tlfs_dir_operations;
		break;
	case S_IFREG:
		inode->i_op = &tlfs_file_inode_operations;
		inode->i_fop = &tlfs_file_operations;
		inode->i_mapping->a_ops = &tlfs_aops;
		if (TLFS_FS(inode->i_sb)->data_csum)
			mapping_set_stable_writes(inode->i_mapping);
		break;
	case S_IFLNK:
		inode->i_op = IS_ENCRYPTED(inode) ? &tlfs_crypt_symlink_inode_operations :
						    &tlfs_symlink_inode_operations;
		break;
	default:
		inode->i_op = &tlfs_special_inode_operations;
		init_special_inode(inode, inode->i_mode, inode->i_rdev);
		break;
	}
}

static struct timespec64 ts_from_disk(const struct tlfs_timespec *t)
{
	return (struct timespec64){ .tv_sec = le64_to_cpu(t->sec), .tv_nsec = le32_to_cpu(t->nsec) };
}

static void ts_to_disk(struct tlfs_timespec *t, struct timespec64 ts)
{
	t->sec = cpu_to_le64(ts.tv_sec);
	t->nsec = cpu_to_le32(ts.tv_nsec);
	t->reserved = 0;
}

static void fill_inode(struct inode *inode, const struct tlfs_inode_item *it)
{
	struct tlfs_inode *ti = TLFS_I(inode);

	inode->i_mode = le32_to_cpu(it->mode);
	i_uid_write(inode, le32_to_cpu(it->uid));
	i_gid_write(inode, le32_to_cpu(it->gid));
	set_nlink(inode, le32_to_cpu(it->nlink));
	inode->i_rdev = new_decode_dev(le32_to_cpu(it->rdev));
	inode->i_size = le64_to_cpu(it->size);
	ti->files = le32_to_cpu(it->files);
	inode->i_blocks = le64_to_cpu(it->blocks) << (TLFS_BLOCK_SHIFT - 9);
	inode->i_generation = (u32)le64_to_cpu(it->generation);
	inode_set_atime_to_ts(inode, ts_from_disk(&it->atime));
	inode_set_mtime_to_ts(inode, ts_from_disk(&it->mtime));
	inode_set_ctime_to_ts(inode, ts_from_disk(&it->ctime));
	ti->btime = ts_from_disk(&it->btime);
	ti->disk_size = inode->i_size;
	ti->flags = (u32)le64_to_cpu(it->flags) & TLFS_FL_MASK;
	ti->parent = le64_to_cpu(it->parent);
	ti->dir_seq = le64_to_cpu(it->dir_seq);
	ti->versions = le64_to_cpu(it->versions);
	ti->history = le64_to_cpu(it->history);
	ti->lineage = le64_to_cpu(it->lineage);
	ti->retired = le64_to_cpu(it->state) & TLFS_INODE_RETIRED;
	ti->worktree = le64_to_cpu(it->state) & TLFS_INODE_WORKTREE;
	ti->system = le64_to_cpu(it->state) & TLFS_INODE_SYSTEM;
	ti->encrypted = le64_to_cpu(it->state) & TLFS_INODE_ENCRYPTED;
	ti->verity = le64_to_cpu(it->state) & TLFS_INODE_VERITY;
	ti->inlined = le64_to_cpu(it->state) & TLFS_INODE_INLINE;
	if (le64_to_cpu(it->state) & TLFS_INODE_UNSEALED)
		set_bit(TLFS_UNSEALED, &ti->state);
	ti->policy = le64_to_cpu(it->policy);
	if (ti->flags & FS_NOCOW_FL) {
		ti->flags &= ~FS_NOCOW_FL;
		ti->policy = ti->policy & TLFS_POLICY_LOCAL ? ti->policy | TLFS_POLICY_IN_PLACE_BIT :
			     TLFS_POLICY_NO_HISTORY | TLFS_POLICY_IN_PLACE_BIT | TLFS_POLICY_LOCAL | TLFS_POLICY_PINNED;
	}
	ti->projid = le32_to_cpu(it->projid);
	ti->changes = le64_to_cpu(it->changes);
}

void tlfs_fill_item(struct tlfs_inode_item *item, struct inode *inode)
{
	struct tlfs_inode *ti = TLFS_I(inode);

	memset(item, 0, sizeof(*item));
	if (!S_ISREG(inode->i_mode))
		ti->disk_size = i_size_read(inode);
	item->size = cpu_to_le64(ti->disk_size);
	item->blocks = cpu_to_le64(inode->i_blocks >> (TLFS_BLOCK_SHIFT - 9));
	item->generation = cpu_to_le64(inode->i_generation);
	item->flags = cpu_to_le64(ti->flags);
	item->parent = cpu_to_le64(ti->parent);
	item->dir_seq = cpu_to_le64(ti->dir_seq);
	item->files = cpu_to_le32(ti->files);
	item->versions = cpu_to_le64(ti->versions);
	item->history = cpu_to_le64(ti->history);
	item->lineage = cpu_to_le64(ti->lineage);
	item->state = cpu_to_le64((ti->retired ? TLFS_INODE_RETIRED : 0) | (ti->worktree ? TLFS_INODE_WORKTREE : 0) |
				   (ti->system ? TLFS_INODE_SYSTEM : 0) | (ti->encrypted ? TLFS_INODE_ENCRYPTED : 0) |
				   (ti->verity ? TLFS_INODE_VERITY : 0) | (ti->inlined ? TLFS_INODE_INLINE : 0) |
				   (test_bit(TLFS_UNSEALED, &ti->state) ? TLFS_INODE_UNSEALED : 0) |
				   (rcu_access_pointer(ti->acl) ? TLFS_INODE_ACL : 0));
	item->projid = cpu_to_le32(ti->projid);
	item->changes = cpu_to_le64(ti->changes);
	item->policy = cpu_to_le64(ti->policy);
	item->transid = cpu_to_le64(TLFS_FS(inode->i_sb)->generation);
	item->mode = cpu_to_le32(inode->i_mode);
	item->uid = cpu_to_le32(i_uid_read(inode));
	item->gid = cpu_to_le32(i_gid_read(inode));
	item->nlink = cpu_to_le32(inode->i_nlink);
	item->rdev = cpu_to_le32(new_encode_dev(inode->i_rdev));
	ts_to_disk(&item->atime, inode_get_atime(inode));
	ts_to_disk(&item->mtime, inode_get_mtime(inode));
	ts_to_disk(&item->ctime, inode_get_ctime(inode));
	ts_to_disk(&item->btime, ti->btime);
}

int tlfs_op_write_inode(struct tlfs_op *op, struct inode *inode, bool create)
{
	struct tlfs_key key = { inode->i_ino, TLFS_INODE_KEY, 0 };
	struct tlfs_inode_item item;
	int err;

	if (!create)
		return tlfs_delay_inode(op->br, inode);
	tlfs_fill_item(&item, inode);
	err = tlfs_op_put(op, &key, &item, sizeof(item), false);
	if (!err)
		tlfs_bare_mark(op, inode);
	if (!err && rcu_access_pointer(TLFS_I(inode)->acl))
		err = tlfs_op_put_acl(op, inode);
	return err;
}

int tlfs_read_link(struct inode *inode, char **out)
{
	loff_t len = inode->i_size, done = 0;
	char *target;
	u64 chunk;

	if (len <= 0 || len >= PATH_MAX)
		return -EUCLEAN;
	target = kmalloc(len + 1, GFP_KERNEL);
	if (!target)
		return -ENOMEM;
	for (chunk = 0; done < len; chunk++) {
		struct tlfs_key key = { inode->i_ino, TLFS_INLINE_KEY, chunk };
		u16 want = min_t(loff_t, len - done, TLFS_INLINE_CHUNK), size;
		int err = tlfs_br_lookup(TLFS_BR(inode), &key, target + done, want, &size);

		if (!err && size != want)
			err = -EUCLEAN;
		if (err) {
			kfree(target);
			return err == -ENOENT || err == -EOVERFLOW ? -EUCLEAN : err;
		}
		done += size;
	}
	target[len] = 0;
	*out = target;
	return 0;
}

static int read_symlink(struct inode *inode)
{
	return TLFS_I(inode)->encrypted ? 0 : tlfs_read_link(inode, &inode->i_link);
}

int tlfs_op_write_symlink(struct tlfs_op *op, struct inode *inode, const char *target, unsigned int len)
{
	unsigned int done;
	u64 chunk = 0;
	int err;

	for (done = 0; done < len; done += TLFS_INLINE_CHUNK, chunk++) {
		struct tlfs_key key = { inode->i_ino, TLFS_INLINE_KEY, chunk };

		err = tlfs_op_put(op, &key, target + done, min_t(unsigned int, len - done, TLFS_INLINE_CHUNK),
				  false);
		if (err)
			return err;
	}
	return 0;
}

struct inode_id {
	struct tlfs_branch *br;
	u64 ino;
};

static int same_inode(struct inode *inode, void *data)
{
	const struct inode_id *id = data;

	return inode->i_ino == id->ino && TLFS_BR(inode) == id->br;
}

static int init_inode(struct inode *inode, void *data)
{
	const struct inode_id *id = data;

	inode->i_ino = id->ino;
	TLFS_I(inode)->br = id->br;
	atomic_inc(&id->br->inodes);
	return 0;
}

static unsigned long inode_hash(struct tlfs_branch *br, u64 ino)
{
	return (unsigned long)(ino ^ (br->id << 40));
}

struct inode *tlfs_ilookup(struct tlfs_branch *br, u64 ino)
{
	struct inode_id id = { br, ino };

	return ilookup5(br->fs->sb, inode_hash(br, ino), same_inode, &id);
}

struct inode *tlfs_ilookup_rcu(struct tlfs_branch *br, u64 ino)
{
	struct inode_id id = { br, ino };

	return find_inode_rcu(br->fs->sb, inode_hash(br, ino), same_inode, &id);
}

struct inode *tlfs_ilookup_nowait(struct tlfs_branch *br, u64 ino)
{
	struct inode *inode;

	rcu_read_lock();
	inode = tlfs_ilookup_rcu(br, ino);
	if (inode)
		inode = igrab(inode);
	rcu_read_unlock();
	return inode;
}

bool tlfs_in_memory(struct tlfs_branch *br, u64 ino)
{
	struct inode_id id = { br, ino };
	bool found;

	rcu_read_lock();
	found = find_inode_rcu(br->fs->sb, inode_hash(br, ino), same_inode, &id);
	rcu_read_unlock();
	return found;
}

struct inode *tlfs_iget(struct super_block *sb, u64 ino)
{
	return tlfs_iget_br(&TLFS_FS(sb)->main, ino);
}

int tlfs_lock_order(const void *a, const void *b)
{
	const struct inode *p = *(struct inode *const *)a, *q = *(struct inode *const *)b;
	bool pd = S_ISDIR(p->i_mode), qd = S_ISDIR(q->i_mode);

	if (pd != qd)
		return pd ? -1 : 1;
	if (pd)
		return p->i_ino < q->i_ino ? -1 : p->i_ino > q->i_ino;
	return p < q ? -1 : p > q;
}

static struct lock_class_key lock_set_key;

void tlfs_lock_set_begin(struct tlfs_lock_set *s, struct inode **v, u32 n)
{
	u32 i, k = 0;

	sort(v, n, sizeof(*v), tlfs_lock_order, NULL);
	for (i = 0; i < n; i++)
		if (!k || v[i] != v[k - 1])
			v[k++] = v[i];
	s->v = v;
	s->n = k;
	s->mapped = 0;
	lockdep_init_map(&s->dep_map, "tlfs_lock_set", &lock_set_key, 0);
	lock_map_acquire(&s->dep_map);
	for (i = 0; i < k; i++)
		down_write_nest_lock(&v[i]->i_rwsem, s);
}

void tlfs_lock_set_mappings(struct tlfs_lock_set *s)
{
	for (; s->mapped < s->n; s->mapped++)
		if (S_ISREG(s->v[s->mapped]->i_mode))
			down_write_nest_lock(&s->v[s->mapped]->i_mapping->invalidate_lock, s);
}

void tlfs_lock_set_end(struct tlfs_lock_set *s)
{
	u32 i;

	for (i = s->mapped; i--;)
		if (S_ISREG(s->v[i]->i_mode))
			up_write(&s->v[i]->i_mapping->invalidate_lock);
	for (i = s->n; i--;)
		up_write(&s->v[i]->i_rwsem);
	lock_map_release(&s->dep_map);
}

struct inode *tlfs_iget_br(struct tlfs_branch *br, u64 ino)
{
	struct super_block *sb = br->fs->sb;
	struct inode_id id = { br, ino };
	struct tlfs_inode_item item;
	struct tlfs_key key = { ino, TLFS_INODE_KEY, 0 };
	struct inode *inode;
	u16 size;
	int err;

	inode = iget5_locked(sb, inode_hash(br, ino), same_inode, init_inode, &id);
	if (!inode)
		return ERR_PTR(-ENOMEM);
	if (!(inode_state_read_once(inode) & I_NEW))
		return inode;
	err = tlfs_br_lookup_near(br, &key, &item, sizeof(item), &size);
	if (!err && (size != sizeof(item) || le64_to_cpu(item.size) > sb->s_maxbytes))
		err = -EUCLEAN;
	if (!err) {
		fill_inode(inode, &item);
		if (S_ISLNK(inode->i_mode))
			err = read_symlink(inode);
		else if (!br->fs->acl_marked || (le64_to_cpu(item.state) & TLFS_INODE_ACL))
			err = tlfs_load_acl(inode);
	}
	if (err) {
		if (err == -EUCLEAN || err == -EOVERFLOW)
			tlfs_err(sb, "inode %llu: damaged metadata", ino);
		iget_failed(inode);
		return ERR_PTR(err == -EOVERFLOW ? -EUCLEAN : err);
	}
	apply_flags(inode);
	set_ops(inode);
	unlock_new_inode(inode);
	return inode;
}

struct inode *tlfs_clone_inode(struct tlfs_branch *br, u64 ino, const struct tlfs_inode_item *it, u64 parent)
{
	struct inode *inode = new_inode(br->fs->sb);
	struct tlfs_inode *ti;

	if (!inode)
		return ERR_PTR(-ENOMEM);
	ti = TLFS_I(inode);
	ti->br = br;
	atomic_inc(&br->inodes);
	inode->i_ino = ino;
	fill_inode(inode, it);
	set_nlink(inode, 0);
	inode->i_blocks = 0;
	ti->parent = parent;
	ti->versions = 0;
	ti->history = 0;
	ti->lineage = 0;
	ti->changes = 0;
	ti->retired = false;
	ti->worktree = false;
	ti->inlined = false;
	if (S_ISDIR(inode->i_mode)) {
		inode->i_size = 0;
		ti->dir_seq = 2;
	} else if (S_ISREG(inode->i_mode)) {
		inode->i_size = 0;
	}
	ti->disk_size = inode->i_size;
	apply_flags(inode);
	set_ops(inode);
	if (insert_inode_locked4(inode, inode_hash(br, ino), same_inode, &(struct inode_id){ br, ino })) {
		make_bad_inode(inode);
		iput(inode);
		return ERR_PTR(-EEXIST);
	}
	return inode;
}

struct inode *tlfs_new_inode(struct mnt_idmap *idmap, struct inode *dir, umode_t mode, dev_t rdev)
{
	struct tlfs_fs *fs = TLFS_FS(dir->i_sb);
	struct tlfs_inode *ti;
	struct inode *inode;
	int err;

	inode = new_inode(dir->i_sb);
	if (!inode)
		return ERR_PTR(-ENOMEM);
	ti = TLFS_I(inode);
	ti->br = TLFS_BR(dir);
	atomic_inc(&ti->br->inodes);
	mutex_lock(&fs->alloc_lock);
	inode->i_ino = tlfs_take_id(fs, &fs->next_ino);
	mutex_unlock(&fs->alloc_lock);
	inode_init_owner(idmap, inode, dir, mode);
	inode_has_no_xattr(inode);
	inode->i_rdev = rdev;
	inode->i_generation = get_random_u32();
	ti->btime = simple_inode_init_ts(inode);
	ti->parent = dir->i_ino;
	ti->dir_seq = S_ISDIR(mode) ? 2 : 0;
	if (S_ISDIR(mode)) {
		set_bit(TLFS_NO_GRAVES, &ti->state);
		ti->seen = kzalloc(sizeof(*ti->seen), GFP_NOFS);
	}
	ti->disk_size = 0;
	ti->flags = 0;
	set_nlink(inode, S_ISDIR(mode) ? 2 : 1);
	err = fscrypt_prepare_new_inode(dir, inode, &ti->encrypted);
	if (err) {
		make_bad_inode(inode);
		iput(inode);
		return ERR_PTR(err);
	}
	apply_flags(inode);
	set_ops(inode);
	if (TLFS_I(dir)->flags & FS_PROJINHERIT_FL) {
		ti->projid = TLFS_I(dir)->projid;
		ti->flags |= TLFS_I(dir)->flags & FS_PROJINHERIT_FL;
	}
	err = tlfs_inherit_acl(dir, inode);
	if (err) {
		make_bad_inode(inode);
		iput(inode);
		return ERR_PTR(err);
	}
	err = insert_inode_locked4(inode, inode_hash(ti->br, inode->i_ino), same_inode,
				   &(struct inode_id){ ti->br, inode->i_ino });
	if (err) {
		tlfs_err(dir->i_sb, "inode %llu already in use", (u64)inode->i_ino);
		make_bad_inode(inode);
		iput(inode);
		return ERR_PTR(-EUCLEAN);
	}
	err = dquot_initialize(inode);
	if (!err)
		err = dquot_alloc_inode(inode);
	if (err) {
		dquot_drop(inode);
		inode->i_flags |= S_NOQUOTA;
		tlfs_discard_inode(inode);
		return ERR_PTR(err);
	}
	return inode;
}

void tlfs_discard_inode(struct inode *inode)
{
	clear_nlink(inode);
	discard_new_inode(inode);
}

static struct tlfs_key orphan_key(u64 ino)
{
	return (struct tlfs_key){ TLFS_ORPHAN_OBJECTID, TLFS_ORPHAN_KEY, ino };
}

bool tlfs_orphaned(struct tlfs_branch *br, struct tlfs_op *op, u64 ino)
{
	struct tlfs_key key = orphan_key(ino);
	__le64 value;
	u16 size;

	if (xa_load(&br->orphans, ino))
		return true;
	return (op ? tlfs_op_lookup(op, &key, &value, sizeof(value), &size) :
		     tlfs_br_lookup(br, &key, &value, sizeof(value), &size)) != -ENOENT;
}

int tlfs_op_add_orphan(struct tlfs_op *op, struct inode *inode)
{
	struct tlfs_key key = orphan_key(inode->i_ino);
	__le64 ino = cpu_to_le64(inode->i_ino);

	if (!xa_is_err(xa_store(&op->br->orphans, inode->i_ino, xa_mk_value(TLFS_ORPHAN_OPEN), GFP_NOFS))) {
		op->fs->changed = true;
		return 0;
	}
	return tlfs_op_put(op, &key, &ino, sizeof(ino), true);
}

int tlfs_op_put_orphan(struct tlfs_op *op, u64 ino)
{
	struct tlfs_key key = orphan_key(ino);
	__le64 value = cpu_to_le64(ino);

	return tlfs_op_put(op, &key, &value, sizeof(value), true);
}

int tlfs_op_drop_orphan(struct tlfs_op *op, u64 ino)
{
	struct tlfs_key key = orphan_key(ino);
	__le64 value;
	u16 size;
	int err;

	if (xa_erase(&op->br->orphans, ino))
		return 0;
	err = tlfs_op_lookup(op, &key, &value, sizeof(value), &size);
	if (err == -ENOENT)
		return 0;
	return err ? err : tlfs_op_delete(op, &key);
}

#define DELETE_BATCH 64
#define RUN_GAP 64

struct inode_items {
	struct xarray *only;
	u64 blocks;
	unsigned int n;
	bool inode;
	struct tlfs_batch_item batch[DELETE_BATCH];
};

static bool evicted_in(struct xarray *orphans, u64 ino)
{
	void *v = xa_load(orphans, ino);

	return v && xa_to_value(v) == TLFS_ORPHAN_EVICTED;
}

static int collect_item(void *arg, const struct tlfs_key *key, const void *data, u16 size)
{
	struct inode_items *it = arg;

	if (it->only && !evicted_in(it->only, key->objectid))
		return 0;
	if (key->type == TLFS_EXTENT_KEY && !tlfs_extent_problem(key, data, size))
		it->blocks += le64_to_cpu(((const struct tlfs_zextent *)data)->ext.blocks);
	it->inode |= key->type == TLFS_INODE_KEY;
	it->batch[it->n++] = (struct tlfs_batch_item){ .key = *key, .remove = true };
	return it->n == DELETE_BATCH;
}

static int delete_range(struct tlfs_op *op, u64 first, u64 end, struct inode_items *it)
{
	struct tlfs_key after = { first, 0, 0 }, last = { end, 0, 0 };
	int err = 0;

	while (!err) {
		it->n = 0;
		err = tlfs_tree_range_at(&tlfs_node_ops, op->fs, &op->br->tree.root, &after, &last, collect_item, it);
		if (err == -ENOENT)
			err = 0;
		if (!err && it->n)
			err = tlfs_op_batch(op, it->batch, it->n);
		if (it->n < DELETE_BATCH)
			break;
		after = it->batch[it->n - 1].key;
	}
	return err;
}

int tlfs_op_delete_inode(struct tlfs_op *op, u64 ino, u64 lineage, bool history)
{
	struct inode_items *it = kzalloc(sizeof(*it), GFP_NOFS);
	int err;

	if (!it)
		return -ENOMEM;
	err = lineage ? tlfs_op_drop_lineage(op, lineage) : 0;
	tlfs_delayed_forget(op->br, ino);
	tlfs_dir_forget(op->br, ino);
	err = err ?: delete_range(op, ino, ino + 1, it);
	if (!err && it->inode)
		tlfs_br_add(op->br, &op->br->inode_count, -1);
	if (!err && history)
		tlfs_br_add(op->br, &op->br->history_blocks, -it->blocks);
	kfree(it);
	return err ? err : tlfs_op_drop_orphan(op, ino);
}

bool tlfs_evicted(struct tlfs_branch *br, u64 ino)
{
	return evicted_in(&br->orphans, ino);
}

static int delete_run(struct tlfs_op *op, u64 first, u64 end, struct inode_items *it)
{
	int err = first < end ? delete_range(op, first, end, it) : 0;

	for (; !err && first < end; first++)
		if (evicted_in(&op->br->orphans, first))
			xa_erase(&op->br->orphans, first);
	return err;
}

int tlfs_op_delete_evicted(struct tlfs_op *op)
{
	struct inode_items *it = kzalloc(sizeof(*it), GFP_NOFS);
	u64 first = 0, end = 0;
	unsigned long ino;
	int err = 0;
	void *v;

	if (!it)
		return -ENOMEM;
	it->only = &op->br->orphans;
	xa_for_each(&op->br->orphans, ino, v) {
		if (xa_to_value(v) != TLFS_ORPHAN_EVICTED)
			continue;
		if (ino > end + RUN_GAP || first == end) {
			err = delete_run(op, first, end, it);
			if (err)
				break;
			first = ino;
		}
		end = ino + 1;
	}
	err = err ?: delete_run(op, first, end, it);
	if (!err)
		tlfs_br_add(op->br, &op->br->history_blocks, -it->blocks);
	kfree(it);
	return err;
}

#define RELEASE_LEAF 8
#define RELEASE_LEAVES 4

static void owe_release(struct tlfs_op *op, u64 ino, unsigned long leaves)
{
	struct xarray *xa = &op->fs->owed_groups;
	void *old = xa_load(xa, ino / RELEASE_LEAF);

	for (;;) {
		unsigned long had = old ? xa_to_value(old) : 0;
		void *cur;

		if (had >= leaves)
			return;
		cur = xa_cmpxchg(xa, ino / RELEASE_LEAF, old, xa_mk_value(leaves), GFP_NOFS);
		if (cur == old || xa_is_err(cur)) {
			tlfs_debt(op->fs, (leaves - had) * tlfs_leaf_blocks(op->fs));
			return;
		}
		old = cur;
	}
}

int tlfs_op_release_later(struct tlfs_op *op, u64 ino, u64 lineage)
{
	int err = tlfs_op_drop_orphan(op, ino);

	if (!err)
		err = xa_err(xa_store(&op->br->orphans, ino, xa_mk_value(TLFS_ORPHAN_EVICTED), GFP_NOFS));
	if (!err && lineage)
		err = xa_err(xa_store(&op->br->released, lineage, xa_mk_value(1), GFP_NOFS));
	if (err)
		return err;
	tlfs_delayed_forget(op->br, ino);
	tlfs_br_add(op->br, &op->br->inode_count, -1);
	op->changed = true;
	owe_release(op, ino, RELEASE_LEAVES);
	return 0;
}

static bool can_defer(struct tlfs_branch *br, struct inode *inode)
{
	void *v = xa_load(&br->orphans, inode->i_ino);

	return v && xa_to_value(v) != TLFS_ORPHAN_EVICTED && !inode->i_blocks && !TLFS_I(inode)->lineage &&
	       !(TLFS_I(inode)->policy & TLFS_POLICY_AUTO);
}

static int defer_delete(struct tlfs_op *op, struct inode *inode)
{
	int err = xa_err(xa_store(&op->br->orphans, inode->i_ino, xa_mk_value(TLFS_ORPHAN_EVICTED), GFP_NOFS));

	if (err)
		return err;
	tlfs_delayed_forget(op->br, inode->i_ino);
	tlfs_dir_forget(op->br, inode->i_ino);
	tlfs_br_add(op->br, &op->br->inode_count, -1);
	owe_release(op, inode->i_ino, 1);
	return 0;
}

static int delete_items(struct inode *inode)
{
	struct tlfs_op op;
	int err = S_ISDIR(inode->i_mode) ? tlfs_release_graves(inode) : 0;

	if (!err)
		err = tlfs_op_begin_shared(TLFS_BR(inode), &op, TLFS_RSV_FORCE | 8, inode, NULL);

	if (err)
		return err;
	if (can_defer(op.br, inode))
		return tlfs_op_end(&op, defer_delete(&op, inode));
	err = TLFS_I(inode)->policy & TLFS_POLICY_AUTO ? tlfs_op_drop_auto(&op, inode->i_ino) : 0;
	return tlfs_op_end(&op, err ?: tlfs_op_delete_inode(&op, inode->i_ino, TLFS_I(inode)->lineage, false));
}

void tlfs_evict_inode(struct inode *inode)
{
	tlfs_defrag_release(inode);
	tlfs_behave_release(inode);
	truncate_inode_pages_final(&inode->i_data);
	tlfs_unpend(inode, 0, U64_MAX);
	xa_destroy(&TLFS_I(inode)->pending);
	if (!inode->i_nlink && !is_bad_inode(inode)) {
		int err = TLFS_I(inode)->retired ? tlfs_retire(inode) : delete_items(inode);
		qsize_t bytes = inode_get_bytes(inode);

		dquot_initialize(inode);
		dquot_free_inode(inode);
		dquot_free_space_nodirty(inode, bytes);

		if (err && err != -EROFS)
			tlfs_err(inode->i_sb, "inode %llu: cannot delete (%d)", (u64)inode->i_ino, err);
	}
	xa_erase(&TLFS_BR(inode)->bare, inode->i_ino);
	if (S_ISDIR(inode->i_mode))
		xa_erase(&TLFS_FS(inode->i_sb)->goals, inode->i_ino);
	tlfs_extmap_forget(inode);
	clear_inode(inode);
	dquot_drop(inode);
	fscrypt_put_encryption_info(inode);
}

static void copy_attr(struct mnt_idmap *idmap, struct inode *inode, struct iattr *attr)
{
	bool owner = i_uid_needs_update(idmap, attr, inode);

	setattr_copy(idmap, inode, attr);
	if (owner)
		tlfs_policy_changed(TLFS_FS(inode->i_sb));
}

int tlfs_setattr(struct mnt_idmap *idmap, struct dentry *dentry, struct iattr *attr)
{
	struct inode *inode = d_inode(dentry);
	struct tlfs_op op;
	int err = READ_ONCE(TLFS_BR(inode)->readonly) ? -EROFS : setattr_prepare(idmap, dentry, attr);

	if (!err)
		err = fscrypt_prepare_setattr(dentry, attr);
	if (!err && IS_VERITY(inode) && (attr->ia_valid & ATTR_SIZE))
		err = -EPERM;
	if (err)
		return err;
	if (tlfs_acl_system(inode))
		return -EPERM;
	if (attr->ia_valid & ATTR_SIZE) {
		clear_bit(TLFS_NO_PACK, &TLFS_I(inode)->state);
		tlfs_seal_settle(inode);
		inode_dio_wait(inode);
		filemap_invalidate_lock(inode->i_mapping);
		err = tlfs_truncate(inode, attr->ia_size);
		filemap_invalidate_unlock(inode->i_mapping);
		if (err)
			return err;
		tlfs_behave_file(inode, TLFS_ACT_TRUNCATE, attr->ia_size, 0);
	}
	if (is_quota_modification(idmap, inode, attr)) {
		err = dquot_initialize(inode);
		if (err)
			return err;
	}
	if (i_uid_needs_update(idmap, attr, inode) || i_gid_needs_update(idmap, attr, inode)) {
		err = dquot_transfer(idmap, inode, attr);
		if (err)
			return err;
	}
	if (!(attr->ia_valid & ATTR_MODE) || !rcu_access_pointer(TLFS_I(inode)->acl)) {
		copy_attr(idmap, inode, attr);
		return tlfs_update_inode(inode);
	}
	err = tlfs_op_begin(TLFS_BR(inode), &op, TLFS_RSV_ITEMS(2));
	if (err)
		return err;
	copy_attr(idmap, inode, attr);
	err = tlfs_op_write_inode(&op, inode, false);
	if (!err)
		err = tlfs_op_acl_chmod(&op, inode);
	return tlfs_op_end(&op, err);
}

int tlfs_update_inode(struct inode *inode)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	int err = tlfs_tx_begin(fs);

	if (err)
		return err;
	down_read(&TLFS_BR(inode)->tree.lock);
	err = tlfs_delay_inode(TLFS_BR(inode), inode);
	up_read(&TLFS_BR(inode)->tree.lock);
	tlfs_tx_end(fs);
	return err;
}

int tlfs_write_inode(struct inode *inode, struct writeback_control *wbc)
{
	return tlfs_update_inode(inode);
}

int tlfs_getattr(struct mnt_idmap *idmap, const struct path *path, struct kstat *stat, u32 request_mask,
		 unsigned int query_flags)
{
	struct inode *inode = d_inode(path->dentry);
	u32 fl = TLFS_I(inode)->flags;

	generic_fillattr(idmap, request_mask, inode, stat);
	if (TLFS_BR(inode)->dev)
		stat->dev = TLFS_BR(inode)->dev;
	stat->blocks += (u64)atomic_long_read(&TLFS_I(inode)->npending) << (TLFS_BLOCK_SHIFT - 9);
	if (fl & FS_APPEND_FL)
		stat->attributes |= STATX_ATTR_APPEND;
	if (fl & FS_IMMUTABLE_FL)
		stat->attributes |= STATX_ATTR_IMMUTABLE;
	if (fl & FS_NODUMP_FL)
		stat->attributes |= STATX_ATTR_NODUMP;
	if (IS_ENCRYPTED(inode))
		stat->attributes |= STATX_ATTR_ENCRYPTED;
	if (IS_VERITY(inode))
		stat->attributes |= STATX_ATTR_VERITY;
	stat->attributes_mask |= STATX_ATTR_APPEND | STATX_ATTR_IMMUTABLE | STATX_ATTR_NODUMP | STATX_ATTR_ENCRYPTED |
				 STATX_ATTR_VERITY;
	stat->result_mask |= STATX_BTIME;
	stat->btime = TLFS_I(inode)->btime;
	return 0;
}

static void apply_flags(struct inode *inode)
{
	u32 fl = TLFS_I(inode)->flags, s = 0;

	if (fl & FS_APPEND_FL)
		s |= S_APPEND;
	if (fl & FS_IMMUTABLE_FL)
		s |= S_IMMUTABLE;
	if ((fl & FS_NOATIME_FL) || TLFS_BR(inode)->readonly)
		s |= S_NOATIME;
	if (fl & FS_SYNC_FL)
		s |= S_SYNC;
	if (fl & FS_DIRSYNC_FL)
		s |= S_DIRSYNC;
	if (TLFS_I(inode)->encrypted)
		s |= S_ENCRYPTED;
	if (TLFS_I(inode)->verity)
		s |= S_VERITY;
	inode_set_flags(inode, s, S_APPEND | S_IMMUTABLE | S_NOATIME | S_SYNC | S_DIRSYNC | S_ENCRYPTED | S_VERITY);
}

int tlfs_fileattr_get(struct dentry *dentry, struct file_kattr *fa)
{
	struct inode *inode = d_inode(dentry);

	fileattr_fill_flags(fa, TLFS_I(inode)->flags | (IS_ENCRYPTED(inode) ? FS_ENCRYPT_FL : 0) |
				    (IS_VERITY(inode) ? FS_VERITY_FL : 0) |
				    (tlfs_in_place_set(NULL, inode) ? FS_NOCOW_FL : 0));
	fa->fsx_projid = TLFS_I(d_inode(dentry))->projid;
	return 0;
}

static int set_projid(struct inode *inode, u32 projid)
{
	struct dquot *to[MAXQUOTAS] = {};
	int err = dquot_initialize(inode);

	if (err || projid == TLFS_I(inode)->projid)
		return err;
	to[PRJQUOTA] = dqget(inode->i_sb, make_kqid_projid(make_kprojid(&init_user_ns, projid)));
	if (IS_ERR(to[PRJQUOTA]))
		return PTR_ERR(to[PRJQUOTA]) == -ESRCH ? 0 : PTR_ERR(to[PRJQUOTA]);
	err = __dquot_transfer(inode, to);
	dqput(to[PRJQUOTA]);
	return err;
}

int tlfs_fileattr_set(struct mnt_idmap *idmap, struct dentry *dentry, struct file_kattr *fa)
{
	struct inode *inode = d_inode(dentry);
	struct tlfs_op op;
	int err;

	if ((fa->fsx_valid && ((fa->fsx_xflags & ~FS_XFLAG_COMMON) || fa->fsx_extsize || fa->fsx_cowextsize)) ||
	    (fa->flags & ~TLFS_FL_MASK) || (!S_ISDIR(inode->i_mode) && (fa->flags & FS_DIRSYNC_FL)))
		return -EOPNOTSUPP;
	if (fa->fsx_valid) {
		err = set_projid(inode, fa->fsx_projid);
		if (err)
			return err;
	}
	err = tlfs_op_begin(TLFS_BR(inode), &op, TLFS_RSV_ITEMS(2));
	if (err)
		return err;
	if (fa->fsx_valid)
		TLFS_I(inode)->projid = fa->fsx_projid;
	if (!(fa->flags & FS_NOCOW_FL) != !tlfs_in_place_set(&op, inode))
		err = tlfs_op_set_nocow(&op, inode, fa->flags & FS_NOCOW_FL);
	if (err)
		return tlfs_op_end(&op, err);
	TLFS_I(inode)->flags = fa->flags & ~FS_NOCOW_FL;
	apply_flags(inode);
	inode_set_ctime_current(inode);
	return tlfs_op_end(&op, tlfs_op_write_inode(&op, inode, false));
}
