// SPDX-License-Identifier: GPL-2.0
#include <linux/iomap.h>
#include <linux/pagemap.h>
#include <linux/slab.h>

#include "tlfs.h"
#include "trace.h"

#define DEFRAG_SMALL 64
#define DEFRAG_SPAN_SHIFT 12
#define DEFRAG_SPAN (1ULL << DEFRAG_SPAN_SHIFT)
#define DEFRAG_DELAY (5 * HZ)
#define DEFRAG_BACKOFF_MAX (640 * HZ)
#define DEFRAG_WRITE_MAX (64 << 10)

struct run {
	u64 first;
	u64 next_bytenr;
	unsigned int pieces;
};

static bool movable(struct inode *inode, const struct tlfs_ext *x)
{
	return !(x->flags & TLFS_EXTENT_UNWRITTEN) && !tlfs_packed(x) &&
	       tlfs_sole_owner(TLFS_FS(inode->i_sb), x->bytenr, x->count);
}

static int redirty(struct inode *inode, u64 first, u64 end)
{
	struct address_space *mapping = inode->i_mapping;
	pgoff_t index = first << (TLFS_BLOCK_SHIFT - PAGE_SHIFT), last = (end << (TLFS_BLOCK_SHIFT - PAGE_SHIFT)) - 1;

	while (index <= last) {
		struct folio *folio = read_mapping_folio(mapping, index, NULL);

		if (IS_ERR(folio))
			return PTR_ERR(folio);
		folio_lock(folio);
		if (folio->mapping == mapping)
			folio_mark_dirty(folio);
		index = folio_next_index(folio);
		folio_unlock(folio);
		folio_put(folio);
	}
	return filemap_write_and_wait_range(mapping, first << TLFS_BLOCK_SHIFT, (end << TLFS_BLOCK_SHIFT) - 1);
}

static int rewrite(struct inode *inode, u64 first, u64 end)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	struct tlfs_inode *ti = TLFS_I(inode);
	u64 start, got;
	int err = tlfs_reserve_run(fs, end - first, &start, &got);

	if (err)
		return err == -ENOSPC ? 0 : err;
	ti->defrag_first = first;
	ti->defrag_bnr = start;
	WRITE_ONCE(ti->defrag_end, first + got);
	err = redirty(inode, first, end);
	WRITE_ONCE(ti->defrag_end, 0);
	tlfs_unreserve(fs, start, got);
	return err;
}

bool tlfs_defrag_owns(struct inode *inode, u64 first, u64 bytenr)
{
	struct tlfs_inode *ti = TLFS_I(inode);

	return first >= ti->defrag_first && first < READ_ONCE(ti->defrag_end) &&
	       bytenr == ti->defrag_bnr + first - ti->defrag_first;
}

int tlfs_op_relocate(struct tlfs_op *op, struct inode *inode, u64 first, u64 end, u64 bytenr)
{
	u64 shift = bytenr - first;

	atomic64_inc(&TLFS_I(inode)->map_seq);
	while (first < end) {
		struct tlfs_ext x;
		u64 hi;
		int err = tlfs_find_extent(op->br, op, inode->i_ino, first, &x);

		if (!err && x.first > first)
			err = -EUCLEAN;
		if (err)
			return err == -ENOENT ? -EUCLEAN : err;
		hi = min(x.first + x.count, end);
		err = tlfs_op_take(op, &x.key) ?: tlfs_ref_range(op->fs, x.bytenr + first - x.first, hi - first, -1);
		if (!err && x.first < first)
			err = tlfs_put_extent(op, inode->i_ino, x.first, first - x.first, x.bytenr, x.flags);
		if (!err)
			err = tlfs_put_extent(op, inode->i_ino, first, hi - first, first + shift, x.flags);
		if (!err && x.first + x.count > hi)
			err = tlfs_put_extent(op, inode->i_ino, hi, x.first + x.count - hi, x.bytenr + hi - x.first,
					      x.flags);
		if (err)
			return err;
		first = hi;
	}
	return 0;
}

bool tlfs_defrag_map(struct inode *inode, u64 pos, struct iomap *map)
{
	struct tlfs_inode *ti = TLFS_I(inode);
	u64 block = pos >> TLFS_BLOCK_SHIFT, end = READ_ONCE(ti->defrag_end);

	if (block < ti->defrag_first || block >= end)
		return false;
	map->type = IOMAP_MAPPED;
	map->flags = 0;
	map->bdev = inode->i_sb->s_bdev;
	map->offset = block << TLFS_BLOCK_SHIFT;
	map->addr = (ti->defrag_bnr + block - ti->defrag_first) << TLFS_BLOCK_SHIFT;
	map->length = (end - block) << TLFS_BLOCK_SHIFT;
	return true;
}

static int flush(struct inode *inode, struct run *r, u64 end, u64 *moved)
{
	bool scattered = r->pieces > 1 && (end - r->first) / r->pieces < DEFRAG_SMALL;
	int err = scattered ? rewrite(inode, r->first, end) : 0;

	if (scattered && !err)
		*moved += end - r->first;
	*r = (struct run){ end, 0, 0 };
	return err;
}

static int scan(struct inode *inode, u64 from, u64 to, u64 *moved)
{
	u64 b = from, end = min_t(u64, to, DIV_ROUND_UP(i_size_read(inode), TLFS_BLOCK_SIZE));
	struct run r = { from, 0, 0 };
	int err = b < end ? filemap_write_and_wait_range(inode->i_mapping, b << TLFS_BLOCK_SHIFT,
							 (end << TLFS_BLOCK_SHIFT) - 1) : 0;

	while (!err && b < end) {
		struct tlfs_ext x;
		u64 stop;

		err = tlfs_file_extent(inode, b, &x);
		if (err == -ENOENT) {
			err = 0;
			break;
		}
		if (err)
			break;
		if (x.first > b || !movable(inode, &x)) {
			stop = x.first > b ? x.first : min(end, x.first + x.count);
			err = flush(inode, &r, b, moved);
			b = r.first = stop;
			continue;
		}
		stop = min(end, x.first + x.count);
		if (stop - r.first > DEFRAG_SPAN)
			err = flush(inode, &r, b, moved);
		if (x.bytenr + b - x.first != r.next_bytenr)
			r.pieces++;
		r.next_bytenr = x.bytenr + stop - x.first;
		b = stop;
		if (!err && fatal_signal_pending(current))
			err = -EINTR;
	}
	return err ?: flush(inode, &r, min(b, end), moved);
}

static int scan_spans(struct inode *inode, u64 *moved)
{
	struct xarray *spans = &TLFS_I(inode)->defrag_spans;
	unsigned long w;
	void *entry;
	int err = 0;

	xa_for_each(spans, w, entry) {
		xa_erase(spans, w);
		if (!err)
			err = scan(inode, (u64)w << DEFRAG_SPAN_SHIFT, ((u64)w + 1) << DEFRAG_SPAN_SHIFT, moved);
	}
	return err;
}

static bool defraggable(struct inode *inode)
{
	return S_ISREG(inode->i_mode) && !TLFS_I(inode)->inlined && !IS_SWAPFILE(inode) && !tlfs_in_place(inode) &&
	       !tlfs_compress_set(inode);
}

static int defrag(struct inode *inode, bool whole, u64 *moved)
{
	u64 start;
	int err = 0;

	*moved = 0;
	if (!defraggable(inode)) {
		xa_destroy(&TLFS_I(inode)->defrag_spans);
		return 0;
	}
	start = TLFS_TRACE_START(tlfs_defrag_file);
	filemap_invalidate_lock(inode->i_mapping);
	if (!mapping_writably_mapped(inode->i_mapping))
		err = whole ? scan(inode, 0, U64_MAX, moved) : scan_spans(inode, moved);
	filemap_invalidate_unlock(inode->i_mapping);
	trace_tlfs_defrag_file(inode->i_sb->s_dev, inode->i_ino, *moved, err, start);
	return err;
}

int tlfs_defrag_file(struct inode *inode)
{
	u64 moved;

	return defrag(inode, true, &moved);
}

static void note_spans(struct tlfs_inode *ti, loff_t pos, size_t len)
{
	unsigned long w = pos >> (TLFS_BLOCK_SHIFT + DEFRAG_SPAN_SHIFT);
	unsigned long last = (pos + len - 1) >> (TLFS_BLOCK_SHIFT + DEFRAG_SPAN_SHIFT);

	for (; w <= last; w++)
		if (!xa_load(&ti->defrag_spans, w))
			xa_store(&ti->defrag_spans, w, xa_mk_value(1), GFP_NOFS);
}

void tlfs_defrag_written(struct inode *inode, loff_t pos, size_t len)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	struct tlfs_inode *ti = TLFS_I(inode);
	bool scattered = pos != ti->defrag_last && pos + len <= i_size_read(inode);
	unsigned long due, held;

	ti->defrag_last = pos + len;
	if (!scattered || !len || len > DEFRAG_WRITE_MAX)
		return;
	note_spans(ti, pos, len);
	if (!list_empty_careful(&ti->defrag_link))
		return;
	spin_lock(&fs->defrag_lock);
	if (!fs->defrag_closed && list_empty(&ti->defrag_link)) {
		due = jiffies + DEFRAG_DELAY;
		held = ti->defrag_done + ti->defrag_backoff;
		ti->defrag_due = time_after(held, due) ? held : due;
		list_add_tail(&ti->defrag_link, &fs->defrag_list);
		queue_delayed_work(system_unbound_wq, &fs->defrag_work, DEFRAG_DELAY);
	}
	spin_unlock(&fs->defrag_lock);
}

static void back_off(struct tlfs_inode *ti, u64 moved)
{
	unsigned long now = jiffies;

	if (!moved)
		return;
	ti->defrag_backoff = time_before(now, ti->defrag_done + 2 * ti->defrag_backoff) ?
				     min_t(unsigned long, 2 * ti->defrag_backoff, DEFRAG_BACKOFF_MAX) :
				     DEFRAG_DELAY;
	ti->defrag_done = now;
}

static struct tlfs_inode *take_due(struct tlfs_fs *fs)
{
	struct tlfs_inode *ti;
	unsigned long next = 0;
	bool waiting = false;

	list_for_each_entry(ti, &fs->defrag_list, defrag_link) {
		if (fs->defrag_closed || time_after_eq(jiffies, ti->defrag_due)) {
			list_del_init(&ti->defrag_link);
			return ti;
		}
		if (!waiting || time_before(ti->defrag_due, next))
			next = ti->defrag_due;
		waiting = true;
	}
	if (waiting)
		queue_delayed_work(system_unbound_wq, &fs->defrag_work,
				   time_after(next, jiffies) ? min_t(unsigned long, next - jiffies, DEFRAG_DELAY) : 0);
	return NULL;
}

void tlfs_defrag_work(struct work_struct *work)
{
	struct tlfs_fs *fs = container_of(to_delayed_work(work), struct tlfs_fs, defrag_work);
	struct tlfs_inode *ti;
	struct inode *inode;
	u64 moved;

	for (;;) {
		spin_lock(&fs->defrag_lock);
		ti = take_due(fs);
		inode = ti ? igrab(&ti->vfs) : NULL;
		spin_unlock(&fs->defrag_lock);
		if (!ti)
			return;
		if (!inode)
			continue;
		inode_lock(inode);
		if (!READ_ONCE(fs->defrag_closed) && !defrag(inode, false, &moved))
			back_off(ti, moved);
		inode_unlock(inode);
		iput(inode);
	}
}

void tlfs_defrag_release(struct inode *inode)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);

	xa_destroy(&TLFS_I(inode)->defrag_spans);
	if (list_empty_careful(&TLFS_I(inode)->defrag_link))
		return;
	spin_lock(&fs->defrag_lock);
	list_del_init(&TLFS_I(inode)->defrag_link);
	spin_unlock(&fs->defrag_lock);
}

void tlfs_defrag_init(struct tlfs_fs *fs)
{
	spin_lock_init(&fs->defrag_lock);
	INIT_LIST_HEAD(&fs->defrag_list);
	INIT_DELAYED_WORK(&fs->defrag_work, tlfs_defrag_work);
}

void tlfs_defrag_close(struct tlfs_fs *fs)
{
	spin_lock(&fs->defrag_lock);
	fs->defrag_closed = true;
	spin_unlock(&fs->defrag_lock);
	mod_delayed_work(system_unbound_wq, &fs->defrag_work, 0);
	flush_delayed_work(&fs->defrag_work);
}

long tlfs_defrag_ioctl(struct file *file)
{
	struct inode *inode = file_inode(file);
	int err;

	if (!(file->f_mode & FMODE_WRITE) && !inode_owner_or_capable(file_mnt_idmap(file), inode))
		return -EPERM;
	if (!S_ISREG(inode->i_mode))
		return -EINVAL;
	inode_lock(inode);
	err = tlfs_defrag_file(inode);
	inode_unlock(inode);
	return err;
}
