// SPDX-License-Identifier: GPL-2.0
#include <linux/backing-dev.h>
#include <linux/blkdev.h>
#include <linux/module.h>
#include <linux/slab.h>

#include "tlfs.h"

#define PER TLFS_RC_PER_PAGE
#define DIRTY XA_MARK_0
#define RETIRING XA_MARK_1
#define EVICT_SCAN 64
static unsigned int rc_cache_pages = 4096;
module_param(rc_cache_pages, uint, 0644);
MODULE_PARM_DESC(rc_cache_pages, "refcount pages kept in memory before clean ones are evicted");

struct rc_page {
	struct rcu_head rcu;
	u32 count[PER];
	DECLARE_BITMAP(fresh, PER);
	DECLARE_BITMAP(pinned, PER);
	DECLARE_BITMAP(retiring, PER);
	DECLARE_BITMAP(reserved, PER);
	DECLARE_BITMAP(logged, PER);
	DECLARE_BITMAP(busy, PER);
	DECLARE_BITMAP(whole, PER / TLFS_NODE_SPAN);
	u16 spans;
	u8 slot;
};

static bool usable(const struct rc_page *rp, u32 i)
{
	return !rp->count[i] && !test_bit(i, rp->pinned) && !test_bit(i, rp->retiring) && !test_bit(i, rp->reserved);
}

static bool span_free(const struct tlfs_fs *fs, const struct rc_page *rp, u64 p, u32 s)
{
	u32 nb = fs->node_blocks, i = s * nb, k;
	u64 first = p * PER + i;

	if (first < fs->data_start || first + nb > fs->total_blocks)
		return false;
	for (k = 0; k < nb; k++)
		if (!usable(rp, i + k))
			return false;
	return true;
}

static void set_span(struct tlfs_fs *fs, struct rc_page *rp, u32 s, bool whole)
{
	if (whole == test_bit(s, rp->whole))
		return;
	if (whole) {
		set_bit(s, rp->whole);
		rp->spans++;
		fs->free_spans++;
	} else {
		clear_bit(s, rp->whole);
		rp->spans--;
		fs->free_spans--;
	}
}

static void span_fix(struct tlfs_fs *fs, struct rc_page *rp, u64 b)
{
	u32 s = b % PER / fs->node_blocks;

	set_span(fs, rp, s, span_free(fs, rp, b / PER, s));
}

static void page_spans(struct tlfs_fs *fs, struct rc_page *rp, u64 p)
{
	u32 s;

	for (s = 0; s < PER / fs->node_blocks; s++)
		set_span(fs, rp, s, span_free(fs, rp, p, s));
}

static bool span_whole(const struct tlfs_fs *fs, const struct rc_page *rp, u32 i)
{
	return test_bit(i / fs->node_blocks, rp->whole);
}

#define BACKED_RSV ((512L << 20) / TLFS_BLOCK_SIZE)

static u64 spans_wanted(struct tlfs_fs *fs, u64 extra, u64 keep)
{
	u64 used = max_t(s64, atomic64_read(&fs->may_use), 0);

	return DIV_ROUND_UP(used + extra + min_t(u64, keep, BACKED_RSV), fs->node_blocks);
}

static bool spare_span(struct tlfs_fs *fs)
{
	return fs->free_spans > spans_wanted(fs, 0, fs->reserve_blocks);
}

static void set_count(struct rc_page *rp, u32 i, u32 count)
{
	WRITE_ONCE(rp->count[i], count);
	if (count)
		set_bit(i, rp->busy);
	else
		clear_bit(i, rp->busy);
}

static void opened(struct tlfs_fs *fs, u64 p)
{
	xa_erase(&fs->rc_full, p);
}

static struct rc_page *read_page(struct tlfs_fs *fs, u64 p, bool suspect, int *err)
{
	struct buffer_head *s0 = sb_bread(fs->sb, tlfs_rc_slot(&fs->rc_map, p, 0));
	struct buffer_head *s1 = sb_bread(fs->sb, tlfs_rc_slot(&fs->rc_map, p, 1));
	struct rc_page *rp = NULL;
	bool rewrite = false;
	int best = -EIO;
	u64 i;

	if (s0 && s1)
		best = tlfs_rc_choose(s0->b_data, s1->b_data, p, fs->fsid, fs->committed, suspect, fs->committed + 1,
				      &rewrite);
	if (best >= 0)
		rp = kzalloc_obj(struct rc_page, GFP_NOFS);
	if (rp) {
		if (best != TLFS_RC_EMPTY)
			for (i = 0; i < PER; i++)
				set_count(rp, i, le32_to_cpu(((const struct tlfs_rc_page *)(best ? s1 : s0)->b_data)->count[i]));
		rp->slot = best == 0 ? 0 : 1;
		if (xa_is_err(xa_store(&fs->rc_cache, p, rp, GFP_NOFS))) {
			kfree(rp);
			rp = NULL;
			best = -ENOMEM;
		} else {
			if (best == TLFS_RC_EMPTY && p * PER >= fs->data_start && (p + 1) * PER <= fs->total_blocks) {
				bitmap_fill(rp->whole, PER / fs->node_blocks);
				rp->spans = PER / fs->node_blocks;
				fs->free_spans += rp->spans;
			} else {
				page_spans(fs, rp, p);
			}
			fs->rc_cached++;
			if (rewrite)
				xa_set_mark(&fs->rc_cache, p, DIRTY);
		}
	} else if (best >= 0) {
		best = -ENOMEM;
	}
	brelse(s0);
	brelse(s1);
	if (best < 0) {
		tlfs_err(fs->sb, "refcount page %llu: cannot load (%d)", p, best);
		*err = best;
	}
	return rp;
}

#define READ_AHEAD 16

static void read_ahead(struct tlfs_fs *fs, u64 p)
{
	u64 q;

	for (q = p + 1; q <= p + READ_AHEAD && q < fs->rc_map.pages; q++)
		if (!xa_load(&fs->rc_cache, q)) {
			sb_breadahead(fs->sb, tlfs_rc_slot(&fs->rc_map, q, 0));
			sb_breadahead(fs->sb, tlfs_rc_slot(&fs->rc_map, q, 1));
		}
}

static struct rc_page *page_of(struct tlfs_fs *fs, u64 b, u32 *i, int *err)
{
	struct rc_page *rp = xa_load(&fs->rc_cache, b / PER);

	*i = b % PER;
	if (rp)
		return rp;
	read_ahead(fs, b / PER);
	return read_page(fs, b / PER, false, err);
}

static bool spans_short(struct tlfs_fs *fs, u64 want)
{
	u64 wanted = spans_wanted(fs, want, 0), tried;
	int err = 0;
	u32 i;

	for (tried = 0; fs->free_spans < wanted && tried < fs->rc_map.pages; tried++) {
		u64 p = fs->span_cursor++ % fs->rc_map.pages;

		if (!xa_load(&fs->rc_cache, p) && !page_of(fs, p * PER, &i, &err))
			break;
	}
	return fs->free_spans < wanted;
}

static void touch(struct tlfs_fs *fs, u64 b)
{
	xa_set_mark(&fs->rc_cache, b / PER, DIRTY);
}

static int load_suspects(struct tlfs_fs *fs)
{
	u64 first = 0, count = 0, i, p;
	bool all = false;
	int err = 0;

	for (i = 0; i < TLFS_INTENT_BLOCKS && !err; i++) {
		struct buffer_head *bh = sb_bread(fs->sb, TLFS_INTENT(fs->rc_pages) + i);
		const struct tlfs_intent *rec;
		u32 r;

		if (!bh)
			return -EIO;
		rec = (const struct tlfs_intent *)bh->b_data;
		if (tlfs_intent_valid(rec, fs->fsid, fs->committed + 1)) {
			fs->generation = max(fs->generation, fs->committed + 2);
			all |= le32_to_cpu(rec->flags) & TLFS_INTENT_ALL;
			for (r = 0; r < le32_to_cpu(rec->nranges) && !err; r++) {
				first = le64_to_cpu(rec->range[r].first);
				count = le64_to_cpu(rec->range[r].count);
				for (p = first; p < first + count && p < fs->rc_map.pages && !err; p++)
					if (!xa_load(&fs->rc_cache, p))
						read_page(fs, p, true, &err);
			}
		}
		brelse(bh);
	}
	for (p = 0; all && p < fs->rc_map.pages && !err; p++)
		if (!xa_load(&fs->rc_cache, p))
			read_page(fs, p, true, &err);
	return err;
}

static void set_reserve(struct tlfs_fs *fs)
{
	fs->reserve_blocks = min(max_t(u64, 256 * fs->node_blocks, fs->total_blocks / 64), fs->total_blocks / 2);
}

static int read_raw(void *ctx, u64 bnr, void *buf)
{
	struct buffer_head *bh = sb_bread(((struct tlfs_fs *)ctx)->sb, bnr);

	if (!bh)
		return -EIO;
	memcpy(buf, bh->b_data, TLFS_BLOCK_SIZE);
	brelse(bh);
	return 0;
}

int tlfs_space_load(struct tlfs_fs *fs)
{
	int err = tlfs_rc_map_load(read_raw, fs, &fs->super, fs->fsid, &fs->rc_map);

	if (err) {
		tlfs_err(fs->sb, "refcount regions: cannot load (%d)", err);
		return err;
	}
	fs->free_blocks = le64_to_cpu(fs->super.free_blocks);
	fs->alloc_hint = fs->data_start;
	set_reserve(fs);
	return load_suspects(fs);
}

int tlfs_space_grow(struct tlfs_fs *fs, u64 blocks, u64 at, u64 pages)
{
	u64 used = pages ? TLFS_REGION_BLOCKS(pages) : 0, b;
	struct rc_page *rp;
	int err = 0;
	u32 i;

	mutex_lock(&fs->alloc_lock);
	if (pages)
		err = tlfs_rc_map_add(&fs->rc_map, pages, at);
	for (b = at; !err && b < at + used; b++) {
		rp = page_of(fs, b, &i, &err);
		if (rp) {
			set_count(rp, i, 1);
			span_fix(fs, rp, b);
			touch(fs, b);
		}
	}
	if (!err) {
		u64 last = (fs->total_blocks - 1) / PER;

		opened(fs, last);
		fs->free_blocks += blocks - fs->total_blocks - used;
		WRITE_ONCE(fs->total_blocks, blocks);
		set_reserve(fs);
		rp = xa_load(&fs->rc_cache, last);
		if (rp)
			page_spans(fs, rp, last);
	}
	mutex_unlock(&fs->alloc_lock);
	if (err)
		tlfs_abort(fs, err);
	return err;
}

void tlfs_space_audit(struct tlfs_fs *fs)
{
	struct rc_page *rp;
	unsigned long p;
	u64 total = 0;
	u32 s;

	mutex_lock(&fs->alloc_lock);
	xa_for_each(&fs->rc_cache, p, rp) {
		for (s = 0; s < PER / fs->node_blocks; s++)
			WARN_ON_ONCE(test_bit(s, rp->whole) != span_free(fs, rp, p, s));
		WARN_ON_ONCE(rp->spans != bitmap_weight(rp->whole, PER / fs->node_blocks));
		total += rp->spans;
	}
	WARN_ON_ONCE(total != fs->free_spans);
	mutex_unlock(&fs->alloc_lock);
}

void tlfs_space_free(struct tlfs_fs *fs)
{
	struct rc_page *rp;
	unsigned long p;

	xa_for_each(&fs->rc_cache, p, rp)
		kfree(rp);
	xa_destroy(&fs->rc_cache);
	xa_destroy(&fs->rc_full);
	tlfs_rc_map_free(&fs->rc_map);
}

static u64 next_open(struct tlfs_fs *fs, u64 p, u64 last)
{
	XA_STATE(xas, &fs->rc_full, p);
	u64 found;

	rcu_read_lock();
	xas_find_marked(&xas, last, XA_FREE_MARK);
	found = xas.xa_node == XAS_RESTART ? U64_MAX : xas.xa_index;
	rcu_read_unlock();
	return found;
}

static void close_spans(const struct tlfs_fs *fs, const struct rc_page *rp, unsigned long *map)
{
	u32 s;

	for (s = 0; rp->spans && s < PER / fs->node_blocks; s++)
		if (test_bit(s, rp->whole))
			bitmap_set(map, s * fs->node_blocks, fs->node_blocks);
}

static void closed_map(struct tlfs_fs *fs, const struct rc_page *rp, u64 p, unsigned long *map)
{
	u64 first = p * PER;

	bitmap_or(map, rp->busy, rp->pinned, PER);
	bitmap_or(map, map, rp->retiring, PER);
	bitmap_or(map, map, rp->reserved, PER);
	if (first < fs->data_start)
		bitmap_set(map, 0, min_t(u64, fs->data_start - first, PER));
	if (first + PER > fs->total_blocks) {
		u32 from = fs->total_blocks > first ? fs->total_blocks - first : 0;

		bitmap_set(map, from, PER - from);
	}
}

struct run {
	u64 want;
	u64 align;
	bool keep;
	u64 budget;
	u64 at;
	u64 best;
	u64 start;
	u64 len;
};

static int find_run(struct tlfs_fs *fs, u64 lo, u64 hi, struct run *r)
{
	DECLARE_BITMAP(map, PER);
	u64 p = lo / PER, prev = U64_MAX, last = (hi - 1) / PER;
	int err = 0;

	r->len = 0;
	while (lo < hi && r->best < r->want && r->budget && (p = next_open(fs, p, last)) != U64_MAX) {
		u32 i, pos = p == lo / PER ? lo % PER : 0, lim = p == last ? (hi - 1) % PER + 1 : PER;
		struct rc_page *rp = page_of(fs, p * PER, &i, &err);

		if (!rp)
			return err;
		closed_map(fs, rp, p, map);
		if (bitmap_full(map, PER))
			xa_store(&fs->rc_full, p, xa_mk_value(1), GFP_NOFS);
		if (r->keep && !spare_span(fs))
			close_spans(fs, rp, map);
		if (p != prev + 1 || pos)
			r->len = 0;
		while (pos < lim && r->best < r->want) {
			u32 z = find_next_zero_bit(map, lim, pos), e;

			if (z != pos)
				r->len = 0;
			if (z >= lim)
				break;
			e = find_next_bit(map, lim, z);
			if (!r->len) {
				r->start = round_up(p * PER + z, r->align);
				if (r->start >= p * PER + e) {
					pos = e;
					continue;
				}
				r->len = p * PER + e - r->start;
			} else {
				r->len += e - z;
			}
			if (r->len > r->best) {
				r->best = r->len;
				r->at = r->start;
			}
			pos = e;
		}
		if (pos != PER)
			r->len = 0;
		r->budget -= min_t(u64, r->budget, PER);
		prev = p++;
	}
	return err;
}

static int search(struct tlfs_fs *fs, u64 from, struct run *r)
{
	int err;

	from = from < fs->data_start || from >= fs->total_blocks ? fs->data_start : from;
	err = find_run(fs, from, fs->total_blocks, r);
	return err ?: find_run(fs, fs->data_start, from, r);
}

static int find_usable(struct tlfs_fs *fs, u64 from, u64 *out, unsigned int want, unsigned int align, bool keep)
{
	struct run r = { .want = want, .align = align, .keep = keep, .budget = U64_MAX };
	int err;

	if (fs->free_blocks < want)
		return -ENOSPC;
	err = search(fs, from, &r);
	if (!err && r.best < want)
		err = -ENOSPC;
	*out = r.at;
	return err;
}

static void draw(struct tlfs_fs *fs, u64 blocks)
{
	struct tlfs_op *op = current->journal_info;
	u64 take;

	if (op && op->fs == fs) {
		take = min(op->rsv, blocks);
		op->rsv -= take;
		atomic64_add(blocks - take, &fs->rsv_overdraft);
	} else if (fs->freezing) {
		take = min(fs->debt_frozen, blocks);
		fs->debt_frozen -= take;
		atomic64_add(blocks - take, &fs->commit_overdraft);
	} else {
		take = 0;
	}
	atomic64_sub(take, &fs->may_use);
}

int tlfs_space_alloc(struct tlfs_fs *fs, u64 *bnr)
{
	struct rc_page *rp;
	unsigned int k;
	int err;
	u32 i;

	mutex_lock(&fs->alloc_lock);
	err = find_usable(fs, fs->alloc_hint, bnr, fs->node_blocks, TLFS_NODE_SPAN, false);
	for (k = 0; !err && k < fs->node_blocks; k++) {
		rp = page_of(fs, *bnr + k, &i, &err);
		set_count(rp, i, 1);
		set_bit(i, rp->fresh);
		span_fix(fs, rp, *bnr + k);
		touch(fs, *bnr + k);
	}
	if (!err) {
		fs->free_blocks -= fs->node_blocks;
		fs->alloc_hint = *bnr + fs->node_blocks;
		draw(fs, fs->node_blocks);
	}
	mutex_unlock(&fs->alloc_lock);
	return err;
}

int tlfs_refcount(struct tlfs_fs *fs, u64 bnr, u32 *count)
{
	struct rc_page *rp;
	int err = 0;
	u32 i;

	rcu_read_lock();
	rp = xa_load(&fs->rc_cache, bnr / PER);
	if (rp)
		*count = READ_ONCE(rp->count[bnr % PER]);
	rcu_read_unlock();
	if (rp)
		return 0;
	mutex_lock(&fs->alloc_lock);
	rp = page_of(fs, bnr, &i, &err);
	if (rp)
		*count = rp->count[i];
	mutex_unlock(&fs->alloc_lock);
	return err;
}

bool tlfs_sole_owner(struct tlfs_fs *fs, u64 bnr, u64 count)
{
	struct rc_page *rp;
	bool sole = true;
	int err = 0;
	u64 b;
	u32 i;

	mutex_lock(&fs->alloc_lock);
	for (b = bnr; sole && b < bnr + count; b++) {
		rp = page_of(fs, b, &i, &err);
		sole = rp && rp->count[i] == 1;
	}
	mutex_unlock(&fs->alloc_lock);
	return sole;
}

u64 tlfs_shared_run(struct tlfs_fs *fs, u64 bnr, u64 count, bool *shared)
{
	struct rc_page *rp;
	int err = 0;
	u64 n;
	u32 i;

	mutex_lock(&fs->alloc_lock);
	rp = page_of(fs, bnr, &i, &err);
	*shared = rp && rp->count[i] > 1;
	for (n = 1; n < count; n++) {
		rp = page_of(fs, bnr + n, &i, &err);
		if (!rp || (rp->count[i] > 1) != *shared)
			break;
	}
	mutex_unlock(&fs->alloc_lock);
	return n;
}

bool tlfs_is_fresh(struct tlfs_fs *fs, u64 bnr)
{
	struct rc_page *rp;
	bool fresh;

	rcu_read_lock();
	rp = xa_load(&fs->rc_cache, bnr / PER);
	fresh = rp && test_bit(bnr % PER, rp->fresh);
	rcu_read_unlock();
	return fresh;
}

static void count_up(struct tlfs_fs *fs, struct rc_page *rp, u32 i)
{
	if (rp->count[i])
		return;
	if (test_and_clear_bit(i, rp->pinned))
		fs->pinned_count--;
	else if (test_and_clear_bit(i, rp->retiring))
		fs->retiring_count--;
	else if (test_and_clear_bit(i, rp->reserved))
		fs->reserved_count--;
	else
		fs->free_blocks--;
}

static bool count_down(struct tlfs_fs *fs, struct rc_page *rp, u32 i)
{
	if (test_and_clear_bit(i, rp->fresh) && !test_bit(i, rp->logged)) {
		fs->free_blocks++;
		return true;
	}
	set_bit(i, rp->pinned);
	fs->pinned_count++;
	return false;
}

int tlfs_ref_range(struct tlfs_fs *fs, u64 bnr, u64 count, int delta)
{
	struct rc_page *rp;
	u64 b;
	int err = 0;
	u32 i;

	mutex_lock(&fs->alloc_lock);
	for (b = bnr; b < bnr + count && !err; b++) {
		bool forget;

		rp = b < fs->data_start || b >= fs->total_blocks ? NULL : page_of(fs, b, &i, &err);
		if (!rp || (delta < 0 && !rp->count[i])) {
			tlfs_err(fs->sb, "reference count of block %llu out of range", b);
			err = err ?: -EUCLEAN;
			break;
		}
		if (delta > 0)
			count_up(fs, rp, i);
		set_count(rp, i, rp->count[i] + delta);
		touch(fs, b);
		if (rp->count[i]) {
			span_fix(fs, rp, b);
			continue;
		}
		forget = count_down(fs, rp, i);
		span_fix(fs, rp, b);
		if (forget) {
			opened(fs, b / PER);
			tlfs_csum_forget(fs, b);
			mutex_unlock(&fs->alloc_lock);
			tlfs_forget_dirty(fs, b);
			mutex_lock(&fs->alloc_lock);
		}
	}
	mutex_unlock(&fs->alloc_lock);
	if (err)
		tlfs_abort(fs, err);
	return err;
}

int tlfs_reserve(struct tlfs_fs *fs, u64 goal, u64 want, u64 *start, u64 *got)
{
	struct rc_page *rp;
	u64 b = 0, n = 0;
	bool keep;
	int err;
	u32 i;

	mutex_lock(&fs->alloc_lock);
	err = find_usable(fs, goal ?: fs->alloc_hint, &b, 1, 1, true);
	keep = !err;
	if (err == -ENOSPC)
		err = find_usable(fs, goal ?: fs->alloc_hint, &b, 1, 1, false);
	*start = b;
	while (!err && n < want && b + n < fs->total_blocks) {
		rp = page_of(fs, b + n, &i, &err);
		if (!rp || !usable(rp, i) || (keep && span_whole(fs, rp, i) && !spare_span(fs)))
			break;
		set_bit(i, rp->reserved);
		span_fix(fs, rp, b + n);
		n++;
	}
	fs->free_blocks -= n;
	fs->reserved_count += n;
	if (n && !goal)
		fs->alloc_hint = b + n;
	mutex_unlock(&fs->alloc_lock);
	*got = n;
	return n ? 0 : (err ?: -ENOSPC);
}

#define GOAL_ZONES 64

u64 tlfs_data_goal(struct inode *inode)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	struct tlfs_inode *ti = TLFS_I(inode);
	u64 goal = READ_ONCE(ti->goal);
	void *v;

	if (goal)
		return goal;
	v = xa_load(&fs->goals, ti->parent);
	if (v)
		return xa_to_value(v);
	return fs->data_start +
	       (atomic_inc_return(&fs->dir_rotor) % GOAL_ZONES) * ((fs->total_blocks - fs->data_start) / GOAL_ZONES);
}

void tlfs_data_placed(struct inode *inode, u64 end)
{
	struct tlfs_inode *ti = TLFS_I(inode);

	WRITE_ONCE(ti->goal, end);
	xa_store(&TLFS_FS(inode->i_sb)->goals, ti->parent, xa_mk_value(end), GFP_NOFS);
}

#define RUN_SCAN_MAX (1ULL << 20)

int tlfs_reserve_run(struct tlfs_fs *fs, u64 want, u64 *start, u64 *got)
{
	struct run r = { .want = want, .align = 1, .keep = true, .budget = RUN_SCAN_MAX };
	struct rc_page *rp;
	int err;
	u64 b;
	u32 i;

	mutex_lock(&fs->alloc_lock);
	err = search(fs, fs->alloc_hint, &r);
	r.best = err ? 0 : min(r.best, want);
	for (b = r.at; b < r.at + r.best; b++) {
		rp = page_of(fs, b, &i, &err);
		set_bit(i, rp->reserved);
		span_fix(fs, rp, b);
	}
	fs->free_blocks -= r.best;
	fs->reserved_count += r.best;
	if (r.best)
		fs->alloc_hint = r.at + r.best;
	mutex_unlock(&fs->alloc_lock);
	*start = r.at;
	*got = r.best;
	return r.best ? 0 : (err ?: -ENOSPC);
}

void tlfs_unreserve(struct tlfs_fs *fs, u64 start, u64 count)
{
	struct rc_page *rp;
	int err = 0;
	u64 b;
	u32 i;

	mutex_lock(&fs->alloc_lock);
	for (b = start; b < start + count; b++) {
		rp = page_of(fs, b, &i, &err);
		if (rp && test_and_clear_bit(i, rp->reserved)) {
			fs->free_blocks++;
			fs->reserved_count--;
			opened(fs, b / PER);
			span_fix(fs, rp, b);
		}
	}
	mutex_unlock(&fs->alloc_lock);
}

void tlfs_claim(struct tlfs_fs *fs, u64 start, u64 count)
{
	struct rc_page *rp;
	int err = 0;
	u64 b;
	u32 i;

	mutex_lock(&fs->alloc_lock);
	for (b = start; b < start + count; b++) {
		rp = page_of(fs, b, &i, &err);
		if (!rp)
			continue;
		if (test_and_clear_bit(i, rp->reserved))
			fs->reserved_count--;
		set_count(rp, i, 1);
		set_bit(i, rp->fresh);
		span_fix(fs, rp, b);
		touch(fs, b);
	}
	mutex_unlock(&fs->alloc_lock);
}

int tlfs_reserve_range(struct tlfs_fs *fs, u64 start, u64 count)
{
	struct rc_page *rp;
	int err = 0;
	u64 b;
	u32 i;

	if (start < fs->data_start || start + count > fs->total_blocks || start + count < start)
		return -EUCLEAN;
	mutex_lock(&fs->alloc_lock);
	for (b = start; b < start + count && !err; b++) {
		rp = page_of(fs, b, &i, &err);
		if (!rp || rp->count[i] || test_bit(i, rp->pinned) || test_and_set_bit(i, rp->reserved))
			continue;
		span_fix(fs, rp, b);
		fs->free_blocks--;
		fs->reserved_count++;
	}
	mutex_unlock(&fs->alloc_lock);
	return err;
}

int tlfs_mark_logged(struct tlfs_fs *fs, u64 start, u64 count)
{
	u64 b = start, end = start + count;
	int err = 0;

	mutex_lock(&fs->alloc_lock);
	while (b < end && !err) {
		u32 i;
		struct rc_page *rp = page_of(fs, b, &i, &err);
		u32 n = min_t(u64, end - b, PER - i);

		if (rp)
			bitmap_set(rp->logged, i, n);
		b += n;
	}
	mutex_unlock(&fs->alloc_lock);
	return err;
}

void tlfs_clear_logged(struct tlfs_fs *fs)
{
	struct rc_page *rp;
	unsigned long p;

	mutex_lock(&fs->alloc_lock);
	xa_for_each(&fs->rc_cache, p, rp)
		bitmap_zero(rp->logged, PER);
	mutex_unlock(&fs->alloc_lock);
}

s64 tlfs_avail_blocks(struct tlfs_fs *fs)
{
	s64 dirty = wb_stat_sum(&fs->sb->s_bdi->wb, WB_RECLAIMABLE);

	return (s64)READ_ONCE(fs->free_blocks) - dirty - atomic64_read(&fs->may_use) - (s64)fs->reserve_blocks;
}

static s64 avail_fast(struct tlfs_fs *fs)
{
	s64 dirty = wb_stat(&fs->sb->s_bdi->wb, WB_RECLAIMABLE) + (s64)nr_cpu_ids * WB_STAT_BATCH;

	return (s64)READ_ONCE(fs->free_blocks) - dirty - atomic64_read(&fs->may_use) - (s64)fs->reserve_blocks;
}

#define DEBT_MAX ((1024L << 20) / TLFS_BLOCK_SIZE)
#define DATA_META_SPAN 64

u64 tlfs_leaf_blocks(const struct tlfs_fs *fs)
{
	return 2 * (u64)fs->node_blocks;
}

static u64 data_meta(const struct tlfs_fs *fs, s64 blocks)
{
	return DIV_ROUND_UP((u64)max_t(s64, blocks, 0), DATA_META_SPAN) * tlfs_leaf_blocks(fs);
}

void tlfs_charge(struct tlfs_fs *fs, u64 blocks)
{
	s64 now = atomic64_add_return(blocks, &fs->charged);

	atomic64_add(data_meta(fs, now) - data_meta(fs, now - blocks), &fs->may_use);
}

u64 tlfs_uncharge(struct tlfs_fs *fs, u64 blocks)
{
	s64 now = atomic64_sub_return(blocks, &fs->charged);

	return data_meta(fs, now + blocks) - data_meta(fs, now);
}

static bool spans_after_commit(struct tlfs_fs *fs, u64 want)
{
	bool lack;

	if (READ_ONCE(fs->free_spans) >= spans_wanted(fs, want, 0))
		return false;
	mutex_lock(&fs->alloc_lock);
	lack = spans_short(fs, want);
	mutex_unlock(&fs->alloc_lock);
	if (!lack || !(READ_ONCE(fs->pinned_count) || READ_ONCE(fs->retiring_count) || atomic64_read(&fs->debt)) ||
	    tlfs_commit(fs))
		return lack;
	mutex_lock(&fs->alloc_lock);
	lack = spans_short(fs, want);
	mutex_unlock(&fs->alloc_lock);
	return lack;
}

int tlfs_charge_room(struct tlfs_fs *fs, u64 blocks)
{
	s64 share = fs->reserve_blocks / 2, want = data_meta(fs, blocks) + tlfs_leaf_blocks(fs), need = want - share;

	if (tlfs_avail_after_commit(fs, need) < need)
		return -ENOSPC;
	return spans_after_commit(fs, want) ? -ENOSPC : 0;
}

bool tlfs_debt_full(struct tlfs_fs *fs, unsigned int times)
{
	s64 floor = fs->reserve_blocks / 4, debt = atomic64_read(&fs->debt), budget = DEBT_MAX;
	s64 held = atomic64_read(&fs->may_use) + (s64)fs->reserve_blocks;

	if ((s64)READ_ONCE(fs->free_blocks) <= 2 * held)
		budget = min_t(s64, floor + max_t(s64, tlfs_avail_blocks(fs), 0) / 4, DEBT_MAX);
	return debt > floor && debt > times * budget;
}

void tlfs_debt(struct tlfs_fs *fs, u64 blocks)
{
	struct tlfs_op *op = current->journal_info;
	u64 take = 0;

	if (op && op->fs == fs) {
		take = min(op->rsv, blocks);
		op->rsv -= take;
		atomic64_add(blocks - take, &fs->rsv_overdraft);
	}
	atomic64_add(blocks - take, &fs->may_use);
	atomic64_add(blocks, &fs->debt);
	if (tlfs_debt_full(fs, 1))
		mod_delayed_work(system_wq, &fs->commit_work, 0);
}

void tlfs_debt_freeze(struct tlfs_fs *fs)
{
	xa_destroy(&fs->owed_groups);
	fs->debt_frozen = atomic64_xchg(&fs->debt, 0);
	fs->freezing = true;
}

void tlfs_debt_settle(struct tlfs_fs *fs)
{
	fs->freezing = false;
	atomic64_sub(fs->debt_frozen, &fs->may_use);
	fs->debt_frozen = 0;
}

bool tlfs_space_tight(struct tlfs_fs *fs)
{
	u64 r = fs->reserve_blocks, free = READ_ONCE(fs->free_blocks);

	return free < r / 4 || (free < r / 2 && READ_ONCE(fs->pinned_count) >= max_t(u64, r / 16, 16));
}

static u64 rsv_blocks(struct tlfs_branch *br, u32 rsv)
{
	u64 path = READ_ONCE(br->tree.root.level) + 1;

	return TLFS_RSV_COUNT(rsv) * (2 * path + 1) * br->fs->node_blocks;
}

int tlfs_space_reserve(struct tlfs_branch *br, u32 rsv, u64 *blocks)
{
	struct tlfs_fs *fs = br->fs;
	u64 want = rsv_blocks(br, rsv);
	s64 extra = rsv & (TLFS_RSV_DELETE | TLFS_RSV_FORCE) ? (s64)fs->reserve_blocks : (s64)fs->reserve_blocks / 2;
	s64 avail;
	bool spans = false;
	int err = 0;

	if ((rsv & TLFS_RSV_FORCE) ||
	    (avail_fast(fs) + extra >= (s64)want &&
	     ((rsv & TLFS_RSV_DELETE) || READ_ONCE(fs->free_spans) >= spans_wanted(fs, want, 0)))) {
		atomic64_add(want, &fs->may_use);
		*blocks = want;
		return 0;
	}
	avail = tlfs_avail_blocks(fs) + extra;
	if (avail < (s64)want && !(rsv & TLFS_RSV_DELETE))
		avail = tlfs_avail_after_commit(fs, want) + extra;
	else if (avail < (s64)want && (rsv & TLFS_RSV_DELETE) && READ_ONCE(fs->pinned_count) && !tlfs_commit(fs))
		avail = tlfs_avail_blocks(fs) + extra;
	if (!(rsv & TLFS_RSV_DELETE) && avail >= (s64)want && spans_after_commit(fs, want)) {
		spans = true;
		avail = tlfs_avail_blocks(fs) + extra;
	}
	mutex_lock(&fs->alloc_lock);
	if (avail < (s64)want || (spans && spans_short(fs, want)))
		err = -ENOSPC;
	else
		atomic64_add(want, &fs->may_use);
	mutex_unlock(&fs->alloc_lock);
	*blocks = err ? 0 : want;
	return err;
}

void tlfs_space_unreserve(struct tlfs_fs *fs, u64 blocks)
{
	atomic64_sub(blocks, &fs->may_use);
}

s64 tlfs_avail_after_commit(struct tlfs_fs *fs, s64 need)
{
	s64 avail = avail_fast(fs);

	if (avail >= need)
		return avail;
	avail = tlfs_avail_blocks(fs);

	if (avail < need && (READ_ONCE(fs->pinned_count) || atomic64_read(&fs->debt))) {
		tlfs_commit(fs);
		avail = tlfs_avail_blocks(fs);
	}
	if (avail < need && tlfs_history_used(fs) && tlfs_history_trim(fs, need - avail, true)) {
		tlfs_commit(fs);
		avail = tlfs_avail_blocks(fs);
	}
	return avail;
}

u64 tlfs_space_disk_free(struct tlfs_fs *fs)
{
	return fs->free_blocks + fs->pinned_count + fs->retiring_count + fs->reserved_count;
}

static struct buffer_head *intent_block(struct tlfs_fs *fs, unsigned int i)
{
	struct buffer_head *bh = sb_getblk(fs->sb, TLFS_INTENT(fs->rc_pages) + i);

	if (bh)
		memset(bh->b_data, 0, TLFS_BLOCK_SIZE);
	return bh;
}

static bool intent_add(struct buffer_head **bhs, unsigned int *b, struct tlfs_fs *fs, u64 first, u64 count)
{
	struct tlfs_intent *rec = (struct tlfs_intent *)bhs[*b - 1]->b_data;
	u32 n = le32_to_cpu(rec->nranges);

	if (n == TLFS_INTENT_RANGES) {
		if (*b == TLFS_INTENT_BLOCKS)
			return false;
		bhs[*b] = intent_block(fs, *b);
		if (!bhs[*b])
			return false;
		rec = (struct tlfs_intent *)bhs[(*b)++]->b_data;
		n = 0;
	}
	rec->range[n].first = cpu_to_le64(first);
	rec->range[n].count = cpu_to_le64(count);
	rec->nranges = cpu_to_le32(n + 1);
	return true;
}

static int prepare_intent(struct tlfs_fs *fs, struct tlfs_writeout *w)
{
	struct buffer_head **bhs = w->intent;
	u64 first = 0, count = 0;
	unsigned int b = 1, i;
	bool all = false;
	struct rc_page *rp;
	unsigned long p;

	bhs[0] = intent_block(fs, 0);
	if (!bhs[0])
		return -ENOMEM;
	xa_for_each_marked(&fs->rc_cache, p, rp, DIRTY) {
		if (count && p == first + count) {
			count++;
			continue;
		}
		if (count && !intent_add(bhs, &b, fs, first, count)) {
			all = true;
			break;
		}
		first = p;
		count = 1;
	}
	if (!all && count && !intent_add(bhs, &b, fs, first, count))
		all = true;
	for (i = 0; i < b; i++) {
		struct tlfs_intent *rec = (struct tlfs_intent *)bhs[i]->b_data;

		rec->magic = cpu_to_le32(TLFS_INTENT_MAGIC);
		rec->generation = cpu_to_le64(w->generation);
		rec->fsid = cpu_to_le64(fs->fsid);
		rec->index = cpu_to_le32(i);
		rec->flags = cpu_to_le32(all ? TLFS_INTENT_ALL : 0);
		tlfs_block_seal(rec);
		set_buffer_uptodate(bhs[i]);
	}
	w->nintent = b;
	return 0;
}

static struct buffer_head *page_block(struct tlfs_fs *fs, struct tlfs_writeout *w, unsigned long p,
				      const struct rc_page *rp)
{
	struct buffer_head *bh = sb_getblk(fs->sb, tlfs_rc_slot(&fs->rc_map, p, !rp->slot));
	struct tlfs_rc_page *page;
	u32 i;

	if (!bh)
		return NULL;
	lock_buffer(bh);
	page = (struct tlfs_rc_page *)bh->b_data;
	memset(page, 0, TLFS_BLOCK_SIZE);
	page->magic = cpu_to_le32(TLFS_RC_MAGIC);
	page->generation = cpu_to_le64(w->generation);
	page->index = cpu_to_le64(p);
	page->fsid = cpu_to_le64(fs->fsid);
	for (i = 0; i < PER; i++)
		page->count[i] = cpu_to_le32(rp->count[i]);
	tlfs_block_seal(page);
	set_buffer_uptodate(bh);
	unlock_buffer(bh);
	return bh;
}

static int prepare_pages(struct tlfs_fs *fs, struct tlfs_writeout *w)
{
	unsigned int n = 0;
	struct rc_page *rp;
	unsigned long p;

	xa_for_each_marked(&fs->rc_cache, p, rp, DIRTY)
		n++;
	w->pages = n ? kmalloc_array(n, sizeof(*w->pages), GFP_NOFS) : NULL;
	if (n && !w->pages)
		return -ENOMEM;
	xa_for_each_marked(&fs->rc_cache, p, rp, DIRTY) {
		w->pages[w->npages] = page_block(fs, w, p, rp);
		if (!w->pages[w->npages])
			return -ENOMEM;
		w->npages++;
		rp->slot = !rp->slot;
		xa_clear_mark(&fs->rc_cache, p, DIRTY);
	}
	return 0;
}

void tlfs_for_each_pinned(struct tlfs_fs *fs, void (*fn)(struct tlfs_fs *fs, u64 bnr))
{
	struct rc_page *rp;
	unsigned long p;
	unsigned int i;

	mutex_lock(&fs->alloc_lock);
	xa_for_each_marked(&fs->rc_cache, p, rp, DIRTY)
		for_each_set_bit(i, rp->pinned, PER)
			fn(fs, (u64)p * PER + i);
	mutex_unlock(&fs->alloc_lock);
}

int tlfs_space_freeze(struct tlfs_fs *fs, struct tlfs_writeout *w)
{
	struct rc_page *rp;
	unsigned long p;
	int err;

	mutex_lock(&fs->alloc_lock);
	xa_for_each_marked(&fs->rc_cache, p, rp, DIRTY) {
		if (!bitmap_empty(rp->pinned, PER))
			xa_set_mark(&fs->rc_cache, p, RETIRING);
		bitmap_or(rp->retiring, rp->retiring, rp->pinned, PER);
		bitmap_zero(rp->pinned, PER);
		bitmap_zero(rp->fresh, PER);
	}
	fs->retiring_count += fs->pinned_count;
	fs->pinned_count = 0;
	err = prepare_intent(fs, w) ?: prepare_pages(fs, w);
	mutex_unlock(&fs->alloc_lock);
	return err;
}

#define WRITE_BATCH 64

int tlfs_space_write(struct tlfs_fs *fs, struct tlfs_writeout *w)
{
	unsigned int i;
	int err = tlfs_write_bhs(w->intent, w->nintent);

	if (!err)
		err = blkdev_issue_flush(fs->sb->s_bdev);
	for (i = 0; !err && i < w->npages; i += WRITE_BATCH)
		err = tlfs_write_bhs(w->pages + i, min_t(unsigned int, WRITE_BATCH, w->npages - i));
	return err;
}

#define TRIM_RUNS 64

struct trim_run {
	u64 first;
	u64 count;
};

static void discard_runs(struct tlfs_fs *fs, const struct trim_run *runs, unsigned int n)
{
	struct bio *bio = NULL;
	struct blk_plug plug;
	unsigned int k;

	blk_start_plug(&plug);
	for (k = 0; k < n; k++)
		__blkdev_issue_discard(fs->sb->s_bdev, runs[k].first << (TLFS_BLOCK_SHIFT - SECTOR_SHIFT),
				       runs[k].count << (TLFS_BLOCK_SHIFT - SECTOR_SHIFT), GFP_NOFS, &bio);
	if (bio) {
		submit_bio_wait(bio);
		bio_put(bio);
	}
	blk_finish_plug(&plug);
}

static unsigned int retiring_runs(struct tlfs_fs *fs, struct trim_run **out)
{
	unsigned int n = 0, cap = 0;
	unsigned long p, start, end;
	struct rc_page *rp;

	*out = NULL;
	xa_for_each_marked(&fs->rc_cache, p, rp, RETIRING)
		for (start = 0; (start = find_next_bit(rp->retiring, PER, start)) < PER; start = end) {
			end = find_next_zero_bit(rp->retiring, PER, start);
			if (n == cap) {
				struct trim_run *more = krealloc_array(*out, cap ? 2 * cap : 64, sizeof(**out), GFP_NOFS);

				if (!more)
					return n;
				*out = more;
				cap = cap ? 2 * cap : 64;
			}
			(*out)[n++] = (struct trim_run){ (u64)p * PER + start, end - start };
		}
	return n;
}

static bool trimmable(const struct rc_page *rp, u32 i)
{
	return usable(rp, i) && !test_bit(i, rp->logged);
}

static int reserve_range(struct tlfs_fs *fs, u64 first, u64 count, bool set)
{
	int err = 0;

	while (count) {
		u32 i, n;
		struct rc_page *rp = page_of(fs, first, &i, &err);

		if (!rp)
			return err;
		n = min_t(u64, count, PER - i);
		if (set) {
			bitmap_set(rp->reserved, i, n);
		} else {
			bitmap_clear(rp->reserved, i, n);
			opened(fs, first / PER);
		}
		page_spans(fs, rp, first / PER);
		first += n;
		count -= n;
	}
	return 0;
}

static u64 free_run_end(struct tlfs_fs *fs, u64 b, u64 end, int *err)
{
	while (b < end) {
		u32 i;
		struct rc_page *rp = page_of(fs, b, &i, err);

		if (!rp)
			break;
		while (b < end && i < PER && trimmable(rp, i)) {
			b++;
			i++;
		}
		if (i < PER)
			break;
	}
	return b;
}

static int claim_runs(struct tlfs_fs *fs, u64 *b, u64 end, u64 minlen, struct trim_run *runs, unsigned int *n)
{
	u64 page = *b / PER;
	int err = 0;

	*n = 0;
	mutex_lock(&fs->alloc_lock);
	while (!err && *b < end && *b / PER == page && *n < TRIM_RUNS) {
		u64 first = *b;

		*b = free_run_end(fs, first, end, &err);
		if (!err && *b - first >= minlen) {
			runs[(*n)++] = (struct trim_run){ first, *b - first };
			err = reserve_range(fs, first, *b - first, true);
		}
		if (*b == first)
			(*b)++;
	}
	mutex_unlock(&fs->alloc_lock);
	return err;
}

static void release_runs(struct tlfs_fs *fs, const struct trim_run *runs, unsigned int n)
{
	unsigned int k;

	mutex_lock(&fs->alloc_lock);
	for (k = 0; k < n; k++)
		reserve_range(fs, runs[k].first, runs[k].count, false);
	mutex_unlock(&fs->alloc_lock);
}

int tlfs_space_trim(struct tlfs_fs *fs, u64 first, u64 end, u64 minlen, u64 *trimmed)
{
	struct trim_run runs[TRIM_RUNS];
	u64 b = max(first, fs->data_start);
	unsigned int n, k;
	int err = 0;

	*trimmed = 0;
	end = min(end, fs->total_blocks);
	while (!err && b < end) {
		err = claim_runs(fs, &b, end, max_t(u64, minlen, 1), runs, &n);
		for (k = 0; !err && k < n; k++) {
			err = blkdev_issue_discard(fs->sb->s_bdev, runs[k].first << (TLFS_BLOCK_SHIFT - SECTOR_SHIFT),
						   runs[k].count << (TLFS_BLOCK_SHIFT - SECTOR_SHIFT), GFP_NOFS);
			if (!err)
				*trimmed += runs[k].count;
		}
		release_runs(fs, runs, n);
		if (!err && fatal_signal_pending(current))
			err = -EINTR;
		cond_resched();
	}
	return err;
}

static bool idle(const struct rc_page *rp)
{
	return bitmap_empty(rp->fresh, PER) && bitmap_empty(rp->pinned, PER) && bitmap_empty(rp->retiring, PER) &&
	       bitmap_empty(rp->reserved, PER) && bitmap_empty(rp->logged, PER);
}

static void evict_clean(struct tlfs_fs *fs)
{
	unsigned long limit = READ_ONCE(rc_cache_pages), p = fs->evict_cursor, scan;
	struct rc_page *rp;

	if (fs->rc_cached <= limit)
		return;
	for (scan = fs->rc_cached - limit + EVICT_SCAN; scan && fs->rc_cached > limit; scan--, p++) {
		rp = xa_find(&fs->rc_cache, &p, ULONG_MAX, XA_PRESENT);
		if (!rp) {
			p = 0;
			rp = xa_find(&fs->rc_cache, &p, ULONG_MAX, XA_PRESENT);
		}
		if (!rp)
			break;
		if (xa_get_mark(&fs->rc_cache, p, DIRTY) || !idle(rp) ||
		    (rp->spans && fs->free_spans - rp->spans < spans_wanted(fs, 0, fs->reserve_blocks)))
			continue;
		fs->free_spans -= rp->spans;
		xa_erase(&fs->rc_cache, p);
		kfree_rcu(rp, rcu);
		fs->rc_cached--;
	}
	fs->evict_cursor = p;
}

void tlfs_space_retire(struct tlfs_fs *fs)
{
	struct rc_page *rp;
	unsigned long p;

	if (fs->discard) {
		struct trim_run *runs;
		unsigned int n;

		mutex_lock(&fs->alloc_lock);
		n = retiring_runs(fs, &runs);
		mutex_unlock(&fs->alloc_lock);
		discard_runs(fs, runs, n);
		kfree(runs);
	}
	mutex_lock(&fs->alloc_lock);
	xa_for_each_marked(&fs->rc_cache, p, rp, RETIRING) {
		bitmap_zero(rp->retiring, PER);
		xa_clear_mark(&fs->rc_cache, p, RETIRING);
		opened(fs, p);
		page_spans(fs, rp, p);
	}
	fs->free_blocks += fs->retiring_count;
	fs->retiring_count = 0;
	evict_clean(fs);
	mutex_unlock(&fs->alloc_lock);
}
