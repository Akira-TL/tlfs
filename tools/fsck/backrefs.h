/* SPDX-License-Identifier: GPL-2.0 */
#ifndef TLFS_TOOLS_BACKREFS_H
#define TLFS_TOOLS_BACKREFS_H

#include "space.h"

struct backref_rec {
	u64 group;
	u64 objectid;
	u64 shift;
	u64 mask;
};

struct backrefs {
	struct backref_rec *recs;
	size_t n;
	size_t cap;
};

void backrefs_expect(struct backrefs *b, u64 objectid, u64 first, u64 bnr, u64 count);
void backrefs_check(struct backrefs *b, int fd, const struct tlfs_super *sb, space_report report, void *ctx);
void backrefs_free(struct backrefs *b);

#endif
