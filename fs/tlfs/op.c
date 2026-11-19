// SPDX-License-Identifier: GPL-2.0
#include "tlfs.h"

int tlfs_op_begin(struct tlfs_fs *fs, struct tlfs_op *op)
{
	int err = tlfs_tx_begin(fs);

	if (err)
		return err;
	down_write(&fs->main.lock);
	op->fs = fs;
	op->before = fs->main.root.bnr;
	op->changed = false;
	return 0;
}

int tlfs_op_end(struct tlfs_op *op, int err)
{
	struct tlfs_fs *fs = op->fs;

	if (fs->main.root.bnr != op->before)
		fs->main.moved = true;
	if (err && op->changed)
		tlfs_abort(fs, err);
	up_write(&fs->main.lock);
	tlfs_tx_end(fs);
	return err;
}

int tlfs_op_lookup(struct tlfs_op *op, const struct tlfs_key *key, void *out, u16 room, u16 *size)
{
	struct tlfs_root *root = &op->fs->main.root;

	return tlfs_tree_lookup(&tlfs_bh_ops, op->fs, root->bnr, root->level, key, out, room, size);
}

int tlfs_op_next(struct tlfs_op *op, const struct tlfs_key *after, struct tlfs_key *key, void *out, u16 room,
		 u16 *size)
{
	struct tlfs_root *root = &op->fs->main.root;

	return tlfs_tree_next(&tlfs_bh_ops, op->fs, root->bnr, root->level, after, key, out, room, size);
}

int tlfs_op_put(struct tlfs_op *op, const struct tlfs_key *key, const void *data, u16 size, bool replace)
{
	struct tlfs_fs *fs = op->fs;

	op->changed = true;
	return tlfs_tree_put(&tlfs_tx_ops, fs, fs->generation, &fs->main.root, key, data, size, replace);
}

int tlfs_op_delete(struct tlfs_op *op, const struct tlfs_key *key)
{
	struct tlfs_fs *fs = op->fs;

	op->changed = true;
	return tlfs_tree_delete(&tlfs_tx_ops, fs, fs->generation, &fs->main.root, key);
}

int tlfs_op_take(struct tlfs_op *op, const struct tlfs_key *key)
{
	struct tlfs_fs *fs = op->fs;

	op->changed = true;
	return tlfs_tree_take(&tlfs_tx_ops, fs, fs->generation, &fs->main.root, key);
}

int tlfs_main_lookup(struct tlfs_fs *fs, const struct tlfs_key *key, void *out, u16 room, u16 *size)
{
	int err;

	if (READ_ONCE(fs->shutdown))
		return -EIO;
	down_read(&fs->main.lock);
	err = tlfs_tree_lookup(&tlfs_bh_ops, fs, fs->main.root.bnr, fs->main.root.level, key, out, room, size);
	up_read(&fs->main.lock);
	return err;
}

int tlfs_main_next(struct tlfs_fs *fs, const struct tlfs_key *after, struct tlfs_key *key, void *out, u16 room,
		   u16 *size)
{
	int err;

	if (READ_ONCE(fs->shutdown))
		return -EIO;
	down_read(&fs->main.lock);
	err = tlfs_tree_next(&tlfs_bh_ops, fs, fs->main.root.bnr, fs->main.root.level, after, key, out, room,
			     size);
	up_read(&fs->main.lock);
	return err;
}
