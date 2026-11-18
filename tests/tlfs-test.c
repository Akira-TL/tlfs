// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

struct linux_dirent64 {
	unsigned long long d_ino;
	long long d_off;
	unsigned short d_reclen;
	unsigned char d_type;
	char d_name[];
};

static int fail(const char *fmt, const char *arg)
{
	fprintf(stderr, fmt, arg);
	fprintf(stderr, ": %s\n", strerror(errno));
	return 1;
}

static int rename2(int argc, char **argv)
{
	unsigned int flags;

	if (argc != 5)
		return 2;
	flags = !strcmp(argv[2], "exchange") ? RENAME_EXCHANGE : !strcmp(argv[2], "noreplace") ? RENAME_NOREPLACE : 0;
	if (syscall(SYS_renameat2, AT_FDCWD, argv[3], AT_FDCWD, argv[4], flags)) {
		printf("%s\n", strerrorname_np(errno));
		return 1;
	}
	return 0;
}

static int list(const char *dir, unsigned char *seen, int n, const char *prefix, int *others)
{
	char buf[512];
	int fd = open(dir, O_RDONLY | O_DIRECTORY);
	long got;

	if (fd < 0)
		return fail("open %s", dir);
	memset(seen, 0, n);
	*others = 0;
	while ((got = syscall(SYS_getdents64, fd, buf, sizeof(buf))) > 0) {
		for (long off = 0; off < got;) {
			struct linux_dirent64 *d = (struct linux_dirent64 *)(buf + off);
			size_t plen = strlen(prefix);

			off += d->d_reclen;
			if (!strcmp(d->d_name, ".") || !strcmp(d->d_name, ".."))
				continue;
			if (!strncmp(d->d_name, prefix, plen) && atoi(d->d_name + plen) < n) {
				int i = atoi(d->d_name + plen);

				if (seen[i]++) {
					fprintf(stderr, "%s listed twice\n", d->d_name);
					close(fd);
					return 1;
				}
			} else {
				(*others)++;
			}
		}
	}
	close(fd);
	if (got < 0)
		return fail("getdents %s", dir);
	return 0;
}

static int touch_name(const char *dir, const char *prefix, int i)
{
	char path[512];
	int fd;

	snprintf(path, sizeof(path), "%s/%s%d", dir, prefix, i);
	fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
	if (fd < 0)
		return fail("create %s", path);
	close(fd);
	return 0;
}

static int many(int argc, char **argv)
{
	int n = argc == 4 ? atoi(argv[3]) : 0, others, i;
	const char *dir = argv[2];
	unsigned char *seen = malloc(n);
	char path[512];

	if (!n || !seen)
		return 2;
	for (i = 0; i < n; i++)
		if (touch_name(dir, "f", i))
			return 1;
	if (list(dir, seen, n, "f", &others))
		return 1;
	for (i = 0; i < n; i++)
		if (!seen[i]) {
			fprintf(stderr, "f%d missing after create\n", i);
			return 1;
		}
	for (i = 1; i < n; i += 2) {
		snprintf(path, sizeof(path), "%s/f%d", dir, i);
		if (unlink(path))
			return fail("unlink %s", path);
	}
	if (list(dir, seen, n, "f", &others))
		return 1;
	for (i = 0; i < n; i++)
		if (seen[i] != !(i & 1)) {
			fprintf(stderr, "f%d %s after unlinking odd names\n", i, seen[i] ? "present" : "missing");
			return 1;
		}
	printf("many: %d created, %d left, %d other names\n", n, (n + 1) / 2, others);
	return others ? 1 : 0;
}

static int churn(const char *dir)
{
	for (int i = 0;; i++) {
		char path[512];

		if (touch_name(dir, "t", i))
			return 1;
		if (i >= 50) {
			snprintf(path, sizeof(path), "%s/t%d", dir, i - 50);
			if (unlink(path))
				return fail("unlink %s", path);
		}
	}
}

static int race(int argc, char **argv)
{
	int n = argc == 5 ? atoi(argv[3]) : 0, secs = argc == 5 ? atoi(argv[4]) : 0, passes = 0, others, status;
	const char *dir = argv[2];
	unsigned char *seen = malloc(n);
	time_t end;
	pid_t child;

	if (!n || !seen)
		return 2;
	for (int i = 0; i < n; i++)
		if (touch_name(dir, "s", i))
			return 1;
	child = fork();
	if (!child)
		_exit(churn(dir));
	end = time(NULL) + secs;
	while (time(NULL) < end) {
		if (list(dir, seen, n, "s", &others))
			goto out;
		for (int i = 0; i < n; i++)
			if (!seen[i]) {
				fprintf(stderr, "s%d missing during concurrent changes\n", i);
				goto out;
			}
		passes++;
	}
out:
	kill(child, SIGKILL);
	waitpid(child, &status, 0);
	if (WIFEXITED(status) && WEXITSTATUS(status)) {
		fprintf(stderr, "churn failed\n");
		return 1;
	}
	printf("race: %d passes over %d stable names\n", passes, n);
	return passes ? 0 : 1;
}

int main(int argc, char **argv)
{
	if (argc >= 2 && !strcmp(argv[1], "rename2"))
		return rename2(argc, argv);
	if (argc >= 3 && !strcmp(argv[1], "many"))
		return many(argc, argv);
	if (argc >= 3 && !strcmp(argv[1], "race"))
		return race(argc, argv);
	fprintf(stderr, "usage: tlfs-test rename2 noreplace|exchange OLD NEW\n"
			"       tlfs-test many DIR N\n"
			"       tlfs-test race DIR N SECONDS\n");
	return 2;
}
