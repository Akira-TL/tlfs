// SPDX-License-Identifier: GPL-2.0
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <linux/fs.h>
#include <sys/stat.h>
#include <dirent.h>
#include <libgen.h>
#include <time.h>
#include <unistd.h>

#include <tlfs/format.h>
#include <tlfs/ioctl.h>

#include "size.h"
#include "tlfs-lines.h"
#include "tlfs-memory.h"
#include "tlfs-changes.h"
#include "tlfs-owners.h"
#include "tlfs-scrub.h"
#include "tlfs-send.h"

#define BATCH 64
#define CHUNK (1 << 20)

static int usage(void)
{
	fprintf(stderr, "usage: tlfs log <file>\n       tlfs cat [-v version] <file>\n"
			"       tlfs policy [[-R] [--in-place | --compress] full|no-history|volatile | inherit]\n"
			"                   <file or directory>\n"
			"       tlfs policy --auto <any path on the volume>\n"
			"       tlfs defrag [-v] <file>\n"
			"       tlfs resize <any path on the volume> [blocks|max]\n"
			"       tlfs scrub <mount point>\n"
			"       tlfs changes <generation, 0 for every file> <any path on the volume>\n"
			"       tlfs owners <block> <any path on the volume>\n"
			"       tlfs memory [<empty directory> <limit such as 512M> | --off <directory>]\n"
			"       tlfs ls [-c change | -t seconds | -s snapshot] <directory>\n"
			"       tlfs cat -s snapshot <path>\n"
			"       tlfs snapshot create|delete <name> <directory>\n"
			"       tlfs snapshot list <any path on the volume>\n"
			"       tlfs df <any path on the volume>\n"
			"       tlfs acl get|drop <file>\n"
			"       tlfs acl set [-l level] <kind:id:rights[+i]> ... <file>\n"
			"       tlfs branch create [-r] [-p parent] <name> <any path on the volume>\n"
			"       tlfs branch freeze <name> <any path on the volume>\n"
			"       tlfs branch delete <name> <any path on the volume>\n"
			"       tlfs branch list <any path on the volume>\n"
			"       tlfs worktree add [-b name] [-f from branch] <source directory> <new directory>\n"
			"       tlfs worktree remove [--delete-branch] <worktree directory>\n"
			"       tlfs worktree list <any path on the volume>\n"
			"       tlfs send [-p parent branch] <read-only branch> <directory> >stream\n"
			"       tlfs receive <directory> <stream\n"
			"       tlfs worktree merge [-n] <from directory> <into directory>\n"
			"       tlfs gc [-a] [-p percent] [-k versions] [-l line-limit] <any path on the volume>\n"
			"       tlfs cat -r change <directory>\n"
			"       tlfs diff [-v from [-v to]] <file>\n"
			"       tlfs blame [-v version] <file>\n"
			"       tlfs edit [-s] [-a agent] <file> <base> <start> <count> <new lines|-> ...\n"
			"       tlfs group <id> <any path on the volume>\n"
			"       tlfs conflicts <file>\n"
			"       tlfs resolve <id> ours|theirs <file>\n"
			"       tlfs watch [-n count] [-t seconds] [-d delay] <any path on the volume>\n"
			"       tlfs revert -v version|-t seconds <file>\n"
			"       tlfs revert -v change|-t seconds <directory>\n"
			"       tlfs revert -g group <any path on the volume>\n"
			"       tlfs revert -s snapshot <file or directory>\n");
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
	printf("version %llu  size %llu  %s.%09u  uid %u  gid %u  pid %u  %.*s", (unsigned long long)v->version,
	       (unsigned long long)v->size, when, v->time_nsec, v->uid, v->gid, v->pid, TLFS_COMM_LEN, v->comm);
	if (v->group)
		printf("  group %llu", (unsigned long long)v->group);
	printf("%s\n", (v->flags & TLFS_VERSION_INFO_LINES) ? "  lines" : "");
}

static const char *const op_names[] = { "?", "add", "remove", "rename", "replace", "exchange", "move-out", "move-in" };

static int load_changes(int fd, struct tlfs_dir_change_info **out, size_t *n)
{
	struct tlfs_dir_changes_arg arg = { .start = 1, .count = BATCH };
	size_t cap = 0;

	*out = NULL;
	*n = 0;
	for (;;) {
		if (*n + BATCH > cap) {
			cap = cap ? cap * 2 : BATCH * 4;
			*out = realloc(*out, cap * sizeof(**out));
			if (!*out)
				return -1;
		}
		arg.buf = (uintptr_t)(*out + *n);
		if (ioctl(fd, TLFS_IOC_DIR_CHANGES, &arg))
			return -1;
		*n += arg.filled;
		if (arg.filled < BATCH)
			return 0;
		arg.start = (*out)[*n - 1].change + 1;
	}
}

static void print_change(const struct tlfs_dir_change_info *c)
{
	const char *op = c->op < sizeof(op_names) / sizeof(op_names[0]) ? op_names[c->op] : "?";
	char when[32];
	time_t sec = (time_t)c->time_sec;
	struct tm tm;

	strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", localtime_r(&sec, &tm));
	printf("change %llu  %s.%09u  %s  %.*s", (unsigned long long)c->change, when, c->time_nsec, op, c->len1,
	       c->name1);
	if (c->len2)
		printf(" -> %.*s", c->len2, c->name2);
	printf("  ino %llu", (unsigned long long)c->ino1);
	if (c->ino2)
		printf(" replaced %llu", (unsigned long long)c->ino2);
	printf("  uid %u  pid %u  %.*s", c->uid, c->pid, TLFS_COMM_LEN, c->comm);
	if (c->lineage && c->version)
		printf("  removed version %llu", (unsigned long long)c->version);
	printf("\n");
}

static int cmd_dir_log(const char *path, int fd)
{
	struct tlfs_dir_change_info *list;
	size_t n;

	if (load_changes(fd, &list, &n)) {
		fprintf(stderr, "tlfs: %s: %s\n", path, strerror(errno));
		free(list);
		return 1;
	}
	for (size_t i = 0; i < n; i++)
		print_change(&list[i]);
	free(list);
	return 0;
}

struct entry {
	char name[256];
	unsigned long long ino;
	unsigned char type;
	bool used;
};

struct listing {
	struct entry *e;
	size_t n, cap;
};

static struct entry *find(struct listing *l, const char *name, unsigned int len)
{
	for (size_t i = 0; i < l->n; i++)
		if (l->e[i].used && strlen(l->e[i].name) == len && !memcmp(l->e[i].name, name, len))
			return &l->e[i];
	return NULL;
}

static void forget(struct listing *l, const char *name, unsigned int len)
{
	struct entry *e = find(l, name, len);

	if (e)
		e->used = false;
}

static void put(struct listing *l, const char *name, unsigned int len, unsigned long long ino, unsigned char type)
{
	struct entry *e = find(l, name, len);

	if (!ino) {
		forget(l, name, len);
		return;
	}
	if (!e) {
		if (l->n == l->cap) {
			l->cap = l->cap ? l->cap * 2 : 64;
			l->e = realloc(l->e, l->cap * sizeof(*l->e));
			if (!l->e)
				exit(1);
		}
		e = &l->e[l->n++];
		memcpy(e->name, name, len);
		e->name[len] = 0;
	}
	e->ino = ino;
	e->type = type;
	e->used = true;
}

static void undo(struct listing *l, const struct tlfs_dir_change_info *c)
{
	switch (c->op) {
	case TLFS_DIR_ADD:
		forget(l, c->name1, c->len1);
		break;
	case TLFS_DIR_REMOVE:
	case TLFS_DIR_MOVE_OUT:
		put(l, c->name1, c->len1, c->ino1, c->type1);
		break;
	case TLFS_DIR_REPLACE:
	case TLFS_DIR_MOVE_IN:
		put(l, c->name1, c->len1, c->ino2, c->type2);
		break;
	case TLFS_DIR_RENAME:
		put(l, c->name2, c->len2, c->ino2, c->type2);
		put(l, c->name1, c->len1, c->ino1, c->type1);
		break;
	case TLFS_DIR_EXCHANGE:
		put(l, c->name1, c->len1, c->ino2, c->type2);
		put(l, c->name2, c->len2, c->ino1, c->type1);
		break;
	}
}

static int by_name(const void *a, const void *b)
{
	return strcmp(((const struct entry *)a)->name, ((const struct entry *)b)->name);
}

static bool after_point(const struct tlfs_dir_change_info *c, int mode, unsigned long long at)
{
	unsigned long long ns = (unsigned long long)c->time_sec * 1000000000ULL + c->time_nsec;

	return mode == 'c' ? c->change > at : mode == 'n' ? ns > at : (unsigned long long)c->time_sec > at;
}

static int listing_at(const char *path, int mode, unsigned long long at, struct listing *l)
{
	struct tlfs_dir_change_info *list = NULL;
	struct dirent *d;
	size_t n;
	DIR *dir = opendir(path);

	if (!dir || load_changes(dirfd(dir), &list, &n)) {
		fprintf(stderr, "tlfs: %s: %s\n", path, strerror(errno));
		free(list);
		if (dir)
			closedir(dir);
		return 1;
	}
	while ((d = readdir(dir)))
		if (strcmp(d->d_name, ".") && strcmp(d->d_name, ".."))
			put(l, d->d_name, strlen(d->d_name), d->d_ino, d->d_type);
	for (size_t i = n; i > 0 && after_point(&list[i - 1], mode, at); i--)
		undo(l, &list[i - 1]);
	free(list);
	closedir(dir);
	return 0;
}

static int cmd_ls(const char *path, int mode, unsigned long long at)
{
	static const char types[] = "?pc?d?b?-?l?s?w";
	struct listing l = { 0 };

	if (listing_at(path, mode, at, &l))
		return 1;
	qsort(l.e, l.n, sizeof(*l.e), by_name);
	for (size_t i = 0; i < l.n; i++)
		if (l.e[i].used)
			printf("%c %llu %s\n", l.e[i].type < 15 ? types[l.e[i].type] : '?', l.e[i].ino, l.e[i].name);
	free(l.e);
	return 0;
}

static int load_snapshots(const char *path, struct tlfs_snapshot_info **out, size_t *n)
{
	struct tlfs_snapshot_arg arg = { .op = TLFS_SNAPSHOT_LIST, .id = 1, .count = BATCH };
	int fd = open_file(path), rc = 0;
	size_t cap = 0;

	*out = NULL;
	*n = 0;
	while (fd >= 0 && !rc) {
		if (*n + BATCH > cap) {
			cap = cap ? cap * 2 : BATCH;
			*out = realloc(*out, cap * sizeof(**out));
			if (!*out)
				exit(1);
		}
		arg.list = (uintptr_t)(*out + *n);
		if (ioctl(fd, TLFS_IOC_SNAPSHOT, &arg)) {
			fprintf(stderr, "tlfs: %s: %s\n", path, strerror(errno));
			rc = 1;
		} else {
			*n += arg.filled;
			if (arg.filled < BATCH)
				break;
			arg.id = (*out)[*n - 1].id + 1;
		}
	}
	if (fd >= 0)
		close(fd);
	return fd < 0 || rc;
}

static int find_snapshot(const char *path, const char *name, struct tlfs_snapshot_info *found)
{
	struct tlfs_snapshot_info *list;
	size_t n;
	int rc = load_snapshots(path, &list, &n);

	for (size_t i = 0; !rc && i < n; i++)
		if (list[i].name_len == strlen(name) && !memcmp(list[i].name, name, list[i].name_len)) {
			*found = list[i];
			free(list);
			return 0;
		}
	if (!rc)
		fprintf(stderr, "tlfs: no snapshot named %s\n", name);
	free(list);
	return 1;
}

static unsigned long long snapshot_ns(const struct tlfs_snapshot_info *s)
{
	return (unsigned long long)s->time_sec * 1000000000ULL + s->time_nsec;
}

static int cmd_snapshot_list(const char *path)
{
	struct tlfs_snapshot_info *list;
	size_t n;

	if (load_snapshots(path, &list, &n))
		return 1;
	for (size_t i = 0; i < n; i++) {
		char when[32];
		time_t sec = (time_t)list[i].time_sec;
		struct tm tm;

		strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", localtime_r(&sec, &tm));
		printf("snapshot %llu  %.*s  %s.%09u  scope %llu  uid %u\n", (unsigned long long)list[i].id,
		       (int)list[i].name_len, list[i].name, when, list[i].time_nsec, (unsigned long long)list[i].scope,
		       list[i].uid);
	}
	free(list);
	return 0;
}

static int cmd_snapshot(const char *op, const char *name, const char *path)
{
	struct tlfs_snapshot_arg arg = { .name = (uintptr_t)name, .name_len = (uint32_t)strlen(name) };
	int fd;

	if (!strcmp(op, "create"))
		arg.op = TLFS_SNAPSHOT_CREATE;
	else if (!strcmp(op, "delete"))
		arg.op = TLFS_SNAPSHOT_DELETE;
	else
		return usage();
	fd = open_file(path);
	if (fd < 0)
		return 1;
	if (ioctl(fd, TLFS_IOC_SNAPSHOT, &arg)) {
		fprintf(stderr, "tlfs: snapshot %s %s: %s\n", op, name, strerror(errno));
		close(fd);
		return 1;
	}
	if (arg.op == TLFS_SNAPSHOT_CREATE)
		printf("snapshot %llu\n", (unsigned long long)arg.id);
	close(fd);
	return 0;
}

static int cmd_ls_snapshot(const char *name, const char *path)
{
	struct tlfs_snapshot_info s;

	return find_snapshot(path, name, &s) ? 1 : cmd_ls(path, 'n', snapshot_ns(&s));
}

static int cmd_cat_snapshot(const char *name, const char *path)
{
	char *dcopy = strdup(path), *bcopy = strdup(path), *dir, *base, *buf = malloc(CHUNK);
	struct tlfs_read_at_arg arg = { .len = CHUNK, .buf = (uintptr_t)buf };
	struct tlfs_snapshot_info s;
	struct listing l = { 0 };
	struct entry *e = NULL;
	int fd = -1, rc = 1;

	if (!dcopy || !bcopy || !buf)
		goto out;
	dir = dirname(dcopy);
	base = basename(bcopy);
	if (find_snapshot(dir, name, &s) || listing_at(dir, 'n', snapshot_ns(&s), &l))
		goto out;
	e = find(&l, base, (unsigned int)strlen(base));
	if (!e) {
		fprintf(stderr, "tlfs: %s: not in snapshot %s\n", path, name);
		goto out;
	}
	arg.ino = e->ino;
	arg.snapshot = s.id;
	fd = open_file(dir);
	for (rc = fd < 0; !rc;) {
		long got = ioctl(fd, TLFS_IOC_READ_AT, &arg);

		if (got < 0) {
			fprintf(stderr, "tlfs: %s: snapshot %s: %s\n", path, name, strerror(errno));
			rc = 1;
		} else if (got == 0 || fwrite(buf, 1, (size_t)got, stdout) != (size_t)got) {
			break;
		} else {
			arg.offset += (unsigned long long)got;
		}
	}
out:
	if (fd >= 0)
		close(fd);
	free(l.e);
	free(dcopy);
	free(bcopy);
	free(buf);
	return rc;
}

static int cmd_cat_removed(const char *path, const char *change)
{
	struct tlfs_read_removed_arg arg = { .change = number_arg(change), .len = CHUNK };
	char *buf = malloc(CHUNK);
	int fd = open_file(path), rc = 0;

	if (fd < 0 || !buf) {
		free(buf);
		return 1;
	}
	arg.buf = (uintptr_t)buf;
	for (;;) {
		long got = ioctl(fd, TLFS_IOC_READ_REMOVED, &arg);

		if (got < 0) {
			fprintf(stderr, "tlfs: %s: change %s: %s\n", path, change, strerror(errno));
			rc = 1;
			break;
		}
		if (got == 0 || fwrite(buf, 1, (size_t)got, stdout) != (size_t)got)
			break;
		arg.offset += (unsigned long long)got;
	}
	free(buf);
	close(fd);
	return rc;
}

static int cmd_log(const char *path)
{
	struct tlfs_version_info buf[BATCH];
	struct tlfs_versions_arg arg = { .start = 1, .buf = (uintptr_t)buf, .count = BATCH };
	int fd = open_file(path);
	struct stat st;

	if (fd < 0)
		return 1;
	if (!fstat(fd, &st) && S_ISDIR(st.st_mode)) {
		int rc = cmd_dir_log(path, fd);

		close(fd);
		return rc;
	}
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
		arg.version = number_arg(want);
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

static int history_call(const char *path, struct tlfs_history_arg *arg)
{
	int fd = open_file(path), rc = 0;

	if (fd < 0)
		return 1;
	if (ioctl(fd, TLFS_IOC_HISTORY, arg)) {
		fprintf(stderr, "tlfs: %s: %s\n", path, strerror(errno));
		rc = 1;
	}
	close(fd);
	return rc;
}

static void print_history(const struct tlfs_history_arg *h)
{
	unsigned long long kib = TLFS_BLOCK_SIZE / 1024;

	printf("total %llu KiB  free %llu KiB\n", (unsigned long long)h->total_blocks * kib,
	       (unsigned long long)h->free_blocks * kib);
	printf("history %llu KiB  lines %llu KiB  limit %llu KiB (%llu%%)\n",
	       (unsigned long long)h->history_blocks * kib, (unsigned long long)h->line_bytes / 1024,
	       (unsigned long long)h->limit_blocks * kib, (unsigned long long)h->percent);
	printf("keep-versions %llu  snapshots %llu  line-max %llu KiB\n", (unsigned long long)h->keep_versions,
	       (unsigned long long)h->snapshots, (unsigned long long)h->lines_max / 1024);
}

static int cmd_df(const char *path)
{
	struct tlfs_history_arg h = { .op = TLFS_HISTORY_GET };

	if (history_call(path, &h))
		return 1;
	print_history(&h);
	return 0;
}

static int cmd_gc(int argc, char **argv)
{
	struct tlfs_history_arg h = { .op = TLFS_HISTORY_GET };
	const char *percent = NULL, *keep = NULL, *path;
	unsigned long long lines = 0;
	bool all = false;
	int i = 0;

	for (; i < argc - 1; i++) {
		if (!strcmp(argv[i], "-a"))
			all = true;
		else if (!strcmp(argv[i], "-p") && i + 2 < argc)
			percent = argv[++i];
		else if (!strcmp(argv[i], "-k") && i + 2 < argc)
			keep = argv[++i];
		else if (!strcmp(argv[i], "-l") && i + 2 < argc && !parse_size(argv[i + 1], &lines))
			i++;
		else
			return usage();
	}
	if (i != argc - 1)
		return usage();
	path = argv[i];
	if (percent || keep || lines) {
		if (history_call(path, &h))
			return 1;
		h.op = TLFS_HISTORY_SET;
		if (percent)
			h.percent = number_arg(percent);
		if (keep)
			h.keep_versions = number_arg(keep);
		if (lines)
			h.lines_max = lines;
		if (history_call(path, &h))
			return 1;
	} else {
		h = (struct tlfs_history_arg){ .op = TLFS_HISTORY_GC, .flags = all ? TLFS_HISTORY_GC_ALL : 0 };
		if (history_call(path, &h))
			return 1;
		printf("freed %llu KiB\n", (unsigned long long)h.freed_blocks * (TLFS_BLOCK_SIZE / 1024));
	}
	print_history(&h);
	return 0;
}

static int cmd_branch_list(const char *path)
{
	struct tlfs_branch_info buf[BATCH];
	struct tlfs_branch_arg arg = { .op = TLFS_BRANCH_LIST, .list = (uintptr_t)buf, .count = BATCH };
	int fd = open_file(path);

	if (fd < 0)
		return 1;
	for (;;) {
		if (ioctl(fd, TLFS_IOC_BRANCH, &arg)) {
			fprintf(stderr, "tlfs: %s: %s\n", path, strerror(errno));
			close(fd);
			return 1;
		}
		for (unsigned int i = 0; i < arg.filled; i++) {
			char when[32];
			time_t sec = (time_t)buf[i].ctime_sec;
			struct tm tm;

			strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", localtime_r(&sec, &tm));
			printf("branch %llu  %.*s  parent %llu  %s%s\n", (unsigned long long)buf[i].id, (int)buf[i].name_len,
			       buf[i].name, (unsigned long long)buf[i].parent, when,
			       buf[i].flags & TLFS_BRANCH_INFO_READONLY ? "  readonly" : "");
		}
		if (arg.filled < BATCH)
			break;
		arg.id = buf[arg.filled - 1].id + 1;
	}
	close(fd);
	return 0;
}

static int branch_op(int fd, struct tlfs_branch_arg *arg, const char *what, const char *name)
{
	if (!ioctl(fd, TLFS_IOC_BRANCH, arg))
		return 0;
	fprintf(stderr, "tlfs: branch %s %s: %s\n", what, name, strerror(errno));
	return 1;
}

static int cmd_branch(int argc, char **argv)
{
	struct tlfs_branch_arg arg = { 0 };
	bool frozen = false, created;
	int fd, rc, i = 1;

	if (argc == 2 && !strcmp(argv[0], "list"))
		return cmd_branch_list(argv[1]);
	if (!strcmp(argv[0], "create"))
		arg.op = TLFS_BRANCH_CREATE;
	else if (!strcmp(argv[0], "delete"))
		arg.op = TLFS_BRANCH_DELETE;
	else if (!strcmp(argv[0], "freeze"))
		arg.op = TLFS_BRANCH_FREEZE;
	else
		return usage();
	for (; arg.op == TLFS_BRANCH_CREATE && i < argc - 2 && argv[i][0] == '-'; i++) {
		if (!strcmp(argv[i], "-r"))
			frozen = true;
		else if (!strcmp(argv[i], "-p") && i + 1 < argc - 2)
			arg.parent = number_arg(argv[++i]);
		else
			return usage();
	}
	if (argc != i + 2)
		return usage();
	arg.name = (uintptr_t)argv[i];
	arg.name_len = (uint32_t)strlen(argv[i]);
	fd = open_file(argv[i + 1]);
	if (fd < 0)
		return 1;
	created = arg.op == TLFS_BRANCH_CREATE;
	rc = branch_op(fd, &arg, argv[0], argv[i]);
	if (!rc && frozen) {
		arg.op = TLFS_BRANCH_FREEZE;
		rc = branch_op(fd, &arg, "freeze", argv[i]);
	}
	if (!rc && created)
		printf("branch %llu\n", (unsigned long long)arg.id);
	close(fd);
	return rc;
}

static const char *const ace_kinds[] = { "", "user", "group", "owner", "owner-group", "everyone" };
static const char ace_rights[] = "rwxlda";

static int parse_ace(const char *spec, struct tlfs_ace_info *e)
{
	char kind[16], rights[16] = "";
	unsigned int id = 0, k;
	const char *p = strchr(spec, ':'), *q = p ? strchr(p + 1, ':') : NULL;

	if (!p || !q || (size_t)(p - spec) >= sizeof(kind) || strlen(q + 1) >= sizeof(rights))
		return -1;
	memcpy(kind, spec, p - spec);
	kind[p - spec] = 0;
	if (q > p + 1) {
		char digits[24];
		unsigned long long n;

		if ((size_t)(q - p - 1) >= sizeof(digits))
			return -1;
		memcpy(digits, p + 1, q - p - 1);
		digits[q - p - 1] = 0;
		if (parse_number(digits, &n) || n > UINT32_MAX)
			return -1;
		id = (unsigned int)n;
	}
	strcpy(rights, q + 1);
	memset(e, 0, sizeof(*e));
	for (k = 1; k <= TLFS_ACE_EVERYONE && strcmp(kind, ace_kinds[k]); k++)
		;
	if (k > TLFS_ACE_EVERYONE)
		return -1;
	e->kind = (uint8_t)k;
	e->id = id;
	for (char *c = rights; *c; c++) {
		const char *at = strchr(ace_rights, *c);

		if (*c == '+' && c[1] == 'i' && !c[2]) {
			e->flags |= TLFS_ACE_INHERIT;
			break;
		}
		if (!at)
			return -1;
		e->rights |= (uint16_t)(1u << (at - ace_rights));
	}
	return 0;
}

static int acl_call(const char *path, struct tlfs_acl_arg *arg)
{
	int fd = open_file(path), rc = 0;

	if (fd < 0)
		return 1;
	if (ioctl(fd, TLFS_IOC_ACL, arg)) {
		fprintf(stderr, "tlfs: acl %s: %s\n", path, strerror(errno));
		rc = 1;
	}
	close(fd);
	return rc;
}

static int cmd_acl_get(const char *path)
{
	struct tlfs_ace_info e[TLFS_ACL_MAX];
	struct tlfs_acl_arg arg = { .op = TLFS_ACL_GET, .count = TLFS_ACL_MAX, .entries = (uintptr_t)e };

	if (acl_call(path, &arg))
		return 1;
	if (!arg.present) {
		printf("no access control list\n");
		return 0;
	}
	printf("level %u\n", arg.level);
	for (unsigned int i = 0; i < arg.count; i++) {
		char rights[8], *c = rights;

		for (unsigned int b = 0; b < sizeof(ace_rights) - 1; b++)
			if (e[i].rights & (1u << b))
				*c++ = ace_rights[b];
		*c = 0;
		if (e[i].kind == TLFS_ACE_USER || e[i].kind == TLFS_ACE_GROUP)
			printf("%s:%u:%s%s\n", ace_kinds[e[i].kind], e[i].id, rights,
			       e[i].flags & TLFS_ACE_INHERIT ? "+i" : "");
		else
			printf("%s::%s%s\n", ace_kinds[e[i].kind], rights, e[i].flags & TLFS_ACE_INHERIT ? "+i" : "");
	}
	return 0;
}

static int cmd_acl(int argc, char **argv)
{
	struct tlfs_ace_info e[TLFS_ACL_MAX];
	struct tlfs_acl_arg arg = { .op = TLFS_ACL_SET, .entries = (uintptr_t)e };
	int i = 1;

	if (argc == 2 && !strcmp(argv[0], "get"))
		return cmd_acl_get(argv[1]);
	if (argc == 2 && !strcmp(argv[0], "drop"))
		return acl_call(argv[1], &(struct tlfs_acl_arg){ .op = TLFS_ACL_DROP });
	if (strcmp(argv[0], "set") || argc < 3)
		return usage();
	if (argc >= 5 && !strcmp(argv[1], "-l")) {
		arg.level = (uint32_t)number_arg(argv[2]);
		i = 3;
	}
	if (argc - i - 1 > TLFS_ACL_MAX)
		return usage();
	for (; i < argc - 1; i++) {
		if (parse_ace(argv[i], &e[arg.count])) {
			fprintf(stderr, "tlfs: bad entry %s\n", argv[i]);
			return 2;
		}
		arg.count++;
	}
	return acl_call(argv[argc - 1], &arg);
}

static int worktree_add(const char *branch, uint64_t from, const char *src, const char *path)
{
	struct tlfs_worktree_arg arg = { .op = TLFS_WORKTREE_ADD, .branch = from };
	char *full;
	int sfd, fd, made = 0, rc = 1;

	if (mkdir(path, 0755) == 0)
		made = 1;
	else if (errno != EEXIST)
		return fprintf(stderr, "tlfs: %s: %s\n", path, strerror(errno)), 1;
	sfd = open(src, O_RDONLY | O_DIRECTORY);
	fd = open(path, O_RDONLY | O_DIRECTORY);
	full = realpath(path, NULL);
	if (sfd < 0 || fd < 0 || !full) {
		fprintf(stderr, "tlfs: worktree add: %s\n", strerror(errno));
		goto out;
	}
	arg.src_fd = sfd;
	arg.path = (uintptr_t)full;
	arg.path_len = (uint32_t)strlen(full);
	if (branch) {
		arg.name = (uintptr_t)branch;
		arg.name_len = (uint32_t)strlen(branch);
	}
	if (ioctl(fd, TLFS_IOC_WORKTREE, &arg)) {
		fprintf(stderr, "tlfs: worktree add %s %s: %s\n", src, path, strerror(errno));
		goto out;
	}
	if (arg.flags & TLFS_WORKTREE_GIT)
		fprintf(stderr, "tlfs: warning: %s contains .git; a system worktree treats it as ordinary files, "
				"use git worktree for git repositories\n", src);
	printf("worktree %s  branch %llu\n", full, (unsigned long long)arg.branch);
	rc = 0;
out:
	if (sfd >= 0)
		close(sfd);
	if (fd >= 0)
		close(fd);
	if (rc && made)
		rmdir(path);
	free(full);
	return rc;
}

static int worktree_remove(bool branch, const char *path)
{
	char *dcopy = strdup(path), *bcopy = strdup(path), *base;
	struct tlfs_worktree_arg arg = { .op = TLFS_WORKTREE_REMOVE, .flags = branch ? TLFS_WORKTREE_DELETE_BRANCH : 0 };
	int fd = -1, rc = 1;

	if (!dcopy || !bcopy)
		goto out;
	base = basename(bcopy);
	fd = open_file(dirname(dcopy));
	if (fd < 0)
		goto out;
	arg.name = (uintptr_t)base;
	arg.name_len = (uint32_t)strlen(base);
	if (ioctl(fd, TLFS_IOC_WORKTREE, &arg))
		fprintf(stderr, "tlfs: worktree remove %s: %s\n", path, strerror(errno));
	else
		rc = 0;
out:
	if (fd >= 0)
		close(fd);
	free(dcopy);
	free(bcopy);
	return rc;
}

static int worktree_list(const char *path)
{
	static struct tlfs_worktree_info buf[BATCH];
	struct tlfs_worktree_arg arg = { .op = TLFS_WORKTREE_LIST, .list = (uintptr_t)buf, .count = BATCH };
	int fd = open_file(path);

	if (fd < 0)
		return 1;
	if (ioctl(fd, TLFS_IOC_WORKTREE, &arg)) {
		fprintf(stderr, "tlfs: %s: %s\n", path, strerror(errno));
		close(fd);
		return 1;
	}
	for (unsigned int i = 0; i < arg.filled; i++)
		printf("worktree %.*s  branch %llu  root %llu\n", (int)buf[i].path_len, buf[i].path,
		       (unsigned long long)buf[i].branch, (unsigned long long)buf[i].root);
	close(fd);
	return 0;
}

static int worktree_merge(bool check, const char *from, const char *into)
{
	static const char *const kinds[] = { "?", "name", "delete", "content", "lines" };
	static struct tlfs_merge_conflict list[256];
	struct tlfs_merge_arg arg = { .flags = check ? TLFS_MERGE_CHECK : 0, .conflicts = (uintptr_t)list,
				      .max_conflicts = 256 };
	int sfd = open(from, O_RDONLY | O_DIRECTORY), fd = open(into, O_RDONLY | O_DIRECTORY), rc = 1;

	if (sfd < 0 || fd < 0) {
		fprintf(stderr, "tlfs: worktree merge: %s\n", strerror(errno));
		goto out;
	}
	arg.src_fd = sfd;
	if (ioctl(fd, TLFS_IOC_MERGE, &arg)) {
		fprintf(stderr, "tlfs: worktree merge %s %s: %s\n", from, into, strerror(errno));
		goto out;
	}
	printf("%s: created %u added %u removed %u updated %u merged %u conflicts %u\n",
	       check ? "would merge" : "merged", arg.created, arg.added, arg.removed, arg.updated, arg.merged,
	       arg.nconflicts);
	for (uint32_t i = 0; i < arg.nconflicts && i < 256; i++)
		printf("conflict ino %llu %s\n", (unsigned long long)list[i].ino,
		       list[i].kind < 5 ? kinds[list[i].kind] : "?");
	rc = 0;
out:
	if (sfd >= 0)
		close(sfd);
	if (fd >= 0)
		close(fd);
	return rc;
}

static int worktree_add_args(int argc, char **argv)
{
	const char *name = NULL;
	uint64_t from = 0;
	int i;

	for (i = 0; i + 1 < argc - 2 && argv[i][0] == '-'; i += 2) {
		if (!strcmp(argv[i], "-b"))
			name = argv[i + 1];
		else if (!strcmp(argv[i], "-f"))
			from = number_arg(argv[i + 1]);
		else
			return usage();
	}
	return argc == i + 2 ? worktree_add(name, from, argv[i], argv[i + 1]) : usage();
}

static int cmd_worktree(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[0], "merge"))
		return worktree_merge(false, argv[1], argv[2]);
	if (argc == 4 && !strcmp(argv[0], "merge") && !strcmp(argv[1], "-n"))
		return worktree_merge(true, argv[2], argv[3]);
	if (argc == 2 && !strcmp(argv[0], "list"))
		return worktree_list(argv[1]);
	if (argc == 2 && !strcmp(argv[0], "remove"))
		return worktree_remove(false, argv[1]);
	if (argc == 3 && !strcmp(argv[0], "remove") && !strcmp(argv[1], "--delete-branch"))
		return worktree_remove(true, argv[2]);
	if (argc >= 3 && !strcmp(argv[0], "add"))
		return worktree_add_args(argc - 1, argv + 1);
	return usage();
}

static const char *const tiers[] = { "full", "no-history", "volatile" };
static const char *const reasons[] = { "unknown", "gate-dir", "gate-file", "gate-in-place" };

static const char *reason_name(unsigned int reason)
{
	return reasons[reason < sizeof(reasons) / sizeof(*reasons) ? reason : 0];
}

static int tier_of(const char *name)
{
	for (int i = 0; i < (int)(sizeof(tiers) / sizeof(*tiers)); i++)
		if (!strcmp(name, tiers[i]))
			return i;
	return -1;
}

static void show_source(const char *path, unsigned long long ino)
{
	char *p = realpath(path, NULL), *slash;
	struct stat st, top;
	int found = 0;

	if (p && !stat(p, &top))
		for (;;) {
			found = !stat(p, &st) && st.st_ino == ino && st.st_dev == top.st_dev;
			slash = strrchr(p, '/');
			if (found || !slash || slash == p)
				break;
			*slash = 0;
		}
	if (found)
		printf(" from %s", p);
	else
		printf(" from inode %llu", ino);
	free(p);
}

static void show_policy(const char *path, const struct tlfs_policy_arg *arg)
{
	bool automatic = arg->flags & TLFS_POLICY_AUTO_SET, here = arg->flags & TLFS_POLICY_SET_HERE;

	printf("%s", arg->tier < sizeof(tiers) / sizeof(*tiers) ? tiers[arg->tier] : "unknown");
	if (automatic)
		printf(" auto:%s", reason_name(TLFS_POLICY_FLAG_REASON(arg->flags)));
	if (here && !automatic)
		printf(" set-here");
	if (!here && arg->source)
		show_source(path, arg->source);
	if (arg->flags & TLFS_POLICY_FORCED)
		printf(" forced");
	if (arg->flags & TLFS_POLICY_IN_PLACE)
		printf(" in-place%s", arg->flags & TLFS_POLICY_IN_PLACE_INACTIVE ? ":inactive" : "");
	if (arg->flags & TLFS_POLICY_COMPRESS)
		printf(" compress");
	if (arg->flags & TLFS_POLICY_INACTIVE)
		printf(" inactive");
	printf("\n");
}

static int cmd_policy(const char *path, const char *tier, unsigned int flags)
{
	struct tlfs_policy_arg arg = { 0 };
	int fd = open_file(path), rc = 0;

	if (fd < 0)
		return 1;
	if (tier) {
		arg.tier = tier_of(tier) < 0 ? 0 : tier_of(tier);
		arg.flags = (tier_of(tier) < 0 ? TLFS_POLICY_INHERIT : 0) | flags;
		rc = ioctl(fd, TLFS_IOC_SET_POLICY, &arg);
	} else {
		rc = ioctl(fd, TLFS_IOC_GET_POLICY, &arg);
		if (!rc)
			show_policy(path, &arg);
	}
	if (rc)
		fprintf(stderr, "tlfs: %s: %s\n", path, strerror(errno));
	close(fd);
	return rc ? 1 : 0;
}

static int cmd_defrag(const char *path, bool verbose)
{
	int fd = open(path, O_RDWR), rc;

	if (fd < 0)
		fd = open_file(path);
	if (fd < 0)
		return 1;
	rc = ioctl(fd, TLFS_IOC_DEFRAG);
	if (rc)
		fprintf(stderr, "tlfs: %s: %s\n", path, strerror(errno));
	else if (verbose)
		printf("%s: defragmented\n", path);
	close(fd);
	return rc ? 1 : 0;
}

static int cmd_resize(const char *path, const char *size)
{
	struct tlfs_resize_arg arg = { 0 };
	unsigned long long blocks;
	int fd, rc;

	if (size && strcmp(size, "max")) {
		if (parse_number(size, &blocks) || !blocks)
			return usage();
		arg.blocks = blocks;
	}
	fd = open_file(path);
	if (fd < 0)
		return 1;
	rc = ioctl(fd, TLFS_IOC_RESIZE, &arg);
	if (rc)
		fprintf(stderr, "tlfs: resize %s: %s\n", path, strerror(errno));
	else
		printf("%s: %llu blocks\n", path, (unsigned long long)arg.blocks);
	close(fd);
	return rc ? 1 : 0;
}

static int policy_args(int argc, char **argv)
{
	unsigned int flags = 0;

	for (; argc > 1 && argv[0][0] == '-'; argc--, argv++) {
		if (!strcmp(argv[0], "-R"))
			flags |= TLFS_POLICY_RECURSIVE;
		else if (!strcmp(argv[0], "--in-place"))
			flags |= TLFS_POLICY_SET_IN_PLACE;
		else if (!strcmp(argv[0], "--compress"))
			flags |= TLFS_POLICY_SET_COMPRESS;
		else
			return usage();
	}
	if (argc == 1 && !flags)
		return cmd_policy(argv[0], NULL, 0);
	if (argc == 2 && (tier_of(argv[0]) >= 0 || (!strcmp(argv[0], "inherit") && !flags)))
		return cmd_policy(argv[1], argv[0], flags);
	return usage();
}

static int cmd_auto_list(const char *path)
{
	struct tlfs_auto_arg arg = { 0 };
	int fd = open_file(path), rc = 0;

	if (fd < 0)
		return 1;
	while (!(rc = ioctl(fd, TLFS_IOC_AUTO_NEXT, &arg)))
		printf("%llu %s %.*s\n", (unsigned long long)arg.ino, reason_name(arg.reason), (int)arg.len, arg.path);
	close(fd);
	if (errno == ENOENT)
		return 0;
	fprintf(stderr, "tlfs: %s: %s\n", path, strerror(errno));
	return 1;
}

static int run(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "log"))
		return cmd_log(argv[2]);
	if (argc == 3 && !strcmp(argv[1], "cat"))
		return cmd_cat(argv[2], NULL);
	if (argc == 5 && !strcmp(argv[1], "cat") && !strcmp(argv[2], "-v"))
		return cmd_cat(argv[4], argv[3]);
	if (argc >= 3 && !strcmp(argv[1], "diff")) {
		const char *from = argc >= 5 && !strcmp(argv[2], "-v") ? argv[3] : NULL;
		const char *to = argc == 7 && !strcmp(argv[4], "-v") ? argv[5] : NULL;

		if (argc == 3 || (argc == 5 && from) || (argc == 7 && from && to))
			return cmd_diff(argv[argc - 1], from, to);
	}
	if (argc >= 3 && !strcmp(argv[1], "edit")) {
		int rc = cmd_edit(argc - 2, argv + 2);

		if (rc != 2)
			return rc;
	}
	if (argc >= 3 && !strcmp(argv[1], "watch")) {
		long count = 0, seconds = 0, delay = 0;
		int i = 2;

		for (; i + 1 < argc && argv[i][0] == '-'; i += 2) {
			if (!strcmp(argv[i], "-n"))
				count = (long)number_arg(argv[i + 1]);
			else if (!strcmp(argv[i], "-t"))
				seconds = (long)number_arg(argv[i + 1]);
			else if (!strcmp(argv[i], "-d"))
				delay = (long)number_arg(argv[i + 1]);
		}
		if (i == argc - 1)
			return cmd_watch(argv[i], count, seconds, delay);
	}
	if (argc == 5 && !strcmp(argv[1], "revert") && !strcmp(argv[2], "-s")) {
		struct tlfs_snapshot_info s;
		char id[24];

		if (find_snapshot(argv[4], argv[3], &s))
			return 1;
		snprintf(id, sizeof(id), "%llu", (unsigned long long)s.id);
		return cmd_revert("-s", id, argv[4]);
	}
	if (argc == 5 && !strcmp(argv[1], "revert")) {
		int rc = cmd_revert(argv[2], argv[3], argv[4]);

		if (rc != 2)
			return rc;
	}
	if (argc == 3 && !strcmp(argv[1], "conflicts"))
		return cmd_conflicts(argv[2]);
	if (argc == 5 && !strcmp(argv[1], "resolve"))
		return cmd_resolve(argv[2], argv[3], argv[4]);
	if (argc == 4 && !strcmp(argv[1], "group"))
		return cmd_group(argv[2], argv[3]);
	if (argc == 3 && !strcmp(argv[1], "blame"))
		return cmd_blame(argv[2], NULL);
	if (argc == 5 && !strcmp(argv[1], "blame") && !strcmp(argv[2], "-v"))
		return cmd_blame(argv[4], argv[3]);
	if (argc == 3 && !strcmp(argv[1], "ls"))
		return cmd_ls(argv[2], 'c', ~0ULL);
	if (argc == 5 && !strcmp(argv[1], "ls") && (!strcmp(argv[2], "-c") || !strcmp(argv[2], "-t")))
		return cmd_ls(argv[4], argv[2][1], number_arg(argv[3]));
	if (argc == 5 && !strcmp(argv[1], "ls") && !strcmp(argv[2], "-s"))
		return cmd_ls_snapshot(argv[3], argv[4]);
	if (argc == 5 && !strcmp(argv[1], "cat") && !strcmp(argv[2], "-s"))
		return cmd_cat_snapshot(argv[3], argv[4]);
	if (argc >= 4 && !strcmp(argv[1], "worktree"))
		return cmd_worktree(argc - 2, argv + 2);
	if (argc >= 4 && !strcmp(argv[1], "acl"))
		return cmd_acl(argc - 2, argv + 2);
	if (argc >= 4 && !strcmp(argv[1], "branch"))
		return cmd_branch(argc - 2, argv + 2);
	if (argc == 3 && !strcmp(argv[1], "df"))
		return cmd_df(argv[2]);
	if (argc >= 3 && !strcmp(argv[1], "gc"))
		return cmd_gc(argc - 2, argv + 2);
	if (argc == 4 && !strcmp(argv[1], "snapshot") && !strcmp(argv[2], "list"))
		return cmd_snapshot_list(argv[3]);
	if (argc == 5 && !strcmp(argv[1], "snapshot"))
		return cmd_snapshot(argv[2], argv[3], argv[4]);
	if (argc == 5 && !strcmp(argv[1], "cat") && !strcmp(argv[2], "-r"))
		return cmd_cat_removed(argv[4], argv[3]);
	if (argc >= 2 && argc <= 4 && !strcmp(argv[1], "memory")) {
		int rc = cmd_memory(argc, argv);

		return rc < 0 ? usage() : rc;
	}
	if (argc == 4 && !strcmp(argv[1], "policy") && !strcmp(argv[2], "--auto"))
		return cmd_auto_list(argv[3]);
	if (argc == 3 && !strcmp(argv[1], "defrag"))
		return cmd_defrag(argv[2], false);
	if (argc == 4 && !strcmp(argv[1], "defrag") && !strcmp(argv[2], "-v"))
		return cmd_defrag(argv[3], true);
	if (argc >= 4 && !strcmp(argv[1], "send")) {
		int rc = cmd_send(argc - 2, argv + 2);

		return rc == 2 ? usage() : rc;
	}
	if (argc == 3 && !strcmp(argv[1], "receive"))
		return cmd_receive(argv[2]);
	if (argc == 3 && !strcmp(argv[1], "scrub"))
		return cmd_scrub(argv[2]);
	if ((argc == 3 || argc == 4) && !strcmp(argv[1], "resize"))
		return cmd_resize(argv[2], argc == 4 ? argv[3] : NULL);
	if (argc == 4 && !strcmp(argv[1], "changes"))
		return cmd_changes(argv[2], argv[3]);
	if (argc == 4 && !strcmp(argv[1], "owners"))
		return cmd_owners(argv[2], argv[3]);
	if (argc >= 3 && !strcmp(argv[1], "policy"))
		return policy_args(argc - 2, argv + 2);
	return usage();
}

int main(int argc, char **argv)
{
	int rc = run(argc, argv);

	if (fflush(stdout) || ferror(stdout)) {
		fprintf(stderr, "tlfs: standard output: %s\n", strerror(errno ?: EIO));
		return rc ?: 1;
	}
	return rc;
}
