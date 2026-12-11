// SPDX-License-Identifier: GPL-2.0
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include <tlfs/format.h>
#include <tlfs/ioctl.h>

#include "size.h"
#include "tlfs-lines.h"

#define CONTEXT 3
#define PAGE_LINES 512
#define PAGE_TEXT (4 << 20)

struct line {
	uint64_t rec;
	uint64_t version;
	uint32_t id;
	uint32_t len;
	const char *text;
};

struct version_lines {
	struct line *l;
	uint32_t n;
	uint32_t flags;
	char *text;
};

static void *must(void *p)
{
	if (!p) {
		fprintf(stderr, "tlfs: out of memory\n");
		exit(1);
	}
	return p;
}

static int load(int fd, const char *path, uint64_t version, struct version_lines *v)
{
	struct tlfs_line_info *info = must(malloc(PAGE_LINES * sizeof(*info)));
	uint32_t room = PAGE_LINES;
	size_t used = 0, cap = PAGE_TEXT;
	struct tlfs_lines_arg arg = { .version = version, .count = PAGE_LINES };

	memset(v, 0, sizeof(*v));
	v->text = must(malloc(cap));
	for (;;) {
		if (cap - used < PAGE_TEXT / 2) {
			cap *= 2;
			v->text = must(realloc(v->text, cap));
		}
		arg.info = (uintptr_t)info;
		arg.text = (uintptr_t)(v->text + used);
		arg.text_len = cap - used;
		if (ioctl(fd, TLFS_IOC_LINES, &arg)) {
			fprintf(stderr, "tlfs: %s: version %llu: %s\n", path, (unsigned long long)version,
				errno == ENODATA ? "not recorded by lines" : strerror(errno));
			free(info);
			return -1;
		}
		v->l = must(realloc(v->l, (arg.total + 1) * sizeof(*v->l)));
		for (uint32_t i = 0; i < arg.filled; i++)
			v->l[v->n + i] = (struct line){ info[i].rec, info[i].version, info[i].line_id, info[i].len,
							(const char *)(uintptr_t)(used + info[i].offset) };
		for (uint32_t i = 0; i < arg.filled; i++)
			used += info[i].len;
		v->n += arg.filled;
		v->flags = arg.flags;
		arg.start = v->n;
		if (v->n >= arg.total || !arg.filled)
			break;
		if (arg.total - v->n > room) {
			room = arg.total - v->n;
			info = must(realloc(info, room * sizeof(*info)));
		}
		arg.count = room;
	}
	for (uint32_t i = 0; i < v->n; i++)
		v->l[i].text = v->text + (uintptr_t)v->l[i].text;
	free(info);
	return 0;
}

static int latest(int fd, uint64_t *out)
{
	struct tlfs_version_info one;
	struct tlfs_versions_arg arg = { .start = 1, .buf = (uintptr_t)&one, .count = 1 };

	if (ioctl(fd, TLFS_IOC_VERSIONS, &arg))
		return -1;
	*out = arg.latest;
	return 0;
}

static int cmp_id(const void *a, const void *b)
{
	uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;

	return x < y ? -1 : x > y;
}

static uint32_t *sorted_ids(const struct version_lines *v)
{
	uint32_t *ids = must(malloc((v->n + 1) * sizeof(*ids)));

	for (uint32_t i = 0; i < v->n; i++)
		ids[i] = v->l[i].id;
	qsort(ids, v->n, sizeof(*ids), cmp_id);
	return ids;
}

static bool has(const uint32_t *ids, uint32_t n, uint32_t id)
{
	return bsearch(&id, ids, n, sizeof(*ids), cmp_id);
}

enum kind { SAME, MOD, DEL, INS };

struct op {
	enum kind kind;
	uint32_t a;
	uint32_t b;
};

static void range(char sign, uint32_t start, uint32_t len)
{
	if (len == 1)
		printf(" %c%u", sign, start + 1);
	else
		printf(" %c%u,%u", sign, len ? start + 1 : start, len);
}

static void put(char sign, const struct line *l, bool last, bool noeol)
{
	printf("%c%.*s\n", sign, (int)l->len, l->text);
	if (last && noeol)
		printf("\\ No newline at end of file\n");
}

static void print_hunk(const struct op *ops, size_t from, size_t to, const struct version_lines *a,
		       const struct version_lines *b)
{
	uint32_t as = 0, bs = 0, al = 0, bl = 0;
	bool aend = a->flags & TLFS_LINES_INFO_NOEOL, bend = b->flags & TLFS_LINES_INFO_NOEOL;
	size_t i, j;

	for (i = 0; i < from; i++) {
		as += ops[i].kind != INS;
		bs += ops[i].kind != DEL;
	}
	for (i = from; i < to; i++) {
		al += ops[i].kind != INS;
		bl += ops[i].kind != DEL;
	}
	printf("@@");
	range('-', as, al);
	range('+', bs, bl);
	printf(" @@\n");
	for (i = from; i < to;) {
		if (ops[i].kind == SAME) {
			bool last_a = ops[i].a + 1 == a->n, last_b = ops[i].b + 1 == b->n;

			put(' ', &a->l[ops[i].a], last_a || last_b, (last_a && aend) || (last_b && bend));
			i++;
			continue;
		}
		for (j = i; j < to && ops[j].kind != SAME; j++)
			if (ops[j].kind != INS)
				put('-', &a->l[ops[j].a], ops[j].a + 1 == a->n, aend);
		for (j = i; j < to && ops[j].kind != SAME; j++)
			if (ops[j].kind != DEL)
				put('+', &b->l[ops[j].b], ops[j].b + 1 == b->n, bend);
		i = j;
	}
}

int cmd_diff(const char *path, const char *va, const char *vb)
{
	struct version_lines a, b;
	uint64_t newest;
	uint32_t *ida, *idb, i = 0, j = 0;
	struct op *ops;
	size_t n = 0, k;
	int fd = open(path, O_RDONLY);

	if (fd < 0 || latest(fd, &newest)) {
		fprintf(stderr, "tlfs: %s: %s\n", path, strerror(errno));
		return 1;
	}
	if (load(fd, path, va ? number_arg(va) : newest - 1, &a) || load(fd, path, vb ? number_arg(vb) : newest, &b))
		return 1;
	ida = sorted_ids(&a);
	idb = sorted_ids(&b);
	ops = must(malloc((a.n + b.n + 1) * sizeof(*ops)));
	while (i < a.n || j < b.n) {
		if (i < a.n && j < b.n && a.l[i].id == b.l[j].id) {
			ops[n++] = (struct op){ a.l[i].rec == b.l[j].rec ? SAME : MOD, i, j };
			i++;
			j++;
		} else if (i < a.n && (j == b.n || !has(idb, b.n, a.l[i].id))) {
			ops[n++] = (struct op){ DEL, i++, j };
		} else {
			ops[n++] = (struct op){ INS, i, j++ };
		}
	}
	printf("--- %s@%s\n+++ %s@%s\n", path, va ? va : "previous", path, vb ? vb : "latest");
	for (k = 0; k < n;) {
		size_t start, end, next;

		while (k < n && ops[k].kind == SAME)
			k++;
		if (k == n)
			break;
		start = k > CONTEXT ? k - CONTEXT : 0;
		end = k;
		for (;;) {
			while (end < n && ops[end].kind != SAME)
				end++;
			for (next = end; next < n && ops[next].kind == SAME; next++)
				;
			if (next == n || next - end > 2 * CONTEXT)
				break;
			end = next;
		}
		end = end + CONTEXT < n ? end + CONTEXT : n;
		print_hunk(ops, start, end, &a, &b);
		k = end;
	}
	free(ops);
	free(ida);
	free(idb);
	close(fd);
	return 0;
}

static int by_version(const void *key, const void *elem)
{
	uint64_t v = *(const uint64_t *)key, w = ((const struct tlfs_version_info *)elem)->version;

	return v < w ? -1 : v > w;
}

static struct tlfs_version_info *load_versions(int fd, uint32_t *n)
{
	struct tlfs_versions_arg arg = { .start = 1, .count = 1024 };
	struct tlfs_version_info *vi = NULL;

	for (*n = 0;;) {
		vi = must(realloc(vi, (*n + arg.count) * sizeof(*vi)));
		arg.buf = (uintptr_t)(vi + *n);
		if (ioctl(fd, TLFS_IOC_VERSIONS, &arg)) {
			free(vi);
			return NULL;
		}
		*n += arg.filled;
		if (arg.filled < arg.count)
			return vi;
		arg.start = vi[*n - 1].version + 1;
	}
}

struct agent_tag {
	bool looked;
	char name[sizeof(((struct tlfs_group_info *)0)->agent) + 1];
};

static const char *agent_of(int fd, const struct tlfs_version_info *who, struct agent_tag *tag)
{
	struct tlfs_group_info info = { .group = who->group };

	if (!tag->looked && who->group && !ioctl(fd, TLFS_IOC_GROUP, &info))
		memcpy(tag->name, info.agent, sizeof(info.agent));
	tag->looked = true;
	return tag->name;
}

int cmd_blame(const char *path, const char *version)
{
	struct tlfs_version_info *vi = NULL;
	struct agent_tag *tags;
	struct version_lines v;
	uint64_t newest;
	uint32_t nv;
	int fd = open(path, O_RDONLY);

	if (fd < 0 || latest(fd, &newest) || !(vi = load_versions(fd, &nv))) {
		fprintf(stderr, "tlfs: %s: %s\n", path, strerror(errno));
		return 1;
	}
	if (load(fd, path, version ? number_arg(version) : newest, &v))
		return 1;
	tags = must(calloc(nv + 1, sizeof(*tags)));
	for (uint32_t i = 0; i < v.n; i++) {
		const struct tlfs_version_info *who = bsearch(&v.l[i].version, vi, nv, sizeof(*vi), by_version);
		char when[32] = "-";

		if (who) {
			const char *agent = agent_of(fd, who, &tags[who - vi]);
			time_t sec = (time_t)who->time_sec;
			struct tm tm;

			strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", localtime_r(&sec, &tm));
			printf("v%-4llu %s uid %-5u pid %-6u %-15.*s%s%s %4u| %.*s\n", (unsigned long long)who->version,
			       when, who->uid, who->pid, TLFS_COMM_LEN, who->comm, *agent ? " agent " : "", agent, i + 1,
			       (int)v.l[i].len, v.l[i].text);
		} else {
			printf("%-5s %-19s %-36s %4u| %.*s\n", "older", when, "", i + 1, (int)v.l[i].len, v.l[i].text);
		}
	}
	free(tags);
	free(vi);
	close(fd);
	return 0;
}

static char *read_all(const char *path, uint32_t *len, uint32_t *lines)
{
	size_t cap = 4096, n = 0;
	char *buf = must(malloc(cap));
	FILE *f = strcmp(path, "-") ? fopen(path, "rb") : NULL;

	*lines = 0;
	if (strcmp(path, "-") && !f) {
		fprintf(stderr, "tlfs: %s: %s\n", path, strerror(errno));
		exit(1);
	}
	for (size_t got = 1; f && got;) {
		if (n == cap)
			buf = must(realloc(buf, cap *= 2));
		got = fread(buf + n, 1, cap - n, f);
		n += got;
	}
	if (f && (ferror(f) | fclose(f))) {
		fprintf(stderr, "tlfs: %s: %s\n", path, strerror(errno));
		exit(1);
	}
	if (n && buf[n - 1] != '\n') {
		if (n == cap)
			buf = must(realloc(buf, cap + 1));
		buf[n++] = '\n';
	}
	for (size_t i = 0; i < n; i++)
		*lines += buf[i] == '\n';
	*len = n;
	return buf;
}

int cmd_edit(int argc, char **argv)
{
	struct tlfs_edit_file files[TLFS_GROUP_FILES];
	struct tlfs_edit_range *ranges[TLFS_GROUP_FILES];
	static uint64_t conflicts[TLFS_GROUP_FILES][64];
	const char *paths[TLFS_GROUP_FILES], *agent = "";
	struct tlfs_edit_arg arg = { 0 };
	int i = 0, nfiles = 0;
	bool durable = false;

	while (argc && argv[0][0] == '-') {
		int used = !strcmp(argv[0], "-s") ? 1 : !strcmp(argv[0], "-a") && argc >= 2 ? 2 : 0;

		if (!used)
			return 2;
		if (used == 1)
			durable = true;
		else
			agent = argv[1];
		argv += used;
		argc -= used;
	}
	if (!argc || argc % 5)
		return 2;
	for (; i < argc; i += 5) {
		int k;

		for (k = 0; k < nfiles && strcmp(paths[k], argv[i]); k++)
			;
		if (k == nfiles) {
			if (nfiles == TLFS_GROUP_FILES)
				return 2;
			paths[k] = argv[i];
			files[k] = (struct tlfs_edit_file){ .fd = open(argv[i], O_RDWR), .base = number_arg(argv[i + 1]) };
			ranges[k] = NULL;
			if (files[k].fd < 0) {
				fprintf(stderr, "tlfs: %s: %s\n", argv[i], strerror(errno));
				return 1;
			}
			nfiles++;
		} else if (files[k].base != number_arg(argv[i + 1])) {
			fprintf(stderr, "tlfs: edit: %s: all ranges of a file share one base version\n", argv[i]);
			return 1;
		}
		ranges[k] = must(realloc(ranges[k], (files[k].nranges + 1) * sizeof(**ranges)));
		struct tlfs_edit_range *r = &ranges[k][files[k].nranges++];
		unsigned long long start = number_arg(argv[i + 2]), count = number_arg(argv[i + 3]);

		if (!start || start > UINT32_MAX || count > UINT32_MAX) {
			fprintf(stderr, "tlfs: edit: line numbers start at 1 and fit in 32 bits\n");
			return 1;
		}
		*r = (struct tlfs_edit_range){ .start = (uint32_t)start - 1, .count = (uint32_t)count };
		r->text = (uintptr_t)read_all(argv[i + 4], &r->len, &r->lines);
	}
	for (int k = 0; k < nfiles; k++) {
		files[k].ranges = (uintptr_t)ranges[k];
		files[k].conflicts = (uintptr_t)conflicts[k];
		files[k].max_conflicts = 64;
	}
	arg.files = (uintptr_t)files;
	arg.nfiles = nfiles;
	arg.agent = (uintptr_t)agent;
	arg.agent_len = strlen(agent);
	if (ioctl(files[0].fd, TLFS_IOC_EDIT, &arg) || (durable && fsync(files[0].fd))) {
		fprintf(stderr, "tlfs: edit: %s\n", strerror(errno));
		return 1;
	}
	printf("group %llu\n", (unsigned long long)arg.group);
	for (int k = 0; k < nfiles; k++) {
		printf("%s version %llu\n", paths[k], (unsigned long long)files[k].version);
		for (uint32_t c = 0; c < files[k].nconflicts && c < 64; c++)
			printf("%s conflict %llu\n", paths[k], (unsigned long long)conflicts[k][c]);
	}
	return 0;
}

int cmd_group(const char *id, const char *path)
{
	struct tlfs_group_info info = { .group = number_arg(id) };
	int fd = open(path, O_RDONLY);
	char when[32];
	time_t sec;
	struct tm tm;

	if (fd < 0 || ioctl(fd, TLFS_IOC_GROUP, &info)) {
		fprintf(stderr, "tlfs: group %s: %s\n", id, strerror(errno));
		return 1;
	}
	sec = (time_t)info.time_sec;
	strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", localtime_r(&sec, &tm));
	printf("group %llu  %s  uid %u  pid %u  %.*s  agent %.*s\n", (unsigned long long)info.group, when, info.uid,
	       info.pid, TLFS_COMM_LEN, info.comm, (int)sizeof(info.agent), info.agent);
	for (uint32_t i = 0; i < info.nfiles; i++)
		printf("  inode %llu version %llu\n", (unsigned long long)info.ino[i], (unsigned long long)info.version[i]);
	close(fd);
	return 0;
}

static void show_text(const char *title, const char *text, uint32_t len)
{
	const char *s = text, *end = text + len;

	printf("  %s:\n", title);
	while (s < end) {
		const char *nl = memchr(s, '\n', end - s);

		if (!nl)
			nl = end;
		printf("  | %.*s\n", (int)(nl - s), s);
		s = nl + 1;
	}
}

int cmd_conflicts(const char *path)
{
	struct tlfs_conflict_info *info = must(calloc(PAGE_LINES, sizeof(*info)));
	struct tlfs_conflicts_arg arg = { .count = PAGE_LINES, .text_len = PAGE_TEXT };
	char *text = must(malloc(PAGE_TEXT));
	int fd = open(path, O_RDONLY);

	if (fd < 0) {
		fprintf(stderr, "tlfs: %s: %s\n", path, strerror(errno));
		return 1;
	}
	arg.info = (uintptr_t)info;
	arg.text = (uintptr_t)text;
	do {
		if (ioctl(fd, TLFS_IOC_CONFLICTS, &arg)) {
			fprintf(stderr, "tlfs: %s: %s\n", path, strerror(errno));
			return 1;
		}
		for (uint32_t i = 0; i < arg.filled; i++) {
			const struct tlfs_conflict_info *c = &info[i];

			printf("conflict %llu  %s  %s  base v%llu lines %u-%u  current v%llu  written v%llu  uid %u  pid %u"
			       "  %.*s\n", (unsigned long long)c->id,
			       c->state == TLFS_CONFLICT_OPEN ? "open" : "resolved",
			       c->kind == TLFS_CONFLICT_HINT ? "same-place-insert" : "conflict", (unsigned long long)c->base,
			       c->base_start + 1, c->base_start + c->base_count, (unsigned long long)c->theirs,
			       (unsigned long long)c->ours, c->uid, c->pid, TLFS_COMM_LEN, c->comm);
			show_text("current", text + c->theirs_off, c->theirs_len);
			show_text("not written", text + c->ours_off, c->ours_len);
		}
		if (arg.filled)
			arg.start = info[arg.filled - 1].id + 1;
	} while (arg.filled);
	free(info);
	free(text);
	close(fd);
	return 0;
}

int cmd_resolve(const char *id, const char *choice, const char *path)
{
	struct tlfs_resolve_arg arg = { .id = number_arg(id),
					.choice = !strcmp(choice, "ours") ? TLFS_RESOLVE_OURS : TLFS_RESOLVE_THEIRS };
	int fd = open(path, O_RDWR);

	if (strcmp(choice, "ours") && strcmp(choice, "theirs"))
		return 2;
	if (fd < 0 || ioctl(fd, TLFS_IOC_RESOLVE, &arg)) {
		fprintf(stderr, "tlfs: resolve %s: %s\n", id, strerror(errno));
		return 1;
	}
	close(fd);
	return 0;
}

int cmd_watch(const char *path, long count, long seconds, long delay)
{
	size_t room = 4 << 20;
	char *buf = must(malloc(room));
	int fd = open(path, O_RDONLY), ev;
	long seen = 0;

	if (fd < 0 || (ev = ioctl(fd, TLFS_IOC_WATCH)) < 0) {
		fprintf(stderr, "tlfs: watch %s: %s\n", path, strerror(errno));
		return 1;
	}
	printf("watching\n");
	fflush(stdout);
	if (delay)
		sleep((unsigned int)delay);
	while (!count || seen < count) {
		struct pollfd p = { .fd = ev, .events = POLLIN };
		const struct tlfs_event *e = (const struct tlfs_event *)buf;
		const char *s;
		ssize_t n;
		int r = poll(&p, 1, seconds ? (int)(seconds * 1000) : -1);

		if (r <= 0)
			break;
		n = read(ev, buf, room);
		if (n <= 0)
			break;
		seen++;
		if (e->type == TLFS_EVENT_LOST) {
			printf("event lost %llu\n", (unsigned long long)e->lost);
			fflush(stdout);
			continue;
		}
		s = (const char *)(e + 1);
		printf("event %s conflict %llu path %.*s inode %llu base v%llu theirs v%llu ours v%llu lines %u-%u\n",
		       e->type == TLFS_EVENT_NEW ? "new" : "resolved", (unsigned long long)e->conflict, (int)e->path_len, s,
		       (unsigned long long)e->ino, (unsigned long long)e->base, (unsigned long long)e->theirs,
		       (unsigned long long)e->ours, e->base_start + 1, e->base_start + e->base_count);
		printf("  ours uid %u pid %u %.*s agent %.*s\n", e->our_uid, e->our_pid, TLFS_COMM_LEN, e->our_comm,
		       (int)e->agent_len, s + e->path_len);
		printf("  theirs uid %u pid %u %.*s\n", e->their_uid, e->their_pid, TLFS_COMM_LEN, e->their_comm);
		show_text("not written", s + e->path_len + e->agent_len, e->ours_len);
		show_text("current", s + e->path_len + e->agent_len + e->ours_len, e->theirs_len);
		fflush(stdout);
	}
	free(buf);
	close(ev);
	close(fd);
	return 0;
}

int cmd_revert(const char *flag, const char *target, const char *path)
{
	static uint64_t conflicts[256];
	struct tlfs_revert_arg arg = { .target = number_arg(target), .conflicts = (uintptr_t)conflicts,
				       .max_conflicts = 256 };
	int fd;

	if (!strcmp(flag, "-v") || !strcmp(flag, "-t") || !strcmp(flag, "-s")) {
		arg.kind = TLFS_REVERT_FILE;
		arg.by = flag[1] == 'v' ? TLFS_REVERT_BY_VERSION : flag[1] == 't' ? TLFS_REVERT_BY_TIME : TLFS_REVERT_BY_SNAPSHOT;
	} else if (!strcmp(flag, "-g")) {
		arg.kind = TLFS_REVERT_GROUP;
	} else {
		return 2;
	}
	fd = open(path, O_RDONLY);
	if (fd >= 0 && arg.kind == TLFS_REVERT_FILE) {
		struct stat st;

		if (!fstat(fd, &st) && S_ISDIR(st.st_mode)) {
			arg.kind = TLFS_REVERT_DIR;
		} else {
			close(fd);
			fd = open(path, O_RDWR);
		}
	}
	if (fd < 0 || ioctl(fd, TLFS_IOC_REVERT, &arg)) {
		fprintf(stderr, "tlfs: revert: %s\n", strerror(errno));
		return 1;
	}
	if (arg.kind == TLFS_REVERT_FILE)
		printf("version %llu\n", (unsigned long long)arg.version);
	else if (arg.kind == TLFS_REVERT_DIR)
		printf("restored %u removed %u reverted %u skipped %u\n", arg.restored, arg.removed, arg.reverted,
		       arg.skipped);
	else
		printf("group %llu\n", (unsigned long long)arg.group);
	for (uint32_t i = 0; i < arg.nconflicts && i < 256; i++)
		printf("conflict %llu\n", (unsigned long long)conflicts[i]);
	close(fd);
	return 0;
}
