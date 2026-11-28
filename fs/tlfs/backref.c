// SPDX-License-Identifier: GPL-2.0
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "tlfs.h"

#define PER_ITEM (TLFS_MAX_ITEM / sizeof(struct tlfs_backref))

struct pending {
	struct tlfs_holders adds;
	struct tlfs_holders drops;
};

static u64 range_mask(unsigned int start, unsigned int n)
{
	return (n == TLFS_BACKREF_BLOCKS ? ~0ULL : (1ULL << n) - 1) << start;
}

static struct pending *pending_of(struct tlfs_fs *fs, u64 group, int *err)
{
	struct xarray *table = &fs->backrefs[fs->backref_cur];
	struct pending *p = xa_load(table, group);

	if (p)
		return p;
	p = kzalloc(sizeof(*p), GFP_NOFS);
	*err = p ? xa_err(xa_store(table, group, p, GFP_NOFS)) : -ENOMEM;
	if (*err) {
		kfree(p);
		return NULL;
	}
	return p;
}

int tlfs_backref_note(struct tlfs_fs *fs, const struct tlfs_key *key, const void *data, u16 size, int delta)
{
	const struct tlfs_extent *x = data;
	u64 bnr, end, shift;
	int err = 0;

	if (!fs->backrefs_on || key->type != TLFS_EXTENT_KEY || size != sizeof(*x) || !x->bytenr)
		return 0;
	bnr = le64_to_cpu(x->bytenr);
	end = bnr + le64_to_cpu(x->blocks);
	shift = key->offset + 1 - le64_to_cpu(x->blocks) - bnr;
	mutex_lock(&fs->backref_lock);
	while (!err && bnr < end) {
		u64 group = bnr / TLFS_BACKREF_BLOCKS, stop = min(end, (group + 1) * TLFS_BACKREF_BLOCKS);
		struct pending *p = pending_of(fs, group, &err);

		if (p)
			err = tlfs_holders_add(delta > 0 ? &p->adds : &p->drops, key->objectid, shift,
					       range_mask(bnr % TLFS_BACKREF_BLOCKS, stop - bnr), 1);
		bnr = stop;
	}
	mutex_unlock(&fs->backref_lock);
	return err;
}

static struct tlfs_key item_key(u64 group, unsigned int slot)
{
	return (struct tlfs_key){ TLFS_BACKREF_OBJECTID, TLFS_BACKREF_KEY,
				  TLFS_BACKREF_OFFSET(group * TLFS_BACKREF_BLOCKS, slot) };
}

static int load_group(struct tlfs_fs *fs, u64 group, struct tlfs_holders *h, unsigned int *items)
{
	struct tlfs_backref *buf = kmalloc(TLFS_MAX_ITEM, GFP_NOFS);
	int err = buf ? 0 : -ENOMEM;

	for (*items = 0; !err; (*items)++) {
		struct tlfs_key key = item_key(group, *items);
		u16 size;

		err = tlfs_tree_lookup(&tlfs_bh_ops, fs, fs->roots.root.bnr, fs->roots.root.level, &key, buf,
				       TLFS_MAX_ITEM, &size);
		if (err == -ENOENT) {
			err = 0;
			break;
		}
		if (!err && size % sizeof(*buf))
			err = -EUCLEAN;
		if (!err)
			err = tlfs_holders_load(h, buf, size / sizeof(*buf));
	}
	kfree(buf);
	return err;
}

static int save_group(struct tlfs_fs *fs, u64 group, struct pending *p)
{
	struct tlfs_holders h = { 0 };
	struct tlfs_backref *out = NULL;
	unsigned int old, n = 0, slot;
	int err = load_group(fs, group, &h, &old) ?: tlfs_holders_merge(&h, &p->adds, 1) ?:
		  tlfs_holders_merge(&h, &p->drops, -1);

	if (!err)
		n = tlfs_holders_store(&h, NULL);
	if (!err && n) {
		out = kvmalloc_array(n, sizeof(*out), GFP_NOFS);
		err = out ? 0 : -ENOMEM;
	}
	if (out)
		tlfs_holders_store(&h, out);
	for (slot = 0; !err && slot * PER_ITEM < n; slot++) {
		struct tlfs_key key = item_key(group, slot);

		err = tlfs_tree_put(&tlfs_tx_ops, fs, fs->generation, &fs->roots.root, &key, out + slot * PER_ITEM,
				    min_t(unsigned int, PER_ITEM, n - slot * PER_ITEM) * sizeof(*out), true);
	}
	for (; !err && slot < old; slot++) {
		struct tlfs_key key = item_key(group, slot);

		err = tlfs_tree_delete(&tlfs_tx_ops, fs, fs->generation, &fs->roots.root, &key);
	}
	kvfree(out);
	tlfs_holders_free(&h);
	return err;
}

static void drop_pending(struct pending *p)
{
	tlfs_holders_free(&p->adds);
	tlfs_holders_free(&p->drops);
	kfree(p);
}

static void drop_table(struct xarray *table)
{
	struct pending *p;
	unsigned long group;

	xa_for_each(table, group, p) {
		xa_erase(table, group);
		drop_pending(p);
	}
}

int tlfs_backref_save(struct tlfs_fs *fs)
{
	struct xarray *table;
	struct pending *p;
	unsigned long group;
	int err = 0;

	if (!fs->backrefs_on)
		return 0;
	mutex_lock(&fs->backref_lock);
	table = &fs->backrefs[fs->backref_cur];
	fs->backref_cur ^= 1;
	mutex_unlock(&fs->backref_lock);
	down_write(&fs->roots.lock);
	xa_for_each(table, group, p)
		err = err ?: save_group(fs, group, p);
	up_write(&fs->roots.lock);
	drop_table(table);
	return err;
}

void tlfs_backref_free(struct tlfs_fs *fs)
{
	drop_table(&fs->backrefs[0]);
	drop_table(&fs->backrefs[1]);
}

static unsigned int owners_of(struct tlfs_fs *fs, const struct tlfs_holders *h, u64 bnr, struct tlfs_owner *out,
			      unsigned int room)
{
	unsigned int i, n = 0, slot = bnr % TLFS_BACKREF_BLOCKS;
	struct tlfs_branch *br;
	unsigned long id;

	mutex_lock(&fs->branch_lock);
	for (i = 0; i < h->n; i++) {
		u64 block = bnr + h->h[i].shift;

		if (!h->h[i].refs[slot])
			continue;
		xa_for_each(&fs->branches, id, br) {
			bool held;

			down_read(&br->tree.lock);
			held = tlfs_br_maps(br, h->h[i].objectid, block, bnr);
			up_read(&br->tree.lock);
			if (held && n < room)
				out[n] = (struct tlfs_owner){ br->id, h->h[i].objectid, block, h->h[i].refs[slot], 0 };
			n += held;
		}
	}
	mutex_unlock(&fs->branch_lock);
	return n;
}

long tlfs_owners_ioctl(struct file *file, struct tlfs_owners_arg __user *uarg)
{
	struct tlfs_fs *fs = TLFS_FS(file_inode(file)->i_sb);
	struct tlfs_holders h = { 0 };
	struct tlfs_owners_arg arg;
	struct tlfs_owner *out;
	unsigned int items;
	int err;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (!fs->backrefs_on)
		return -EOPNOTSUPP;
	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	arg.count = min_t(u32, arg.count, 1024);
	out = kvmalloc_array(arg.count ?: 1, sizeof(*out), GFP_KERNEL);
	if (!out)
		return -ENOMEM;
	err = tlfs_sync_volume(fs->sb);
	if (!err) {
		down_read(&fs->roots.lock);
		err = load_group(fs, arg.bnr / TLFS_BACKREF_BLOCKS, &h, &items);
		up_read(&fs->roots.lock);
	}
	if (!err) {
		arg.total = owners_of(fs, &h, arg.bnr, out, arg.count);
		arg.count = min(arg.count, arg.total);
		if (copy_to_user(u64_to_user_ptr(arg.entries), out, arg.count * sizeof(*out)) ||
		    copy_to_user(uarg, &arg, sizeof(arg)))
			err = -EFAULT;
	}
	tlfs_holders_free(&h);
	kvfree(out);
	return err;
}
