// SPDX-License-Identifier: GPL-2.0
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/file.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/uaccess.h>
#include <linux/unaligned.h>

#include <tlfs/ioctl.h>

#include "lines.h"

#define EDIT_RANGES 4096
#define EDIT_TEXT (1U << 20)

static int edit_fetch(struct tlfs_edit_job *f)
{
	u64 total = 0, at = 0;
	u32 i;

	if (!f->req.nranges || f->req.nranges > EDIT_RANGES)
		return -EINVAL;
	f->ranges = kvmalloc_array(f->req.nranges, sizeof(*f->ranges), GFP_KERNEL);
	if (!f->ranges)
		return -ENOMEM;
	if (copy_from_user(f->ranges, u64_to_user_ptr(f->req.ranges), f->req.nranges * sizeof(*f->ranges)))
		return -EFAULT;
	for (i = 0; i < f->req.nranges; i++)
		total += f->ranges[i].len;
	if (total > EDIT_TEXT)
		return -E2BIG;
	f->text = kvmalloc(total + 1, GFP_KERNEL);
	if (!f->text)
		return -ENOMEM;
	for (i = 0; i < f->req.nranges; i++) {
		const char *t = f->text + at;
		u32 len = f->ranges[i].len, lines = 0, k;

		if (copy_from_user(f->text + at, u64_to_user_ptr(f->ranges[i].text), len))
			return -EFAULT;
		for (k = 0; k < len; k++)
			lines += t[k] == '\n';
		if (lines != f->ranges[i].lines || (len && t[len - 1] != '\n'))
			return -EINVAL;
		f->ranges[i].text = at;
		at += len;
	}
	return 0;
}

static void put_eol(char *buf, u64 *pos, bool crlf)
{
	if (crlf)
		buf[(*pos)++] = '\r';
	buf[(*pos)++] = '\n';
}

static int refine(struct tlfs_plan *p)
{
	struct tlfs_hunk *coarse = p->hunks;
	u32 n = p->nhunks, cap = 0, i;
	int err = 0;

	p->hunks = NULL;
	p->nhunks = 0;
	for (i = 0; !err && i < n; i++)
		err = tlfs_line_diff_range(p->o.hash, coarse[i].old_pos, coarse[i].old_pos + coarse[i].del, p->t.hash,
					   coarse[i].new_pos, coarse[i].new_pos + coarse[i].ins, &p->hunks, &p->nhunks,
					   &cap);
	kvfree(coarse);
	return err;
}

static bool needs_restore(const struct tlfs_order *o, const u32 *alive, const struct tlfs_edit_range *r, u32 id)
{
	u32 k;

	if (!tlfs_has_id(alive, o->n, id))
		return true;
	for (k = r->start; k < r->start + r->count; k++)
		if (o->line_id[k] == id)
			return true;
	return false;
}

static int edit_build(struct tlfs_branch *br, u64 base_size, struct tlfs_edit_job *f)
{
	const struct tlfs_text *cur = &f->snap->t;
	struct tlfs_order *o = &f->p.o;
	bool crlf = o->flags & TLFS_LINES_CRLF;
	u64 cap = base_size + 2 * (u64)o->n + 2, pos = 0;
	u32 i, oi = 0, cap_hunks = 0, lines = 0, *alive = NULL;
	const u32 *ids = f->ids;
	s64 shift = 0;
	int err = 0;

	for (i = 0; i < f->req.nranges; i++) {
		cap += f->ranges[i].len + 2 * (u64)f->ranges[i].lines;
		lines += f->ranges[i].lines;
	}
	if (cur->len > base_size)
		return -EUCLEAN;
	if (cap > TLFS_LINES_FILE_MAX + EDIT_TEXT * 2)
		return -EFBIG;
	f->p.t.buf = kvmalloc(cap + LINE_ROOM, GFP_KERNEL);
	if (!f->p.t.buf)
		return -ENOMEM;
	if (ids) {
		alive = tlfs_sorted_ids(o);
		f->p.given = kvcalloc(o->n + lines + 1, sizeof(u32), GFP_KERNEL);
		if (!alive || !f->p.given)
			err = -ENOMEM;
	}
	for (i = 0; !err && i <= f->req.nranges; i++) {
		const struct tlfs_edit_range *r = i < f->req.nranges ? &f->ranges[i] : NULL;
		u32 until = r ? r->start : o->n, k, added;
		const char *s, *end;

		if (r && (r->start < oi || r->start > o->n || r->count > o->n - r->start)) {
			err = r->start < oi ? -EINVAL : -ERANGE;
			break;
		}
		for (; oi < until; oi++) {
			memcpy(f->p.t.buf + pos, cur->buf + cur->start[oi], cur->size[oi]);
			pos += cur->size[oi];
			put_eol(f->p.t.buf, &pos, crlf);
		}
		if (!r)
			break;
		s = f->text + r->text;
		end = s + r->len;
		for (k = 0, added = 0; k < r->lines; k++) {
			const char *nl = memchr(s, '\n', end - s);
			u32 given = ids ? *ids++ : 0;

			if (!nl || nl - s > LINE_ROOM) {
				err = nl ? -E2BIG : -EINVAL;
				break;
			}
			if (!given || needs_restore(o, alive, r, given)) {
				memcpy(f->p.t.buf + pos, s, nl - s);
				pos += nl - s;
				put_eol(f->p.t.buf, &pos, crlf);
				if (given)
					f->p.given[r->start + shift + added] = given;
				added++;
			}
			s = nl + 1;
		}
		if (!err && s != end)
			err = -EINVAL;
		if (!err && (r->count || added))
			err = tlfs_add_hunk(&f->p.hunks, &f->p.nhunks, &cap_hunks,
				       (struct tlfs_hunk){ r->start, r->count, r->start + shift, added });
		shift += (s64)added - r->count;
		oi = r->start + r->count;
	}
	kvfree(alive);
	if (err)
		return err;
	if ((o->flags & TLFS_LINES_NOEOL) && pos)
		pos -= crlf ? 2 : 1;
	if (pos > READ_ONCE(br->fs->lines_max))
		return -EFBIG;
	f->p.t.len = pos;
	err = tlfs_text_split(&f->p.t);
	if (err == -EINVAL)
		return -EILSEQ;
	if (err)
		return err;
	f->p.text = true;
	f->p.prev = true;
	return f->p.given ? 0 : refine(&f->p);
}

static int write_runs(struct tlfs_edit_job *f)
{
	struct block_device *bdev = f->inode->i_sb->s_bdev;
	u64 blocks = DIV_ROUND_UP(f->p.t.len, TLFS_BLOCK_SIZE), at = 0, i;
	struct page **pages = kvcalloc(blocks, sizeof(*pages), GFP_KERNEL);
	struct bio *bio = NULL;
	struct blk_plug plug;
	int err = pages ? 0 : -ENOMEM;
	u32 r;

	for (i = 0; !err && i < blocks; i++) {
		u64 n = min_t(u64, TLFS_BLOCK_SIZE, f->p.t.len - i * TLFS_BLOCK_SIZE);

		pages[i] = alloc_page(GFP_KERNEL);
		if (!pages[i]) {
			err = -ENOMEM;
			break;
		}
		memcpy_to_page(pages[i], 0, f->p.t.buf + i * TLFS_BLOCK_SIZE, n);
		memzero_page(pages[i], n, TLFS_BLOCK_SIZE - n);
	}
	blk_start_plug(&plug);
	for (r = 0; !err && r < f->nruns; r++)
		for (i = 0; i < f->run_count[r]; i++, at++) {
			if (!i || !bio_add_page(bio, pages[at], TLFS_BLOCK_SIZE, 0)) {
				bio = blk_next_bio(bio, bdev, min_t(u64, f->run_count[r] - i, BIO_MAX_VECS), REQ_OP_WRITE,
						   GFP_KERNEL);
				bio->bi_iter.bi_sector = (f->run_start[r] + i) << (TLFS_BLOCK_SHIFT - SECTOR_SHIFT);
				__bio_add_page(bio, pages[at], TLFS_BLOCK_SIZE, 0);
			}
		}
	if (bio) {
		err = submit_bio_wait(bio) ?: err;
		bio_put(bio);
	}
	blk_finish_plug(&plug);
	for (i = 0; pages && i < blocks; i++)
		if (pages[i])
			__free_page(pages[i]);
	kvfree(pages);
	return err;
}

static void edit_unreserve(struct tlfs_fs *fs, struct tlfs_edit_job *f)
{
	while (f->nruns) {
		f->nruns--;
		tlfs_unreserve(fs, f->run_start[f->nruns], f->run_count[f->nruns]);
	}
}

static int edit_write(struct tlfs_fs *fs, struct tlfs_edit_job *f)
{
	u64 need = DIV_ROUND_UP(f->p.t.len, TLFS_BLOCK_SIZE), done = 0;
	int err = 0;

	f->inl = f->p.t.len && tlfs_may_inline(f->inode, 0, f->p.t.len);
	if (f->inl)
		return 0;
	if (tlfs_avail_after_commit(fs, need) < (s64)need)
		return -ENOSPC;
	while (!err && done < need) {
		u64 start, got;

		err = tlfs_reserve(fs, 0, need - done, &start, &got);
		if (err)
			break;
		f->run_start[f->nruns] = start;
		f->run_count[f->nruns++] = got;
		done += got;
	}
	if (!err)
		err = write_runs(f);
	if (err)
		edit_unreserve(fs, f);
	return err;
}

static int place(struct tlfs_op *op, struct tlfs_edit_job *f)
{
	struct inode *inode = f->inode;
	u64 first = 0;
	u32 i;
	int err;

	if (f->inl) {
		err = tlfs_set_range(op, inode, 1, U64_MAX, 0, 0) ?: tlfs_op_set_inline(op, inode, f->p.t.buf, f->p.t.len);
	} else {
		err = tlfs_set_range(op, inode, DIV_ROUND_UP(f->p.t.len, TLFS_BLOCK_SIZE), U64_MAX, 0, 0);
		for (i = 0; !err && i < f->nruns; i++) {
			tlfs_claim(op->fs, f->run_start[i], f->run_count[i]);
			err = tlfs_set_range(op, inode, first, first + f->run_count[i], f->run_start[i],
					     tlfs_stamp(inode, 0));
			first += f->run_count[i];
		}
		f->nruns = 0;
	}
	if (err)
		return err;
	i_size_write(inode, f->p.t.len);
	TLFS_I(inode)->disk_size = f->p.t.len;
	inode_set_mtime_to_ts(inode, inode_set_ctime_current(inode));
	return 0;
}

static int edit_apply(struct tlfs_op *op, struct tlfs_edit_job *f, u64 group)
{
	struct inode *inode = f->inode;
	struct tlfs_inode *ti = TLFS_I(inode);
	struct tlfs_line_state st;
	u64 lineage = ti->lineage, first_rec;
	int err = place(op, f) ?: tlfs_op_seal(op, inode, group);

	if (!err)
		err = tlfs_line_state_read(op->br, op, lineage, &st);
	if (err)
		return err;
	f->version = ti->versions;
	first_rec = le64_to_cpu(st.next_rec);
	err = tlfs_op_store_plan(op, lineage, f->version, &f->p, &st);
	if (!err)
		err = tlfs_op_set_lines_flag(op, lineage, f->version, first_rec);
	st.converted = cpu_to_le64(f->version);
	if (!err)
		err = tlfs_line_state_put(op, lineage, &st);
	if (!err)
		err = tlfs_op_drop_old_history(op, lineage, f->version - 1);
	if (!err && f->undo_hi)
		err = tlfs_op_reopen_conflicts(op, inode, lineage, f->undo_lo, f->undo_hi);
	if (!err)
		err = tlfs_op_resolve_touched(op, inode, lineage, f->version, f->base);
	if (!err)
		err = tlfs_op_put_conflicts(op, lineage, f, group);
	if (!err)
		tlfs_log_needs_commit(op->br, inode);
	return err;
}

static u32 edit_rsv(const struct tlfs_edit_job *files, u32 n)
{
	u32 i, items = 2;

	for (i = 0; i < n; i++)
		items += DIV_ROUND_UP(files[i].p.t.n, TLFS_RSV_BATCH) + 4;
	return items;
}

static int put_group(struct tlfs_op *op, u64 group, struct tlfs_edit_job *files, u32 n, const char *agent, u32 alen)
{
	size_t size = sizeof(struct tlfs_group) + n * sizeof(struct tlfs_group_file) + alen;
	struct tlfs_key key = { TLFS_GROUP_OBJECTID, TLFS_GROUP_KEY, group };
	struct tlfs_group *g = kzalloc(size, GFP_KERNEL);
	struct tlfs_group_file *gf = (struct tlfs_group_file *)(g + 1);
	struct timespec64 now;
	u32 i;
	int err;

	BUILD_BUG_ON(sizeof(struct tlfs_group) + TLFS_GROUP_FILES * sizeof(struct tlfs_group_file) + TLFS_GROUP_AGENT >
		     TLFS_MAX_ITEM);
	if (!g)
		return -ENOMEM;
	ktime_get_real_ts64(&now);
	g->time.sec = cpu_to_le64(now.tv_sec);
	g->time.nsec = cpu_to_le32(now.tv_nsec);
	g->uid = cpu_to_le32(from_kuid(&init_user_ns, current_fsuid()));
	g->pid = cpu_to_le32(task_tgid_nr(current));
	strscpy_pad(g->comm, current->comm);
	g->nfiles = cpu_to_le16(n);
	g->agent_len = cpu_to_le16(alen);
	for (i = 0; i < n; i++)
		gf[i] = (struct tlfs_group_file){ cpu_to_le64(files[i].inode->i_ino),
						  cpu_to_le64(TLFS_I(files[i].inode)->lineage),
						  cpu_to_le64(files[i].version) };
	memcpy(gf + n, agent, alen);
	err = tlfs_op_put(op, &key, g, size, false);
	kfree(g);
	if (!err && group > TLFS_GROUPS_KEPT) {
		key.offset = group - TLFS_GROUPS_KEPT;
		err = tlfs_op_delete(op, &key);
		if (err == -ENOENT)
			err = 0;
	}
	return err;
}

static int line_version(struct tlfs_branch *br, u64 lineage, u64 version, struct tlfs_version_item *item)
{
	int err = tlfs_lookup_version(br, lineage, version, item);

	if (err)
		return err == -ENOENT ? -ESTALE : err;
	if (!(le64_to_cpu(item->flags) & TLFS_VERSION_LINES))
		return le64_to_cpu(item->size) > READ_ONCE(br->fs->lines_max) ? -EFBIG : -EILSEQ;
	return 0;
}

static int edit_prepare(struct tlfs_fs *fs, struct tlfs_edit_job *f)
{
	struct inode *inode = f->inode;
	struct tlfs_inode *ti = TLFS_I(inode);
	struct tlfs_version_item item, base;
	struct tlfs_line_snap *old = NULL;
	struct tlfs_order prior = { 0 };
	bool behind;
	int err;

	err = tlfs_may_rewrite(inode);
	if (err)
		return err;
	if (tlfs_no_history(inode) || tlfs_lines_off(inode))
		return -EOPNOTSUPP;
	err = tlfs_version_seal(inode);
	if (!err)
		err = filemap_write_and_wait(inode->i_mapping);
	if (err)
		return err;
	if (!ti->versions || !f->req.base || f->req.base > ti->versions)
		return -ESTALE;
	f->base = f->req.base;
	err = tlfs_lines_convert(inode);
	behind = f->req.base != ti->versions;
	if (!err)
		err = line_version(TLFS_BR(inode), ti->lineage, ti->versions, &item);
	if (!err && behind)
		err = line_version(TLFS_BR(inode), ti->lineage, f->req.base, &base) ?:
		      tlfs_snap_get(inode, ti->lineage, f->req.base, le64_to_cpu(base.size), &old) ?:
		      tlfs_snap_order(old, &prior);
	if (!err)
		err = tlfs_snap_get(inode, ti->lineage, ti->versions, le64_to_cpu(item.size), &f->snap) ?:
		      tlfs_snap_order(f->snap, &f->p.o);
	if (!err && !f->loaded)
		err = edit_fetch(f);
	if (!err && behind)
		err = tlfs_merge(TLFS_BR(inode), ti->lineage, f, &prior, &f->p.o);
	tlfs_free_order(&prior);
	tlfs_snap_put(old);
	f->req.base = ti->versions;
	return err ? err : edit_build(TLFS_BR(inode), le64_to_cpu(item.size), f);
}

static void edit_release(struct tlfs_edit_job *f)
{
	kvfree(f->ranges);
	kvfree(f->text);
	kvfree(f->ids);
	tlfs_free_plan(&f->p);
	tlfs_free_conflicts(f);
	tlfs_snap_put(f->snap);
}

static int by_ino(const void *a, const void *b)
{
	u64 x = ((const struct tlfs_edit_job *)a)->inode->i_ino, y = ((const struct tlfs_edit_job *)b)->inode->i_ino;

	return x < y ? -1 : x > y;
}

static void swap_files(void *a, void *b, int size)
{
	struct tlfs_edit_job t;

	memcpy(&t, a, sizeof(t));
	memcpy(a, b, sizeof(t));
	memcpy(b, &t, sizeof(t));
}

static int edit_run(struct tlfs_fs *fs, struct tlfs_edit_job *files, u32 n, const char *agent, u32 alen, u64 *group)
{
	struct inode **v = kvmalloc_array(n, sizeof(*v), GFP_KERNEL);
	struct tlfs_lock_set set;
	struct tlfs_op op;
	u32 i;
	int err = v ? 0 : -ENOMEM;

	for (i = 0; !err && i < n; i++) {
		v[i] = files[i].inode;
		if (TLFS_BR(v[i]) != TLFS_BR(v[0]))
			err = -EXDEV;
	}
	if (err) {
		kvfree(v);
		return err;
	}
	tlfs_lock_set_begin(&set, v, n);
	for (i = 0; !err && i < n; i++)
		err = edit_prepare(fs, &files[i]);
	for (i = 0; !err && i < n; i++)
		err = edit_write(fs, &files[i]);
	if (!err) {
		tlfs_lock_set_mappings(&set);
		err = tlfs_op_begin_set(TLFS_BR(v[0]), &op, TLFS_RSV_ITEMS(edit_rsv(files, n)), &set);
	}
	if (!err) {
		*group = tlfs_take_id(fs, &fs->next_group);
		for (i = 0; !err && i < n; i++)
			err = edit_apply(&op, &files[i], *group);
		if (!err)
			err = put_group(&op, *group, files, n, agent, alen);
		err = tlfs_op_end(&op, err);
	}
	for (i = 0; !err && i < n; i++)
		tlfs_snap_plan(files[i].inode, TLFS_I(files[i].inode)->lineage, files[i].version, &files[i].p);
	for (i = 0; i < set.mapped; i++)
		truncate_inode_pages(v[i]->i_mapping, 0);
	for (i = 0; i < n; i++)
		edit_unreserve(fs, &files[i]);
	tlfs_lock_set_end(&set);
	kvfree(v);
	return err;
}

static int put_result(struct tlfs_edit_file __user *u, const struct tlfs_edit_job *f)
{
	u64 ptr;
	u32 max, i;

	if (put_user(f->version, &u->version) || put_user(f->nconflicts, &u->nconflicts) ||
	    get_user(ptr, &u->conflicts) || get_user(max, &u->max_conflicts))
		return -EFAULT;
	for (i = 0; i < f->nconflicts && i < max; i++)
		if (put_user(f->conflicts[i].id, (u64 __user *)u64_to_user_ptr(ptr) + i))
			return -EFAULT;
	return 0;
}

long tlfs_edit_ioctl(struct file *file, struct tlfs_edit_arg __user *uarg)
{
	struct super_block *sb = file_inode(file)->i_sb;
	struct tlfs_fs *fs = TLFS_FS(sb);
	struct tlfs_edit_arg arg;
	struct tlfs_edit_job *files;
	char agent[TLFS_GROUP_AGENT];
	u32 i;
	int err = 0;

	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	if (!arg.nfiles || arg.nfiles > TLFS_GROUP_FILES || arg.agent_len > TLFS_GROUP_AGENT)
		return -EINVAL;
	if (copy_from_user(agent, u64_to_user_ptr(arg.agent), arg.agent_len))
		return -EFAULT;
	files = kvcalloc(arg.nfiles, sizeof(*files), GFP_KERNEL);
	if (!files)
		return -ENOMEM;
	for (i = 0; !err && i < arg.nfiles; i++) {
		struct tlfs_edit_file __user *u = u64_to_user_ptr(arg.files) + i * sizeof(struct tlfs_edit_file);

		if (copy_from_user(&files[i].req, u, sizeof(files[i].req))) {
			err = -EFAULT;
			break;
		}
		files[i].file = fget(files[i].req.fd);
		if (!files[i].file)
			err = -EBADF;
		else if (file_inode(files[i].file)->i_sb != sb || !S_ISREG(file_inode(files[i].file)->i_mode))
			err = -EXDEV;
		else if (!(files[i].file->f_mode & FMODE_WRITE))
			err = -EBADF;
		else
			files[i].inode = file_inode(files[i].file);
	}
	if (!err) {
		sort(files, arg.nfiles, sizeof(*files), by_ino, swap_files);
		for (i = 1; i < arg.nfiles; i++)
			if (files[i].inode == files[i - 1].inode)
				err = -EINVAL;
	}
	if (!err) {
		sb_start_write(sb);
		err = edit_run(fs, files, arg.nfiles, agent, arg.agent_len, &arg.group);
		sb_end_write(sb);
	}
	for (i = 0; !err && i < arg.nfiles; i++) {
		struct tlfs_edit_file __user *u = u64_to_user_ptr(arg.files);

		for (u32 k = 0; k < arg.nfiles; k++) {
			s32 fd;

			if (get_user(fd, &u[k].fd))
				err = -EFAULT;
			else if (fd == files[i].req.fd)
				err = put_result(&u[k], &files[i]);
		}
	}
	if (!err && copy_to_user(uarg, &arg, sizeof(arg)))
		err = -EFAULT;
	for (i = 0; i < arg.nfiles; i++) {
		if (files[i].file)
			fput(files[i].file);
		edit_release(&files[i]);
	}
	kvfree(files);
	return err;
}

long tlfs_group_ioctl(struct file *file, struct tlfs_group_info __user *uarg)
{
	size_t room = sizeof(struct tlfs_group) + TLFS_GROUP_FILES * sizeof(struct tlfs_group_file) + TLFS_GROUP_AGENT;
	struct tlfs_group_info *info = kzalloc(sizeof(*info), GFP_KERNEL);
	struct tlfs_group *g = kmalloc(room, GFP_KERNEL);
	const struct tlfs_group_file *gf;
	struct tlfs_key key = { TLFS_GROUP_OBJECTID, TLFS_GROUP_KEY, 0 };
	u16 size, i, n;
	int err = info && g ? 0 : -ENOMEM;

	if (!err && get_user(info->group, &uarg->group))
		err = -EFAULT;
	key.offset = info ? info->group : 0;
	if (!err)
		err = tlfs_br_lookup(TLFS_BR(file_inode(file)), &key, g, room, &size);
	n = err ? 0 : le16_to_cpu(g->nfiles);
	if (!err && (size < sizeof(*g) || n > TLFS_GROUP_FILES || le16_to_cpu(g->agent_len) > TLFS_GROUP_AGENT ||
		     size != sizeof(*g) + n * sizeof(*gf) + le16_to_cpu(g->agent_len)))
		err = -EUCLEAN;
	if (!err) {
		gf = (const struct tlfs_group_file *)(g + 1);
		info->time_sec = le64_to_cpu(g->time.sec);
		info->time_nsec = le32_to_cpu(g->time.nsec);
		info->uid = le32_to_cpu(g->uid);
		info->pid = le32_to_cpu(g->pid);
		info->nfiles = n;
		memcpy(info->comm, g->comm, sizeof(info->comm));
		memcpy(info->agent, gf + n, le16_to_cpu(g->agent_len));
		for (i = 0; i < n; i++) {
			info->ino[i] = le64_to_cpu(gf[i].ino);
			info->version[i] = le64_to_cpu(gf[i].version);
		}
		if (copy_to_user(uarg, info, sizeof(*info)))
			err = -EFAULT;
	}
	kfree(info);
	kfree(g);
	return err;
}

static int resolve_ours(struct file *file, const struct tlfs_conflict *h)
{
	struct inode *inode = file_inode(file);
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	u32 len = le32_to_cpu(h->ours_len), i, start = 0, count = 0, lines = 0;
	const char *ours = (const char *)tlfs_conflict_ours(h);
	struct tlfs_edit_job *job = kvzalloc(sizeof(*job), GFP_KERNEL);
	struct tlfs_branch *br = TLFS_BR(inode);
	struct tlfs_order o = { 0 };
	u64 lineage = READ_ONCE(TLFS_I(inode)->lineage), version, group;
	int err = job ? tlfs_lines_convert(inode) : -ENOMEM;

	version = READ_ONCE(TLFS_I(inode)->versions);
	if (!err)
		err = tlfs_load_order(br, NULL, lineage, version, &o) ?: tlfs_fill_lines(br, NULL, lineage, &o);
	if (!err)
		err = tlfs_conflict_area(h, &o, &start, &count);
	for (i = 0; i < len; i++)
		lines += ours[i] == '\n';
	if (!err) {
		job->ranges = kvmalloc(sizeof(*job->ranges), GFP_KERNEL);
		job->text = kvmemdup(ours, len, GFP_KERNEL);
		err = job->ranges && job->text ? 0 : -ENOMEM;
	}
	if (!err) {
		*job->ranges = (struct tlfs_edit_range){ start, count, lines, len, 0 };
		job->file = get_file(file);
		job->inode = inode;
		job->req.base = version;
		job->req.nranges = 1;
		job->loaded = true;
		sb_start_write(inode->i_sb);
		err = edit_run(fs, job, 1, "", 0, &group);
		sb_end_write(inode->i_sb);
	}
	tlfs_free_order(&o);
	if (job) {
		if (job->file)
			fput(job->file);
		edit_release(job);
		kvfree(job);
	}
	return err;
}

long tlfs_resolve_ioctl(struct file *file, struct tlfs_resolve_arg __user *uarg)
{
	struct inode *inode = file_inode(file);
	u64 lineage = READ_ONCE(TLFS_I(inode)->lineage);
	struct tlfs_resolve_arg arg;
	const struct tlfs_conflict *h;
	struct tlfs_op op;
	u8 *blob;
	u64 size;
	int err;

	if (!(file->f_mode & FMODE_WRITE))
		return -EBADF;
	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	if (arg.choice != TLFS_RESOLVE_OURS && arg.choice != TLFS_RESOLVE_THEIRS)
		return -EINVAL;
	err = tlfs_read_conflict(TLFS_BR(file_inode(file)), NULL, lineage, arg.id, &blob, &size);
	if (err)
		return err;
	h = (const struct tlfs_conflict *)blob;
	if (h->state != TLFS_CONFLICT_OPEN || h->kind != TLFS_CONFLICT_CONFLICT)
		err = -EINVAL;
	if (!err && arg.choice == TLFS_RESOLVE_OURS)
		err = resolve_ours(file, h);
	kvfree(blob);
	if (!err)
		err = tlfs_op_begin(TLFS_BR(file_inode(file)), &op, TLFS_RSV_ITEMS(2));
	if (err)
		return err;
	err = tlfs_read_conflict(TLFS_BR(file_inode(file)), &op, lineage, arg.id, &blob, &size);
	if (err)
		return tlfs_op_end(&op, err);
	if (((struct tlfs_conflict *)blob)->state == TLFS_CONFLICT_OPEN) {
		err = tlfs_op_set_conflict(&op, lineage, arg.id, TLFS_CONFLICT_RESOLVED, 0);
		if (!err)
			tlfs_conflict_event(&op, inode, TLFS_EVENT_RESOLVED, arg.id, blob);
	}
	kvfree(blob);
	return tlfs_op_end(&op, err);
}

int tlfs_content_prepare(struct inode *inode, char *content, u64 size, u64 target, struct tlfs_edit_job **out)
{
	struct tlfs_edit_job *job = kvzalloc(sizeof(*job), GFP_KERNEL);
	int err;

	*out = NULL;
	if (!job)
		return -ENOMEM;
	job->inode = inode;
	job->undo_lo = target + 1;
	job->undo_hi = U64_MAX;
	job->p.t.buf = content;
	job->p.t.len = size;
	err = edit_write(TLFS_FS(inode->i_sb), job);
	job->p.t.buf = NULL;
	if (!err && job->inl) {
		job->p.t.buf = kvmemdup(content, size, GFP_KERNEL);
		if (!job->p.t.buf)
			err = -ENOMEM;
	}
	if (err) {
		kvfree(job);
		return err;
	}
	*out = job;
	return 0;
}

int tlfs_op_apply_content(struct tlfs_op *op, struct tlfs_edit_job *job)
{
	struct inode *inode = job->inode;
	int err;

	op->changed = true;
	err = place(op, job) ?: tlfs_op_seal(op, inode, 0);
	return err ?: tlfs_op_reopen_conflicts(op, inode, TLFS_I(inode)->lineage, job->undo_lo, job->undo_hi);
}

void tlfs_content_done(struct tlfs_edit_job *job)
{
	if (!job)
		return;
	edit_unreserve(TLFS_FS(job->inode->i_sb), job);
	kvfree(job->p.t.buf);
	kvfree(job);
}

static int revert_content(struct inode *inode, char *content, u64 size, u64 target)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);
	struct tlfs_edit_job *job;
	struct tlfs_op op;
	int err = tlfs_content_prepare(inode, content, size, target, &job);

	if (err)
		return err;
	filemap_invalidate_lock(inode->i_mapping);
	err = tlfs_op_begin(TLFS_BR(inode), &op, TLFS_RSV_ITEMS(8));
	if (!err)
		err = tlfs_op_end(&op, tlfs_op_apply_content(&op, job));
	truncate_inode_pages(inode->i_mapping, 0);
	filemap_invalidate_unlock(inode->i_mapping);
	tlfs_content_done(job);
	if (!err)
		err = tlfs_commit(fs);
	if (!err && tlfs_lines_convert_as(inode, target))
		tlfs_lines_queue(inode);
	return err;
}

static int revert_file(struct inode *inode, u32 by, u64 target, const struct tlfs_point *at, u64 *out)
{
	struct tlfs_inode *ti = TLFS_I(inode);
	struct tlfs_version_item item;
	u64 version = target;
	int err;

	if (!S_ISREG(inode->i_mode))
		return -EINVAL;
	err = tlfs_may_rewrite(inode);
	if (err)
		return err;
	if (tlfs_no_history(inode))
		return -EOPNOTSUPP;
	inode_lock(inode);
	err = tlfs_version_seal(inode);
	if (!err)
		err = filemap_write_and_wait(inode->i_mapping);
	if (!err)
		tlfs_lines_convert(inode);
	if (!err && by != TLFS_REVERT_BY_VERSION)
		err = tlfs_version_before(TLFS_BR(inode), ti->lineage, at, &version, &item);
	if (!err && (!version || version > ti->versions))
		err = -ENOENT;
	if (!err)
		err = tlfs_lookup_version(TLFS_BR(inode), ti->lineage, version, &item);
	if (!err && (le64_to_cpu(item.flags) & TLFS_VERSION_LINES)) {
		char *content = tlfs_assemble_lines(TLFS_BR(inode), ti->lineage, version, le64_to_cpu(item.size));

		err = IS_ERR(content) ? PTR_ERR(content) :
					revert_content(inode, content, le64_to_cpu(item.size), version);
		if (!IS_ERR(content))
			kvfree(content);
	} else if (!err) {
		err = tlfs_revert_extents(inode, version, le64_to_cpu(item.size));
	}
	*out = ti->versions;
	inode_unlock(inode);
	return err;
}


struct inverse {
	struct tlfs_edit_job *f;
	struct tlfs_branch *br;
	u64 lineage;
	const struct tlfs_order *before;
	struct tlfs_edit_range *r;
	u64 used;
	u64 cap;
	u32 nids;
	char *line;
};

static void open_range(struct inverse *iv, u32 at)
{
	if (iv->r)
		return;
	iv->r = &iv->f->ranges[iv->f->req.nranges++];
	*iv->r = (struct tlfs_edit_range){ .start = at, .text = iv->used };
}

static int put_back(struct inverse *iv, u32 k)
{
	u32 len, id;
	int err = tlfs_read_line(iv->br, NULL, iv->lineage, iv->before->rec[k], iv->line, &len, &id);

	if (!err && iv->used + len + 1 > iv->cap) {
		u64 cap = max(2 * iv->cap, iv->used + len + 1);
		char *more = kvrealloc(iv->f->text, cap, GFP_KERNEL);

		if (!more)
			return -ENOMEM;
		iv->f->text = more;
		iv->cap = cap;
	}
	if (err)
		return err;
	memcpy(iv->f->text + iv->used, iv->line, len);
	iv->used += len;
	iv->f->text[iv->used++] = '\n';
	iv->r->lines++;
	iv->r->len += len + 1;
	iv->f->ids[iv->nids++] = iv->before->line_id[k];
	return 0;
}

static int build_inverse(struct inverse *iv, const struct tlfs_order *after, const s32 *at)
{
	const struct tlfs_order *before = iv->before;
	s32 *from = kvmalloc_array(after->n + 1, sizeof(*from), GFP_KERNEL);
	u32 *gap = kvmalloc_array(before->n + 1, sizeof(*gap), GFP_KERNEL);
	u32 g, k, last = 0;
	int err = from && gap ? 0 : -ENOMEM;

	for (g = 0; !err && g < after->n; g++)
		from[g] = -1;
	for (k = 0; !err && k < before->n; k++) {
		if (at[k] >= 0) {
			from[at[k]] = k;
			last = at[k] + 1;
		}
		gap[k] = last;
	}
	for (g = 0, k = 0; !err && g <= after->n; g++) {
		for (; !err && k < before->n && (at[k] >= 0 ? (u32)at[k] < g : gap[k] <= g); k++) {
			if (at[k] >= 0)
				continue;
			open_range(iv, g);
			err = put_back(iv, k);
		}
		if (err || g == after->n)
			break;
		if (from[g] >= 0 && after->rec[g] == before->rec[from[g]]) {
			iv->r = NULL;
			continue;
		}
		open_range(iv, g);
		iv->r->count++;
		if (from[g] >= 0)
			err = put_back(iv, from[g]);
	}
	kvfree(from);
	kvfree(gap);
	return err;
}

static int inverse_job(struct tlfs_fs *fs, struct tlfs_edit_job *f, u64 version)
{
	struct tlfs_branch *br = TLFS_BR(f->inode);
	u64 lineage = TLFS_I(f->inode)->lineage;
	struct tlfs_order before = { 0 }, after = { 0 };
	struct inverse iv = { f, br, lineage, &before };
	struct tlfs_version_item prev, cur;
	s32 *at = NULL;
	int err = version > 1 ? 0 : -EOPNOTSUPP;

	if (!err)
		err = tlfs_lookup_version(br, lineage, version - 1, &prev) ?: tlfs_lookup_version(br, lineage, version, &cur);
	if (!err && (!(le64_to_cpu(prev.flags) & TLFS_VERSION_LINES) || !(le64_to_cpu(cur.flags) & TLFS_VERSION_LINES)))
		err = -EILSEQ;
	if (!err)
		err = tlfs_load_order(br, NULL, lineage, version - 1, &before) ?: tlfs_fill_lines(br, NULL, lineage, &before) ?:
		      tlfs_load_order(br, NULL, lineage, version, &after) ?: tlfs_fill_lines(br, NULL, lineage, &after);
	if (!err) {
		at = tlfs_map_ids(&before, &after);
		f->ranges = kvmalloc_array(after.n + before.n + 1, sizeof(*f->ranges), GFP_KERNEL);
		f->ids = kvmalloc_array(before.n + 1, sizeof(u32), GFP_KERNEL);
		iv.line = kvmalloc(LINE_ROOM, GFP_KERNEL);
		if (!at || !f->ranges || !f->ids || !iv.line)
			err = -ENOMEM;
	}
	if (!err)
		err = build_inverse(&iv, &after, at);
	f->req.base = version;
	f->loaded = true;
	kvfree(iv.line);
	kvfree(at);
	tlfs_free_order(&before);
	tlfs_free_order(&after);
	return err;
}

static int job_from_text(struct tlfs_edit_job *f, u64 version, struct tlfs_text *t)
{
	u64 lineage = TLFS_I(f->inode)->lineage;
	struct tlfs_order o = { 0 };
	struct tlfs_hunk *hunks = NULL;
	u32 n = 0, h, k;
	u64 total = 0, at = 0;
	int err = tlfs_load_order(TLFS_BR(f->inode), NULL, lineage, version, &o);

	if (!err)
		err = tlfs_fill_lines(TLFS_BR(f->inode), NULL, lineage, &o);
	if (!err)
		err = tlfs_text_split(t);
	if (!err)
		err = tlfs_line_diff(&o, t, &hunks, &n);
	for (h = 0; !err && h < n; h++)
		for (k = 0; k < hunks[h].ins; k++)
			total += t->size[hunks[h].new_pos + k] + 1;
	if (!err) {
		f->ranges = kvmalloc_array(n + 1, sizeof(*f->ranges), GFP_KERNEL);
		f->text = kvmalloc(total + 1, GFP_KERNEL);
		if (!f->ranges || !f->text)
			err = -ENOMEM;
	}
	for (h = 0; !err && h < n; h++) {
		u64 start = at;

		for (k = 0; k < hunks[h].ins; k++) {
			u32 i = hunks[h].new_pos + k;

			memcpy(f->text + at, t->buf + t->start[i], t->size[i]);
			at += t->size[i];
			f->text[at++] = '\n';
		}
		f->ranges[h] = (struct tlfs_edit_range){ hunks[h].old_pos, hunks[h].del, hunks[h].ins, at - start, start };
	}
	f->req.base = version;
	f->req.nranges = n;
	f->loaded = true;
	kvfree(hunks);
	tlfs_free_order(&o);
	return err;
}

static int revert_group(struct file *file, u64 group, struct tlfs_revert_arg *arg)
{
	struct tlfs_fs *fs = TLFS_FS(file_inode(file)->i_sb);
	size_t room = sizeof(struct tlfs_group) + TLFS_GROUP_FILES * sizeof(struct tlfs_group_file) + TLFS_GROUP_AGENT;
	struct tlfs_key key = { TLFS_GROUP_OBJECTID, TLFS_GROUP_KEY, group };
	struct tlfs_group *g = kmalloc(room, GFP_KERNEL);
	const struct tlfs_group_file *gf;
	struct tlfs_edit_job *jobs = NULL;
	u32 n = 0, i, filled = 0;
	u16 size;
	int err = g ? tlfs_br_lookup(TLFS_BR(file_inode(file)), &key, g, room, &size) : -ENOMEM;

	if (!err && (size < sizeof(*g) || le16_to_cpu(g->nfiles) > TLFS_GROUP_FILES ||
		     size < sizeof(*g) + le16_to_cpu(g->nfiles) * sizeof(*gf)))
		err = -EUCLEAN;
	if (!err && !uid_eq(current_fsuid(), make_kuid(&init_user_ns, le32_to_cpu(g->uid))) && !capable(CAP_SYS_ADMIN))
		err = -EPERM;
	if (!err) {
		n = le16_to_cpu(g->nfiles);
		gf = (const struct tlfs_group_file *)(g + 1);
		jobs = kvcalloc(n, sizeof(*jobs), GFP_KERNEL);
		if (!jobs)
			err = -ENOMEM;
	}
	for (i = 0; !err && i < n; i++) {
		struct inode *inode = tlfs_iget_br(TLFS_BR(file_inode(file)), le64_to_cpu(gf[i].ino));

		if (IS_ERR(inode)) {
			err = PTR_ERR(inode);
			break;
		}
		jobs[i].inode = inode;
		if (!inode->i_nlink || TLFS_I(inode)->lineage != le64_to_cpu(gf[i].lineage))
			err = -ESTALE;
		if (!err)
			err = inode_permission(file_mnt_idmap(file), inode, MAY_WRITE);
		if (!err)
			err = inverse_job(fs, &jobs[i], le64_to_cpu(gf[i].version));
		jobs[i].undo_lo = jobs[i].undo_hi = le64_to_cpu(gf[i].version);
	}
	if (!err) {
		sort(jobs, n, sizeof(*jobs), by_ino, swap_files);
		err = edit_run(fs, jobs, n, "", 0, &arg->group);
	}
	for (i = 0; !err && i < n; i++) {
		u32 c;

		for (c = 0; c < jobs[i].nconflicts && filled < arg->max_conflicts; c++, filled++)
			if (put_user(jobs[i].conflicts[c].id, (u64 __user *)u64_to_user_ptr(arg->conflicts) + filled))
				err = -EFAULT;
		arg->nconflicts += jobs[i].nconflicts;
	}
	for (i = 0; jobs && i < n; i++) {
		if (jobs[i].inode)
			iput(jobs[i].inode);
		edit_release(&jobs[i]);
	}
	kvfree(jobs);
	kfree(g);
	return err;
}

static int revert_point(struct tlfs_fs *fs, struct tlfs_revert_arg *arg, struct tlfs_point *at)
{
	*at = (struct tlfs_point){ 0 };
	switch (arg->kind == TLFS_REVERT_GROUP ? TLFS_REVERT_BY_VERSION : arg->by) {
	case TLFS_REVERT_BY_VERSION:
		return 0;
	case TLFS_REVERT_BY_TIME:
		at->ns = arg->target >= U64_MAX / NSEC_PER_SEC ? U64_MAX : (arg->target + 1) * NSEC_PER_SEC - 1;
		return 0;
	case TLFS_REVERT_BY_SNAPSHOT:
		return tlfs_snapshot_point(fs, arg->target, at);
	default:
		return -EINVAL;
	}
}

long tlfs_revert_ioctl(struct file *file, struct tlfs_revert_arg __user *uarg)
{
	struct inode *inode = file_inode(file);
	struct tlfs_revert_arg arg;
	struct tlfs_point at;
	u32 by;
	int err;

	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	arg.nconflicts = 0;
	arg.restored = 0;
	arg.removed = 0;
	arg.reverted = 0;
	arg.skipped = 0;
	err = revert_point(TLFS_FS(inode->i_sb), &arg, &at);
	if (err)
		return err;
	by = arg.by == TLFS_REVERT_BY_VERSION ? arg.by : TLFS_REVERT_BY_TIME;
	if (arg.kind == TLFS_REVERT_FILE) {
		if (!(file->f_mode & FMODE_WRITE))
			return -EBADF;
		err = mnt_want_write_file(file);
		if (!err) {
			err = revert_file(inode, by, arg.target, &at, &arg.version);
			mnt_drop_write_file(file);
		}
	} else if (arg.kind == TLFS_REVERT_GROUP) {
		err = mnt_want_write_file(file);
		if (!err) {
			err = revert_group(file, arg.target, &arg);
			mnt_drop_write_file(file);
		}
	} else if (arg.kind == TLFS_REVERT_DIR) {
		err = tlfs_revert_dir(file, by, arg.target, &at, &arg);
	} else {
		err = -EINVAL;
	}
	if (!err && copy_to_user(uarg, &arg, sizeof(arg)))
		err = -EFAULT;
	return err;
}

int tlfs_merge_text(struct inode *target, u64 base, char *text, u64 len, u32 *conflicts)
{
	struct tlfs_fs *fs = TLFS_FS(target->i_sb);
	struct tlfs_edit_job job = { .inode = target };
	struct tlfs_text t = { .buf = text, .len = len };
	struct tlfs_op op;
	u64 group;
	int err = job_from_text(&job, base, &t);

	t.buf = NULL;
	tlfs_free_text(&t);
	if (!err)
		err = edit_prepare(fs, &job);
	if (!err)
		err = edit_write(fs, &job);
	if (!err)
		err = tlfs_op_begin(TLFS_BR(target), &op, TLFS_RSV_ITEMS(edit_rsv(&job, 1)));
	if (!err) {
		group = tlfs_take_id(fs, &fs->next_group);
		err = edit_apply(&op, &job, group);
		if (!err)
			err = put_group(&op, group, &job, 1, "", 0);
		err = tlfs_op_end(&op, err);
	}
	if (!err)
		tlfs_snap_plan(target, TLFS_I(target)->lineage, job.version, &job.p);
	truncate_inode_pages(target->i_mapping, 0);
	edit_unreserve(fs, &job);
	*conflicts = job.nconflicts;
	edit_release(&job);
	return err;
}
