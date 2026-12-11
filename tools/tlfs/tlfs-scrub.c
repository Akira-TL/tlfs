// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <tlfs/format.h>
#include <tlfs/ioctl.h>

#include "tlfs-scrub.h"

static struct tlfs_scrub_arg result;
static char *found[TLFS_SCRUB_BAD_MAX];

static int match(const char *path, const struct stat *st, int type, struct FTW *ftw)
{
	(void)type;
	(void)ftw;
	for (unsigned int i = 0; i < result.nbad; i++)
		if (!found[i] && result.bad[i].branch == TLFS_MAIN_BRANCH && st->st_ino == result.bad[i].ino)
			found[i] = strdup(path);
	return 0;
}

static void report(const char *root)
{
	if (result.nbad)
		nftw(root, match, 64, FTW_PHYS | FTW_MOUNT);
	for (unsigned int i = 0; i < result.nbad; i++) {
		const struct tlfs_scrub_bad *b = &result.bad[i];

		if (found[i])
			printf("damaged data: %s at offset %llu (block %llu)\n", found[i],
			       (unsigned long long)b->block * 4096, (unsigned long long)b->bytenr);
		else
			printf("damaged data: object %llu of branch %llu at offset %llu (block %llu)\n",
			       (unsigned long long)b->ino, (unsigned long long)b->branch,
			       (unsigned long long)b->block * 4096, (unsigned long long)b->bytenr);
		free(found[i]);
	}
	if (result.data_errors > result.nbad)
		printf("%llu more damaged data block(s), see the kernel log\n",
		       (unsigned long long)(result.data_errors - result.nbad));
}

int cmd_scrub(const char *path)
{
	int fd = open(path, O_RDONLY | O_DIRECTORY);

	if (fd < 0 || ioctl(fd, TLFS_IOC_SCRUB, &result)) {
		fprintf(stderr, "tlfs: %s: %s\n", path, strerror(errno));
		if (fd >= 0)
			close(fd);
		return 1;
	}
	close(fd);
	printf("nodes checked: %llu, copies repaired: %llu, not repairable: %llu\n",
	       (unsigned long long)result.nodes, (unsigned long long)result.node_repaired,
	       (unsigned long long)result.node_failed);
	printf("data blocks checked: %llu, damaged: %llu\n", (unsigned long long)result.data_blocks,
	       (unsigned long long)result.data_errors);
	report(path);
	return result.data_errors || result.node_failed ? 1 : 0;
}
