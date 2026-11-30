// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <dirent.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/openat2.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <tlfs/ioctl.h>
#include <tlfs/stream.h>

#include "tlfs-send.h"

#define CMD_MAX (1u << 20)
#define LIST_BATCH 64

struct attrs {
	const uint8_t *v[TLFS_ATTR_MAX];
	uint32_t len[TLFS_ATTR_MAX];
};

static int fail(const char *what, const char *path)
{
	fprintf(stderr, "tlfs: %s %s: %s\n", what, path, strerror(errno));
	return 1;
}

static int branch_id(int fd, const char *name, __u64 *id, bool *frozen)
{
	struct tlfs_branch_info buf[LIST_BATCH];
	struct tlfs_branch_arg arg = { .op = TLFS_BRANCH_LIST, .list = (uintptr_t)buf, .count = LIST_BATCH };

	for (;;) {
		if (ioctl(fd, TLFS_IOC_BRANCH, &arg))
			return -errno;
		for (uint32_t i = 0; i < arg.filled; i++) {
			if (buf[i].name_len == strlen(name) && !memcmp(buf[i].name, name, buf[i].name_len)) {
				*id = buf[i].id;
				*frozen = buf[i].flags & TLFS_BRANCH_INFO_READONLY;
				return 0;
			}
		}
		if (arg.filled < LIST_BATCH)
			return -ENOENT;
		arg.id = buf[arg.filled - 1].id + 1;
	}
}

static int frozen_id(int fd, const char *name, __u64 *id)
{
	bool frozen;
	int err = branch_id(fd, name, id, &frozen);

	if (!err && !frozen)
		err = -EINVAL;
	if (err)
		fprintf(stderr, "tlfs: branch %s: %s\n", name, err == -EINVAL ? "not read-only" : strerror(-err));
	return err;
}

int cmd_send(int argc, char **argv)
{
	struct tlfs_send_arg arg = { .out_fd = STDOUT_FILENO };
	const char *parent = NULL;
	int fd, rc = 1;

	if (argc == 4 && !strcmp(argv[0], "-p")) {
		parent = argv[1];
		argc -= 2;
		argv += 2;
	}
	if (argc != 2)
		return 2;
	if (isatty(STDOUT_FILENO)) {
		fprintf(stderr, "tlfs: send: refusing to write the stream to a terminal\n");
		return 1;
	}
	fd = open(argv[1], O_RDONLY | O_DIRECTORY);
	if (fd < 0)
		return fail("send", argv[1]);
	if (!frozen_id(fd, argv[0], &arg.snap) && (!parent || !frozen_id(fd, parent, &arg.parent)))
		rc = ioctl(fd, TLFS_IOC_SEND, &arg) ? fail("send", argv[1]) : 0;
	close(fd);
	return rc;
}

static bool read_all(void *buf, size_t len)
{
	size_t done = 0;

	while (done < len) {
		ssize_t n = read(STDIN_FILENO, (char *)buf + done, len - done);

		if (n <= 0)
			return false;
		done += n;
	}
	return true;
}

static bool parse(const uint8_t *p, uint32_t len, struct attrs *a)
{
	memset(a, 0, sizeof(*a));
	while (len) {
		const struct tlfs_stream_attr *h = (const void *)p;
		uint32_t n;
		uint16_t type;

		if (len < sizeof(*h))
			return false;
		n = le32toh(h->len);
		type = le16toh(h->type);
		if (n > len - sizeof(*h) || !type || type >= TLFS_ATTR_MAX)
			return false;
		a->v[type] = p + sizeof(*h);
		a->len[type] = n;
		p += sizeof(*h) + n;
		len -= sizeof(*h) + n;
	}
	return true;
}

static bool string(const struct attrs *a, int type, char *out)
{
	if (!a->v[type] || !a->len[type] || a->len[type] >= PATH_MAX || memchr(a->v[type], 0, a->len[type]))
		return false;
	memcpy(out, a->v[type], a->len[type]);
	out[a->len[type]] = 0;
	return true;
}

static bool number(const struct attrs *a, int type, uint64_t *out)
{
	uint32_t x4;
	uint64_t x8;

	if (a->len[type] == 4)
		*out = le32toh((memcpy(&x4, a->v[type], 4), x4));
	else if (a->len[type] == 8)
		*out = le64toh((memcpy(&x8, a->v[type], 8), x8));
	else
		return false;
	return true;
}

static bool safe(const char *path)
{
	const char *c = path;

	if (!strcmp(path, "."))
		return true;
	if (*path == '/')
		return false;
	while (*c) {
		const char *end = strchrnul(c, '/');
		size_t n = end - c;

		if (!n || (n == 1 && c[0] == '.') || (n == 2 && c[0] == '.' && c[1] == '.'))
			return false;
		c = *end ? end + 1 : end;
	}
	return c[-1] != '/';
}

static int parent_of(int root, const char *path, const char **leaf)
{
	struct open_how how = { .flags = O_PATH | O_DIRECTORY,
				.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS };
	char dir[PATH_MAX];
	const char *slash = strrchr(path, '/');

	if (!strcmp(path, ".")) {
		*leaf = "";
		return dup(root);
	}
	*leaf = slash ? slash + 1 : path;
	if (!slash)
		return dup(root);
	memcpy(dir, path, slash - path);
	dir[slash - path] = 0;
	return syscall(SYS_openat2, root, dir, &how, sizeof(how));
}

static int open_leaf(int dfd, const char *leaf, int flags)
{
	return *leaf ? openat(dfd, leaf, flags | O_NOFOLLOW | O_CLOEXEC) : openat(dfd, ".", flags | O_CLOEXEC);
}

static int remove_tree(int dfd, const char *leaf)
{
	int fd = openat(dfd, leaf, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	struct dirent *de;
	DIR *d;
	int rc = 0;

	if (fd < 0)
		return errno == ENOTDIR || errno == ELOOP ? unlinkat(dfd, leaf, 0) : -1;
	d = fdopendir(fd);
	if (!d) {
		close(fd);
		return -1;
	}
	while (!rc && (de = readdir(d)))
		if (strcmp(de->d_name, ".") && strcmp(de->d_name, ".."))
			rc = remove_tree(dirfd(d), de->d_name);
	closedir(d);
	return rc ?: unlinkat(dfd, leaf, AT_REMOVEDIR);
}

static int set_times(int dfd, const char *leaf, const struct attrs *a)
{
	struct timespec ts[2];
	const struct tlfs_stream_time *t[2] = { (const void *)a->v[TLFS_ATTR_ATIME],
						(const void *)a->v[TLFS_ATTR_MTIME] };

	for (int i = 0; i < 2; i++) {
		if (a->len[TLFS_ATTR_ATIME + i] != sizeof(*t[i]))
			return errno = EINVAL, -1;
		ts[i] = (struct timespec){ .tv_sec = (time_t)le64toh(t[i]->sec), .tv_nsec = le32toh(t[i]->nsec) };
	}
	return utimensat(dfd, *leaf ? leaf : ".", ts, AT_SYMLINK_NOFOLLOW);
}

static int on_file(int dfd, const char *leaf, uint16_t cmd, const struct attrs *a)
{
	char name[PATH_MAX];
	uint64_t off = 0, size = 0;
	struct stat st;
	int fd, rc = -1;

	if (cmd == TLFS_CMD_SETXATTR || cmd == TLFS_CMD_RMXATTR) {
		if (!string(a, TLFS_ATTR_XNAME, name) || fstatat(dfd, *leaf ? leaf : ".", &st, AT_SYMLINK_NOFOLLOW))
			return errno = errno ?: EINVAL, -1;
		if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode))
			return 0;
	}
	fd = open_leaf(dfd, leaf, cmd == TLFS_CMD_SETXATTR || cmd == TLFS_CMD_RMXATTR ? O_RDONLY : O_WRONLY);
	if (fd < 0)
		return -1;
	if (cmd == TLFS_CMD_WRITE && number(a, TLFS_ATTR_OFFSET, &off) && a->v[TLFS_ATTR_DATA])
		rc = pwrite(fd, a->v[TLFS_ATTR_DATA], a->len[TLFS_ATTR_DATA], off) == a->len[TLFS_ATTR_DATA] ? 0 : -1;
	else if (cmd == TLFS_CMD_PUNCH && number(a, TLFS_ATTR_OFFSET, &off) && number(a, TLFS_ATTR_SIZE, &size))
		rc = fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, off, size);
	else if (cmd == TLFS_CMD_TRUNCATE && number(a, TLFS_ATTR_SIZE, &size))
		rc = ftruncate(fd, size);
	else if (cmd == TLFS_CMD_SETXATTR)
		rc = fsetxattr(fd, name, a->v[TLFS_ATTR_DATA], a->len[TLFS_ATTR_DATA], 0);
	else if (cmd == TLFS_CMD_RMXATTR)
		rc = fremovexattr(fd, name);
	else
		errno = EINVAL;
	close(fd);
	return rc;
}

static int apply(int root, uint16_t cmd, const struct attrs *a)
{
	char path[PATH_MAX], path2[PATH_MAX];
	const char *leaf, *leaf2;
	uint64_t mode = 0, rdev = 0, uid = 0, gid = 0;
	int dfd, dfd2 = -1, rc;

	if (!string(a, TLFS_ATTR_PATH, path) || !safe(path))
		return errno = EINVAL, -1;
	if ((cmd == TLFS_CMD_RENAME || cmd == TLFS_CMD_LINK) && (!string(a, TLFS_ATTR_PATH2, path2) || !safe(path2)))
		return errno = EINVAL, -1;
	if (cmd == TLFS_CMD_SYMLINK && !string(a, TLFS_ATTR_PATH2, path2))
		return errno = EINVAL, -1;
	dfd = parent_of(root, path, &leaf);
	if (dfd < 0)
		return -1;
	if (cmd == TLFS_CMD_RENAME || cmd == TLFS_CMD_LINK) {
		dfd2 = parent_of(root, path2, &leaf2);
		if (dfd2 < 0) {
			close(dfd);
			return -1;
		}
	}
	number(a, TLFS_ATTR_MODE, &mode);
	switch (cmd) {
	case TLFS_CMD_MKFILE:
		rc = openat(dfd, leaf, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, (mode_t)mode);
		rc = rc < 0 ? rc : close(rc);
		break;
	case TLFS_CMD_MKDIR:
		rc = mkdirat(dfd, leaf, (mode_t)mode);
		break;
	case TLFS_CMD_MKNOD:
		rc = number(a, TLFS_ATTR_RDEV, &rdev) ? mknodat(dfd, leaf, (mode_t)mode, (dev_t)rdev) : -1;
		break;
	case TLFS_CMD_SYMLINK:
		rc = symlinkat(path2, dfd, leaf);
		break;
	case TLFS_CMD_RENAME:
		rc = renameat(dfd, leaf, dfd2, leaf2);
		break;
	case TLFS_CMD_LINK:
		rc = linkat(dfd2, leaf2, dfd, leaf, 0);
		break;
	case TLFS_CMD_UNLINK:
		rc = unlinkat(dfd, leaf, 0);
		break;
	case TLFS_CMD_RMTREE:
		rc = remove_tree(dfd, leaf);
		break;
	case TLFS_CMD_CHOWN:
		rc = number(a, TLFS_ATTR_UID, &uid) && number(a, TLFS_ATTR_GID, &gid) ?
			     fchownat(dfd, *leaf ? leaf : ".", (uid_t)uid, (gid_t)gid, AT_SYMLINK_NOFOLLOW) : -1;
		break;
	case TLFS_CMD_CHMOD:
		rc = fchmodat(dfd, *leaf ? leaf : ".", (mode_t)mode, AT_SYMLINK_NOFOLLOW);
		break;
	case TLFS_CMD_UTIMES:
		rc = set_times(dfd, leaf, a);
		break;
	default:
		rc = on_file(dfd, leaf, cmd, a);
	}
	close(dfd);
	if (dfd2 >= 0)
		close(dfd2);
	return rc;
}

static int receive_into(int root)
{
	struct tlfs_stream_cmd h;
	struct attrs a;
	uint8_t *buf = malloc(CMD_MAX);
	int rc = 1;

	while (buf && rc) {
		uint16_t cmd;
		uint32_t len;

		if (!read_all(&h, sizeof(h))) {
			fprintf(stderr, "tlfs: receive: stream ended early\n");
			break;
		}
		cmd = le16toh(h.cmd);
		len = le32toh(h.len);
		if (cmd == TLFS_CMD_END) {
			rc = 0;
		} else if (!cmd || cmd >= TLFS_CMD_MAX || len > CMD_MAX || !read_all(buf, len) || !parse(buf, len, &a)) {
			fprintf(stderr, "tlfs: receive: malformed stream\n");
			break;
		} else if (apply(root, cmd, &a)) {
			fprintf(stderr, "tlfs: receive: command %u on %.*s: %s\n", cmd, (int)a.len[TLFS_ATTR_PATH],
				(const char *)a.v[TLFS_ATTR_PATH], strerror(errno));
			break;
		}
	}
	free(buf);
	return rc;
}

static int add_entry(const char *src, const char *entry, const char *name, __u64 from)
{
	struct tlfs_worktree_arg arg = { .op = TLFS_WORKTREE_ADD, .name = (uintptr_t)name, .name_len = strlen(name),
					 .branch = from, .path = (uintptr_t)entry, .path_len = strlen(entry) };
	int sfd = open(src, O_RDONLY | O_DIRECTORY), fd = open(entry, O_RDONLY | O_DIRECTORY), rc = -1;

	if (sfd >= 0 && fd >= 0) {
		arg.src_fd = sfd;
		rc = ioctl(fd, TLFS_IOC_WORKTREE, &arg);
	}
	if (sfd >= 0)
		close(sfd);
	if (fd >= 0)
		close(fd);
	return rc;
}

static int drop_entry(const char *parent, const char *leaf, uint32_t flags)
{
	struct tlfs_worktree_arg arg = { .op = TLFS_WORKTREE_REMOVE, .flags = flags, .name = (uintptr_t)leaf,
					 .name_len = strlen(leaf) };
	int fd = open(parent, O_RDONLY | O_DIRECTORY), rc;

	if (fd < 0)
		return -1;
	rc = ioctl(fd, TLFS_IOC_WORKTREE, &arg);
	close(fd);
	return rc;
}

static int freeze(const char *dir, const char *name)
{
	struct tlfs_branch_arg arg = { .op = TLFS_BRANCH_FREEZE, .name = (uintptr_t)name, .name_len = strlen(name) };
	int fd = open(dir, O_RDONLY | O_DIRECTORY), rc;

	if (fd < 0)
		return -1;
	rc = ioctl(fd, TLFS_IOC_BRANCH, &arg);
	close(fd);
	return rc;
}

static int receive_branch(const char *full, const char *name, __u64 from)
{
	char entry[PATH_MAX], *slash = strrchr(full, '/');
	int root, rc;

	if (snprintf(entry, sizeof(entry), "%.*s/.tlfs-recv-%s", (int)(slash - full), full, name) >= PATH_MAX)
		return errno = ENAMETOOLONG, fail("receive into", full);
	if (mkdir(entry, 0700))
		return fail("receive: making", entry);
	if (add_entry(full, entry, name, from)) {
		rc = fail("receive: opening a worktree on", full);
		rmdir(entry);
		return rc;
	}
	root = open(entry, O_RDONLY | O_DIRECTORY);
	rc = root < 0 ? fail("receive", entry) : receive_into(root);
	if (root >= 0) {
		syncfs(root);
		close(root);
	}
	slash = strrchr(entry, '/');
	*slash = 0;
	if (drop_entry(entry, slash + 1, rc ? TLFS_WORKTREE_DELETE_BRANCH : 0) && !rc)
		rc = fail("receive: removing the worktree in", entry);
	if (!rc && freeze(full, name))
		rc = fail("receive: freezing branch", name);
	return rc;
}

int cmd_receive(const char *dir)
{
	struct tlfs_stream_head h;
	char name[256] = "", parent[256] = "", *full = realpath(dir, NULL);
	__u64 from = 0;
	int fd, rc;

	if (!full)
		return fail("receive", dir);
	if (!read_all(&h, sizeof(h)) || memcmp(h.magic, TLFS_STREAM_MAGIC, sizeof(h.magic)) ||
	    le32toh(h.version) != TLFS_STREAM_VERSION || !h.name_len || !read_all(name, h.name_len) ||
	    !read_all(parent, h.parent_len) || (!h.parent_len != !(le32toh(h.flags) & TLFS_STREAM_INCREMENTAL)) ||
	    strchr(name, '/')) {
		fprintf(stderr, "tlfs: receive: not a tlfs send stream\n");
		free(full);
		return 1;
	}
	fd = open(full, O_RDONLY | O_DIRECTORY);
	rc = fd < 0 ? fail("receive", dir) : h.parent_len && frozen_id(fd, parent, &from) ? 1 : 0;
	if (fd >= 0)
		close(fd);
	if (!rc)
		rc = receive_branch(full, name, from);
	free(full);
	return rc;
}
