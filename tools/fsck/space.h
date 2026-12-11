/* SPDX-License-Identifier: GPL-2.0 */
#ifndef TLFS_TOOLS_SPACE_H
#define TLFS_TOOLS_SPACE_H

#include "disk.h"
#include "status.h"

struct space_ref {
	u64 start;
	u64 count;
};

struct space {
	int fd;
	u64 total;
	u64 data_start;
	u64 rc_pages;
	struct tlfs_rc_map rc_map;
	u64 committed;
	u64 fsid;
	struct space_ref *refs;
	size_t nrefs;
	size_t cap;
	bool sorted;
	u64 *seen;
	size_t seen_n;
	size_t seen_cap;
	struct tlfs_intent_range *suspect;
	u32 nsuspect;
	bool all_suspect;
};

typedef void (*space_report)(void *ctx, u64 bnr, const char *what);

int space_init(struct space *s, int fd, const struct tlfs_super *sb);
void space_free(struct space *s);
void space_add(struct space *s, u64 start, u64 count);
bool space_first_visit(struct space *s, u64 bnr);
u64 space_compare(struct space *s, space_report report, void *ctx);
int space_stored(struct space *s, u64 bnr, u32 *count);
bool space_referenced(struct space *s, u64 bnr);
void space_counts(struct space *s, u32 *out);

#endif
