// SPDX-License-Identifier: GPL-2.0
#include <linux/bio.h>
#include <linux/crc32c.h>
#include <linux/highmem.h>

#include "log.h"

#define GROUP_MASK ((u64)TLFS_CSUM_PER_ITEM - 1)
#define PRESENT (1UL << 32)
#define CLEARED (1UL << 33)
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
	if (xa_is_err(xa_store(&fs->csums, bnr, xa_mk_value(value), GFP_NOFS)))
		tlfs_abort(fs, -ENOMEM);
}

void tlfs_csum_written(struct tlfs_fs *fs, struct bio *bio, u64 bnr, u64 count, bool keep)
{
	struct folio_iter fi;
	u64 done = 0;

	if (!fs->data_csum)
		return;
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
	int err = tlfs_tree_lookup(&tlfs_bh_ops, fs, fs->roots.root.bnr, fs->roots.root.level, &key, it,
				   sizeof(*it), &size);

	if (err == -ENOENT)
		memset(it, 0, sizeof(*it));
	else if (!err && size != sizeof(*it))
		err = -EUCLEAN;
	return err;
}

static int stored(struct tlfs_fs *fs, u64 bnr, u32 *crc)
{
	void *entry = xa_load(&fs->csums, bnr);
	unsigned int slot = bnr & GROUP_MASK;
	struct tlfs_csum_item it;
	int err;

	if (entry) {
		*crc = (u32)xa_to_value(entry);
		return xa_to_value(entry) & PRESENT ? 0 : -ENOENT;
	}
	err = load_group(fs, bnr, &it);
	if (err)
		return err;
	if (!(le64_to_cpu(it.present) & (1ULL << slot)))
		return -ENOENT;
	*crc = le32_to_cpu(it.crc[slot]);
	return 0;
}

bool tlfs_csum_absent(struct tlfs_fs *fs, u64 bnr, u64 count)
{
	u64 b;
	u32 crc;
	int found = -ENOENT;

	if (!fs->data_csum)
		return true;
	down_read(&fs->roots.lock);
	for (b = bnr; b < bnr + count && found == -ENOENT; b++)
		found = stored(fs, b, &crc);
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

int tlfs_csum_verify(struct tlfs_fs *fs, struct folio *folio, size_t offset, size_t length, u64 bnr)
{
	size_t off;
	int err = 0;

	if (!fs->data_csum)
		return 0;
	down_read(&fs->roots.lock);
	for (off = 0; !err && off < length; off += TLFS_BLOCK_SIZE, bnr++) {
		u32 want;
		int found = stored(fs, bnr, &want);

		if (found == -ENOENT)
			continue;
		if (found)
			err = found;
		else if (block_crc(folio, offset + off) != want)
			err = -EIO;
		if (err == -EIO)
			tlfs_err(fs->sb, "data checksum mismatch at block %llu (inode %llu, offset %llu)", bnr,
				 (u64)folio->mapping->host->i_ino, folio_pos(folio) + offset + off);
	}
	up_read(&fs->roots.lock);
	return err;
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
	unsigned long index = bnr;
	unsigned int n = 0;
	u64 start = bnr;
	void *entry;
	u32 *crc;

	if (!fs->data_csum)
		return 0;
	crc = kmalloc_array(LOG_CSUMS, sizeof(*crc), GFP_NOFS);
	if (!crc)
		return -ENOMEM;
	xa_for_each_range(&fs->csums, index, entry, bnr, bnr + count - 1) {
		if (!(xa_to_value(entry) & PRESENT))
			continue;
		if (n && (index != start + n || n == LOG_CSUMS)) {
			log_run(w, ino, start, crc, n);
			n = 0;
		}
		if (!n)
			start = index;
		crc[n++] = (u32)xa_to_value(entry);
	}
	log_run(w, ino, start, crc, n);
	kfree(crc);
	return w->err;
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
