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
#include "tlfs-owners.h"

#define OWNERS_MAX 1024

int cmd_owners(const char *block, const char *path)
{
	static struct tlfs_owner out[OWNERS_MAX];
	struct tlfs_owners_arg arg = { number_arg(block), (uintptr_t)out, OWNERS_MAX, 0 };
	int fd = open(path, O_RDONLY);

	if (fd < 0 || ioctl(fd, TLFS_IOC_OWNERS, &arg)) {
		fprintf(stderr, "tlfs: %s: %s\n", path, strerror(errno));
		if (fd >= 0)
			close(fd);
		return 1;
	}
	close(fd);
	for (unsigned int i = 0; i < arg.count; i++)
		printf("branch %llu object %llu block %llu refs %u\n", (unsigned long long)out[i].branch,
		       (unsigned long long)out[i].objectid, (unsigned long long)out[i].block, out[i].refs);
	if (arg.total > arg.count)
		printf("%u more owner(s)\n", arg.total - arg.count);
	return 0;
}
