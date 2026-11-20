// SPDX-License-Identifier: GPL-2.0
#include "tlfs.h"

void tlfs_op_enter(struct tlfs_branch *br, struct tlfs_op *op)
{
	down_write(&br->tree.lock);
	op->fs = br->fs;
	op->br = br;
	op->before = br->tree.root.bnr;
	op->changed = false;
}

int tlfs_op_leave(struct tlfs_op *op, int err)
{
	if (op->br->tree.root.bnr != op->before)
		op->br->tree.moved = true;
	if (err && op->changed)
		tlfs_abort(op->fs, err);
	up_write(&op->br->tree.lock);
	return err;
}

int tlfs_op_begin(struct tlfs_branch *br, struct tlfs_op *op)
{
	int err = tlfs_tx_begin(br->fs);

	if (!err)
		tlfs_op_enter(br, op);
	return err;
}

int tlfs_op_end(struct tlfs_op *op, int err)
{
	struct tlfs_fs *fs = op->fs;

	err = tlfs_op_leave(op, err);
	tlfs_tx_end(fs);
	return err;
}

int tlfs_op_lookup(struct tlfs_op *op, const struct tlfs_key *key, void *out, u16 room, u16 *size)
{
	struct tlfs_root *root = &op->br->tree.root;

	return tlfs_tree_lookup(&tlfs_bh_ops, op->fs, root->bnr, root->level, key, out, room, size);
}

int tlfs_op_next(struct tlfs_op *op, const struct tlfs_key *after, struct tlfs_key *key, void *out, u16 room,
		 u16 *size)
{
	struct tlfs_root *root = &op->br->tree.root;

	return tlfs_tree_next(&tlfs_bh_ops, op->fs, root->bnr, root->level, after, key, out, room, size);
}

int tlfs_op_put(struct tlfs_op *op, const struct tlfs_key *key, const void *data, u16 size, bool replace)
{
	struct tlfs_fs *fs = op->fs;

	op->changed = true;
	return tlfs_tree_put(&tlfs_tx_ops, fs, fs->generation, &op->br->tree.root, key, data, size, replace);
}

int tlfs_op_delete(struct tlfs_op *op, const struct tlfs_key *key)
{
	struct tlfs_fs *fs = op->fs;

	op->changed = true;
	return tlfs_tree_delete(&tlfs_tx_ops, fs, fs->generation, &op->br->tree.root, key);
}

int tlfs_op_take(struct tlfs_op *op, const struct tlfs_key *key)
{
	struct tlfs_fs *fs = op->fs;

	op->changed = true;
	return tlfs_tree_take(&tlfs_tx_ops, fs, fs->generation, &op->br->tree.root, key);
}

int tlfs_br_lookup(struct tlfs_branch *br, const struct tlfs_key *key, void *out, u16 room, u16 *size)
{
	struct tlfs_fs *fs = br->fs;
	int err;

	if (READ_ONCE(fs->shutdown))
		return -EIO;
	down_read(&br->tree.lock);
	err = tlfs_tree_lookup(&tlfs_bh_ops, fs, br->tree.root.bnr, br->tree.root.level, key, out, room, size);
	up_read(&br->tree.lock);
	return err;
}

int tlfs_br_next(struct tlfs_branch *br, const struct tlfs_key *after, struct tlfs_key *key, void *out, u16 room,
		 u16 *size)
{
	struct tlfs_fs *fs = br->fs;
	int err;

	if (READ_ONCE(fs->shutdown))
		return -EIO;
	down_read(&br->tree.lock);
	err = tlfs_tree_next(&tlfs_bh_ops, fs, br->tree.root.bnr, br->tree.root.level, after, key, out, room,
			     size);
	up_read(&br->tree.lock);
	return err;
}

int tlfs_br_next_nested(struct tlfs_branch *br, const struct tlfs_key *after, struct tlfs_key *key, void *out, u16 room,
			u16 *size)
{
	struct tlfs_fs *fs = br->fs;
	int err;

	if (READ_ONCE(fs->shutdown))
		return -EIO;
	down_read_nested(&br->tree.lock, SINGLE_DEPTH_NESTING);
	err = tlfs_tree_next(&tlfs_bh_ops, fs, br->tree.root.bnr, br->tree.root.level, after, key, out, room,
			     size);
	up_read(&br->tree.lock);
	return err;
}
