// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <grp.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <linux/falloc.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <linux/fscrypt.h>
#include <linux/fsverity.h>
#include <tlfs/ioctl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#ifndef FS_IOC_SHUTDOWN
#define FS_IOC_SHUTDOWN _IOR('X', 125, __u32)
#endif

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

#define FSX_MAX (1 << 20)
#define FSX_ALIGN 4096

static unsigned long long fsx_state;
static unsigned char fsx_model[FSX_MAX], fsx_buf[FSX_MAX];
static unsigned char *fsx_dbuf;
static long fsx_size;
static long fsx_max = FSX_MAX;
static char fsx_log[64][96];
static unsigned long fsx_step;

static unsigned long long fsx_rnd(void)
{
	fsx_state ^= fsx_state << 13;
	fsx_state ^= fsx_state >> 7;
	fsx_state ^= fsx_state << 17;
	return fsx_state;
}

static void fsx_note(const char *fmt, long a, long b)
{
	snprintf(fsx_log[fsx_step % 64], sizeof(fsx_log[0]), fmt, fsx_step, a, b);
}

static int fsx_fail(const char *what, long off)
{
	fprintf(stderr, "fsx: %s (%s) at offset %ld, step %lu, size %ld; last operations:\n", what, strerror(errno),
		off, fsx_step, fsx_size);
	for (unsigned long i = fsx_step > 63 ? fsx_step - 63 : 1; i <= fsx_step; i++)
		fprintf(stderr, "  %s\n", fsx_log[i % 64]);
	return 1;
}

static int fsx_compare(const unsigned char *got, long off, long len)
{
	for (long i = 0; i < len; i++)
		if (got[i] != fsx_model[off + i])
			return fsx_fail("data differs from the model", off + i);
	return 0;
}

static void fsx_span(long *off, long *len, long limit, long most)
{
	*off = limit ? (long)(fsx_rnd() % limit) : 0;
	*len = 1 + (long)(fsx_rnd() % most);
	if (*off + *len > limit)
		*len = limit - *off;
}

static int fsx_write(int fd)
{
	long off, len;

	fsx_span(&off, &len, fsx_max, 65536);
	for (long i = 0; i < len; i++)
		fsx_buf[i] = (unsigned char)fsx_rnd();
	fsx_note("%lu write %ld+%ld", off, len);
	if (pwrite(fd, fsx_buf, len, off) != len)
		return fsx_fail("write failed", off);
	memcpy(fsx_model + off, fsx_buf, len);
	if (off + len > fsx_size)
		fsx_size = off + len;
	return 0;
}

static int fsx_read(int fd)
{
	long off, len;

	if (!fsx_size)
		return 0;
	fsx_span(&off, &len, fsx_size, 65536);
	fsx_note("%lu read %ld+%ld", off, len);
	if (pread(fd, fsx_buf, len, off) != len)
		return fsx_fail("short read", off);
	return fsx_compare(fsx_buf, off, len);
}

static int fsx_truncate(int fd)
{
	long size = (long)(fsx_rnd() % fsx_max);

	fsx_note("%lu truncate %ld (from %ld)", size, fsx_size);
	if (ftruncate(fd, size))
		return fsx_fail("truncate failed", size);
	if (size < fsx_size)
		memset(fsx_model + size, 0, fsx_size - size);
	fsx_size = size;
	return 0;
}

static int fsx_map(int fd, bool write)
{
	long off, len, start;
	unsigned char *p;

	if (!fsx_size)
		return 0;
	fsx_span(&off, &len, fsx_size, 65536);
	start = off & ~(long)(FSX_ALIGN - 1);
	fsx_note(write ? "%lu mapwrite %ld+%ld" : "%lu mapread %ld+%ld", off, len);
	p = mmap(NULL, off + len - start, write ? PROT_READ | PROT_WRITE : PROT_READ, MAP_SHARED, fd, start);
	if (p == MAP_FAILED)
		return fsx_fail("mmap failed", off);
	if (write) {
		for (long i = 0; i < len; i++)
			fsx_model[off + i] = (unsigned char)fsx_rnd();
		memcpy(p + off - start, fsx_model + off, len);
		if (fsx_rnd() % 2 && msync(p, off + len - start, MS_SYNC))
			return fsx_fail("msync failed", off);
	} else if (fsx_compare(p + off - start, off, len)) {
		munmap(p, off + len - start);
		return 1;
	}
	munmap(p, off + len - start);
	return 0;
}

static int fsx_direct(int dfd, bool write)
{
	long off = (long)(fsx_rnd() % ((fsx_max + FSX_ALIGN - 1) / FSX_ALIGN)) * FSX_ALIGN;
	long len = (long)(1 + fsx_rnd() % 16) * FSX_ALIGN, got;

	if (write && off + len > fsx_max)
		len = (fsx_max - off) / FSX_ALIGN * FSX_ALIGN;
	if (!len)
		return 0;
	fsx_note(write ? "%lu direct write %ld+%ld" : "%lu direct read %ld+%ld", off, len);
	if (write) {
		for (long i = 0; i < len; i++)
			fsx_dbuf[i] = (unsigned char)fsx_rnd();
		if (pwrite(dfd, fsx_dbuf, len, off) != len)
			return fsx_fail("direct write failed", off);
		memcpy(fsx_model + off, fsx_dbuf, len);
		if (off + len > fsx_size)
			fsx_size = off + len;
		return 0;
	}
	got = pread(dfd, fsx_dbuf, len, off);
	if (got < 0)
		return fsx_fail("direct read failed", off);
	if (got != (off >= fsx_size ? 0 : fsx_size - off < len ? fsx_size - off : len))
		return fsx_fail("direct read returned the wrong length", off);
	return fsx_compare(fsx_dbuf, off, got);
}

static long fsx_aligned(long limit)
{
	return limit >= FSX_ALIGN ? (long)(fsx_rnd() % (limit / FSX_ALIGN)) * FSX_ALIGN : 0;
}

static int fsx_falloc(int fd)
{
	int kind = (int)(fsx_rnd() % 5), keep = (int)(fsx_rnd() % 2), mode;
	long off, len;

	switch (kind) {
	case 0:
	case 2:
		fsx_span(&off, &len, fsx_max, 65536);
		mode = (kind ? FALLOC_FL_ZERO_RANGE : 0) | (keep ? FALLOC_FL_KEEP_SIZE : 0);
		fsx_note(kind ? "%lu zero range %ld+%ld" : "%lu fallocate %ld+%ld", off, len);
		if (fallocate(fd, mode, off, len))
			return fsx_fail("fallocate failed", off);
		if (kind)
			memset(fsx_model + off, 0, len);
		if (!keep && off + len > fsx_size)
			fsx_size = off + len;
		if (keep && off + len > fsx_size && off < fsx_size)
			memset(fsx_model + fsx_size, 0, off + len - fsx_size);
		return 0;
	case 1:
		if (!fsx_size)
			return 0;
		fsx_span(&off, &len, fsx_size, 65536);
		fsx_note("%lu punch hole %ld+%ld", off, len);
		if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, off, len))
			return fsx_fail("punch hole failed", off);
		memset(fsx_model + off, 0, len);
		return 0;
	case 3:
		off = fsx_aligned(fsx_size);
		len = FSX_ALIGN * (1 + (long)(fsx_rnd() % 16));
		if (off + len >= fsx_size)
			return 0;
		fsx_note("%lu collapse %ld+%ld", off, len);
		if (fallocate(fd, FALLOC_FL_COLLAPSE_RANGE, off, len))
			return fsx_fail("collapse range failed", off);
		memmove(fsx_model + off, fsx_model + off + len, fsx_size - off - len);
		memset(fsx_model + fsx_size - len, 0, len);
		fsx_size -= len;
		return 0;
	default:
		off = fsx_aligned(fsx_size);
		len = FSX_ALIGN * (1 + (long)(fsx_rnd() % 16));
		if (off >= fsx_size || fsx_size + len > fsx_max)
			return 0;
		fsx_note("%lu insert range %ld+%ld", off, len);
		if (fallocate(fd, FALLOC_FL_INSERT_RANGE, off, len))
			return fsx_fail("insert range failed", off);
		memmove(fsx_model + off + len, fsx_model + off, fsx_size - off);
		memset(fsx_model + off, 0, len);
		fsx_size += len;
		return 0;
	}
}

static int fsx_check_all(int fd)
{
	struct stat st;

	if (fstat(fd, &st) || st.st_size != fsx_size)
		return fsx_fail("file size differs from the model", st.st_size);
	if (pread(fd, fsx_buf, fsx_size, 0) != fsx_size)
		return fsx_fail("short full read", 0);
	return fsx_compare(fsx_buf, 0, fsx_size);
}

static int fsx_save(const char *path)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);

	if (fd < 0 || write(fd, fsx_model, fsx_size) != fsx_size)
		return fail("save model to %s", path);
	close(fd);
	return 0;
}

static int fsx(int argc, char **argv)
{
	unsigned long ops = argc >= 4 ? strtoul(argv[3], NULL, 10) : 10000;
	int fd, dfd, err = 0;

	fsx_state = argc >= 5 ? strtoull(argv[4], NULL, 10) | 1 : 88172645463325252ULL;
	if (argc >= 7)
		fsx_max = strtol(argv[6], NULL, 10) < FSX_MAX ? strtol(argv[6], NULL, 10) : FSX_MAX;
	if (posix_memalign((void **)&fsx_dbuf, FSX_ALIGN, 16 * FSX_ALIGN))
		return 2;
	fd = open(argv[2], O_RDWR | O_CREAT | O_TRUNC, 0644);
	dfd = open(argv[2], O_RDWR | O_DIRECT);
	if (fd < 0 || dfd < 0)
		return fail("open %s", argv[2]);
	for (fsx_step = 1; fsx_step <= ops && !err; fsx_step++) {
		switch (fsx_rnd() % 14) {
		case 0: case 1: case 2: err = fsx_write(fd); break;
		case 3: case 4: err = fsx_read(fd); break;
		case 5: err = fsx_truncate(fd); break;
		case 6: err = fsx_map(fd, true); break;
		case 7: err = fsx_map(fd, false); break;
		case 8: fsx_note("%lu fsync %ld%ld", 0, 0); err = fsync(fd) ? fsx_fail("fsync failed", 0) : 0; break;
		case 9: err = fsx_direct(dfd, true); break;
		case 10: err = fsx_direct(dfd, false); break;
		case 11: case 12: err = fsx_falloc(fd); break;
		default: err = fsx_check_all(fd); break;
		}
		if (!err && fsx_step % 1000 == 0)
			err = fsx_check_all(fd);
	}
	if (!err)
		err = fsx_check_all(fd);
	close(dfd);
	close(fd);
	if (!err && argc >= 6)
		err = fsx_save(argv[5]);
	if (!err)
		printf("fsx: %lu operations, final size %ld\n", ops, fsx_size);
	return err;
}

static int map_write(int argc, char **argv)
{
	int fd = open(argv[2], O_RDWR), secs = argc == 4 ? atoi(argv[3]) : 0;
	unsigned int seed = 1;
	time_t end = time(NULL) + secs;
	struct stat st;

	if (fd < 0 || fstat(fd, &st) || st.st_size < 4096 || secs <= 0)
		return fail("open %s", argv[2]);
	while (time(NULL) < end) {
		char *p = mmap(NULL, st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

		if (p == MAP_FAILED)
			return fail("mmap %s", argv[2]);
		for (int i = 0; i < 4; i++)
			p[(rand_r(&seed) % (st.st_size / 4096)) * 4096]++;
		sync_file_range(fd, 0, st.st_size, SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER);
		munmap(p, st.st_size);
	}
	close(fd);
	return 0;
}

static int copy_direct(int argc, char **argv)
{
	int in, out;
	void *buf;
	ssize_t n;

	if (argc != 4 || posix_memalign(&buf, 4096, 1 << 20))
		return 2;
	in = open(argv[2], O_RDONLY | O_DIRECT);
	out = open(argv[3], O_WRONLY | O_DIRECT);
	if (in < 0 || out < 0)
		return fail("open %s", in < 0 ? argv[2] : argv[3]);
	while ((n = read(in, buf, 1 << 20)) > 0)
		if (write(out, buf, n) != n)
			return fail("write %s", argv[3]);
	if (n < 0)
		return fail("read %s", argv[2]);
	fsync(out);
	return 0;
}

static unsigned long long stress_state;
static sigjmp_buf stress_jump;

static void stress_sigbus(int sig)
{
	(void)sig;
	siglongjmp(stress_jump, 1);
}

static unsigned int stress_rnd(unsigned int n)
{
	stress_state ^= stress_state << 13;
	stress_state ^= stress_state >> 7;
	stress_state ^= stress_state << 17;
	return (unsigned int)(stress_state % n);
}

static int stress_bad(int err)
{
	return err == EIO || err == EUCLEAN || err == EROFS || err == ENOMEM || err == EFAULT;
}

static void stress_name(char *out, size_t len, const char *dir)
{
	if (stress_rnd(4) == 0)
		snprintf(out, len, "%s/d%u/n%u", dir, stress_rnd(8), stress_rnd(32));
	else
		snprintf(out, len, "%s/n%u", dir, stress_rnd(64));
}

static void stress_map(const char *path)
{
	int fd = open(path, O_RDWR);
	struct stat st;

	if (fd < 0)
		return;
	if (!fstat(fd, &st) && st.st_size > 0) {
		char *p = mmap(NULL, st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

		if (p != MAP_FAILED) {
			if (!sigsetjmp(stress_jump, 1))
				p[stress_rnd(st.st_size)]++;
			munmap(p, st.st_size);
		}
	}
	close(fd);
}

static int stress_one(const char *dir)
{
	static char data[65536];
	char a[512], b[512];
	int fd, ret = 0;

	stress_name(a, sizeof(a), dir);
	stress_name(b, sizeof(b), dir);
	switch (stress_rnd(12)) {
	case 0:
	case 1:
		fd = open(a, O_WRONLY | O_CREAT | (stress_rnd(2) ? O_APPEND : 0), 0644);
		if (fd >= 0) {
			ret = pwrite(fd, data, 1 + stress_rnd(sizeof(data)), stress_rnd(1 << 20)) < 0 ? -1 : 0;
			if (!ret && stress_rnd(8) == 0)
				ret = fsync(fd);
			close(fd);
		} else {
			ret = -1;
		}
		break;
	case 2:
		ret = truncate(a, stress_rnd(1 << 20));
		break;
	case 3:
		ret = unlink(a);
		break;
	case 4:
		ret = rename(a, b);
		break;
	case 5:
		snprintf(a, sizeof(a), "%s/d%u", dir, stress_rnd(8));
		ret = mkdir(a, 0755);
		break;
	case 6:
		snprintf(a, sizeof(a), "%s/d%u", dir, stress_rnd(8));
		ret = rmdir(a);
		break;
	case 7:
		ret = link(a, b);
		break;
	case 8:
		ret = symlink(a, b);
		break;
	case 9:
		fd = open(a, O_RDONLY);
		if (fd >= 0) {
			ret = pread(fd, data, sizeof(data), stress_rnd(1 << 20)) < 0 ? -1 : 0;
			close(fd);
		} else {
			ret = -1;
		}
		break;
	case 10:
		stress_map(a);
		break;
	default:
		ret = rename(a, b) ? -1 : 0;
		break;
	}
	if (ret && stress_bad(errno)) {
		fprintf(stderr, "stress: unexpected error on %s: %s\n", a, strerror(errno));
		return 1;
	}
	return 0;
}

static int stress(int argc, char **argv)
{
	int procs = argc == 5 ? atoi(argv[3]) : 0, secs = argc == 5 ? atoi(argv[4]) : 0, failed = 0;

	if (procs <= 0 || secs <= 0)
		return 2;
	for (int p = 0; p < procs; p++) {
		if (fork() == 0) {
			time_t end = time(NULL) + secs;
			unsigned long ops = 0;

			stress_state = 0x9e3779b97f4a7c15ULL * (p + 1);
			signal(SIGBUS, stress_sigbus);
			while (time(NULL) < end) {
				if (stress_one(argv[2]))
					_exit(1);
				ops++;
			}
			printf("stress: process %d did %lu operations\n", p, ops);
			fflush(stdout);
			_exit(0);
		}
	}
	for (int p = 0; p < procs; p++) {
		int status;

		wait(&status);
		failed |= !WIFEXITED(status) || WEXITSTATUS(status);
	}
	return failed;
}

static int osync_write(int argc, char **argv)
{
	long size = argc >= 4 ? atol(argv[3]) : 0, chunk = argc >= 5 ? atol(argv[4]) : 65536;
	bool direct = argc >= 6 && !strcmp(argv[5], "direct");
	char *buf = NULL;
	int fd = open(argv[2], O_WRONLY | O_CREAT | O_TRUNC | O_SYNC | (direct ? O_DIRECT : 0), 0644);

	if (posix_memalign((void **)&buf, 4096, chunk))
		buf = NULL;

	if (fd < 0 || !buf || size <= 0 || chunk <= 0)
		return fd < 0 ? fail("open %s", argv[2]) : 2;
	memset(buf, 0x5a, chunk);
	for (long off = 0; off < size; off += chunk)
		if (pwrite(fd, buf, chunk, off) != chunk)
			return fail("write %s", argv[2]);
	close(fd);
	return 0;
}

static int sync_rewrite(int argc, char **argv)
{
	int fd = argc == 4 ? open(argv[2], O_RDWR) : -1;
	long count = argc == 4 ? atol(argv[3]) : 0, blocks;
	struct stat st;
	char buf[4096];

	if (argc != 4)
		return 2;
	if (fd < 0 || fstat(fd, &st))
		return fail("open %s", argv[2]);
	blocks = st.st_size / 4096;
	for (long i = 0; i < count && blocks; i++) {
		memset(buf, (int)(i & 0xff), sizeof(buf));
		if (pwrite(fd, buf, sizeof(buf), (i * 37 % blocks) * 4096) != sizeof(buf) || fsync(fd))
			return fail("rewrite %s", argv[2]);
	}
	close(fd);
	return 0;
}

static int falloc_cmd(int argc, char **argv)
{
	int fd = argc == 6 ? open(argv[2], O_RDWR) : -1;

	if (argc != 6)
		return 2;
	if (fd < 0)
		return fail("open %s", argv[2]);
	if (fallocate(fd, (int)strtol(argv[3], NULL, 0), atol(argv[4]), atol(argv[5])))
		return fail("fallocate %s", argv[2]);
	close(fd);
	return 0;
}

static int sync_range_cmd(int argc, char **argv)
{
	int fd = argc == 5 ? open(argv[2], O_RDWR) : -1;
	unsigned int flags = SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER;

	if (argc != 5)
		return 2;
	if (fd < 0)
		return fail("open %s", argv[2]);
	if (sync_file_range(fd, atol(argv[3]), atol(argv[4]), flags))
		return fail("sync_file_range %s", argv[2]);
	close(fd);
	return 0;
}

static int tmpfile_cmd(int argc, char **argv)
{
	int fd = open(argv[2], O_TMPFILE | O_RDWR, 0644);
	char path[64];

	if (fd < 0)
		return fail("O_TMPFILE in %s", argv[2]);
	if (write(fd, "tmp", 3) != 3 || fsync(fd))
		return fail("write %s", argv[2]);
	if (argc >= 4) {
		snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
		if (linkat(AT_FDCWD, path, AT_FDCWD, argv[3], AT_SYMLINK_FOLLOW))
			return fail("linkat %s", argv[3]);
		return 0;
	}
	pause();
	return 0;
}

static int clone_fresh(const char *dir, int rounds)
{
	char src[PATH_MAX], dst[PATH_MAX], want[64], got[64];
	int bad = 0, i;

	snprintf(src, sizeof(src), "%s/fresh.tmp", dir);
	snprintf(dst, sizeof(dst), "%s/fresh", dir);
	for (i = 0; i < rounds; i++) {
		int len = snprintf(want, sizeof(want), "set(X %d)\n", i), in, out, n;

		in = open(src, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (in < 0 || write(in, want, len) != len || close(in))
			return fail("write %s", src);
		in = open(src, O_RDONLY);
		out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (in < 0 || out < 0 || ioctl(out, FICLONE, in))
			return fail("clone into %s", dst);
		close(in);
		close(out);
		unlink(src);
		in = open(dst, O_RDONLY);
		n = in < 0 ? -1 : read(in, got, sizeof(got));
		close(in);
		bad += n != len || memcmp(got, want, len);
	}
	printf("%d of %d clones differ\n", bad, rounds);
	return bad ? 1 : 0;
}

static int clone_cmd(char **argv)
{
	int in = open(argv[2], O_RDONLY), out = open(argv[3], O_WRONLY | O_CREAT | O_TRUNC, 0644);

	if (in < 0)
		return fail("open %s", argv[2]);
	if (out < 0)
		return fail("open %s", argv[3]);
	if (ioctl(out, FICLONE, in))
		return fail("clone into %s", argv[3]);
	close(in);
	close(out);
	return 0;
}

static int flags_cmd(int argc, char **argv)
{
	int fd = open(argv[2], O_RDONLY), flags;

	if (fd < 0)
		return fail("open %s", argv[2]);
	if (argc >= 4) {
		flags = (int)strtol(argv[3], NULL, 0);
		if (ioctl(fd, FS_IOC_SETFLAGS, &flags))
			return fail("set flags on %s", argv[2]);
	} else {
		if (ioctl(fd, FS_IOC_GETFLAGS, &flags))
			return fail("get flags of %s", argv[2]);
		printf("0x%x\n", flags);
	}
	close(fd);
	return 0;
}

static double now_seconds(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int bench_one(const char *dir, int p, long mb)
{
	static char buf[1 << 16];
	char path[512];
	int fd;

	snprintf(path, sizeof(path), "%s/bench%d", dir, p);
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return fail("open %s", path);
	memset(buf, p, sizeof(buf));
	for (long i = 0; i < mb * 16; i++)
		if (write(fd, buf, sizeof(buf)) != sizeof(buf))
			return fail("write %s", path);
	if (fsync(fd))
		return fail("fsync %s", path);
	close(fd);
	return 0;
}

static int bench(int argc, char **argv)
{
	int procs = argc == 5 ? atoi(argv[3]) : 0, failed = 0;
	long mb = argc == 5 ? atol(argv[4]) : 0;
	double start = now_seconds();

	if (procs <= 0 || mb <= 0)
		return 2;
	for (int p = 0; p < procs; p++)
		if (fork() == 0)
			_exit(bench_one(argv[2], p, mb));
	for (int p = 0; p < procs; p++) {
		int status;

		wait(&status);
		failed |= !WIFEXITED(status) || WEXITSTATUS(status);
	}
	printf("bench: %d process(es) x %ld MiB in %.2f s, %.1f MiB/s\n", procs, mb, now_seconds() - start,
	       procs * mb / (now_seconds() - start));
	return failed;
}

static int crypt_key(const char *mnt, const char *seed)
{
	struct fscrypt_add_key_arg *arg = calloc(1, sizeof(*arg) + 64);
	int fd = open(mnt, O_RDONLY | O_DIRECTORY);

	if (!arg || fd < 0)
		return fail("open %s", mnt);
	arg->key_spec.type = FSCRYPT_KEY_SPEC_TYPE_IDENTIFIER;
	arg->raw_size = 64;
	for (int i = 0; i < 64; i++)
		arg->raw[i] = (unsigned char)(seed[i % strlen(seed)] + i);
	if (ioctl(fd, FS_IOC_ADD_ENCRYPTION_KEY, arg))
		return fail("add key on %s", mnt);
	for (int i = 0; i < FSCRYPT_KEY_IDENTIFIER_SIZE; i++)
		printf("%02x", arg->key_spec.u.identifier[i]);
	printf("\n");
	return 0;
}

static int parse_id(const char *hex, __u8 *id)
{
	for (int i = 0; i < FSCRYPT_KEY_IDENTIFIER_SIZE; i++) {
		unsigned int b;

		if (sscanf(hex + 2 * i, "%2x", &b) != 1)
			return -1;
		id[i] = (__u8)b;
	}
	return 0;
}

static int crypt_policy(const char *dir, const char *hex)
{
	struct fscrypt_policy_v2 p = { .version = FSCRYPT_POLICY_V2,
				       .contents_encryption_mode = FSCRYPT_MODE_AES_256_XTS,
				       .filenames_encryption_mode = FSCRYPT_MODE_AES_256_CTS,
				       .flags = FSCRYPT_POLICY_FLAGS_PAD_32 };
	int fd = open(dir, O_RDONLY | O_DIRECTORY);

	if (fd < 0 || parse_id(hex, p.master_key_identifier))
		return fail("open %s", dir);
	if (ioctl(fd, FS_IOC_SET_ENCRYPTION_POLICY, &p))
		return fail("set policy on %s", dir);
	return 0;
}

static int crypt_remove(const char *mnt, const char *hex)
{
	struct fscrypt_remove_key_arg arg = { .key_spec.type = FSCRYPT_KEY_SPEC_TYPE_IDENTIFIER };
	int fd = open(mnt, O_RDONLY | O_DIRECTORY);

	if (fd < 0 || parse_id(hex, arg.key_spec.u.identifier))
		return fail("open %s", mnt);
	if (ioctl(fd, FS_IOC_REMOVE_ENCRYPTION_KEY, &arg))
		return fail("remove key on %s", mnt);
	return 0;
}

static int verity_enable(const char *path)
{
	struct fsverity_enable_arg arg = { .version = 1, .hash_algorithm = FS_VERITY_HASH_ALG_SHA256,
					   .block_size = 4096 };
	int fd = open(path, O_RDONLY);

	if (fd < 0 || ioctl(fd, FS_IOC_ENABLE_VERITY, &arg))
		return fail("enable verity on %s", path);
	return 0;
}

static int verity_measure(const char *path)
{
	struct fsverity_digest *d = calloc(1, sizeof(*d) + 64);
	int fd = open(path, O_RDONLY);

	if (!d || fd < 0)
		return fail("open %s", path);
	d->digest_size = 64;
	if (ioctl(fd, FS_IOC_MEASURE_VERITY, d))
		return fail("measure %s", path);
	for (int i = 0; i < d->digest_size; i++)
		printf("%02x", d->digest[i]);
	printf("\n");
	return 0;
}

static int run_as(char **argv)
{
	unsigned int id = (unsigned int)strtoul(argv[2], NULL, 0);

	if (setgroups(0, NULL) || setgid(id) || setuid(id))
		return fail("setuid %s", argv[2]);
	execvp(argv[3], argv + 3);
	return fail("exec %s", argv[3]);
}

static int map_extents(const char *path, bool logical)
{
	struct fiemap *fm = calloc(1, sizeof(*fm) + 64 * sizeof(struct fiemap_extent));
	int fd = open(path, O_RDONLY);
	unsigned int i;

	if (fd < 0 || !fm)
		return fail("open %s", path);
	fm->fm_length = ~0ULL;
	fm->fm_flags = FIEMAP_FLAG_SYNC;
	fm->fm_extent_count = 64;
	if (ioctl(fd, FS_IOC_FIEMAP, fm))
		return fail("fiemap %s", path);
	for (i = 0; i < fm->fm_mapped_extents; i++) {
		const struct fiemap_extent *e = &fm->fm_extents[i];

		if (logical)
			printf("%llu %llu %s\n", (unsigned long long)e->fe_logical, (unsigned long long)e->fe_length,
			       e->fe_flags & FIEMAP_EXTENT_UNWRITTEN ? "unwritten" : "written");
		else
			printf("%llu%s\n", (unsigned long long)e->fe_physical,
			       e->fe_flags & FIEMAP_EXTENT_ENCODED ? " encoded" : "");
	}
	free(fm);
	close(fd);
	return 0;
}

static int sync_files(int argc, char **argv)
{
	bool data_only = !strcmp(argv[1], "fdatasync");

	for (int i = 2; i < argc; i++) {
		int fd = open(argv[i], O_RDONLY);

		if (fd < 0)
			return fail("open %s", argv[i]);
		if (data_only ? fdatasync(fd) : fsync(fd))
			return fail("sync %s", argv[i]);
		close(fd);
	}
	return 0;
}

static int fs_control(int argc, char **argv)
{
	unsigned long cmd = !strcmp(argv[1], "freeze") ? FIFREEZE : !strcmp(argv[1], "thaw") ? FITHAW : FS_IOC_SHUTDOWN;
	unsigned int flags = argc >= 4 ? (unsigned int)atoi(argv[3]) : 0;
	int fd = open(argv[2], O_RDONLY);

	if (fd < 0)
		return fail("open %s", argv[2]);
	if (ioctl(fd, cmd, cmd == FS_IOC_SHUTDOWN ? &flags : NULL))
		return fail("%s", argv[1]);
	close(fd);
	return 0;
}

static int cmd_xattr(int argc, char **argv)
{
	static char buf[65536];
	ssize_t n;

	if (!strcmp(argv[1], "setxattr") && argc == 5) {
		size_t len = strlen(argv[4]);

		if (!strncmp(argv[4], "size=", 5)) {
			len = strtoul(argv[4] + 5, NULL, 0);
			if (len > sizeof(buf))
				len = sizeof(buf);
			for (size_t i = 0; i < len; i++)
				buf[i] = (char)('a' + i % 26);
		} else {
			memcpy(buf, argv[4], len);
		}
		n = lsetxattr(argv[2], argv[3], buf, len, 0);
	} else if (!strcmp(argv[1], "getxattr") && argc == 4) {
		n = lgetxattr(argv[2], argv[3], buf, sizeof(buf));
		if (n >= 0)
			fwrite(buf, 1, (size_t)n, stdout);
	} else if (!strcmp(argv[1], "listxattr") && argc == 3) {
		n = llistxattr(argv[2], buf, sizeof(buf));
		for (ssize_t i = 0; n > 0 && i < n; i += (ssize_t)strlen(buf + i) + 1)
			printf("%s\n", buf + i);
	} else if (!strcmp(argv[1], "rmxattr") && argc == 4) {
		n = lremovexattr(argv[2], argv[3]);
	} else {
		return 2;
	}
	if (n < 0) {
		perror(argv[1]);
		return 1;
	}
	return 0;
}

static int bad_edit(const char *path, const char *base)
{
	static const char text[] = "x\n";
	struct tlfs_edit_range r = { .start = 5, .count = 5, .lines = 5, .len = sizeof(text) - 1,
				     .text = (uintptr_t)text };
	struct tlfs_edit_file file = { .fd = open(path, O_RDWR), .base = strtoull(base, NULL, 0), .nranges = 1,
				       .ranges = (uintptr_t)&r };
	struct tlfs_edit_arg arg = { .files = (uintptr_t)&file, .nfiles = 1 };

	if (file.fd < 0 || !ioctl(file.fd, TLFS_IOC_EDIT, &arg))
		return 1;
	printf("%s\n", strerror(errno));
	return 0;
}

static int wide_edit(const char *dir, const char *count)
{
	static const char text[] = "X\n";
	struct tlfs_edit_range r = { .start = 1, .count = 1, .lines = 1, .len = sizeof(text) - 1,
				     .text = (uintptr_t)text };
	unsigned int n = strtoul(count, NULL, 0), i;
	struct tlfs_edit_file *files = calloc(n, sizeof(*files));
	struct tlfs_edit_arg arg = { .files = (uintptr_t)files, .nfiles = n };
	char path[PATH_MAX];

	for (i = 0; files && i < n; i++) {
		snprintf(path, sizeof(path), "%s/f%u", dir, i);
		files[i] = (struct tlfs_edit_file){ .fd = open(path, O_RDWR), .base = 1, .nranges = 1,
						    .ranges = (uintptr_t)&r };
		if (files[i].fd < 0)
			return 1;
	}
	printf("%s\n", !files ? "no memory" : ioctl(files[0].fd, TLFS_IOC_EDIT, &arg) ? strerror(errno) : "ok");
	return 0;
}

static int read_at(const char *dir, const char *snap, const char *ino)
{
	char buf[64];
	struct tlfs_read_at_arg arg = { .snapshot = strtoull(snap, NULL, 0), .ino = strtoull(ino, NULL, 0),
					.len = sizeof(buf), .buf = (uintptr_t)buf };
	int fd = open(dir, O_RDONLY | O_DIRECTORY);

	if (fd < 0)
		return fail("open %s", dir);
	if (ioctl(fd, TLFS_IOC_READ_AT, &arg) < 0)
		printf("%s\n", strerror(errno));
	else
		printf("read\n");
	return 0;
}

int main(int argc, char **argv)
{
	if (argc >= 3 && strstr(argv[1], "xattr"))
		return cmd_xattr(argc, argv);
	if (argc == 3 && !strcmp(argv[1], "verity-enable"))
		return verity_enable(argv[2]);
	if (argc == 3 && !strcmp(argv[1], "verity-measure"))
		return verity_measure(argv[2]);
	if (argc == 4 && !strcmp(argv[1], "crypt-key"))
		return crypt_key(argv[2], argv[3]);
	if (argc == 4 && !strcmp(argv[1], "crypt-policy"))
		return crypt_policy(argv[2], argv[3]);
	if (argc == 4 && !strcmp(argv[1], "crypt-remove"))
		return crypt_remove(argv[2], argv[3]);
	if (argc >= 4 && !strcmp(argv[1], "as"))
		return run_as(argv);
	if (argc >= 3 && !strcmp(argv[1], "where"))
		return map_extents(argv[2], false);
	if (argc >= 3 && !strcmp(argv[1], "extents"))
		return map_extents(argv[2], true);
	if (argc >= 3 && !strcmp(argv[1], "bench"))
		return bench(argc, argv);
	if (argc == 4 && !strcmp(argv[1], "clone-fresh"))
		return clone_fresh(argv[2], atoi(argv[3]));
	if (argc == 4 && !strcmp(argv[1], "clone"))
		return clone_cmd(argv);
	if (argc >= 3 && !strcmp(argv[1], "flags"))
		return flags_cmd(argc, argv);
	if (argc >= 3 && !strcmp(argv[1], "tmpfile"))
		return tmpfile_cmd(argc, argv);
	if (argc >= 2 && !strcmp(argv[1], "sync-rewrite"))
		return sync_rewrite(argc, argv);
	if (argc >= 2 && !strcmp(argv[1], "falloc"))
		return falloc_cmd(argc, argv);
	if (argc >= 2 && !strcmp(argv[1], "sync-range"))
		return sync_range_cmd(argc, argv);
	if (argc >= 4 && !strcmp(argv[1], "osync"))
		return osync_write(argc, argv);
	if (argc >= 3 && (!strcmp(argv[1], "fsync") || !strcmp(argv[1], "fdatasync")))
		return sync_files(argc, argv);
	if (argc >= 3 && (!strcmp(argv[1], "shutdown") || !strcmp(argv[1], "freeze") || !strcmp(argv[1], "thaw")))
		return fs_control(argc, argv);
	if (argc >= 2 && !strcmp(argv[1], "copy-direct"))
		return copy_direct(argc, argv);
	if (argc >= 2 && !strcmp(argv[1], "stress"))
		return stress(argc, argv);
	if (argc >= 3 && !strcmp(argv[1], "fsx"))
		return fsx(argc, argv);
	if (argc >= 2 && !strcmp(argv[1], "rename2"))
		return rename2(argc, argv);
	if (argc >= 3 && !strcmp(argv[1], "many"))
		return many(argc, argv);
	if (argc >= 3 && !strcmp(argv[1], "race"))
		return race(argc, argv);
	if (argc == 4 && !strcmp(argv[1], "mapwrite"))
		return map_write(argc, argv);
	if (argc == 4 && !strcmp(argv[1], "bad-edit"))
		return bad_edit(argv[2], argv[3]);
	if (argc == 4 && !strcmp(argv[1], "wide-edit"))
		return wide_edit(argv[2], argv[3]);
	if (argc == 5 && !strcmp(argv[1], "read-at"))
		return read_at(argv[2], argv[3], argv[4]);
	fprintf(stderr, "usage: tlfs-test rename2 noreplace|exchange OLD NEW\n"
			"       tlfs-test many DIR N\n"
			"       tlfs-test race DIR N SECONDS\n"
			"       tlfs-test mapwrite FILE SECONDS\n"
			"       tlfs-test bad-edit FILE BASE\n"
			"       tlfs-test read-at DIR SNAPSHOT INO\n"
			"       tlfs-test fsx FILE [OPS [SEED [MODEL]]]\n"
			"       tlfs-test copy-direct SRC DST\n"
			"       tlfs-test stress DIR PROCS SECONDS\n"
			"       tlfs-test shutdown MOUNTPOINT [0|1|2]\n"
			"       tlfs-test freeze|thaw MOUNTPOINT\n"
			"       tlfs-test fsync|fdatasync FILE...\n"
			"       tlfs-test osync FILE SIZE [CHUNK [direct]]\n"
			"       tlfs-test falloc FILE MODE OFFSET LENGTH\n"
			"       tlfs-test sync-range FILE OFFSET LENGTH\n"
			"       tlfs-test tmpfile DIR [LINKNAME]\n"
			"       tlfs-test flags FILE [VALUE]\n"
			"       tlfs-test bench DIR PROCS MIB\n"
			"       tlfs-test where FILE\n"
			"       tlfs-test extents FILE\n"
			"       tlfs-test as UID COMMAND...\n");
	return 2;
}
