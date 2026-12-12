// SPDX-License-Identifier: GPL-2.0
#include <linux/bio.h>
#include <linux/crc32c.h>
#include <linux/highmem.h>
#include <linux/sched/mm.h>

#include "log.h"

#define GROUP_MASK ((u64)TLFS_CSUM_PER_ITEM - 1)
#define LEAF_BLOCKS (8 * (GROUP_MASK + 1))
#define PRESENT TLFS_CSUM_PRESENT
#define CLEARED (1UL << 33)
#define UNLOGGED XA_MARK_0
#define LOG_CSUMS                                                                                         \
	((TLFS_BLOCK_SIZE - sizeof(struct tlfs_log_block) - sizeof(struct tlfs_log_record) -               \
	  sizeof(struct tlfs_log_csum)) / sizeof(__le32))

static struct tlfs_key group_key(u64 bnr)
{
	return (struct tlfs_key){ TLFS_CSUM_OBJECTID, TLFS_CSUM_KEY, bnr & ~GROUP_MASK };
}

static u32 block_crc(struct folio *folio, size_t offset)
{
	void *p = kmap_local_folio(folio, offset);
	u32 crc = crc32c(~0, p, TLFS_BLOCK_SIZE);

	kunmap_local(p);
	return crc;
}

static void note(struct tlfs_fs *fs, u64 bnr, unsigned long value)
{
	void *old;

	xa_lock(&fs->csums);
	old = __xa_store(&fs->csums, bnr, xa_mk_value(value), GFP_NOFS);
	if (!xa_is_err(old) && (value & PRESENT))
		__xa_set_mark(&fs->csums, bnr, UNLOGGED);
	else if (!xa_is_err(old))
		__xa_clear_mark(&fs->csums, bnr, UNLOGGED);
	xa_unlock(&fs->csums);
	if (xa_is_err(old))
		tlfs_abort(fs, -ENOMEM);
}

static void owe(struct tlfs_fs *fs, u64 bnr, u64 count)
{
	u64 first;

	for (first = round_down(bnr, LEAF_BLOCKS); first < bnr + count; first += LEAF_BLOCKS) {
		unsigned long i = first;

		if (!xa_find(&fs->csums, &i, first + LEAF_BLOCKS - 1, XA_PRESENT))
			tlfs_debt(fs, tlfs_leaf_blocks(fs));
	}
}

void tlfs_csum_buf(struct tlfs_fs *fs, const void *buf, u64 bnr, u64 count)
{
	u64 i;

	if (fs->data_csum)
		owe(fs, bnr, count);
	for (i = 0; fs->data_csum && i < count; i++)
		note(fs, bnr + i, PRESENT | crc32c(~0, buf + i * TLFS_BLOCK_SIZE, TLFS_BLOCK_SIZE));
}

void tlfs_csum_written(struct tlfs_fs *fs, struct bio *bio, u64 bnr, u64 count, bool keep)
{
	struct folio_iter fi;
	u64 done = 0;

	if (!fs->data_csum)
		return;
	owe(fs, bnr, count);
	if (!keep) {
		for (; done < count; done++)
			note(fs, bnr + done, CLEARED);
		return;
	}
	bio_for_each_folio_all(fi, bio) {
		size_t off;

		for (off = 0; off < fi.length && done < count; off += TLFS_BLOCK_SIZE, done++)
			note(fs, bnr + done, PRESENT | block_crc(fi.folio, fi.offset + off));
	}
}

static int load_group(struct tlfs_fs *fs, u64 bnr, struct tlfs_csum_item *it)
{
	struct tlfs_key key = group_key(bnr);
	u16 size;
	int err = tlfs_tree_lookup_near(&tlfs_node_ops, fs, fs->roots.root.bnr, fs->roots.root.level, &key, it,
					sizeof(*it), &size);

	if (err == -ENOENT)
		memset(it, 0, sizeof(*it));
	else if (!err && size != sizeof(*it))
		err = -EUCLEAN;
	return err;
}

struct group_cache {
	u64 group;
	int err;
	struct tlfs_csum_item it;
};

static int stored(struct tlfs_fs *fs, struct group_cache *g, u64 bnr, u32 *crc)
{
	void *entry = xa_load(&fs->csums, bnr);
	unsigned int slot = bnr & GROUP_MASK;

	if (entry) {
		*crc = (u32)xa_to_value(entry);
		return xa_to_value(entry) & PRESENT ? 0 : -ENOENT;
	}
	if (g->group != (bnr & ~GROUP_MASK)) {
		g->group = bnr & ~GROUP_MASK;
		g->err = load_group(fs, bnr, &g->it);
	}
	if (g->err && g->err != -ENOENT)
		return g->err;
	if (!(le64_to_cpu(g->it.present) & (1ULL << slot)))
		return -ENOENT;
	*crc = le32_to_cpu(g->it.crc[slot]);
	return 0;
}

bool tlfs_csum_absent(struct tlfs_fs *fs, u64 bnr, u64 count)
{
	struct group_cache g = { .group = U64_MAX };
	u64 b;
	u32 crc;
	int found = -ENOENT;

	if (!fs->data_csum)
		return true;
	down_read(&fs->roots.lock);
	for (b = bnr; b < bnr + count && found == -ENOENT; b++)
		found = stored(fs, &g, b, &crc);
	up_read(&fs->roots.lock);
	return found == -ENOENT;
}

static void retire(struct tlfs_fs *fs, u64 bnr)
{
	note(fs, bnr, CLEARED);
}

void tlfs_csum_forget(struct tlfs_fs *fs, u64 bnr)
{
	if (fs->data_csum)
		xa_erase(&fs->csums, bnr);
}

u64 *tlfs_csum_fetch(struct tlfs_fs *fs, u64 bnr, unsigned int count)
{
	struct group_cache g = { .group = U64_MAX };
	unsigned int nofs, i;
	bool any = false;
	u64 *sums;
	int err = 0;

	if (!fs->data_csum)
		return NULL;
	nofs = memalloc_nofs_save();
	sums = kvmalloc_array(count, sizeof(*sums), GFP_KERNEL);
	memalloc_nofs_restore(nofs);
	if (!sums)
		return ERR_PTR(-ENOMEM);
	down_read(&fs->roots.lock);
	for (i = 0; !err && i < count; i++) {
		u32 crc;
		int found = stored(fs, &g, bnr + i, &crc);

		sums[i] = found ? 0 : PRESENT | crc;
		any |= !found;
		if (found && found != -ENOENT)
			err = found;
	}
	up_read(&fs->roots.lock);
	if (err || !any)
		kvfree(sums);
	return err ? ERR_PTR(err) : any ? sums : NULL;
}

bool tlfs_csum_ok(u64 sum, const void *block)
{
	return !(sum & PRESENT) || crc32c(~0, block, TLFS_BLOCK_SIZE) == (u32)sum;
}

int tlfs_csum_check(struct tlfs_fs *fs, const u64 *sums, struct folio *folio, size_t offset, size_t length,
		    u64 bnr, unsigned int first)
{
	size_t off;

	for (off = 0; sums && off < length; off += TLFS_BLOCK_SIZE, first++, bnr++) {
		if (!(sums[first] & PRESENT) || block_crc(folio, offset + off) == (u32)sums[first])
			continue;
		tlfs_err(fs->sb, "data checksum mismatch at block %llu (inode %llu, offset %llu)", bnr,
			 (u64)folio->mapping->host->i_ino, folio_pos(folio) + offset + off);
		return -EIO;
	}
	return 0;
}

static int save_group(struct tlfs_fs *fs, u64 group)
{
	struct tlfs_key key = group_key(group);
	struct tlfs_csum_item it;
	unsigned long index = group;
	void *entry;
	int err = load_group(fs, group, &it);
	bool had = !err;

	if (err && err != -ENOENT)
		return err;
	xa_for_each_range(&fs->csums, index, entry, group, group + GROUP_MASK) {
		unsigned long v = xa_to_value(entry);
		u64 bit = 1ULL << (index & GROUP_MASK);

		if (v & PRESENT) {
			it.present |= cpu_to_le64(bit);
			it.crc[index & GROUP_MASK] = cpu_to_le32((u32)v);
		} else {
			it.present &= ~cpu_to_le64(bit);
		}
		xa_erase(&fs->csums, index);
	}
	if (it.present)
		return tlfs_tree_put(&tlfs_tx_ops, fs, fs->generation, &fs->roots.root, &key, &it, sizeof(it), true);
	return had ? tlfs_tree_delete(&tlfs_tx_ops, fs, fs->generation, &fs->roots.root, &key) : 0;
}

static void log_run(struct log_writer *w, u64 ino, u64 bnr, const u32 *crc, unsigned int n)
{
	struct tlfs_log_csum *rec = n ? tlfs_log_add(w, TLFS_LOG_CSUM, ino, struct_size(rec, crc, n)) : NULL;
	unsigned int i;

	if (!rec)
		return;
	rec->bytenr = cpu_to_le64(bnr);
	for (i = 0; i < n; i++)
		rec->crc[i] = cpu_to_le32(crc[i]);
}

int tlfs_csum_log(struct tlfs_fs *fs, struct log_writer *w, u64 ino, u64 bnr, u64 count)
{
	XA_STATE(xas, &fs->csums, bnr);
	unsigned long index;
	unsigned int n = 0;
	u64 start = bnr;
	void *entry;
	u32 *crc;

	if (!fs->data_csum)
		return 0;
	crc = kmalloc_array(LOG_CSUMS, sizeof(*crc), GFP_NOFS);
	if (!crc)
		return -ENOMEM;
	rcu_read_lock();
	xas_for_each_marked(&xas, entry, bnr + count - 1, UNLOGGED) {
		if (xas_retry(&xas, entry) || !(xa_to_value(entry) & PRESENT))
			continue;
		index = xas.xa_index;
		if (n && (index != start + n || n == LOG_CSUMS)) {
			xas_pause(&xas);
			rcu_read_unlock();
			log_run(w, ino, start, crc, n);
			rcu_read_lock();
			n = 0;
		}
		if (!n)
			start = index;
		crc[n++] = (u32)xa_to_value(entry);
	}
	rcu_read_unlock();
	log_run(w, ino, start, crc, n);
	kfree(crc);
	return w->err;
}

void tlfs_csum_logged(struct tlfs_fs *fs, const struct tlfs_log_record *rec)
{
	const struct tlfs_log_csum *x = (const void *)(rec + 1);
	unsigned int n = (le16_to_cpu(rec->len) - sizeof(*x)) / sizeof(__le32), i;
	u64 bnr = le64_to_cpu(x->bytenr);

	for (i = 0; i < n; i++) {
		void *v = xa_mk_value(PRESENT | le32_to_cpu(x->crc[i]));

		xa_lock(&fs->csums);
		if (xa_load(&fs->csums, bnr + i) == v)
			__xa_clear_mark(&fs->csums, bnr + i, UNLOGGED);
		xa_unlock(&fs->csums);
	}
}

int tlfs_csum_replay(struct tlfs_fs *fs, const struct tlfs_log_record *rec)
{
	const struct tlfs_log_csum *x = (const void *)(rec + 1);
	u16 len = le16_to_cpu(rec->len);
	unsigned int i;

	if (len < sizeof(*x) || (len - sizeof(*x)) % sizeof(__le32))
		return -EUCLEAN;
	for (i = 0; i < (len - sizeof(*x)) / sizeof(__le32); i++)
		note(fs, le64_to_cpu(x->bytenr) + i, PRESENT | le32_to_cpu(x->crc[i]));
	return 0;
}

int tlfs_csum_save(struct tlfs_fs *fs)
{
	unsigned long index = 0;
	void *entry;
	int err = 0;

	if (!fs->data_csum)
		return 0;
	tlfs_for_each_pinned(fs, retire);
	down_write(&fs->roots.lock);
	while (!err && (entry = xa_find(&fs->csums, &index, ULONG_MAX, XA_PRESENT)))
		err = save_group(fs, index & ~GROUP_MASK);
	up_write(&fs->roots.lock);
	return err;
}

void tlfs_csum_free(struct tlfs_fs *fs)
{
	xa_destroy(&fs->csums);
}
