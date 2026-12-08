// SPDX-License-Identifier: GPL-2.0
#include "behave.h"

#define MS 1000000ULL
#define LATE_MIN (10 * MS)
#define RECENT (60000 * MS)

static const u64 size_edges[TLFS_SIZE_BUCKETS - 1] = { 4 << 10, 8 << 10, 16 << 10, 32 << 10, 64 << 10, 128 << 10 };
static const u64 jump_edges[TLFS_JUMP_BUCKETS - 1] = { 0, 4 << 10, 64 << 10, 1 << 20, 16 << 20 };
static const u64 gap_edges[TLFS_GAP_BUCKETS - 1] = { MS, 10 * MS, 100 * MS, 1000 * MS };
static const u64 age_edges[TLFS_AGE_BUCKETS - 1] = { 100 * MS, 1000 * MS, 10000 * MS, 60000 * MS };
static const u64 gone_size_edges[TLFS_GONE_SIZE_BUCKETS - 1] = { 4 << 10, 64 << 10, 1 << 20 };

unsigned int tlfs_bucket(u64 v, const u64 *edges, unsigned int n)
{
	unsigned int i = 0;

	while (i < n && v > edges[i])
		i++;
	return i;
}

static void bump(u16 *c)
{
	if (*c != (u16)~0)
		(*c)++;
}

static void gap(u16 *gaps, u64 *last_ns, u64 now_ns)
{
	if (*last_ns && now_ns >= *last_ns)
		bump(&gaps[tlfs_bucket(now_ns - *last_ns, gap_edges, TLFS_GAP_BUCKETS - 1)]);
	*last_ns = now_ns;
}

enum tlfs_write_kind tlfs_write_kind(const struct tlfs_file_behave *b, u64 pos, u64 len, u64 size)
{
	if (pos == size)
		return TLFS_WRITE_APPEND;
	if (pos > size)
		return TLFS_WRITE_EXTEND;
	if (pos == b->last_end)
		return TLFS_WRITE_SEQUENTIAL;
	if (b->last_start <= pos && pos < b->last_end && pos + len > b->last_end)
		return TLFS_WRITE_TAIL;
	return pos + len <= size ? TLFS_WRITE_OVERWRITE : TLFS_WRITE_EXTEND;
}

static unsigned int shapes(const struct tlfs_file_behave *b, enum tlfs_write_kind kind, u64 age_ns)
{
	unsigned int s = 0;

	if (age_ns > RECENT)
		return 0;
	if (age_ns >= LATE_MIN)
		s |= TLFS_SHAPE_LATE;
	if (kind != TLFS_WRITE_APPEND)
		s |= TLFS_SHAPE_REWRITE;
	return s & ~b->told;
}

unsigned int tlfs_file_write(struct tlfs_file_behave *b, u64 now_ns, u64 pos, u64 len, u64 size, u64 age_ns)
{
	u64 jump = pos > b->last_end ? pos - b->last_end : b->last_end - pos;
	enum tlfs_write_kind kind = tlfs_write_kind(b, pos, len, size);
	unsigned int told = shapes(b, kind, age_ns);

	b->told |= told;
	if (pos != size && b->nonappend != ~0U)
		b->nonappend++;
	bump(&b->kinds[kind]);
	bump(&b->sizes[tlfs_bucket(len, size_edges, TLFS_SIZE_BUCKETS - 1)]);
	bump(&b->jumps[tlfs_bucket(jump, jump_edges, TLFS_JUMP_BUCKETS - 1)]);
	if (pos >> TLFS_WINDOW_SHIFT != b->last_start >> TLFS_WINDOW_SHIFT)
		bump(&b->window_moves);
	gap(b->gaps, &b->last_ns, now_ns);
	b->last_start = pos;
	b->last_end = pos + len;
	return told;
}

void tlfs_file_fsync(struct tlfs_file_behave *b, u64 now_ns)
{
	bump(&b->fsyncs);
	gap(b->gaps, &b->last_ns, now_ns);
}

void tlfs_file_truncate(struct tlfs_file_behave *b, u64 now_ns)
{
	bump(&b->truncates);
	gap(b->gaps, &b->last_ns, now_ns);
}

void tlfs_file_tick(struct tlfs_file_behave *b)
{
	memset(b->kinds, 0, sizeof(*b) - offsetof(struct tlfs_file_behave, kinds));
}

static bool burst(const struct tlfs_dir_behave *b)
{
	return b->made[TLFS_CHILD_FILE] + b->made[TLFS_CHILD_DIR] + b->gone[TLFS_CHILD_FILE] +
		       b->gone[TLFS_CHILD_DIR] == TLFS_BURST;
}

bool tlfs_dir_made(struct tlfs_dir_behave *b, u64 now_ns, enum tlfs_child_kind kind)
{
	bump(&b->made[kind]);
	b->net++;
	gap(b->gaps, &b->last_ns, now_ns);
	return burst(b);
}

bool tlfs_dir_gone(struct tlfs_dir_behave *b, u64 now_ns, enum tlfs_child_kind kind, u64 age_ns, u64 size)
{
	bump(&b->gone[kind]);
	bump(&b->ages[tlfs_bucket(age_ns, age_edges, TLFS_AGE_BUCKETS - 1)]);
	if (kind == TLFS_CHILD_FILE)
		bump(&b->gone_sizes[tlfs_bucket(size, gone_size_edges, TLFS_GONE_SIZE_BUCKETS - 1)]);
	b->net--;
	gap(b->gaps, &b->last_ns, now_ns);
	return burst(b);
}

void tlfs_dir_shapes(struct tlfs_dir_behave *b, unsigned int shapes)
{
	if (shapes & TLFS_SHAPE_LATE)
		bump(&b->late);
	if (shapes & TLFS_SHAPE_REWRITE)
		bump(&b->rewritten);
}

void tlfs_dir_renamed(struct tlfs_dir_behave *b, u64 now_ns, enum tlfs_rename_kind kind)
{
	bump(&b->renames[kind]);
	b->net += kind == TLFS_RENAME_IN ? 1 : kind == TLFS_RENAME_OUT ? -1 : 0;
	gap(b->gaps, &b->last_ns, now_ns);
}

void tlfs_dir_tick(struct tlfs_dir_behave *b)
{
	if (b->made[TLFS_CHILD_FILE] + b->made[TLFS_CHILD_DIR] > b->gone[TLFS_CHILD_FILE] + b->gone[TLFS_CHILD_DIR])
		bump(&b->grew);
	memset(b->made, 0, offsetof(struct tlfs_dir_behave, churning) - offsetof(struct tlfs_dir_behave, made));
}
