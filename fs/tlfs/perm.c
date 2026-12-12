// SPDX-License-Identifier: GPL-2.0
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include <tlfs/ioctl.h>

#include "tlfs.h"

#define AGENT_UID_BASE 0x70000000U
#define AGENT_GID_BASE 0x78000000U
#define AGENT_SPAN 2000U
#define AGENT_OWNER_MIN 1000U

struct tlfs_acl_mem {
	struct rcu_head rcu;
	u8 level;
	u16 count;
	struct tlfs_ace e[];
};

static struct {
	bool (*enabled)(void);
	bool (*acts_for)(const struct cred *cred, kuid_t uid, u32 aid);
	bool (*granted)(const struct cred *cred, struct dentry *dentry, int mask);
	void (*note)(const struct cred *cred, struct dentry *dentry, int mask);
} tl;

void tlfs_perm_init(void)
{
	tl.enabled = __symbol_get("tl_enabled");
	tl.acts_for = __symbol_get("tl_acts_for");
	tl.granted = __symbol_get("tl_file_granted");
	tl.note = __symbol_get("tl_note_denied");
}

void tlfs_perm_exit(void)
{
	void *fns[] = { tl.enabled, tl.acts_for, tl.granted, tl.note };
	int i;

	for (i = 0; i < ARRAY_SIZE(fns); i++)
		if (fns[i])
			symbol_put_addr(fns[i]);
}

static bool tl_on(void)
{
	return tl.enabled && tl.enabled();
}

static bool agent_uid(u32 uid)
{
	return uid >= AGENT_UID_BASE && uid < AGENT_GID_BASE;
}

static bool is_agent(const struct cred *cred)
{
	return tl_on() && agent_uid(from_kuid(&init_user_ns, cred->fsuid));
}

static int acts_for_owner(struct inode *inode, const struct cred *cred, bool rcu)
{
	u32 owner = from_kuid(&init_user_ns, inode->i_uid), user, aid;

	if (uid_eq(cred->fsuid, inode->i_uid))
		return 1;
	if (!agent_uid(owner) || !tl_on())
		return 0;
	user = AGENT_OWNER_MIN + (owner - AGENT_UID_BASE) / AGENT_SPAN;
	aid = (owner - AGENT_UID_BASE) % AGENT_SPAN;
	if (from_kuid(&init_user_ns, cred->fsuid) == user)
		return 1;
	if (!is_agent(cred) || !tl.acts_for)
		return 0;
	if (rcu)
		return -ECHILD;
	return tl.acts_for(cred, make_kuid(&init_user_ns, user), aid);
}

static bool tl_granted(struct inode *inode, int mask)
{
	struct dentry *alias;
	bool ok = false;

	if (!tl.granted)
		return false;
	alias = d_find_alias(inode);
	if (alias) {
		ok = tl.granted(current_cred(), alias, mask);
		if (!ok && tl.note)
			tl.note(current_cred(), alias, mask);
		dput(alias);
	}
	return ok;
}

static struct tlfs_acl_mem *acl_parse(const u8 *buf, u16 size)
{
	const struct tlfs_acl *hdr = (const struct tlfs_acl *)buf;
	struct tlfs_acl_mem *acl;
	u16 count;

	if (size < sizeof(*hdr))
		return ERR_PTR(-EUCLEAN);
	count = le16_to_cpu(hdr->count);
	if (count > TLFS_ACL_MAX || size != sizeof(*hdr) + count * sizeof(struct tlfs_ace))
		return ERR_PTR(-EUCLEAN);
	acl = kmalloc(struct_size(acl, e, count), GFP_NOFS);
	if (!acl)
		return ERR_PTR(-ENOMEM);
	acl->level = hdr->level;
	acl->count = count;
	memcpy(acl->e, hdr + 1, count * sizeof(struct tlfs_ace));
	return acl;
}

int tlfs_load_acl(struct inode *inode)
{
	struct tlfs_key key = { inode->i_ino, TLFS_ACL_KEY, 0 };
	u8 buf[TLFS_ACL_ITEM_MAX];
	struct tlfs_acl_mem *acl;
	u16 size;
	int err = tlfs_br_lookup(TLFS_BR(inode), &key, buf, sizeof(buf), &size);

	if (err)
		return err == -ENOENT ? 0 : err;
	acl = acl_parse(buf, size);
	if (IS_ERR(acl))
		return PTR_ERR(acl);
	rcu_assign_pointer(TLFS_I(inode)->acl, acl);
	return 0;
}

void tlfs_free_acl(struct inode *inode)
{
	kfree(rcu_dereference_protected(TLFS_I(inode)->acl, 1));
}

static bool matches(const struct tlfs_ace *e, struct inode *inode, const struct cred *cred, bool owner)
{
	switch (e->kind) {
	case TLFS_ACE_OWNER:
		return owner;
	case TLFS_ACE_OWNER_GROUP:
		return in_group_p(inode->i_gid);
	case TLFS_ACE_EVERYONE:
		return true;
	case TLFS_ACE_USER:
		return uid_eq(cred->fsuid, make_kuid(&init_user_ns, le32_to_cpu(e->id)));
	case TLFS_ACE_GROUP:
		return in_group_p(make_kgid(&init_user_ns, le32_to_cpu(e->id)));
	default:
		return false;
	}
}

static u16 rights_of(const struct tlfs_acl_mem *acl, struct inode *inode, const struct cred *cred, bool owner)
{
	u16 rights = owner ? TLFS_RIGHT_ADMIN : 0;
	u16 i;

	for (i = 0; i < acl->count; i++)
		if (matches(&acl->e[i], inode, cred, owner))
			rights |= le16_to_cpu(acl->e[i].rights);
	return rights;
}

static u16 needed(int mask, bool dir)
{
	u16 need = 0;

	if (mask & MAY_READ)
		need |= dir ? TLFS_RIGHT_LIST : TLFS_RIGHT_READ;
	if (mask & (MAY_WRITE | MAY_APPEND))
		need |= TLFS_RIGHT_WRITE;
	if (mask & MAY_EXEC)
		need |= TLFS_RIGHT_EXEC;
	return need;
}

static int by_list(struct inode *inode, int mask, int owner, bool *system)
{
	u16 need = needed(mask, S_ISDIR(inode->i_mode)), rights;
	struct tlfs_acl_mem *acl;

	rcu_read_lock();
	acl = rcu_dereference(TLFS_I(inode)->acl);
	if (!acl) {
		rcu_read_unlock();
		return -ENODATA;
	}
	rights = rights_of(acl, inode, current_cred(), owner > 0);
	*system = acl->level >= TLFS_LEVEL_SYSTEM;
	rcu_read_unlock();
	if (*system && (mask & (MAY_WRITE | MAY_APPEND)))
		return -EPERM;
	return (rights & need) == need ? 0 : -EACCES;
}

static int by_mode(struct mnt_idmap *idmap, struct inode *inode, int mask, int owner)
{
	int need = mask & (MAY_READ | MAY_WRITE | MAY_EXEC);
	int err = generic_permission(idmap, inode, mask);

	if (err != -EACCES || owner <= 0 || uid_eq(current_fsuid(), inode->i_uid))
		return err;
	return ((inode->i_mode >> 6) & need) == need ? 0 : -EACCES;
}

int tlfs_permission(struct mnt_idmap *idmap, struct inode *inode, int mask)
{
	bool rcu = mask & MAY_NOT_BLOCK, system = false;
	int owner, err;

	if ((mask & MAY_WRITE) && READ_ONCE(TLFS_BR(inode)->readonly))
		return -EROFS;

	owner = acts_for_owner(inode, current_cred(), rcu);
	if (owner < 0)
		return owner;
	err = by_list(inode, mask, owner, &system);

	if (err == -ENODATA)
		err = by_mode(idmap, inode, mask, owner);
	else if (err == -EPERM)
		return -EACCES;
	else if (err && capable_wrt_inode_uidgid(idmap, inode, CAP_DAC_OVERRIDE))
		err = 0;
	else if (err && !(mask & (MAY_WRITE | MAY_APPEND | MAY_EXEC)) &&
		 capable_wrt_inode_uidgid(idmap, inode, CAP_DAC_READ_SEARCH))
		err = 0;
	if (err != -EACCES || !is_agent(current_cred()))
		return err;
	if (rcu)
		return -ECHILD;
	return tl_granted(inode, mask & (MAY_READ | MAY_WRITE | MAY_EXEC | MAY_APPEND)) ? 0 : -EACCES;
}

static u16 bits_to_rights(umode_t bits, bool dir)
{
	return ((bits & 4) ? (dir ? TLFS_RIGHT_LIST : TLFS_RIGHT_READ) : 0) | ((bits & 2) ? TLFS_RIGHT_WRITE : 0) |
	       ((bits & 1) ? TLFS_RIGHT_EXEC : 0);
}

static umode_t rights_to_bits(u16 rights)
{
	return ((rights & (TLFS_RIGHT_READ | TLFS_RIGHT_LIST)) ? 4 : 0) | ((rights & TLFS_RIGHT_WRITE) ? 2 : 0) |
	       ((rights & TLFS_RIGHT_EXEC) ? 1 : 0);
}

static void present_mode(struct inode *inode, const struct tlfs_acl_mem *acl)
{
	umode_t u = 0, g = 0, o = 0;
	u16 i;

	for (i = 0; i < acl->count; i++) {
		u16 r = le16_to_cpu(acl->e[i].rights);

		if (acl->e[i].kind == TLFS_ACE_OWNER)
			u |= rights_to_bits(r);
		else if (acl->e[i].kind == TLFS_ACE_OWNER_GROUP)
			g |= rights_to_bits(r);
		else if (acl->e[i].kind == TLFS_ACE_EVERYONE)
			o |= rights_to_bits(r);
	}
	inode->i_mode = (inode->i_mode & ~0777) | (u << 6) | (g << 3) | o;
}

int tlfs_op_put_acl(struct tlfs_op *op, struct inode *inode)
{
	struct tlfs_acl_mem *acl = rcu_dereference_protected(TLFS_I(inode)->acl, 1);
	struct tlfs_key key = { inode->i_ino, TLFS_ACL_KEY, 0 };
	u8 buf[TLFS_ACL_ITEM_MAX];
	struct tlfs_acl *hdr = (struct tlfs_acl *)buf;
	int err;

	if (!acl) {
		err = tlfs_op_delete(op, &key);
		return err == -ENOENT ? 0 : err;
	}
	*hdr = (struct tlfs_acl){ .level = acl->level, .count = cpu_to_le16(acl->count) };
	memcpy(hdr + 1, acl->e, acl->count * sizeof(struct tlfs_ace));
	return tlfs_op_put(op, &key, buf, sizeof(*hdr) + acl->count * sizeof(struct tlfs_ace), true);
}

static int store_acl(struct tlfs_op *op, struct inode *inode, struct tlfs_acl_mem *acl)
{
	struct tlfs_acl_mem *old = rcu_replace_pointer(TLFS_I(inode)->acl, acl, true);
	int err = tlfs_op_put_acl(op, inode);

	if (!err)
		tlfs_log_needs_commit(op->br, inode);
	if (err) {
		rcu_assign_pointer(TLFS_I(inode)->acl, old);
		kfree(acl);
		return err;
	}
	if (old)
		kfree_rcu(old, rcu);
	if (acl)
		present_mode(inode, acl);
	inode_set_ctime_current(inode);
	return tlfs_op_write_inode(op, inode, false);
}

int tlfs_op_take_acl(struct tlfs_op *op, struct inode *inode, const u8 *raw, u16 len)
{
	struct tlfs_acl_mem *acl = len ? acl_parse(raw, len) : NULL, *old;
	int err;

	if (IS_ERR(acl))
		return PTR_ERR(acl);
	old = rcu_replace_pointer(TLFS_I(inode)->acl, acl, true);
	err = tlfs_op_put_acl(op, inode);
	if (old)
		kfree_rcu(old, rcu);
	return err;
}

static umode_t class_bits(struct inode *inode, u8 kind)
{
	umode_t m = inode->i_mode;

	return (kind == TLFS_ACE_OWNER ? m >> 6 : kind == TLFS_ACE_OWNER_GROUP ? m >> 3 : m) & 7;
}

int tlfs_op_acl_chmod(struct tlfs_op *op, struct inode *inode)
{
	struct tlfs_acl_mem *cur = rcu_dereference_protected(TLFS_I(inode)->acl, 1), *acl;
	bool dir = S_ISDIR(inode->i_mode), seen[TLFS_ACE_EVERYONE + 1] = { false };
	u16 i, keep = TLFS_RIGHT_DELETE | TLFS_RIGHT_ADMIN;
	u8 kind;

	if (!cur)
		return 0;
	acl = kmalloc(struct_size(acl, e, TLFS_ACL_MAX), GFP_NOFS);
	if (!acl)
		return -ENOMEM;
	memcpy(acl, cur, struct_size(cur, e, cur->count));
	for (i = 0; i < acl->count; i++) {
		struct tlfs_ace *e = &acl->e[i];

		if (e->kind < TLFS_ACE_OWNER)
			continue;
		seen[e->kind] = true;
		e->rights = cpu_to_le16((le16_to_cpu(e->rights) & keep) | bits_to_rights(class_bits(inode, e->kind), dir));
	}
	for (kind = TLFS_ACE_OWNER; kind <= TLFS_ACE_EVERYONE; kind++)
		if (!seen[kind] && class_bits(inode, kind) && acl->count < TLFS_ACL_MAX)
			acl->e[acl->count++] = (struct tlfs_ace){
				kind, 0, cpu_to_le16(bits_to_rights(class_bits(inode, kind), dir)), 0
			};
	return store_acl(op, inode, acl);
}

static struct tlfs_acl_mem *inherit(const struct tlfs_acl_mem *parent, struct inode *inode, bool whole)
{
	struct tlfs_acl_mem *acl = kmalloc(struct_size(acl, e, TLFS_ACL_MAX), GFP_ATOMIC);
	u8 kind;
	u16 i;

	if (!acl)
		return NULL;
	acl->level = parent->level >= TLFS_LEVEL_SYSTEM ? 0 : parent->level;
	acl->count = 0;
	for (kind = TLFS_ACE_OWNER; !whole && kind <= TLFS_ACE_EVERYONE; kind++)
		acl->e[acl->count++] = (struct tlfs_ace){
			kind, 0, cpu_to_le16(bits_to_rights(class_bits(inode, kind), S_ISDIR(inode->i_mode))), 0
		};
	for (i = 0; i < parent->count && acl->count < TLFS_ACL_MAX; i++)
		if (whole || (parent->e[i].flags & TLFS_ACE_INHERIT))
			acl->e[acl->count++] = parent->e[i];
	return acl;
}

int tlfs_inherit_acl(struct inode *dir, struct inode *inode)
{
	struct tlfs_acl_mem *parent, *acl = NULL;

	rcu_read_lock();
	parent = rcu_dereference(TLFS_I(dir)->acl);
	if (parent)
		acl = inherit(parent, inode, is_agent(current_cred()));
	rcu_read_unlock();
	if (!parent)
		return 0;
	if (!acl)
		return -ENOMEM;
	rcu_assign_pointer(TLFS_I(inode)->acl, acl);
	present_mode(inode, acl);
	return 0;
}

bool tlfs_acl_system(struct inode *inode)
{
	struct tlfs_acl_mem *acl;
	bool sys;

	rcu_read_lock();
	acl = rcu_dereference(TLFS_I(inode)->acl);
	sys = acl && acl->level >= TLFS_LEVEL_SYSTEM;
	rcu_read_unlock();
	return sys;
}

int tlfs_may_rewrite(struct inode *inode)
{
	return IS_APPEND(inode) || IS_IMMUTABLE(inode) || IS_VERITY(inode) || IS_SWAPFILE(inode) ||
	       tlfs_acl_system(inode) ? -EPERM : 0;
}

int tlfs_may_unlink(struct mnt_idmap *idmap, struct inode *dir, struct inode *inode)
{
	return IS_APPEND(dir) || check_sticky(idmap, dir, inode) || IS_APPEND(inode) || IS_IMMUTABLE(inode) ||
	       IS_SWAPFILE(inode) || tlfs_acl_system(inode) ? -EPERM : 0;
}

static bool may_admin(struct inode *inode)
{
	struct tlfs_acl_mem *acl;
	bool ok;

	if (inode_owner_or_capable(&nop_mnt_idmap, inode) || acts_for_owner(inode, current_cred(), false) > 0)
		return true;
	rcu_read_lock();
	acl = rcu_dereference(TLFS_I(inode)->acl);
	ok = acl && (rights_of(acl, inode, current_cred(), false) & TLFS_RIGHT_ADMIN);
	rcu_read_unlock();
	return ok;
}

long tlfs_acl_ioctl(struct file *file, struct tlfs_acl_arg __user *uarg)
{
	struct inode *inode = file_inode(file);
	struct tlfs_acl_mem *acl, *cur;
	struct tlfs_acl_arg arg;
	struct tlfs_op op;
	u32 i;
	int err;

	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	if (arg.op == TLFS_ACL_GET) {
		struct tlfs_ace_info info[TLFS_ACL_MAX];
		u32 n = 0;

		rcu_read_lock();
		cur = rcu_dereference(TLFS_I(inode)->acl);
		arg.present = !!cur;
		arg.level = cur ? cur->level : 0;
		for (i = 0; cur && i < cur->count; i++)
			info[n++] = (struct tlfs_ace_info){ cur->e[i].kind, cur->e[i].flags, le16_to_cpu(cur->e[i].rights),
							    le32_to_cpu(cur->e[i].id) };
		rcu_read_unlock();
		if (copy_to_user(u64_to_user_ptr(arg.entries), info, min(n, arg.count) * sizeof(*info)))
			return -EFAULT;
		arg.count = n;
		return copy_to_user(uarg, &arg, sizeof(arg)) ? -EFAULT : 0;
	}
	if (arg.op != TLFS_ACL_SET && arg.op != TLFS_ACL_DROP)
		return -EINVAL;
	if (arg.count > TLFS_ACL_MAX || arg.level > TLFS_LEVEL_SYSTEM)
		return -EINVAL;
	if (!may_admin(inode))
		return -EPERM;
	err = tlfs_acl_system(inode) ? -EPERM : 0;
	if (!err && arg.op == TLFS_ACL_SET && arg.level && !capable(CAP_SYS_ADMIN))
		err = -EPERM;
	if (err)
		return err;
	acl = NULL;
	if (arg.op == TLFS_ACL_SET) {
		struct tlfs_ace_info info[TLFS_ACL_MAX];

		if (copy_from_user(info, u64_to_user_ptr(arg.entries), arg.count * sizeof(*info)))
			return -EFAULT;
		acl = kmalloc(struct_size(acl, e, arg.count), GFP_KERNEL);
		if (!acl)
			return -ENOMEM;
		acl->level = arg.level;
		acl->count = arg.count;
		for (i = 0; i < arg.count; i++) {
			if (!info[i].kind || info[i].kind > TLFS_ACE_EVERYONE) {
				kfree(acl);
				return -EINVAL;
			}
			acl->e[i] = (struct tlfs_ace){ info[i].kind, info[i].flags & TLFS_ACE_INHERIT,
						       cpu_to_le16(info[i].rights), cpu_to_le32(info[i].id) };
		}
	}
	err = mnt_want_write_file(file);
	if (err) {
		kfree(acl);
		return err;
	}
	inode_lock(inode);
	err = tlfs_op_begin(TLFS_BR(inode), &op, TLFS_RSV_ITEMS(2));
	if (!err) {
		op.changed = true;
		err = tlfs_op_end(&op, store_acl(&op, inode, acl));
	} else {
		kfree(acl);
	}
	inode_unlock(inode);
	mnt_drop_write_file(file);
	return err;
}
