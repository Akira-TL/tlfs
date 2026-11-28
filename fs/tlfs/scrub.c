// SPDX-License-Identifier: GPL-2.0
#include <linux/bio.h>
#include <linux/slab.h>

#include "tlfs.h"

#define SCRUB_CHUNK 64
#define SCRUB_BATCH 4096
#define SCRUB_SPANS 64
#define SCRUB_ITEMS 1024

struct span {
	u64 ino;
	u64 first;
	u64 bytenr;
	u64 count;
};

struct scrub {
	struct tlfs_fs *fs;
	struct tlfs_branch *br;
	struct tlfs_scrub_arg *out;
	struct xarray seen;
	struct page *pages[SCRUB_CHUNK];
	struct span spans[SCRUB_SPANS];
	unsigned int nspans;
	unsigned int items;
	u64 blocks;
	struct tlfs_key last;
	int err;
};

static int scrub_io(struct tlfs_fs *fs, struct page **pages, unsigned int n, u64 at, blk_opf_t op)
{
	struct bio *bio = bio_alloc(fs->sb->s_bdev, n, op, GFP_NOFS);
	unsigned int i;
	int err;

	bio->bi_iter.bi_sector = at << (TLFS_BLOCK_SHIFT - SECTOR_SHIFT);
	for (i = 0; i < n; i++)
		__bio_add_page(bio, pages[i], TLFS_BLOCK_SIZE, 0);
	err = submit_bio_wait(bio);
	bio_put(bio);
	return err;
}

static bool writable(struct tlfs_fs *fs)
{
	return !sb_rdonly(fs->sb) && !READ_ONCE(fs->shutdown);
}

static void check_node(struct scrub *s, u64 bnr, const void *data)
{
	const struct tlfs_node_header *h = data;
	struct tlfs_fs *fs = s->fs;
	void *buf = page_address(s->pages[0]);
	unsigned int copy;

	if (s->err || xa_load(&s->seen, bnr) || xa_load(&fs->dirty, bnr) ||
	    le64_to_cpu(h->generation) > READ_ONCE(fs->committed))
		return;
	s->err = xa_err(xa_store(&s->seen, bnr, xa_mk_value(1), GFP_NOFS));
	s->out->nodes++;
	for (copy = 0; !s->err && copy < fs->node_blocks; copy++) {
		if (!scrub_io(fs, s->pages, 1, bnr + copy, REQ_OP_READ) && !memcmp(buf, data, TLFS_BLOCK_SIZE))
			continue;
		memcpy(buf, data, TLFS_BLOCK_SIZE);
		if (writable(fs) && !scrub_io(fs, s->pages, 1, bnr + copy, REQ_OP_WRITE)) {
			tlfs_err(fs->sb, "block %llu: damaged, rewritten by scrub", bnr + copy);
			atomic64_inc(&fs->node_fixes);
		} else {
			tlfs_err(fs->sb, "block %llu: damaged, cannot rewrite it", bnr + copy);
			s->out->node_failed++;
		}
	}
}

static void scrub_lock(void *ctx, u64 bnr, unsigned int level, enum tlfs_lock_mode mode)
{
	tlfs_bh_ops.locks->lock(((struct scrub *)ctx)->fs, bnr, level, mode);
}

static void scrub_unlock(void *ctx, u64 bnr, unsigned int level, enum tlfs_lock_mode mode)
{
	tlfs_bh_ops.locks->unlock(((struct scrub *)ctx)->fs, bnr, level, mode);
}

static const struct tlfs_lock_ops scrub_locks = { .lock = scrub_lock, .unlock = scrub_unlock };

static int scrub_get(void *ctx, u64 bnr, const void **data, void **handle)
{
	struct scrub *s = ctx;
	int err = tlfs_bh_ops.get(s->fs, bnr, data, handle);

	if (!err)
		check_node(s, bnr, *data);
	return err;
}

static void scrub_put(void *ctx, void *handle)
{
	tlfs_bh_ops.put(((struct scrub *)ctx)->fs, handle);
}

static void scrub_readahead(void *ctx, u64 bnr)
{
	tlfs_bh_ops.readahead(((struct scrub *)ctx)->fs, bnr);
}

static const struct tlfs_block_ops scrub_ops = {
	.get = scrub_get, .put = scrub_put, .readahead = scrub_readahead, .locks = &scrub_locks,
};

static int gather(void *arg, const struct tlfs_key *key, const void *data, u16 size)
{
	const struct tlfs_extent *x = data;
	struct scrub *s = arg;

	s->last = *key;
	if (key->type == TLFS_EXTENT_KEY && size == sizeof(*x) && x->bytenr &&
	    !(le64_to_cpu(x->flags) & TLFS_EXTENT_UNWRITTEN)) {
		s->spans[s->nspans++] = (struct span){ key->objectid, key->offset + 1 - le64_to_cpu(x->blocks),
						       le64_to_cpu(x->bytenr), le64_to_cpu(x->blocks) };
		s->blocks += le64_to_cpu(x->blocks);
	}
	return s->err ?: ++s->items >= SCRUB_ITEMS || s->nspans == SCRUB_SPANS || s->blocks >= SCRUB_BATCH;
}

static bool still_maps(struct scrub *s, u64 ino, u64 block, u64 bnr)
{
	struct tlfs_key after = block ? (struct tlfs_key){ ino, TLFS_EXTENT_KEY, block - 1 } :
					(struct tlfs_key){ ino, TLFS_EXTENT_KEY - 1, ~0ULL }, key;
	struct tlfs_root *root = &s->br->tree.root;
	struct tlfs_extent x;
	u16 size;

	return !tlfs_tree_next(&tlfs_bh_ops, s->fs, root->bnr, root->level, &after, &key, &x, sizeof(x), &size) &&
	       key.objectid == ino && key.type == TLFS_EXTENT_KEY && key.offset + 1 - le64_to_cpu(x.blocks) <= block &&
	       le64_to_cpu(x.bytenr) + block - (key.offset + 1 - le64_to_cpu(x.blocks)) == bnr;
}

static bool damaged(struct scrub *s, u64 bnr)
{
	u64 *sums;
	bool bad;

	if (scrub_io(s->fs, s->pages, 1, bnr, REQ_OP_READ))
		return true;
	sums = tlfs_csum_fetch(s->fs, bnr, 1);
	bad = !IS_ERR(sums) && !tlfs_csum_ok(sums ? *sums : 0, page_address(s->pages[0]));
	if (!IS_ERR(sums))
		kvfree(sums);
	return bad;
}

static void confirm(struct scrub *s, u64 ino, u64 block, u64 bnr)
{
	struct tlfs_scrub_arg *out = s->out;
	bool bad;

	down_read(&s->br->tree.lock);
	bad = still_maps(s, ino, block, bnr) && damaged(s, bnr);
	up_read(&s->br->tree.lock);
	if (!bad)
		return;
	tlfs_err(s->fs->sb, "scrub: data checksum mismatch at block %llu (branch %llu, inode %llu, block %llu)", bnr,
		 s->br->id, ino, block);
	if (out->nbad < TLFS_SCRUB_BAD_MAX)
		out->bad[out->nbad++] = (struct tlfs_scrub_bad){ s->br->id, ino, block, bnr };
	out->data_errors++;
}

static int verify_chunk(struct scrub *s, const struct span *sp, u64 at, unsigned int n)
{
	u64 *sums = tlfs_csum_fetch(s->fs, sp->bytenr + at, n);
	unsigned int i;
	int err;

	if (IS_ERR_OR_NULL(sums))
		return PTR_ERR_OR_ZERO(sums);
	err = scrub_io(s->fs, s->pages, n, sp->bytenr + at, REQ_OP_READ);
	for (i = 0; i < n; i++) {
		if (!(sums[i] & TLFS_CSUM_PRESENT))
			continue;
		s->out->data_blocks++;
		if (err || !tlfs_csum_ok(sums[i], page_address(s->pages[i])))
			confirm(s, sp->ino, sp->first + at + i, sp->bytenr + at + i);
	}
	kvfree(sums);
	return 0;
}

static int verify_spans(struct scrub *s)
{
	unsigned int i;
	int err = 0;

	for (i = 0; !err && i < s->nspans; i++) {
		const struct span *sp = &s->spans[i];
		u64 at;

		for (at = 0; !err && at < sp->count; at += SCRUB_CHUNK)
			err = verify_chunk(s, sp, at, min_t(u64, SCRUB_CHUNK, sp->count - at)) ?:
			      (fatal_signal_pending(current) ? -EINTR : 0);
	}
	s->nspans = 0;
	s->blocks = 0;
	s->items = 0;
	return err;
}

static int scan(struct scrub *s, struct rw_semaphore *lock, struct tlfs_root *root)
{
	int err;

	s->last = (struct tlfs_key){ 0, 0, 0 };
	do {
		down_read(lock);
		err = tlfs_tree_scan(&scrub_ops, s, root->bnr, root->level, &s->last, gather, s);
		up_read(lock);
		err = s->err ?: verify_spans(s) ?: err;
		cond_resched();
	} while (!err);
	return err == -ENOENT ? 0 : err;
}

static int scrub_all(struct scrub *s)
{
	struct tlfs_fs *fs = s->fs;
	struct tlfs_branch *br;
	unsigned long id;
	int err = scan(s, &fs->roots.lock, &fs->roots.root);

	mutex_lock(&fs->branch_lock);
	xa_for_each(&fs->branches, id, br) {
		s->br = br;
		err = err ?: scan(s, &br->tree.lock, &br->tree.root);
	}
	mutex_unlock(&fs->branch_lock);
	return err;
}

static void scrub_free(struct scrub *s)
{
	unsigned int i;

	for (i = 0; i < SCRUB_CHUNK; i++)
		if (s->pages[i])
			__free_page(s->pages[i]);
	xa_destroy(&s->seen);
	kfree(s->out);
	kfree(s);
}

static struct scrub *scrub_new(struct tlfs_fs *fs)
{
	struct scrub *s = kzalloc(sizeof(*s), GFP_KERNEL);
	unsigned int i;
	bool ok;

	if (!s)
		return NULL;
	s->fs = fs;
	xa_init(&s->seen);
	s->out = kzalloc(sizeof(*s->out), GFP_KERNEL);
	ok = s->out;
	for (i = 0; ok && i < SCRUB_CHUNK; i++) {
		s->pages[i] = alloc_page(GFP_KERNEL);
		ok = s->pages[i];
	}
	if (ok)
		return s;
	scrub_free(s);
	return NULL;
}

long tlfs_scrub_ioctl(struct file *file, struct tlfs_scrub_arg __user *arg)
{
	struct tlfs_fs *fs = TLFS_FS(file_inode(file)->i_sb);
	struct scrub *s;
	s64 fixes;
	int err;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	s = scrub_new(fs);
	if (!s)
		return -ENOMEM;
	fixes = atomic64_read(&fs->node_fixes);
	err = scrub_all(s);
	s->out->node_repaired = atomic64_read(&fs->node_fixes) - fixes;
	if (!err && copy_to_user(arg, s->out, sizeof(*s->out)))
		err = -EFAULT;
	scrub_free(s);
	return err;
}
