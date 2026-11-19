// SPDX-License-Identifier: GPL-2.0
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <linux/fs.h>
#include <time.h>
#include <unistd.h>

#include <tlfs/ioctl.h>

#define BATCH 64
#define CHUNK (1 << 20)

static int usage(void)
{
	fprintf(stderr, "usage: tlfs log <file>\n       tlfs cat [-v version] <file>\n"
			"       tlfs versions [on|off] <file or directory>\n");
	return 2;
}

static int open_file(const char *path)
{
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		fprintf(stderr, "tlfs: %s: %s\n", path, strerror(errno));
	return fd;
}

static void print_version(const struct tlfs_version_info *v)
{
	char when[32];
	time_t sec = (time_t)v->time_sec;
	struct tm tm;

	strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", localtime_r(&sec, &tm));
	printf("version %llu  size %llu  %s.%09u  uid %u  gid %u  pid %u  %.*s\n", (unsigned long long)v->version,
	       (unsigned long long)v->size, when, v->time_nsec, v->uid, v->gid, v->pid, TLFS_COMM_LEN, v->comm);
}

static int cmd_log(const char *path)
{
	struct tlfs_version_info buf[BATCH];
	struct tlfs_versions_arg arg = { .start = 1, .buf = (uintptr_t)buf, .count = BATCH };
	int fd = open_file(path);

	if (fd < 0)
		return 1;
	for (;;) {
		if (ioctl(fd, TLFS_IOC_VERSIONS, &arg)) {
			fprintf(stderr, "tlfs: %s: %s\n", path, strerror(errno));
			close(fd);
			return 1;
		}
		for (unsigned int i = 0; i < arg.filled; i++)
			print_version(&buf[i]);
		if (arg.filled < BATCH)
			break;
		arg.start = buf[arg.filled - 1].version + 1;
	}
	close(fd);
	return 0;
}

static int latest_version(int fd, unsigned long long *out)
{
	struct tlfs_version_info one;
	struct tlfs_versions_arg arg = { .start = 1, .buf = (uintptr_t)&one, .count = 1 };

	if (ioctl(fd, TLFS_IOC_VERSIONS, &arg))
		return -1;
	*out = arg.latest;
	return 0;
}

static int cmd_cat(const char *path, const char *want)
{
	struct tlfs_read_version_arg arg = { 0 };
	char *buf = malloc(CHUNK);
	int fd = open_file(path), rc = 0;

	if (fd < 0 || !buf) {
		free(buf);
		return 1;
	}
	arg.buf = (uintptr_t)buf;
	arg.len = CHUNK;
	if (want) {
		arg.version = strtoull(want, NULL, 0);
	} else if (latest_version(fd, &arg.version)) {
		fprintf(stderr, "tlfs: %s: %s\n", path, strerror(errno));
		rc = 1;
	}
	while (!rc) {
		long n = ioctl(fd, TLFS_IOC_READ_VERSION, &arg);

		if (n < 0) {
			fprintf(stderr, "tlfs: %s: version %llu: %s\n", path, (unsigned long long)arg.version,
				strerror(errno));
			rc = 1;
		} else if (n == 0) {
			break;
		} else if (fwrite(buf, 1, (size_t)n, stdout) != (size_t)n) {
			rc = 1;
		} else {
			arg.offset += (unsigned long long)n;
		}
	}
	free(buf);
	close(fd);
	return rc;
}

static int cmd_versions(const char *path, const char *mode)
{
	int fd = open_file(path), flags = 0, rc = 0;

	if (fd < 0)
		return 1;
	if (ioctl(fd, FS_IOC_GETFLAGS, &flags)) {
		fprintf(stderr, "tlfs: %s: %s\n", path, strerror(errno));
		rc = 1;
	} else if (!mode) {
		printf("%s\n", flags & FS_NOCOW_FL ? "off" : "on");
	} else {
		flags = !strcmp(mode, "off") ? flags | FS_NOCOW_FL : flags & ~FS_NOCOW_FL;
		if (ioctl(fd, FS_IOC_SETFLAGS, &flags)) {
			fprintf(stderr, "tlfs: %s: %s\n", path, strerror(errno));
			rc = 1;
		}
	}
	close(fd);
	return rc;
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "log"))
		return cmd_log(argv[2]);
	if (argc == 3 && !strcmp(argv[1], "cat"))
		return cmd_cat(argv[2], NULL);
	if (argc == 5 && !strcmp(argv[1], "cat") && !strcmp(argv[2], "-v"))
		return cmd_cat(argv[4], argv[3]);
	if (argc == 3 && !strcmp(argv[1], "versions"))
		return cmd_versions(argv[2], NULL);
	if (argc == 4 && !strcmp(argv[1], "versions") && (!strcmp(argv[2], "on") || !strcmp(argv[2], "off")))
		return cmd_versions(argv[3], argv[2]);
	return usage();
}
