// SPDX-License-Identifier: GPL-2.0
#include <linux/blkdev.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/vmalloc.h>

#include "log.h"
#include "trace.h"

#define LOG_HEADER sizeof(struct tlfs_log_block)
#define LOG_SPACE (TLFS_BLOCK_SIZE - LOG_HEADER)
#define EXTENTS_PER_RECORD ((LOG_SPACE - sizeof(struct tlfs_log_record)) / sizeof(struct tlfs_log_extent))

static u8 *room(struct log_writer *w, u16 len)
{
	struct tlfs_log_block *cur = w->n ? (struct tlfs_log_block *)w->blocks[w->n - 1] : NULL;
	u8 *block;

	if (cur && le32_to_cpu(cur->used) + len <= TLFS_BLOCK_SIZE) {
		u8 *at = (u8 *)cur + le32_to_cpu(cur->used);

		cur->used = cpu_to_le32(le32_to_cpu(cur->used) + len);
		return at;
	}
	if (w->n == w->cap) {
		unsigned int cap = w->cap ? w->cap * 2 : 8;
		u8 **blocks = krealloc(w->blocks, cap * sizeof(*blocks), GFP_NOFS);

		if (!blocks)
			return NULL;
		w->blocks = blocks;
		w->cap = cap;
	}
	block = kzalloc(TLFS_BLOCK_SIZE, GFP_NOFS);
	if (!block)
		return NULL;
	w->blocks[w->n++] = block;
	((struct tlfs_log_block *)block)->used = cpu_to_le32(LOG_HEADER + len);
	return block + LOG_HEADER;
}

void *tlfs_log_add(struct log_writer *w, u16 type, u64 ino, u16 payload)
{
	struct tlfs_log_record *rec;

	if (w->err)
		return NULL;
	rec = (struct tlfs_log_record *)room(w, sizeof(*rec) + payload);
	if (!rec) {
		w->err = -ENOMEM;
		return NULL;
	}
	rec->type = cpu_to_le16(type);
	rec->len = cpu_to_le16(payload);
	rec->branch = cpu_to_le32(w->br->id);
	rec->ino = cpu_to_le64(ino);
	return rec + 1;
}

static void free_writer(struct log_writer *w)
{
	while (w->sent)
		brelse(w->bhs[--w->sent]);
	kfree(w->bhs);
	while (w->n)
		kfree(w->blocks[--w->n]);
	kfree(w->blocks);
	while (w->nheld)
		iput(w->held[--w->nheld]);
	kfree(w->held);
	kfree(w->ops);
	kfree(w->stamps);
}

static bool past_extents(int err, const struct tlfs_key *key, u64 ino)
{
	return err == -ENOENT || ((!err || err == -EOVERFLOW) && (key->objectid != ino || key->type != TLFS_EXTENT_KEY));
}

static void flush_extents(struct log_writer *w, u64 ino, const struct tlfs_log_extent *buf, unsigned int n)
{
	void *p = n ? tlfs_log_add(w, TLFS_LOG_EXTENTS, ino, n * sizeof(*buf)) : NULL;

	if (p)
		memcpy(p, buf, n * sizeof(*buf));
}

static struct tlfs_key extents_from(u64 ino, u64 first)
{
	return first ? (struct tlfs_key){ ino, TLFS_EXTENT_KEY, first - 1 } :
		       (struct tlfs_key){ ino, TLFS_EXTENT_KEY - 1, ~0ULL };
}

int tlfs_log_extents(struct tlfs_fs *fs, struct log_writer *w, u64 ino, u64 first, u64 end)
{
	struct tlfs_key after = extents_from(ino, first), key;
	struct tlfs_log_extent *buf;
	struct tlfs_zextent z;
	struct tlfs_extent ext;
	unsigned int n = 0;
	u16 size;
	int err;

	buf = kmalloc_array(EXTENTS_PER_RECORD, sizeof(*buf), GFP_NOFS);
	if (!buf)
		return -ENOMEM;
	for (;;) {
		err = tlfs_tree_next_at(&tlfs_node_ops, fs, &w->br->tree.root, &after, &key, &z, sizeof(z), &size);
		if (past_extents(err, &key, ino)) {
			err = 0;
			break;
		}
		if (!err && size == sizeof(z))
			err = -EAGAIN;
		else if (!err && size != sizeof(ext))
			err = -EUCLEAN;
		if (err)
			break;
		ext = z.ext;
		after = key;
		if (key.offset >= end)
			break;
		buf[n].count = ext.blocks;
		buf[n].bytenr = ext.bytenr;
		buf[n].flags = ext.flags;
		buf[n].first = cpu_to_le64(key.offset + 1 - le64_to_cpu(ext.blocks));
		err = tlfs_mark_logged(fs, le64_to_cpu(ext.bytenr), le64_to_cpu(ext.blocks)) ?:
		      tlfs_csum_log(fs, w, ino, le64_to_cpu(ext.bytenr), le64_to_cpu(ext.blocks));
		if (err)
			break;
		if (++n == EXTENTS_PER_RECORD) {
			flush_extents(w, ino, buf, n);
			n = 0;
		}
	}
	if (!err)
		flush_extents(w, ino, buf, n);
	kfree(buf);
	return err ? err : w->err;
}

static int remember_blocks(struct tlfs_fs *fs, u64 start, u64 count)
{
	while (fs->log_nblocks + count > fs->log_cap) {
		unsigned int cap = fs->log_cap ? fs->log_cap * 2 : 64;
		u64 *blocks = krealloc(fs->log_blocks, cap * sizeof(*blocks), GFP_NOFS);

		if (!blocks)
			return -ENOMEM;
		fs->log_blocks = blocks;
		fs->log_cap = cap;
	}
	while (count--)
		fs->log_blocks[fs->log_nblocks++] = start++;
	return 0;
}

static int write_log_blocks(struct tlfs_fs *fs, struct log_writer *w, u64 *head)
{
	u64 prev = fs->log_head, seq = fs->log_seq + 1;
	int err = 0;

	w->bhs = kcalloc(w->n + 1, sizeof(*w->bhs), GFP_NOFS);
	if (!w->bhs)
		return -ENOMEM;
	while (w->sent < w->n && !err) {
		u64 start, got, j;

		err = tlfs_reserve(fs, 0, w->n - w->sent, &start, &got);
		if (err)
			break;
		err = remember_blocks(fs, start, got);
		if (err) {
			tlfs_unreserve(fs, start, got);
			break;
		}
		for (j = 0; j < got && !err; j++) {
			struct tlfs_log_block *lb = (struct tlfs_log_block *)w->blocks[w->sent];
			struct buffer_head *bh = sb_getblk(fs->sb, start + j);

			if (!bh) {
				err = -ENOMEM;
				break;
			}
			lb->magic = cpu_to_le32(TLFS_LOG_MAGIC);
			lb->bytenr = cpu_to_le64(start + j);
			lb->committed = cpu_to_le64(fs->committed);
			lb->seq = cpu_to_le64(seq);
			lb->prev = cpu_to_le64(prev);
			tlfs_block_seal(lb);
			lock_buffer(bh);
			memcpy(bh->b_data, lb, TLFS_BLOCK_SIZE);
			set_buffer_uptodate(bh);
			unlock_buffer(bh);
			w->bhs[w->sent++] = bh;
			prev = start + j;
		}
	}
	tlfs_submit_bhs(w->bhs, w->sent);
	*head = prev;
	return err;
}

static int write_anchor(struct tlfs_fs *fs, struct log_writer *w, u64 seq, u64 head)
{
	struct buffer_head *bh = sb_getblk(fs->sb, TLFS_LOG_ANCHOR(fs->rc_pages) + seq % TLFS_LOG_ANCHORS);
	struct tlfs_log_anchor *a;

	if (!bh)
		return -ENOMEM;
	lock_buffer(bh);
	memset(bh->b_data, 0, TLFS_BLOCK_SIZE);
	a = (struct tlfs_log_anchor *)bh->b_data;
	a->magic = cpu_to_le32(TLFS_ANCHOR_MAGIC);
	a->committed = cpu_to_le64(fs->committed);
	a->seq = cpu_to_le64(seq);
	a->head = cpu_to_le64(head);
	tlfs_block_seal(a);
	set_buffer_uptodate(bh);
	unlock_buffer(bh);
	w->bhs[w->sent++] = bh;
	tlfs_submit_bhs(&bh, 1);
	return 0;
}

static void drop_last_record(struct log_writer *w, u16 payload)
{
	struct tlfs_log_block *cur = (struct tlfs_log_block *)w->blocks[w->n - 1];

	cur->used = cpu_to_le32(le32_to_cpu(cur->used) - sizeof(struct tlfs_log_record) - payload);
}

static int tree_get(const void *src, const struct tlfs_key *key, void *out, u16 room, u16 *size)
{
	const struct log_writer *w = src;

	return tlfs_tree_lookup_at(&tlfs_node_ops, w->br->fs, &w->br->tree.root, key, out,
				room, size);
}

static int log_inline(struct tlfs_fs *fs, struct log_writer *w, u64 oid)
{
	u8 *buf;
	u64 born;
	int len;

	if (!(le64_to_cpu(fs->super.feature_incompat) & TLFS_FEATURE_INCOMPAT_INLINE))
		return 0;
	buf = kmalloc(sizeof(__le64) + TLFS_INLINE_MAX, GFP_NOFS);
	if (!buf)
		return -ENOMEM;
	len = tlfs_inline_read(tree_get, w, oid, buf + sizeof(__le64), &born);
	if (len >= 0) {
		put_unaligned_le64(born, buf);
		len += sizeof(__le64);
	}
	if (len == -ENOENT)
		len = 0;
	if (len >= 0) {
		void *p = tlfs_log_add(w, TLFS_LOG_INLINE, oid, len);

		if (p)
			memcpy(p, buf, len);
	}
	kfree(buf);
	return len < 0 ? len : w->err;
}

static int apply_inline(struct tlfs_op *op, u64 oid, const u8 *payload, u16 len)
{
	int err;

	if (len && len < sizeof(__le64))
		return -EUCLEAN;
	err = tlfs_op_drop_inline(op, oid);
	if (!err && len)
		err = tlfs_op_put_inline(op, oid, payload + sizeof(__le64), len - sizeof(__le64),
					 get_unaligned_le64(payload));
	return err;
}

struct changed_keys {
	struct xarray keys;
	atomic_long_t stamp;
};

static struct changed_keys *changed_of(struct tlfs_branch *br, u64 ino)
{
	struct changed_keys *d = xa_load(&br->ext_changed, ino), *old;

	if (d)
		return d;
	d = kzalloc(sizeof(*d), GFP_NOFS);
	if (!d)
		return NULL;
	xa_init(&d->keys);
	old = xa_cmpxchg(&br->ext_changed, ino, NULL, d, GFP_NOFS);
	if (!old)
		return d;
	kfree(d);
	return xa_is_err(old) ? NULL : old;
}

void tlfs_log_note_extent(struct tlfs_branch *br, const struct tlfs_key *key)
{
	struct changed_keys *d;
	void *stamp;

	if (key->type != TLFS_EXTENT_KEY)
		return;
	d = changed_of(br, key->objectid);
	stamp = d ? xa_mk_value(atomic_long_inc_return(&d->stamp) & LONG_MAX) : NULL;
	if (!d || xa_is_err(xa_store(&d->keys, key->offset, stamp, GFP_NOFS)))
		br->fs->names_lost = true;
}

void tlfs_log_forget_extents(struct tlfs_branch *br)
{
	struct changed_keys *d;
	unsigned long ino;

	xa_for_each(&br->ext_changed, ino, d) {
		xa_destroy(&d->keys);
		kfree(d);
	}
	xa_destroy(&br->ext_changed);
}

static void changed_logged(struct tlfs_branch *br, u64 ino, long stamp)
{
	struct changed_keys *d = xa_load(&br->ext_changed, ino);
	unsigned long key;
	void *v;

	if (!d)
		return;
	xa_for_each(&d->keys, key, v)
		if (xa_to_value(v) <= stamp)
			xa_cmpxchg(&d->keys, key, v, NULL, GFP_NOFS);
}

static u64 next_extent_key(struct tlfs_fs *fs, struct log_writer *w, u64 ino, u64 from)
{
	struct tlfs_key after = extents_from(ino, from), key;
	struct tlfs_zextent z;
	u16 size;
	int err = tlfs_tree_next_at(&tlfs_node_ops, fs, &w->br->tree.root, &after, &key, &z, sizeof(z), &size);

	return (err && err != -EOVERFLOW) || key.objectid != ino || key.type != TLFS_EXTENT_KEY ? U64_MAX : key.offset;
}

static int log_range(struct tlfs_fs *fs, struct log_writer *w, u64 ino, u64 first, u64 end)
{
	struct tlfs_log_range *range = tlfs_log_add(w, TLFS_LOG_DROP_RANGE, ino, sizeof(*range));

	if (!range)
		return w->err;
	*range = (struct tlfs_log_range){ cpu_to_le64(first), cpu_to_le64(end) };
	return tlfs_log_extents(fs, w, ino, first, end);
}

static int note_stamp(struct log_writer *w, u64 oid, long stamp)
{
	if (w->nstamps == w->cap_stamps) {
		unsigned int cap = w->cap_stamps ? w->cap_stamps * 2 : 8;
		struct log_stamp *stamps = krealloc(w->stamps, cap * sizeof(*stamps), GFP_NOFS);

		if (!stamps)
			return -ENOMEM;
		w->stamps = stamps;
		w->cap_stamps = cap;
	}
	w->stamps[w->nstamps++] = (struct log_stamp){ oid, stamp };
	return 0;
}

static int log_changed_extents(struct tlfs_fs *fs, struct log_writer *w, u64 oid)
{
	struct changed_keys *d = xa_load(&w->br->ext_changed, oid);
	u64 first = 0, end = 0;
	unsigned long key;
	int err;
	void *v;

	if (!d || xa_empty(&d->keys))
		return 0;
	if (tlfs_set_feature(fs, &fs->super.feature_incompat, TLFS_FEATURE_INCOMPAT_LOG_RANGE))
		return -EAGAIN;
	err = note_stamp(w, oid, atomic_long_read(&d->stamp) & LONG_MAX);
	xa_for_each(&d->keys, key, v) {
		if (err)
			return err;
		if (end && next_extent_key(fs, w, oid, end) >= key) {
			end = key + 1;
			continue;
		}
		if (end)
			err = log_range(fs, w, oid, first, end);
		first = key;
		end = key + 1;
	}
	return err ?: log_range(fs, w, oid, first, end);
}

static void stamps_logged(struct log_writer *w)
{
	unsigned int i;

	for (i = 0; i < w->nstamps; i++)
		changed_logged(w->br, w->stamps[i].oid, w->stamps[i].stamp);
}

static int log_versions(struct tlfs_fs *fs, struct log_writer *w, struct inode *inode, u64 from)
{
	u64 v, lineage = TLFS_I(inode)->lineage;
	int err = 0;

	for (v = from; lineage && v <= TLFS_I(inode)->versions && !err; v++) {
		struct tlfs_key key = { lineage, TLFS_VERSION_KEY, v };
		struct tlfs_log_version *rec;
		u64 history;
		u16 size;

		rec = tlfs_log_add(w, TLFS_LOG_VERSION, lineage, sizeof(*rec));
		if (!rec)
			return w->err;
		rec->version = cpu_to_le64(v);
		err = tlfs_tree_lookup_at(&tlfs_node_ops, fs, &w->br->tree.root, &key, &rec->item,
				       sizeof(rec->item), &size);
		if (err == -ENOENT) {
			drop_last_record(w, sizeof(*rec));
			err = 0;
			continue;
		}
		if (!err && size != sizeof(rec->item))
			err = -EUCLEAN;
		if (err)
			break;
		history = le64_to_cpu(rec->item.history);
		if (!history)
			continue;
		err = log_changed_extents(fs, w, history);
		if (!err)
			err = log_inline(fs, w, history);
	}
	return err;
}

int tlfs_log_inode_state(struct tlfs_fs *fs, struct log_writer *w, struct inode *inode)
{
	struct tlfs_inode_item *item = tlfs_log_add(w, TLFS_LOG_INODE, inode->i_ino, sizeof(*item));
	void *changed = xa_load(&w->br->vers_changed, inode->i_ino);

	if (item)
		tlfs_fill_item(item, inode);
	if (changed && !w->err)
		w->err = log_versions(fs, w, inode, xa_to_value(changed));
	if (!w->err && S_ISREG(inode->i_mode))
		w->err = log_changed_extents(fs, w, inode->i_ino) ?: log_inline(fs, w, inode->i_ino);
	return w->err;
}

static void mark_logged_csums(struct tlfs_fs *fs, const struct log_writer *w)
{
	unsigned int i;

	for (i = 0; i < w->n; i++) {
		const u8 *block = w->blocks[i];
		u32 used = le32_to_cpu(((const struct tlfs_log_block *)block)->used), pos = LOG_HEADER;

		while (pos < used) {
			const struct tlfs_log_record *rec = (const struct tlfs_log_record *)(block + pos);

			if (le16_to_cpu(rec->type) == TLFS_LOG_CSUM)
				tlfs_csum_logged(fs, rec);
			pos += sizeof(*rec) + le16_to_cpu(rec->len);
		}
	}
}

static struct tlfs_logged logged_now(struct tlfs_fs *fs, struct inode *inode)
{
	struct tlfs_inode *ti = TLFS_I(inode);

	return (struct tlfs_logged){ fs->generation, ti->disk_size, ti->versions, test_bit(TLFS_UNSEALED, &ti->state) };
}

static bool extents_logged(struct tlfs_branch *br, u64 ino)
{
	struct changed_keys *d = xa_load(&br->ext_changed, ino);

	return !d || xa_empty(&d->keys);
}

bool tlfs_log_covers_data(struct inode *inode)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	struct tlfs_branch *br = TLFS_BR(inode);
	struct tlfs_inode *ti = TLFS_I(inode);
	struct tlfs_logged now;
	bool covered;

	if (ti->inlined || br->fresh)
		return false;
	down_read(&br->tree.lock);
	now = logged_now(fs, inode);
	covered = now.gen == ti->logged.gen && now.size == ti->logged.size && now.versions == ti->logged.versions &&
		  now.unsealed == ti->logged.unsealed && extents_logged(br, inode->i_ino);
	up_read(&br->tree.lock);
	return covered;
}

static int log_inode(struct inode *inode)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	struct log_writer w = { .br = TLFS_BR(inode) };
	struct tlfs_logged now;
	void *changed;
	u64 head;
	int err;

	if (w.br->fresh)
		return tlfs_commit(fs);
	tlfs_wait_merge(fs);
	err = tlfs_tx_begin_settled(fs);
	if (err)
		return err;
	mutex_lock(&fs->log_lock);
	down_write(&w.br->tree.lock);
	if (fs->names_lost || xa_load(&TLFS_BR(inode)->name_changed, inode->i_ino))
		err = -EAGAIN;
	else
		err = tlfs_namelog_write(fs, &w, inode);
	if (err && err != -EAGAIN)
		w.err = err;
	changed = xa_load(&w.br->vers_changed, inode->i_ino);
	now = logged_now(fs, inode);
	if (err != -EAGAIN)
		err = w.err ?: tlfs_log_inode_state(fs, &w, inode);
	up_write(&w.br->tree.lock);
	if (err == -EAGAIN) {
		mutex_unlock(&fs->log_lock);
		tlfs_tx_end(fs);
		free_writer(&w);
		return tlfs_commit(fs);
	}
	if (!err)
		err = write_log_blocks(fs, &w, &head);
	if (!err)
		err = write_anchor(fs, &w, fs->log_seq + 1, head);
	err = tlfs_wait_bhs(w.bhs, w.sent) ?: err;
	if (!err)
		err = blkdev_issue_flush(fs->sb->s_bdev);
	if (!err) {
		fs->log_seq++;
		fs->log_head = head;
		tlfs_namelog_logged(&w);
		stamps_logged(&w);
		mark_logged_csums(fs, &w);
		TLFS_I(inode)->logged = now;
		if (changed)
			xa_cmpxchg(&w.br->vers_changed, inode->i_ino, changed, xa_mk_value(TLFS_I(inode)->versions),
				   GFP_NOFS);
	}
	mutex_unlock(&fs->log_lock);
	tlfs_tx_end(fs);
	free_writer(&w);
	return err;
}

static void forget_changes(struct tlfs_fs *fs)
{
	struct tlfs_branch *br;
	unsigned long id;

	xa_for_each(&fs->branches, id, br) {
		xa_destroy(&br->name_changed);
		xa_destroy(&br->vers_changed);
		tlfs_log_forget_extents(br);
		tlfs_namelog_reset(br);
	}
}

void tlfs_log_release(struct tlfs_fs *fs)
{
	unsigned int i;

	for (i = 0; i < fs->log_nblocks; i++)
		tlfs_unreserve(fs, fs->log_blocks[i], 1);
	fs->log_nblocks = 0;
	fs->log_seq = 0;
	fs->log_head = 0;
	tlfs_clear_logged(fs);
}

void tlfs_log_needs_commit(struct tlfs_branch *br, struct inode *inode)
{
	if (xa_is_err(xa_store(&br->name_changed, inode->i_ino, xa_mk_value(1), GFP_NOFS)))
		br->fs->names_lost = true;
}

void tlfs_log_new_tx(struct tlfs_fs *fs)
{
	forget_changes(fs);
	fs->names_lost = false;
}

void tlfs_log_free(struct tlfs_fs *fs)
{
	forget_changes(fs);
	kfree(fs->log_blocks);
	fs->log_blocks = NULL;
	fs->log_cap = 0;
	fs->log_nblocks = 0;
}

struct anchor {
	u64 seq;
	u64 head;
};

static unsigned int find_anchors(struct tlfs_fs *fs, struct anchor *found)
{
	unsigned int slot, n = 0;

	for (slot = 0; slot < TLFS_LOG_ANCHORS; slot++) {
		struct buffer_head *bh = sb_bread(fs->sb, TLFS_LOG_ANCHOR(fs->rc_pages) + slot);
		const struct tlfs_log_anchor *a;

		if (!bh)
			continue;
		a = (const struct tlfs_log_anchor *)bh->b_data;
		if (le32_to_cpu(a->magic) == TLFS_ANCHOR_MAGIC && tlfs_block_csum_ok(a) &&
		    le64_to_cpu(a->committed) == fs->committed) {
			found[n].seq = le64_to_cpu(a->seq);
			found[n++].head = le64_to_cpu(a->head);
		}
		brelse(bh);
	}
	if (n > 1 && found[1].seq > found[0].seq)
		swap(found[0], found[1]);
	return n;
}

static int read_chain(struct tlfs_fs *fs, u64 seq, u64 head, u8 ***out, unsigned int *count)
{
	unsigned int n = 0, cap = 0;
	u8 **blocks = NULL;
	u64 bnr = head;

	while (bnr) {
		struct buffer_head *bh;
		const struct tlfs_log_block *lb;
		u8 *copy;

		if (bnr < fs->data_start || bnr >= fs->total_blocks || n >= fs->total_blocks)
			goto bad;
		bh = sb_bread(fs->sb, bnr);
		if (!bh)
			goto bad;
		lb = (const struct tlfs_log_block *)bh->b_data;
		if (le32_to_cpu(lb->magic) != TLFS_LOG_MAGIC || !tlfs_block_csum_ok(lb) ||
		    le64_to_cpu(lb->bytenr) != bnr || le64_to_cpu(lb->committed) != fs->committed ||
		    le64_to_cpu(lb->seq) > seq || le32_to_cpu(lb->used) < LOG_HEADER ||
		    le32_to_cpu(lb->used) > TLFS_BLOCK_SIZE) {
			brelse(bh);
			goto bad;
		}
		if (n == cap) {
			u8 **more = krealloc(blocks, (cap = cap ? cap * 2 : 16) * sizeof(*blocks), GFP_KERNEL);

			if (!more) {
				brelse(bh);
				goto nomem;
			}
			blocks = more;
		}
		copy = kmemdup(bh->b_data, TLFS_BLOCK_SIZE, GFP_KERNEL);
		bnr = le64_to_cpu(lb->prev);
		brelse(bh);
		if (!copy)
			goto nomem;
		blocks[n++] = copy;
	}
	*out = blocks;
	*count = n;
	return 0;
bad:
	while (n)
		kfree(blocks[--n]);
	kfree(blocks);
	return -EUCLEAN;
nomem:
	while (n)
		kfree(blocks[--n]);
	kfree(blocks);
	return -ENOMEM;
}

static bool is_history(struct tlfs_op *op, u64 ino)
{
	struct tlfs_key key = { ino, TLFS_INODE_KEY, 0 };
	struct tlfs_inode_item it;
	u16 size;

	return tlfs_op_lookup(op, &key, &it, sizeof(it), &size) == -ENOENT;
}

static int drop_extents(struct tlfs_op *op, u64 ino, u64 first, u64 end)
{
	bool history = is_history(op, ino);
	struct tlfs_key after = extents_from(ino, first), key;
	struct tlfs_zextent ext;
	u16 size;
	int err;

	for (;;) {
		err = tlfs_op_next(op, &after, &key, &ext, sizeof(ext), &size);
		if (past_extents(err, &key, ino))
			return 0;
		if (err)
			return err;
		after = key;
		if (key.offset >= end)
			return 0;
		if (history)
			tlfs_br_add(op->br, &op->br->history_blocks, -le64_to_cpu(ext.ext.blocks));
		err = tlfs_op_delete(op, &key);
		if (err)
			return err;
	}
}

static int apply_extents(struct tlfs_op *op, u64 ino, const struct tlfs_log_extent *x, unsigned int n)
{
	unsigned int i;
	int err = 0;
	bool history = is_history(op, ino);

	for (i = 0; i < n && !err; i++) {
		u64 first = le64_to_cpu(x[i].first), count = le64_to_cpu(x[i].count);
		struct tlfs_key key = { ino, TLFS_EXTENT_KEY, first + count - 1 };
		struct tlfs_extent ext = { x[i].bytenr, x[i].count, x[i].flags };

		err = tlfs_ref_range(op->fs, le64_to_cpu(x[i].bytenr), count, 1);
		if (!err)
			err = tlfs_op_put(op, &key, &ext, sizeof(ext), false);
		if (!err && history)
			tlfs_br_add(op->br, &op->br->history_blocks, count);
	}
	return err;
}

static int apply_version(struct tlfs_op *op, u64 lineage, const struct tlfs_log_version *rec, u16 len)
{
	struct tlfs_key key = { lineage, TLFS_VERSION_KEY, 0 };
	struct tlfs_history_item hi;
	u64 history, seq;
	int err;

	if (len != sizeof(*rec))
		return -EUCLEAN;
	key.offset = le64_to_cpu(rec->version);
	history = le64_to_cpu(rec->item.history);
	if (max(history, lineage) >= op->fs->next_ino)
		op->fs->next_ino = max(history, lineage) + 1;
	err = tlfs_op_put(op, &key, &rec->item, len - sizeof(rec->version), true);
	if (err)
		return err;
	seq = le64_to_cpu(rec->item.seq);
	if (seq >= op->fs->next_seq)
		op->fs->next_seq = seq + 1;
	key = (struct tlfs_key){ TLFS_HISTORY_OBJECTID, TLFS_HISTORY_KEY, seq };
	hi = (struct tlfs_history_item){ cpu_to_le64(lineage), rec->version };
	err = tlfs_op_put(op, &key, &hi, sizeof(hi), true);
	if (!err && le64_to_cpu(rec->version) == 1)
		err = tlfs_op_put_lineage(op, lineage, 0, seq);
	return err;
}

static int apply_owner(struct tlfs_op *op, u64 ino, const struct tlfs_inode_item *it)
{
	u64 lineage = le64_to_cpu(it->lineage);

	if (!lineage)
		return 0;
	if (lineage >= op->fs->next_ino)
		op->fs->next_ino = lineage + 1;
	return tlfs_op_put_lineage(op, lineage, ino, 0);
}

static int apply_record(struct tlfs_op *op, const struct tlfs_log_record *rec, unsigned int *records,
			struct namelog_replay *r)
{
	u64 ino = le64_to_cpu(rec->ino);
	u16 len = le16_to_cpu(rec->len);
	const void *payload = rec + 1;
	struct tlfs_key key = { ino, TLFS_INODE_KEY, 0 };
	struct tlfs_inode_item old;
	u16 size;

	(*records)++;
	switch (le16_to_cpu(rec->type)) {
	case TLFS_LOG_INODE:
		if (len != sizeof(struct tlfs_inode_item))
			return -EUCLEAN;
		if (tlfs_op_lookup(op, &key, &old, sizeof(old), &size) && !xa_load(&r->inodes, ino))
			return -EUCLEAN;
		return tlfs_op_put(op, &key, payload, len, true) ?: apply_owner(op, ino, payload);
	case TLFS_LOG_VERSION:
		return apply_version(op, ino, payload, len);
	case TLFS_LOG_DROP_EXTENTS:
		return drop_extents(op, ino, 0, U64_MAX);
	case TLFS_LOG_DROP_RANGE:
		if (len != sizeof(struct tlfs_log_range))
			return -EUCLEAN;
		return drop_extents(op, ino, le64_to_cpu(((const struct tlfs_log_range *)payload)->first),
				    le64_to_cpu(((const struct tlfs_log_range *)payload)->end));
	case TLFS_LOG_EXTENTS:
		if (len % sizeof(struct tlfs_log_extent))
			return -EUCLEAN;
		return apply_extents(op, ino, payload, len / sizeof(struct tlfs_log_extent));
	case TLFS_LOG_INLINE:
		return apply_inline(op, ino, payload, len);
	case TLFS_LOG_CSUM:
		return tlfs_csum_replay(op->fs, rec);
	default:
		return tlfs_namelog_apply(op, rec, r);
	}
}

static int switch_branch(struct tlfs_op *op, u64 id)
{
	struct tlfs_branch *br;

	if (op->br->id == id)
		return 0;
	br = xa_load(&op->fs->branches, id);
	if (!br)
		return -EUCLEAN;
	tlfs_op_leave(op, 0);
	tlfs_op_enter(br, op);
	op->changed = true;
	return 0;
}

static int apply_block(struct tlfs_op *op, const u8 *block, unsigned int *records, struct namelog_replay *r)
{
	u32 used = le32_to_cpu(((const struct tlfs_log_block *)block)->used);
	u32 pos = LOG_HEADER;
	int err = 0;

	while (!err && pos < used) {
		const struct tlfs_log_record *rec = (const struct tlfs_log_record *)(block + pos);

		if (used - pos < sizeof(*rec) || used - pos - sizeof(*rec) < le16_to_cpu(rec->len))
			return -EUCLEAN;
		err = switch_branch(op, le32_to_cpu(rec->branch) ?: TLFS_MAIN_BRANCH);
		if (!err)
			err = apply_record(op, rec, records, r);
		pos += sizeof(*rec) + le16_to_cpu(rec->len);
	}
	return err;
}

static int visit_extents(struct tlfs_fs *fs, u8 **blocks, unsigned int n, bool reserve)
{
	unsigned int i;
	int err = 0;

	for (i = 0; i < n && !err; i++) {
		u32 used = le32_to_cpu(((const struct tlfs_log_block *)blocks[i])->used);
		u32 pos = LOG_HEADER;

		while (!err && pos < used) {
			const struct tlfs_log_record *rec = (const struct tlfs_log_record *)(blocks[i] + pos);
			const struct tlfs_log_extent *x = (const struct tlfs_log_extent *)(rec + 1);
			u16 len;
			unsigned int k;

			if (used - pos < sizeof(*rec) || used - pos - sizeof(*rec) < le16_to_cpu(rec->len))
				return -EUCLEAN;
			len = le16_to_cpu(rec->len);
			for (k = 0; le16_to_cpu(rec->type) == TLFS_LOG_EXTENTS && k < len / sizeof(*x) && !err; k++) {
				u64 start = le64_to_cpu(x[k].bytenr), count = le64_to_cpu(x[k].count);

				if (reserve)
					err = tlfs_reserve_range(fs, start, count);
				else
					tlfs_unreserve(fs, start, count);
			}
			pos += sizeof(*rec) + len;
		}
	}
	return err;
}

int tlfs_log_inode(struct inode *inode)
{
	u64 start = TLFS_TRACE_START(tlfs_log_inode);
	int err = log_inode(inode);

	trace_tlfs_log_inode(inode->i_sb->s_dev, inode->i_ino, err, start);
	return err;
}

static void free_chain(u8 **blocks, unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n; i++)
		kfree(blocks[i]);
	kfree(blocks);
}

int tlfs_log_replay(struct tlfs_fs *fs)
{
	unsigned int n = 0, records = 0, i;
	u8 **blocks = NULL;
	struct tlfs_op op;
	struct anchor anchors[TLFS_LOG_ANCHORS];
	unsigned int found = find_anchors(fs, anchors), a;
	int err = 0;

	for (a = 0; a < found; a++) {
		err = read_chain(fs, anchors[a].seq, anchors[a].head, &blocks, &n);
		if (err != -EUCLEAN)
			break;
	}
	if (err == -EUCLEAN)
		tlfs_err(fs->sb, "log is damaged");
	else if (!err && a)
		pr_info("tlfs (%s): log of anchor %llu is incomplete, replaying anchor %llu\n", fs->sb->s_id,
			anchors[0].seq, anchors[a].seq);
	if (err || !found)
		return err;
	if (n && bdev_read_only(fs->sb->s_bdev)) {
		tlfs_err(fs->sb, "the log needs replay but the device is read-only; mount with norecovery to skip it");
		free_chain(blocks, n);
		return -EROFS;
	}
	err = visit_extents(fs, blocks, n, true);
	if (!err)
		err = tlfs_op_begin(&fs->main, &op, TLFS_RSV_FORCE | 16);
	if (!err) {
		struct namelog_replay r;

		xa_init(&r.ops);
		xa_init(&r.inodes);
		op.changed = true;
		for (i = n; i > 0 && !err; i--)
			err = apply_block(&op, blocks[i - 1], &records, &r);
		err = err ?: tlfs_namelog_settle(&op, &r);
		err = tlfs_op_end(&op, err);
		xa_destroy(&r.ops);
		xa_destroy(&r.inodes);
	}
	visit_extents(fs, blocks, n, false);
	free_chain(blocks, n);
	if (err) {
		tlfs_err(fs->sb, "log replay failed (%d)", err);
		return err;
	}
	pr_info("tlfs (%s): replayed %u log record(s) from %u block(s)\n", fs->sb->s_id, records, n);
	return sb_rdonly(fs->sb) ? 0 : tlfs_commit(fs);
}
