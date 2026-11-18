// SPDX-License-Identifier: GPL-2.0
#include <linux/slab.h>

#include "tlfs.h"

static struct kmem_cache *tlfs_inode_cache;

struct inode *tlfs_alloc_inode(struct super_block *sb)
{
	struct tlfs_inode *ti = alloc_inode_sb(sb, tlfs_inode_cache, GFP_KERNEL);

	return ti ? &ti->vfs : NULL;
}

void tlfs_free_inode(struct inode *inode)
{
	kmem_cache_free(tlfs_inode_cache, TLFS_I(inode));
}

static void tlfs_inode_once(void *p)
{
	struct tlfs_inode *ti = p;

	inode_init_once(&ti->vfs);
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

static struct timespec64 ts_from_disk(const struct tlfs_timespec *t)
{
	return (struct timespec64){ .tv_sec = le64_to_cpu(t->sec), .tv_nsec = le32_to_cpu(t->nsec) };
}

static void fill_inode(struct inode *inode, const struct tlfs_inode_item *it)
{
	struct tlfs_inode *ti = TLFS_I(inode);

	inode->i_mode = le32_to_cpu(it->mode);
	i_uid_write(inode, le32_to_cpu(it->uid));
	i_gid_write(inode, le32_to_cpu(it->gid));
	set_nlink(inode, le32_to_cpu(it->nlink));
	inode->i_size = le64_to_cpu(it->size);
	inode->i_blocks = le64_to_cpu(it->blocks) << (TLFS_BLOCK_SHIFT - 9);
	inode->i_generation = (u32)le64_to_cpu(it->generation);
	inode_set_atime_to_ts(inode, ts_from_disk(&it->atime));
	inode_set_mtime_to_ts(inode, ts_from_disk(&it->mtime));
	inode_set_ctime_to_ts(inode, ts_from_disk(&it->ctime));
	ti->parent = le64_to_cpu(it->parent);
	ti->dir_seq = le64_to_cpu(it->dir_seq);
}

struct inode *tlfs_iget(struct super_block *sb, u64 ino)
{
	struct tlfs_fs *fs = TLFS_FS(sb);
	struct tlfs_inode_item item;
	struct tlfs_key key = { ino, TLFS_INODE_KEY, 0 };
	struct inode *inode;
	u16 size;
	int err;

	inode = iget_locked(sb, ino);
	if (!inode)
		return ERR_PTR(-ENOMEM);
	if (!(inode_state_read_once(inode) & I_NEW))
		return inode;
	down_read(&fs->main.lock);
	err = tlfs_tree_lookup(&tlfs_bh_ops, fs, fs->main.root.bnr, fs->main.root.level, &key, &item,
			       sizeof(item), &size);
	up_read(&fs->main.lock);
	if (!err && size != sizeof(item))
		err = -EUCLEAN;
	if (err) {
		if (err == -EUCLEAN)
			tlfs_err(sb, "inode %llu: damaged metadata", ino);
		iget_failed(inode);
		return ERR_PTR(err);
	}
	fill_inode(inode, &item);
	if (S_ISDIR(inode->i_mode)) {
		inode->i_op = &tlfs_dir_inode_operations;
		inode->i_fop = &tlfs_dir_operations;
	} else {
		iget_failed(inode);
		return ERR_PTR(-EUCLEAN);
	}
	unlock_new_inode(inode);
	return inode;
}

static void ts_to_disk(struct tlfs_timespec *t, struct timespec64 ts)
{
	t->sec = cpu_to_le64(ts.tv_sec);
	t->nsec = cpu_to_le32(ts.tv_nsec);
	t->reserved = 0;
}

int tlfs_write_inode_item(struct inode *inode)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	struct tlfs_inode *ti = TLFS_I(inode);
	struct tlfs_key key = { inode->i_ino, TLFS_INODE_KEY, 0 };
	struct tlfs_inode_item item = { 0 };
	u64 before;
	int err;

	item.size = cpu_to_le64(inode->i_size);
	item.blocks = cpu_to_le64(inode->i_blocks >> (TLFS_BLOCK_SHIFT - 9));
	item.generation = cpu_to_le64(inode->i_generation);
	item.parent = cpu_to_le64(ti->parent);
	item.dir_seq = cpu_to_le64(ti->dir_seq);
	item.mode = cpu_to_le32(inode->i_mode);
	item.uid = cpu_to_le32(i_uid_read(inode));
	item.gid = cpu_to_le32(i_gid_read(inode));
	item.nlink = cpu_to_le32(inode->i_nlink);
	ts_to_disk(&item.atime, inode_get_atime(inode));
	ts_to_disk(&item.mtime, inode_get_mtime(inode));
	ts_to_disk(&item.ctime, inode_get_ctime(inode));
	err = tlfs_tx_begin(fs);
	if (err)
		return err;
	down_write(&fs->main.lock);
	before = fs->main.root.bnr;
	err = tlfs_tree_put(&tlfs_tx_ops, fs, fs->generation, &fs->main.root, &key, &item, sizeof(item), true);
	if (fs->main.root.bnr != before)
		fs->main.moved = true;
	up_write(&fs->main.lock);
	if (err)
		tlfs_abort(fs, err);
	tlfs_tx_end(fs);
	return err;
}

int tlfs_setattr(struct mnt_idmap *idmap, struct dentry *dentry, struct iattr *attr)
{
	struct inode *inode = d_inode(dentry);
	int err = setattr_prepare(idmap, dentry, attr);

	if (err)
		return err;
	if (attr->ia_valid & ATTR_SIZE)
		return -EOPNOTSUPP;
	setattr_copy(idmap, inode, attr);
	return tlfs_write_inode_item(inode);
}
