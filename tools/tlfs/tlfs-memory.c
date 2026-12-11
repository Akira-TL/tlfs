// SPDX-License-Identifier: GPL-2.0
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#include "size.h"
#include "tlfs-memory.h"

#define MARK "# tlfs memory\n"
#define LINE_ROOM 4096

static const char *fstab(void)
{
	const char *path = getenv("TLFS_FSTAB");

	return path && *path ? path : "/etc/fstab";
}

static int fail(const char *path, const char *what)
{
	fprintf(stderr, "tlfs: %s: %s%s%s\n", path, what, errno ? ": " : "", errno ? strerror(errno) : "");
	return 1;
}

static int escape(const char *in, char *out, size_t room)
{
	size_t o = 0;

	for (; *in && o + 5 < room; in++) {
		if (*in == ' ' || *in == '\t' || *in == '\n' || *in == '\\')
			o += snprintf(out + o, room - o, "\\%03o", (unsigned char)*in);
		else
			out[o++] = *in;
	}
	out[o] = 0;
	if (!*in)
		return 0;
	errno = ENAMETOOLONG;
	return -1;
}

static int empty_dir(const char *path)
{
	DIR *d = opendir(path);
	struct dirent *e;
	int empty = 1;

	if (!d)
		return -1;
	while (empty && (e = readdir(d)))
		empty = !strcmp(e->d_name, ".") || !strcmp(e->d_name, "..");
	closedir(d);
	return empty;
}

static int mount_point(const char *line, char *point, size_t room)
{
	char fmt[32];

	snprintf(fmt, sizeof(fmt), "%%*s %%%zus", room - 1);
	return sscanf(line, fmt, point) == 1;
}

static int replace(FILE *out, const char *tmp, mode_t mode)
{
	int bad = fflush(out) || ferror(out) || fchmod(fileno(out), mode) || fsync(fileno(out));

	bad = fclose(out) || bad;
	if (!bad && !rename(tmp, fstab()))
		return 0;
	unlink(tmp);
	return -1;
}

static int read_lines(char ***lines, size_t *n, mode_t *mode)
{
	FILE *in = fopen(fstab(), "r");
	char *line = NULL;
	size_t cap = 0;
	struct stat st;
	int rc = 0;

	*lines = NULL;
	*n = 0;
	*mode = 0644;
	if (!in)
		return errno == ENOENT ? 0 : -1;
	while (!rc && getline(&line, &cap, in) > 0) {
		char **more = realloc(*lines, (*n + 1) * sizeof(**lines));

		if (more)
			*lines = more;
		if (!more || !((*lines)[*n] = strdup(line)))
			rc = -1;
		else
			(*n)++;
	}
	free(line);
	if (!rc && !ferror(in) && !fstat(fileno(in), &st))
		*mode = st.st_mode & 07777;
	else
		rc = -1;
	fclose(in);
	return rc;
}

static int rewrite(const char *escaped, const char *add)
{
	char **lines, tmp[PATH_MAX], point[LINE_ROOM];
	size_t n, i;
	mode_t mode;
	FILE *out;
	int rc;

	if (read_lines(&lines, &n, &mode)) {
		rc = fail(fstab(), "cannot read");
		goto out;
	}
	snprintf(tmp, sizeof(tmp), "%s.tlfs", fstab());
	out = fopen(tmp, "w");
	for (i = 0; out && i < n; i++) {
		if (!strcmp(lines[i], MARK) && i + 1 < n && mount_point(lines[i + 1], point, sizeof(point)) &&
		    !strcmp(point, escaped))
			i++;
		else
			fputs(lines[i], out);
	}
	if (out && add)
		fprintf(out, "%s%s\n", MARK, add);
	rc = !out || replace(out, tmp, mode) ? fail(fstab(), "cannot rewrite") : 0;
out:
	for (i = 0; i < n; i++)
		free(lines[i]);
	free(lines);
	return rc;
}

static int memory_on(const char *dir, const char *limit)
{
	char path[PATH_MAX], escaped[LINE_ROOM], opts[256], line[LINE_ROOM + 512];
	unsigned long long bytes;
	struct stat st;

	if (!limit || parse_size(limit, &bytes)) {
		errno = 0;
		return fail(dir, "a memory limit such as 512M or 2G is required");
	}
	if (!realpath(dir, path) || stat(path, &st))
		return fail(dir, "cannot resolve");
	if (empty_dir(path) != 1) {
		errno = ENOTEMPTY;
		return fail(path, "the directory must exist and be empty");
	}
	snprintf(opts, sizeof(opts), "size=%llu,mode=%04o,uid=%u,gid=%u", bytes, st.st_mode & 07777, st.st_uid,
		 st.st_gid);
	if (mount("tmpfs", path, "tmpfs", MS_NOSUID | MS_NODEV, opts))
		return fail(path, "cannot mount tmpfs");
	if (escape(path, escaped, sizeof(escaped))) {
		umount(path);
		return fail(path, "cannot record");
	}
	snprintf(line, sizeof(line), "tmpfs %s tmpfs %s,nosuid,nodev 0 0", escaped, opts);
	if (rewrite(escaped, line)) {
		umount(path);
		return 1;
	}
	return 0;
}

static int memory_off(const char *dir)
{
	char path[PATH_MAX], escaped[LINE_ROOM];

	if (!realpath(dir, path))
		return fail(dir, "cannot resolve");
	if (umount(path) && errno != EINVAL)
		return fail(path, "cannot unmount");
	return escape(path, escaped, sizeof(escaped)) ? fail(path, "cannot record") : rewrite(escaped, NULL);
}

static int memory_list(void)
{
	char line[LINE_ROOM], point[LINE_ROOM], opts[LINE_ROOM];
	FILE *in = fopen(fstab(), "r");
	int marked = 0;

	if (!in)
		return errno == ENOENT ? 0 : fail(fstab(), "cannot read");
	while (fgets(line, sizeof(line), in)) {
		if (marked && sscanf(line, "%*s %4095s %*s %4095s", point, opts) == 2)
			printf("%s %s\n", point, opts);
		marked = !strcmp(line, MARK);
	}
	fclose(in);
	return 0;
}

int cmd_memory(int argc, char **argv)
{
	if (argc == 2)
		return memory_list();
	if (argc == 4 && !strcmp(argv[2], "--off"))
		return memory_off(argv[3]);
	if (argc == 3 || argc == 4)
		return memory_on(argv[2], argc == 4 ? argv[3] : NULL);
	return -1;
}
