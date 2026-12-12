// SPDX-License-Identifier: GPL-2.0
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "image.h"
#include "repair.h"

void fixes_add(struct fixes *x, const struct fix *f)
{
	if (x->n == x->cap) {
		x->cap = x->cap ? 2 * x->cap : 64;
		x->f = fsck_must(realloc(x->f, x->cap * sizeof(*x->f)));
	}
	x->f[x->n++] = *f;
}

static int put(struct image *img, const struct tlfs_key *key, const void *data, u16 size)
{
	return tlfs_tree_put(&image_tx_ops, img, img->generation, &img->main, key, data, size, true);
}

static int drop(struct image *img, const struct tlfs_key *key)
{
	int err = tlfs_tree_delete(&image_tx_ops, img, img->generation, &img->main, key);

	return err == -ENOENT ? 0 : err;
}

static int lookup(struct image *img, const struct tlfs_key *key, void *out, u16 room, u16 *size)
{
	return tlfs_tree_lookup(&image_block_ops, img, img->main.bnr, img->main.level, key, out, room, size);
}

static int remove_name(struct image *img, const struct fix *f)
{
	struct tlfs_key key = { f->key.objectid, TLFS_DIRENT_KEY, tlfs_name_hash(f->name, f->len) };
	u8 buf[TLFS_MAX_ITEM];
	u16 size, at, n = tlfs_dirent_size(f->len);
	int err = lookup(img, &key, buf, sizeof(buf), &size);

	if (!err && !tlfs_dirent_find(buf, size, f->name, f->len, &at)) {
		memmove(buf + at, buf + at + n, size - at - n);
		size -= n;
		err = size ? put(img, &key, buf, size) : drop(img, &key);
	}
	if (err && err != -ENOENT)
		return err;
	key = (struct tlfs_key){ f->key.objectid, TLFS_DIRINDEX_KEY, f->index };
	return drop(img, &key);
}

static int drop_items(struct image *img, u64 objectid, u8 type)
{
	struct tlfs_key after = { objectid, type ? type - 1 : 0, type ? ~0ULL : 0 }, key;
	u8 buf[TLFS_MAX_ITEM];
	u16 size;
	int err;

	while (!(err = tlfs_tree_next(&image_block_ops, img, img->main.bnr, img->main.level, &after, &key, buf,
				      sizeof(buf), &size)) &&
	       key.objectid == objectid && (!type || key.type == type)) {
		err = drop(img, &key);
		if (err)
			return err;
		after = key;
	}
	return err == -ENOENT || !err ? 0 : err;
}

static int fix_inode(struct image *img, const struct fix *f)
{
	struct tlfs_key key = { f->ino, TLFS_INODE_KEY, 0 };
	struct tlfs_inode_item it;
	u16 size;
	int err = lookup(img, &key, &it, sizeof(it), &size);

	if (err || size != sizeof(it))
		return err ?: -EUCLEAN;
	switch (f->kind) {
	case FIX_DROP_INLINE:
		it.state &= ~cpu_to_le64(TLFS_INODE_INLINE);
		break;
	case FIX_FORGET_HISTORY:
		it.lineage = it.versions = it.history = 0;
		break;
	case FIX_INLINE_SIZE:
		it.size = cpu_to_le64(f->size);
		break;
	case FIX_VERSIONS:
		it.versions = cpu_to_le64(f->size);
		it.history = cpu_to_le64(f->index);
		break;
	case FIX_INODE:
		it.size = cpu_to_le64(f->size);
		it.dir_seq = cpu_to_le64(f->dir_seq);
		it.nlink = cpu_to_le32((u32)f->nlink);
		it.files = cpu_to_le32((u32)f->files);
		break;
	case FIX_ORPHAN:
		it.nlink = 0;
		break;
	case FIX_ACL_MARK:
		it.state = f->size ? it.state | cpu_to_le64(TLFS_INODE_ACL) : it.state & ~cpu_to_le64(TLFS_INODE_ACL);
		break;
	default:
		it.nlink = cpu_to_le32((u32)f->nlink);
	}
	err = put(img, &key, &it, sizeof(it));
	if (!err && f->kind == FIX_DROP_INLINE)
		err = drop_items(img, f->ino, TLFS_INLINE_KEY);
	if (!err && f->kind == FIX_ORPHAN) {
		__le64 value = cpu_to_le64(f->ino);

		key = (struct tlfs_key){ TLFS_ORPHAN_OBJECTID, TLFS_ORPHAN_KEY, f->ino };
		err = put(img, &key, &value, sizeof(value));
	}
	return err;
}

static int rekey(struct image *img, const struct tlfs_key *from)
{
	struct tlfs_key to = { from->objectid, from->type, 0 };
	u8 buf[TLFS_MAX_ITEM];
	u16 size;

	return lookup(img, from, buf, sizeof(buf), &size) ?: put(img, &to, buf, size) ?: drop(img, from);
}

static int apply(struct image *img, const struct fix *f)
{
	u8 de[sizeof(struct tlfs_dirent) + TLFS_NAME_LEN];

	switch (f->kind) {
	case FIX_REMOVE_NAME:
		return remove_name(img, f);
	case FIX_DELETE_KEY:
		return drop(img, &f->key);
	case FIX_DROP_OBJECT:
		return drop_items(img, f->key.objectid, 0);
	case FIX_REKEY:
		return rekey(img, &f->key);
	case FIX_PUT_HISTORY:
		return put(img, &f->key, &(struct tlfs_history_item){ cpu_to_le64(f->ino), cpu_to_le64(f->index) },
			   sizeof(struct tlfs_history_item));
	case FIX_PUT_INDEX:
		tlfs_dirent_fill(de, f->ino, f->index, f->type, f->name, f->len);
		return put(img, &(struct tlfs_key){ f->key.objectid, TLFS_DIRINDEX_KEY, f->index }, de,
			   tlfs_dirent_size(f->len));
	default:
		return fix_inode(img, f);
	}
}

int repair_namespace(const char *path, const struct fixes *x)
{
	struct image img;
	int err = image_open(&img, path, false);

	for (size_t i = 0; !err && i < x->n; i++)
		err = apply(&img, &x->f[i]);
	if (!err)
		err = image_commit(&img);
	image_close(&img);
	if (err)
		printf("cannot apply %zu namespace repair(s) (%d)\n", x->n, err);
	else
		printf("applied %zu namespace repair(s)\n", x->n);
	return err;
}

static int drop_backrefs(struct image *img)
{
	struct tlfs_key after = { TLFS_BACKREF_OBJECTID, TLFS_BACKREF_KEY - 1, ~0ULL }, key;
	u8 buf[TLFS_MAX_ITEM];
	u16 size;
	int err;

	while (!(err = tlfs_tree_next(&image_block_ops, img, img->roots.bnr, img->roots.level, &after, &key, buf,
				      sizeof(buf), &size)) &&
	       key.objectid == TLFS_BACKREF_OBJECTID && key.type == TLFS_BACKREF_KEY) {
		err = tlfs_tree_delete(&image_tx_ops, img, img->generation, &img->roots, &key);
		if (err)
			return err;
		after = key;
	}
	return err == -ENOENT || !err ? 0 : err;
}

static int write_backrefs(struct image *img, const struct backrefs *b)
{
	size_t i = 0;
	int err = drop_backrefs(img);

	while (!err && i < b->n) {
		struct tlfs_holders h = { 0 }, none = { 0 };
		struct tlfs_backref_slot *v = NULL;
		unsigned int n = 0;
		u64 group = b->recs[i].group;

		for (; !err && i < b->n && b->recs[i].group == group; i++)
			err = tlfs_holders_add(&h, b->recs[i].objectid, b->recs[i].shift, b->recs[i].mask, 1);
		if (!err)
			err = tlfs_backref_update(&v, &n, &h, &none) ?:
			      tlfs_backref_write_slots(&image_tx_ops, img, img->generation, &img->roots, group, v, n);
		tlfs_backref_slots_free(v, n);
		tlfs_holders_free(&h);
	}
	return err;
}

static int set_counts(struct image *img, const struct branch_counts *f)
{
	struct tlfs_key key = { f->branch, TLFS_BRANCH_KEY, 0 };
	struct tlfs_branch_item it;
	u16 size;
	int err;

	if (f->branch == TLFS_MAIN_BRANCH) {
		img->sb.inode_count = cpu_to_le64(f->inodes);
		img->sb.history_blocks = cpu_to_le64(f->history);
		img->sb.line_bytes = cpu_to_le64(f->lines);
		return 0;
	}
	err = tlfs_tree_lookup(&image_block_ops, img, img->roots.bnr, img->roots.level, &key, &it, sizeof(it), &size);
	if (err || size != sizeof(it))
		return err ?: -EUCLEAN;
	it.inode_count = cpu_to_le64(f->inodes);
	it.history_blocks = cpu_to_le64(f->history);
	it.line_bytes = cpu_to_le64(f->lines);
	return tlfs_tree_put(&image_tx_ops, img, img->generation, &img->roots, &key, &it, sizeof(it), true);
}

int repair_derived(const char *path, struct space *sp, struct backrefs *b, const struct branch_counts *found,
		   size_t nfound)
{
	struct image img;
	int err = image_open(&img, path, false);

	if (!err) {
		space_counts(sp, img.rc);
		err = write_backrefs(&img, b);
	}
	for (size_t i = 0; !err && i < nfound; i++)
		err = set_counts(&img, &found[i]);
	if (!err)
		err = image_commit(&img);
	image_close(&img);
	if (err)
		printf("cannot rebuild the reference counts and back references (%d)\n", err);
	else
		printf("rebuilt the reference counts, back references and branch counts\n");
	return err;
}
