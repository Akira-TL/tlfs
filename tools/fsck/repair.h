/* SPDX-License-Identifier: GPL-2.0 */
#ifndef TLFS_TOOLS_REPAIR_H
#define TLFS_TOOLS_REPAIR_H

#include "backrefs.h"

struct branch_counts {
	u64 branch;
	u64 inodes;
	u64 history;
	u64 lines;
};

enum fix_kind {
	FIX_REMOVE_NAME,
	FIX_DELETE_KEY,
	FIX_DROP_OBJECT,
	FIX_INODE,
	FIX_NLINK,
	FIX_ORPHAN,
	FIX_PUT_INDEX,
	FIX_PUT_HISTORY,
	FIX_REKEY,
	FIX_DROP_INLINE,
	FIX_FORGET_HISTORY,
	FIX_INLINE_SIZE,
	FIX_VERSIONS,
	FIX_ACL_MARK,
};

struct fix {
	enum fix_kind kind;
	struct tlfs_key key;
	u64 nlink;
	u64 size;
	u64 dir_seq;
	u64 files;
	u16 len;
	char name[TLFS_NAME_LEN];
	u64 ino;
	u64 index;
	u8 type;
};

struct fixes {
	struct fix *f;
	size_t n;
	size_t cap;
};

void fixes_add(struct fixes *x, const struct fix *f);
int repair_namespace(const char *path, const struct fixes *x);
int repair_derived(const char *path, struct space *sp, struct backrefs *b, const struct branch_counts *found,
		   size_t nfound);

#endif
