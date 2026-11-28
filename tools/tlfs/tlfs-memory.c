// SPDX-License-Identifier: GPL-2.0
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>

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

static int parse_limit(const char *s, unsigned long long *bytes)
{
	unsigned long long n;
	char *end;

	errno = 0;
	n = strtoull(s, &end, 10);
	if (errno || end == s || !n)
		return -1;
	switch (toupper((unsigned char)*end)) {
	case 'K': n <<= 10; end++; break;
	case 'M': n <<= 20; end++; break;
	case 'G': n <<= 30; end++; break;
	default: break;
	}
	if (*end)
		return -1;
	*bytes = n;
	return 0;
}

static void escape(const char *in, char *out, size_t room)
{
	size_t o = 0;

	for (; *in && o + 5 < room; in++) {
		if (*in == ' ' || *in == '\t' || *in == '\n' || *in == '\\')
			o += snprintf(out + o, room - o, "\\%03o", (unsigned char)*in);
		else
			out[o++] = *in;
	}
	out[o] = 0;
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

static int rewrite(const char *escaped, const char *add)
{
	char **lines = NULL, *line = NULL, tmp[PATH_MAX], point[LINE_ROOM];
	FILE *in = fopen(fstab(), "r"), *out;
	struct stat st = { .st_mode = 0644 };
	size_t n = 0, cap = 0, i;
	int rc = 0;

	if (!in && errno != ENOENT)
		return fail(fstab(), "cannot read");
	while (in && getline(&line, &cap, in) > 0) {
		char **more = realloc(lines, (n + 1) * sizeof(*lines));

		if (!more)
			break;
		lines = more;
		lines[n++] = strdup(line);
	}
	free(line);
	if (in) {
		fstat(fileno(in), &st);
		fclose(in);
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
	if (!out || fchmod(fileno(out), st.st_mode & 07777) || fclose(out) || rename(tmp, fstab()))
		rc = fail(fstab(), "cannot rewrite");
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

	if (!limit || parse_limit(limit, &bytes)) {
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
	escape(path, escaped, sizeof(escaped));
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
	escape(path, escaped, sizeof(escaped));
	return rewrite(escaped, NULL);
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
