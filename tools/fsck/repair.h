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

int repair_derived(const char *path, struct space *sp, struct backrefs *b, const struct branch_counts *found,
		   size_t nfound);

#endif
