// SPDX-License-Identifier: GPL-2.0
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <tlfs/ioctl.h>

#include "size.h"
#include "tlfs-changes.h"

#define PAGE_ENTRIES 4096

static void show(const struct tlfs_change *c, unsigned int n)
{
	for (unsigned int i = 0; i < n; i++)
		printf("%llu %llu %o %llu %llu\n", (unsigned long long)c[i].ino, (unsigned long long)c[i].parent,
		       c[i].mode, (unsigned long long)c[i].size, (unsigned long long)c[i].transid);
}

int cmd_changes(const char *since, const char *path)
{
	struct tlfs_change *buf = calloc(PAGE_ENTRIES, sizeof(*buf));
	struct tlfs_changes_arg arg = { .since = number_arg(since) };
	int fd = open(path, O_RDONLY);
	int rc = 0;

	if (!buf || fd < 0) {
		fprintf(stderr, "tlfs: %s: %s\n", path, strerror(errno));
		free(buf);
		return 1;
	}
	arg.entries = (uintptr_t)buf;
	do {
		uint64_t generation = arg.generation;

		arg.count = PAGE_ENTRIES;
		if (ioctl(fd, TLFS_IOC_CHANGES, &arg)) {
			fprintf(stderr, "tlfs: %s: %s\n", path, strerror(errno));
			rc = 1;
			break;
		}
		if (!generation) {
			printf("generation %llu\n", (unsigned long long)arg.generation);
			generation = arg.generation;
		}
		arg.generation = generation;
		show(buf, arg.count);
	} while (!arg.done);
	close(fd);
	free(buf);
	return rc;
}
