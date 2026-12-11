// SPDX-License-Identifier: GPL-2.0
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include <tlfs/ioctl.h>

#define GROUP 4
#define FILE_LINES 256
#define SAME_LINES 4000
#define MAX_OPS (1 << 18)

enum mode { FILES, GROUPS, OVERLAP, SAME };

struct worker {
	pthread_t thread;
	unsigned int id;
	unsigned int nfiles;
	int fd[GROUP];
	__u64 base[GROUP];
	unsigned long ops;
	unsigned long failed;
	__u32 *lat;
};

static atomic_bool go, stop;
static atomic_uint ready;
static enum mode mode;
static unsigned int workers;
static const char *dir;

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static int make_file(unsigned int n, unsigned int lines)
{
	char path[4096];
	FILE *f;

	snprintf(path, sizeof(path), "%s/f%u", dir, n);
	f = fopen(path, "w");
	if (!f)
		return -1;
	for (unsigned int i = 0; i < lines; i++)
		fprintf(f, "line %u of file %u\n", i, n);
	return fflush(f) || fsync(fileno(f)) | fclose(f) ? -1 : 0;
}

static unsigned int nfiles_total(void)
{
	return mode == FILES ? workers : mode == GROUPS ? GROUP * workers : mode == OVERLAP ? workers + GROUP - 1 : 1;
}

static unsigned int first_file(const struct worker *w)
{
	return mode == FILES || mode == OVERLAP ? w->id : mode == GROUPS ? GROUP * w->id : 0;
}

static unsigned int edited_line(const struct worker *w, unsigned long i)
{
	unsigned int span = SAME_LINES / workers;

	return mode == SAME ? w->id * span + i % span : w->id;
}

static __u64 latest(int fd)
{
	struct tlfs_version_info one;
	struct tlfs_versions_arg arg = { .start = 1, .buf = (uintptr_t)&one, .count = 1 };

	return ioctl(fd, TLFS_IOC_VERSIONS, &arg) ? 0 : arg.latest;
}

static int edit(struct worker *w, unsigned long i)
{
	struct tlfs_edit_range ranges[GROUP];
	struct tlfs_edit_file files[GROUP];
	__u64 conflicts[GROUP][8];
	struct tlfs_edit_arg arg = { .files = (uintptr_t)files, .nfiles = w->nfiles };
	char text[64];
	int len = snprintf(text, sizeof(text), "worker %u edit %lu\n", w->id, i);

	for (unsigned int k = 0; k < w->nfiles; k++) {
		ranges[k] = (struct tlfs_edit_range){ edited_line(w, i), 1, 1, len, (uintptr_t)text };
		files[k] = (struct tlfs_edit_file){ .fd = w->fd[k], .nranges = 1, .base = w->base[k],
						    .ranges = (uintptr_t)&ranges[k], .conflicts = (uintptr_t)conflicts[k],
						    .max_conflicts = 8 };
	}
	if (ioctl(w->fd[0], TLFS_IOC_EDIT, &arg))
		return -1;
	for (unsigned int k = 0; k < w->nfiles; k++)
		w->base[k] = files[k].version;
	return 0;
}

static void *run(void *p)
{
	struct worker *w = p;

	if (edit(w, 0))
		w->failed++;
	atomic_fetch_add(&ready, 1);
	while (!atomic_load(&go))
		sched_yield();
	for (unsigned long i = 1; !atomic_load(&stop) && w->ops < MAX_OPS; i++) {
		double start = now();

		if (edit(w, i)) {
			w->failed++;
			continue;
		}
		w->lat[w->ops++] = (now() - start) * 1e6;
	}
	return NULL;
}

static int open_worker(struct worker *w, unsigned int id)
{
	char path[4096];

	w->id = id;
	w->nfiles = mode == GROUPS || mode == OVERLAP ? GROUP : 1;
	w->lat = malloc(MAX_OPS * sizeof(*w->lat));
	for (unsigned int k = 0; k < w->nfiles; k++) {
		snprintf(path, sizeof(path), "%s/f%u", dir, first_file(w) + k);
		w->fd[k] = open(path, O_RDWR);
		if (w->fd[k] < 0 || !(w->base[k] = latest(w->fd[k])))
			return -1;
	}
	return w->lat ? 0 : -1;
}

static unsigned long long sectors_written(void)
{
	const char *path = getenv("TLFS_BENCH_STAT");
	unsigned long long v[7] = { 0 };
	FILE *f = path ? fopen(path, "r") : NULL;

	if (f) {
		if (fscanf(f, "%llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]) != 7)
			v[6] = 0;
		fclose(f);
	}
	return v[6];
}

static void clear_trace(void)
{
	const char *path = getenv("TLFS_BENCH_TRACE");
	int fd = path ? open(path, O_WRONLY | O_TRUNC) : -1;

	if (fd >= 0)
		close(fd);
}

static int by_value(const void *a, const void *b)
{
	__u32 x = *(const __u32 *)a, y = *(const __u32 *)b;

	return x < y ? -1 : x > y;
}

static int report(struct worker *ws, double seconds, unsigned long long sectors)
{
	unsigned long total = 0, failed = 0, at = 0;
	__u32 *all;

	for (unsigned int i = 0; i < workers; i++) {
		total += ws[i].ops;
		failed += ws[i].failed;
	}
	all = malloc((total + 1) * sizeof(*all));
	if (!all)
		return 1;
	for (unsigned int i = 0; i < workers; i++) {
		memcpy(all + at, ws[i].lat, ws[i].ops * sizeof(*all));
		at += ws[i].ops;
	}
	qsort(all, total, sizeof(*all), by_value);
	printf("ops %lu seconds %.2f ops_per_s %.0f p50_us %u p99_us %u failed %lu written_mib %.1f\n", total, seconds,
	       total / seconds, total ? all[total / 2] : 0, total ? all[total * 99 / 100] : 0, failed,
	       sectors * 512.0 / (1 << 20));
	free(all);
	return 0;
}

int main(int argc, char **argv)
{
	static const char *const names[] = { "files", "groups", "overlap", "same" };
	unsigned long long sectors;
	struct worker *ws;
	double seconds, start;

	if (argc != 5) {
		fprintf(stderr, "usage: tlfs-edit-bench files|groups|overlap|same <workers> <seconds> <dir>\n");
		return 2;
	}
	for (mode = FILES; mode <= SAME && strcmp(argv[1], names[mode]); mode++)
		;
	workers = atoi(argv[2]);
	seconds = atof(argv[3]);
	dir = argv[4];
	if (mode > SAME || !workers || workers > SAME_LINES || seconds <= 0)
		return 2;
	for (unsigned int n = 0; n < nfiles_total(); n++)
		if (make_file(n, mode == SAME ? SAME_LINES : FILE_LINES)) {
			perror("tlfs-edit-bench: setup");
			return 1;
		}
	ws = calloc(workers, sizeof(*ws));
	for (unsigned int i = 0; i < workers; i++)
		if (!ws || open_worker(&ws[i], i)) {
			perror("tlfs-edit-bench: open");
			return 1;
		}
	for (unsigned int i = 0; i < workers; i++)
		pthread_create(&ws[i].thread, NULL, run, &ws[i]);
	while (atomic_load(&ready) < workers)
		usleep(1000);
	clear_trace();
	sectors = sectors_written();
	start = now();
	atomic_store(&go, true);
	usleep(seconds * 1e6);
	atomic_store(&stop, true);
	seconds = now() - start;
	sectors = sectors_written() - sectors;
	for (unsigned int i = 0; i < workers; i++)
		pthread_join(ws[i].thread, NULL);
	return report(ws, seconds, sectors);
}
