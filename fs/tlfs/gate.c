// SPDX-License-Identifier: GPL-2.0
#include <linux/dcache.h>
#include <linux/timekeeping.h>

#include "behave.h"
#include "tlfs.h"

static u64 born(struct inode *inode)
{
	return timespec64_to_ns(&TLFS_I(inode)->btime);
}

static int entries(struct inode *dir)
{
	return TLFS_I(dir)->files + (dir->i_nlink > 2 ? dir->i_nlink - 2 : 0);
}

static struct tlfs_behave *gated(struct inode *dir, int recent)
{
	struct tlfs_behave *b = tlfs_behave_get(dir);

	if (b && !READ_ONCE(b->gate.alloc_sec)) {
		int old = entries(dir) - recent;

		spin_lock(&b->lock);
		if (!b->gate.alloc_sec)
			tlfs_gate_dir_init(&b->gate, ktime_get_real_ns(), old > 0 ? old : 0);
		spin_unlock(&b->lock);
	}
	return b;
}

static void bump(struct tlfs_behave *b, u32 *n, int delta)
{
	spin_lock(&b->lock);
	*n = delta < 0 && *n < -delta ? 0 : *n + delta;
	spin_unlock(&b->lock);
}

static void add(struct tlfs_behave *b, enum tlfs_gate_item kind, struct inode *child, int delta)
{
	spin_lock(&b->lock);
	tlfs_gate_add(&b->gate, kind, born(child), ktime_get_real_ns(), delta);
	spin_unlock(&b->lock);
}

static struct inode *parent_of(struct inode *inode)
{
	u64 parent = TLFS_I(inode)->parent;

	return parent && parent != inode->i_ino ? tlfs_ilookup(TLFS_BR(inode), parent) : NULL;
}

static void prove(struct inode *dir, int delta)
{
	struct inode *d = igrab(dir);
	int depth = 0;

	while (d && depth++ < 64) {
		struct tlfs_behave *b = gated(d, 0);
		struct inode *up = parent_of(d);

		if (b) {
			bump(b, &b->gate.tree_proof, delta);
			tlfs_behave_activate(b, false);
		}
		iput(d);
		d = up;
	}
	iput(d);
}

static bool full(struct inode *dir)
{
	return entries(dir) > 0;
}

static void fullness(struct inode *dir, bool was)
{
	struct tlfs_behave *b = TLFS_I(dir)->behave;
	struct inode *up;

	if (full(dir) == was || (b && READ_ONCE(b->decided)))
		return;
	up = parent_of(dir);
	if (up) {
		struct tlfs_behave *p = TLFS_I(up)->behave;

		if (p && READ_ONCE(p->gate.alloc_sec))
			add(p, TLFS_GATE_SUBDIR, dir, was ? -1 : 1);
		iput(up);
	}
}

void tlfs_gate_prepare(struct inode *dir, int files, int dirs)
{
	gated(dir, files + dirs);
}

void tlfs_gate_item(struct inode *dir, struct inode *child, int delta)
{
	struct tlfs_behave *b = TLFS_I(dir)->behave, *c = TLFS_I(child)->behave;
	bool was = entries(dir) - delta > 0;

	if (!b || !READ_ONCE(b->gate.alloc_sec))
		return;
	if (S_ISDIR(child->i_mode)) {
		if (c && READ_ONCE(c->decided))
			bump(b, &b->gate.switched, delta);
		else if (full(child))
			add(b, TLFS_GATE_SUBDIR, child, delta);
		if (c && READ_ONCE(c->gate.tree_proof))
			prove(dir, delta * (int)READ_ONCE(c->gate.tree_proof));
	} else {
		u32 n = c ? c->file.nonappend : 0;

		if (n >= TLFS_GATE_DIR_PROOF) {
			bump(b, &b->gate.proof, delta);
			prove(dir, delta);
		} else if (!n) {
			add(b, TLFS_GATE_FILE, child, delta);
		}
	}
	fullness(dir, was);
	tlfs_behave_activate(b, false);
}

void tlfs_gate_written(struct file *file, struct tlfs_behave *b, bool nonappend)
{
	u32 n = b->file.nonappend;
	struct dentry *parent;
	struct tlfs_behave *p;

	if (!nonappend || (n != 1 && n != TLFS_GATE_DIR_PROOF))
		return;
	parent = dget_parent(file->f_path.dentry);
	p = gated(d_inode(parent), 0);
	if (p && n == 1) {
		add(p, TLFS_GATE_FILE, file_inode(file), -1);
	} else if (p) {
		bump(p, &p->gate.proof, 1);
		prove(d_inode(parent), 1);
	}
	dput(parent);
}

static void suggest(struct inode *inode, u8 reason)
{
	struct dentry *dentry = d_find_alias(inode);

	if (dentry) {
		tlfs_auto_suggest(dentry, inode, reason);
		dput(dentry);
	}
}

static struct tlfs_behave *decide_dir(struct tlfs_behave *b, struct inode *inode)
{
	struct tlfs_behave *p = NULL;
	struct inode *up;
	bool ready;

	if (b->decided || inode->i_ino == TLFS_ROOT_INO || inode->i_ino == READ_ONCE(TLFS_BR(inode)->view) ||
	    !tlfs_auto_wants(inode, false))
		return NULL;
	spin_lock(&b->lock);
	ready = tlfs_gate_ready(&b->gate, ktime_get_real_ns());
	spin_unlock(&b->lock);
	if (!ready)
		return NULL;
	WRITE_ONCE(b->decided, true);
	up = parent_of(inode);
	if (up) {
		p = TLFS_I(up)->behave;
		if (p && READ_ONCE(p->gate.alloc_sec)) {
			if (full(inode))
				add(p, TLFS_GATE_SUBDIR, inode, -1);
			bump(p, &p->gate.switched, 1);
		} else {
			p = NULL;
		}
		iput(up);
	}
	suggest(inode, TLFS_AUTO_GATE_DIR);
	return p;
}

static void decide_file(struct tlfs_behave *b, struct inode *inode)
{
	enum tlfs_gate_verdict v = tlfs_gate_file(b->file.nonappend);

	if (v <= b->verdict || !tlfs_auto_wants(inode, v == TLFS_GATE_IN_PLACE_FILE))
		return;
	b->verdict = v;
	suggest(inode, v == TLFS_GATE_IN_PLACE_FILE ? TLFS_AUTO_GATE_IN_PLACE : TLFS_AUTO_GATE_FILE);
}

struct tlfs_behave *tlfs_gate_judge(struct tlfs_behave *b, struct inode *inode)
{
	struct tlfs_fs *fs = TLFS_FS(inode->i_sb);

	if (!READ_ONCE(fs->auto_policy) || READ_ONCE(fs->stopping))
		return NULL;
	if (S_ISDIR(inode->i_mode))
		return b->gate.alloc_sec ? decide_dir(b, inode) : NULL;
	if (S_ISREG(inode->i_mode))
		decide_file(b, inode);
	return NULL;
}

void tlfs_gate_rename(struct inode *od, struct inode *nd, struct inode *old, struct inode *new, bool exchange)
{
	int of = !S_ISDIR(old->i_mode), odr = !of, nf = new ? !S_ISDIR(new->i_mode) : 0, ndr = new ? !nf : 0;

	if (od == nd) {
		if (new && !exchange) {
			tlfs_gate_prepare(od, -nf, -ndr);
			tlfs_gate_item(od, new, -1);
		}
		return;
	}
	if (exchange) {
		tlfs_gate_prepare(od, nf - of, ndr - odr);
		tlfs_gate_prepare(nd, of - nf, odr - ndr);
		tlfs_gate_item(od, old, -1);
		tlfs_gate_item(nd, new, -1);
		tlfs_gate_item(nd, old, 1);
		tlfs_gate_item(od, new, 1);
		return;
	}
	tlfs_gate_prepare(od, -of, -odr);
	tlfs_gate_prepare(nd, of - nf, odr - ndr);
	tlfs_gate_item(od, old, -1);
	if (new)
		tlfs_gate_item(nd, new, -1);
	tlfs_gate_item(nd, old, 1);
}

void tlfs_gate_entry(struct inode *dir, struct inode *child, int delta)
{
	bool sub = S_ISDIR(child->i_mode);

	tlfs_gate_prepare(dir, sub ? 0 : delta, sub ? delta : 0);
	tlfs_gate_item(dir, child, delta);
}
