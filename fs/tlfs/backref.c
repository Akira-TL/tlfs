// SPDX-License-Identifier: GPL-2.0
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "tlfs.h"

#define BACKREF_LEAF_GROUPS 8

struct pending {
	struct tlfs_holders adds;
	struct tlfs_holders drops;
};

static u64 range_mask(unsigned int start, unsigned int n)
{
	return (n == TLFS_BACKREF_BLOCKS ? ~0ULL : (1ULL << n) - 1) << start;
}

static bool leaf_pending(struct xarray *table, u64 group)
{
	unsigned long first = round_down(group, BACKREF_LEAF_GROUPS);

	return xa_find(table, &first, first + BACKREF_LEAF_GROUPS - 1, XA_PRESENT);
}

static bool many_slots(u32 holders)
{
	return holders > TLFS_MAX_ITEM / sizeof(struct tlfs_backref);
}

static u64 group_cost(struct tlfs_fs *fs, struct xarray *table, u64 group, u32 holders)
{
	return many_slots(holders) || !leaf_pending(table, group) ? tlfs_leaf_blocks(fs) : 0;
}

static struct pending *pending_of(struct tlfs_fs *fs, u64 group, u32 holders, int *err)
{
	struct xarray *table = &fs->backrefs[fs->backref_cur];
	struct pending *p = xa_load(table, group);
	u64 cost;

	if (p)
		return p;
	cost = group_cost(fs, table, group, holders);
	if (cost)
		tlfs_debt(fs, cost);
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
	u64 bnr, end, n, shift;
	u32 holders = 1;
	int err = 0;

	if (!fs->backrefs_on || key->type != TLFS_EXTENT_KEY || tlfs_extent_disk(key, data, size, &bnr, &n, &shift))
		return 0;
	end = bnr + n;
	tlfs_refcount(fs, bnr, &holders);
	mutex_lock(&fs->backref_lock);
	while (!err && bnr < end) {
		u64 group = bnr / TLFS_BACKREF_BLOCKS, stop = min(end, (group + 1) * TLFS_BACKREF_BLOCKS);
		struct pending *p = pending_of(fs, group, holders, &err);
		struct tlfs_holders *side = p && delta > 0 ? &p->adds : p ? &p->drops : NULL;
		unsigned int had = side ? side->n : 0;
		u64 mask = range_mask(bnr % TLFS_BACKREF_BLOCKS, stop - bnr);

		if (p)
			err = tlfs_holders_add(side, key->objectid, shift, mask, 1);
		if (!err && side && side->n > had && had && many_slots(holders))
			tlfs_debt(fs, tlfs_leaf_blocks(fs));
		bnr = stop;
	}
	mutex_unlock(&fs->backref_lock);
	return err;
}

static int load_group(struct tlfs_fs *fs, u64 group, struct tlfs_holders *h, unsigned int *items)
{
	return tlfs_backref_read(&tlfs_node_ops, fs, fs->roots.root.bnr, fs->roots.root.level, group, h, items);
}

static int save_group(struct tlfs_fs *fs, u64 group, struct pending *p)
{
	struct tlfs_backref_slot *v;
	unsigned int n;
	int err = tlfs_backref_slots(&tlfs_node_ops, fs, fs->roots.root.bnr, fs->roots.root.level, group, &v, &n) ?:
		  tlfs_backref_update(&v, &n, &p->adds, &p->drops) ?:
		  tlfs_backref_write_slots(&tlfs_tx_ops, fs, fs->generation, &fs->roots.root, group, v, n);

	tlfs_backref_slots_free(v, n);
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

static bool listed(const u64 *objs, unsigned int n, u64 id)
{
	while (n--)
		if (objs[n] == id)
			return true;
	return false;
}

int tlfs_held_only_by(struct tlfs_fs *fs, struct tlfs_branch *br, u64 bnr, u64 n, const u64 *objs, unsigned int nobjs)
{
	struct tlfs_owner own[16];
	u64 b = bnr;
	int err = fs->backrefs_on ? 0 : -EOPNOTSUPP;

	while (!err && b < bnr + n) {
		u64 group = b / TLFS_BACKREF_BLOCKS, end = min(bnr + n, (group + 1) * TLFS_BACKREF_BLOCKS);
		struct tlfs_holders h = { 0 };
		unsigned int items;

		down_read(&fs->roots.lock);
		err = load_group(fs, group, &h, &items);
		up_read(&fs->roots.lock);
		for (; !err && b < end; b++) {
			unsigned int k, total = owners_of(fs, &h, b, own, ARRAY_SIZE(own));

			if (total > ARRAY_SIZE(own))
				err = -EBUSY;
			for (k = 0; !err && k < total; k++)
				if (own[k].branch != br->id || !listed(objs, nobjs, own[k].objectid))
					err = -EBUSY;
		}
		tlfs_holders_free(&h);
	}
	return err;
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
