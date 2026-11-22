// SPDX-License-Identifier: GPL-2.0
#include <linux/cred.h>
#include <linux/dcache.h>
#include <linux/module.h>

#define AGENT_UID_BASE 0x70000000U
#define AGENT_SPAN 2000U

static unsigned int boss;
static unsigned int worker;
static unsigned long granted_ino;
static unsigned int denials;
module_param(boss, uint, 0644);
module_param(worker, uint, 0644);
module_param(granted_ino, ulong, 0644);
module_param(denials, uint, 0444);

bool tl_enabled(void);
bool tl_acts_for(const struct cred *cred, kuid_t uid, u32 aid);
bool tl_file_granted(const struct cred *cred, struct dentry *dentry, int mask);
void tl_note_denied(const struct cred *cred, struct dentry *dentry, int mask);

static u32 aid_of(const struct cred *cred)
{
	return (from_kuid(&init_user_ns, cred->fsuid) - AGENT_UID_BASE) % AGENT_SPAN;
}

bool tl_enabled(void)
{
	return true;
}
EXPORT_SYMBOL_GPL(tl_enabled);

bool tl_acts_for(const struct cred *cred, kuid_t uid, u32 aid)
{
	u32 user = 1000 + (from_kuid(&init_user_ns, cred->fsuid) - AGENT_UID_BASE) / AGENT_SPAN;

	return boss && from_kuid(&init_user_ns, uid) == user && aid_of(cred) == boss && aid == worker;
}
EXPORT_SYMBOL_GPL(tl_acts_for);

bool tl_file_granted(const struct cred *cred, struct dentry *dentry, int mask)
{
	return granted_ino && d_inode(dentry) && d_inode(dentry)->i_ino == granted_ino;
}
EXPORT_SYMBOL_GPL(tl_file_granted);

void tl_note_denied(const struct cred *cred, struct dentry *dentry, int mask)
{
	denials++;
}
EXPORT_SYMBOL_GPL(tl_note_denied);

MODULE_DESCRIPTION("tlfs test stand-in for the tlkernel security module functions");
MODULE_LICENSE("GPL");
