/* SPDX-License-Identifier: GPL-2.0 */
#ifndef TLFS_TOOLS_FSCK_STATUS_H
#define TLFS_TOOLS_FSCK_STATUS_H

#include <stdio.h>
#include <stdlib.h>

enum fsck_status {
	FSCK_CLEAN = 0,
	FSCK_CORRECTED = 1,
	FSCK_UNCORRECTED = 4,
	FSCK_ERROR = 8,
	FSCK_USAGE = 16,
};

static inline void *fsck_must(void *p)
{
	if (!p) {
		fflush(stdout);
		fprintf(stderr, "fsck.tlfs: out of memory\n");
		exit(FSCK_ERROR);
	}
	return p;
}

#endif
