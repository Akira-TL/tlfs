// SPDX-License-Identifier: GPL-2.0
#include <assert.h>
#include <stdio.h>

#include "../../fs/tlfs/core/behave.h"

#define MS 1000000ULL

static void buckets_by_edges(void)
{
	static const u64 edges[] = { 4096, 65536 };

	assert(tlfs_bucket(0, edges, 2) == 0);
	assert(tlfs_bucket(4096, edges, 2) == 0);
	assert(tlfs_bucket(4097, edges, 2) == 1);
	assert(tlfs_bucket(65536, edges, 2) == 1);
	assert(tlfs_bucket(65537, edges, 2) == 2);
}

static void classifies_writes(void)
{
	struct tlfs_file_behave b = { 0 };

	assert(tlfs_write_kind(&b, 0, 4096, 0) == TLFS_WRITE_APPEND);
	tlfs_file_write(&b, 1, 0, 4096, 0, 0);
	assert(tlfs_write_kind(&b, 8192, 4096, 4096) == TLFS_WRITE_EXTEND);
	assert(tlfs_write_kind(&b, 2048, 4096, 4096) == TLFS_WRITE_TAIL);
	tlfs_file_write(&b, 2, 4096, 4096, 4096, 0);
	assert(tlfs_write_kind(&b, 8192, 100, 1 << 20) == TLFS_WRITE_SEQUENTIAL);
	assert(tlfs_write_kind(&b, 65536, 4096, 1 << 20) == TLFS_WRITE_OVERWRITE);
	assert(tlfs_write_kind(&b, (1 << 20) - 100, 4096, 1 << 20) == TLFS_WRITE_EXTEND);
	assert(b.kinds[TLFS_WRITE_APPEND] == 2);
}

static void counts_file_events(void)
{
	struct tlfs_file_behave b = { 0 };

	tlfs_file_write(&b, 10 * MS, 0, 4096, 0, 0);
	tlfs_file_write(&b, 10 * MS + 500, 1 << 20, 200 << 10, 1 << 30, 0);
	tlfs_file_fsync(&b, 30 * MS);
	tlfs_file_write(&b, 3000 * MS, 64 << 20, 4096, 1 << 30, 0);
	assert(b.sizes[0] == 2 && b.sizes[6] == 1);
	assert(b.jumps[0] == 1 && b.jumps[3] == 1 && b.jumps[5] == 1);
	assert(b.gaps[0] == 1 && b.gaps[2] == 1 && b.gaps[4] == 1);
	assert(b.fsyncs == 1 && b.window_moves == 1);
	tlfs_file_tick(&b);
	assert(!b.kinds[TLFS_WRITE_OVERWRITE] && !b.fsyncs && !b.gaps[4]);
	assert(b.last_start == 64 << 20 && b.last_end == (64 << 20) + 4096 && b.last_ns == 3000 * MS);
}

static void counts_directory_events(void)
{
	struct tlfs_dir_behave b = { 0 };
	bool burst = false;
	int i;

	for (i = 0; i < TLFS_BURST - 2; i++)
		assert(!tlfs_dir_made(&b, MS + i, TLFS_CHILD_FILE));
	assert(!tlfs_dir_made(&b, 2 * MS, TLFS_CHILD_DIR));
	burst = tlfs_dir_gone(&b, 3 * MS, TLFS_CHILD_FILE, 50 * MS, 100);
	assert(burst);
	assert(!tlfs_dir_gone(&b, 4 * MS, TLFS_CHILD_DIR, 120000 * MS, 0));
	tlfs_dir_renamed(&b, 5 * MS, TLFS_RENAME_OUT);
	assert(b.made[TLFS_CHILD_FILE] == TLFS_BURST - 2 && b.made[TLFS_CHILD_DIR] == 1);
	assert(b.ages[0] == 1 && b.ages[4] == 1 && b.gone_sizes[0] == 1);
	assert(b.net == TLFS_BURST - 1 - 2 - 1);
	b.churning = 3;
	tlfs_dir_tick(&b);
	assert(!b.made[TLFS_CHILD_FILE] && !b.renames[TLFS_RENAME_OUT] && !b.gaps[0]);
	assert(b.net == TLFS_BURST - 4 && b.churning == 3 && b.last_ns == 5 * MS);
}

static void reports_child_shapes(void)
{
	struct tlfs_file_behave f = { 0 };
	struct tlfs_dir_behave d = { 0 };

	assert(tlfs_file_write(&f, 0, 0, 4096, 0, 0) == 0);
	assert(tlfs_file_write(&f, MS, 4096, 4096, 4096, 5 * MS) == 0);
	assert(tlfs_file_write(&f, 20 * MS, 0, 100, 8192, 20 * MS) == (TLFS_SHAPE_LATE | TLFS_SHAPE_REWRITE));
	assert(tlfs_file_write(&f, 30 * MS, 0, 100, 8192, 30 * MS) == 0);
	tlfs_file_tick(&f);
	assert(tlfs_file_write(&f, 40 * MS, 0, 100, 8192, 40 * MS) == 0);
	memset(&f, 0, sizeof(f));
	assert(tlfs_file_write(&f, 0, 0, 100, 8192, 120000 * MS) == 0);
	tlfs_dir_shapes(&d, TLFS_SHAPE_LATE | TLFS_SHAPE_REWRITE);
	tlfs_dir_shapes(&d, TLFS_SHAPE_LATE);
	assert(d.late == 2 && d.rewritten == 1);
	tlfs_dir_tick(&d);
	assert(!d.late && !d.rewritten && !d.grew);
	tlfs_dir_made(&d, 0, TLFS_CHILD_FILE);
	tlfs_dir_tick(&d);
	tlfs_dir_made(&d, 0, TLFS_CHILD_FILE);
	tlfs_dir_gone(&d, 0, TLFS_CHILD_FILE, 0, 0);
	tlfs_dir_tick(&d);
	assert(d.grew == 1);
}

static void saturates(void)
{
	struct tlfs_file_behave b = { 0 };
	int i;

	for (i = 0; i < 70000; i++)
		tlfs_file_fsync(&b, 0);
	assert(b.fsyncs == 65535);
}

static void applies_threshold_rules(void)
{
	struct tlfs_rules r = { 0 };
	int i;

	assert(!tlfs_rule_scattered(&r, 0, 4096, 0));
	assert(tlfs_rule_scattered(&r, 1 << 20, 4096, 128 << 20));
	assert(!tlfs_rule_scattered(&r, (1 << 20) + 4096, 4096, 128 << 20));
	assert(!tlfs_rule_scattered(&r, 0, 128 << 10, 128 << 20));
	for (i = 1; i < 256; i++)
		assert(!tlfs_rule_random(&r, i * MS, 128 << 20));
	assert(tlfs_rule_random(&r, 300 * MS, 128 << 20));
	assert(!tlfs_rule_random(&r, 400 * MS, 1 << 20));
	memset(&r, 0, sizeof(r));
	for (i = 0; i < 128; i++)
		tlfs_rule_removed(&r, 50 * MS, 100);
	tlfs_rule_removed(&r, 200000 * MS, 100);
	tlfs_rule_removed(&r, 50 * MS, 1 << 20);
	for (i = 1; i < 256; i++)
		assert(!tlfs_rule_created(&r));
	assert(tlfs_rule_created(&r) && !r.seen && !r.hits);
	for (i = 0; i < 256; i++)
		assert(!tlfs_rule_created(&r));
}

int main(void)
{
	buckets_by_edges();
	classifies_writes();
	counts_file_events();
	counts_directory_events();
	saturates();
	reports_child_shapes();
	applies_threshold_rules();
	printf("test-behave: all passed\n");
	return 0;
}
