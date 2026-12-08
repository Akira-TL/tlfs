// SPDX-License-Identifier: GPL-2.0
#include <assert.h>
#include <stdio.h>

#include "../../fs/tlfs/core/gate.h"

#define S 1000000000ULL

static void prove(struct tlfs_gate_dir *d, u64 born, u64 now)
{
	tlfs_gate_add(d, TLFS_GATE_FILE, born, now, -1);
	d->proof++;
	d->tree_proof++;
}

static void file_verdicts(void)
{
	assert(tlfs_gate_file(0) == TLFS_GATE_KEEP);
	assert(tlfs_gate_file(1) == TLFS_GATE_NO_HISTORY);
	assert(tlfs_gate_file(7) == TLFS_GATE_NO_HISTORY);
	assert(tlfs_gate_file(8) == TLFS_GATE_IN_PLACE_FILE);
}

static void fresh_output(void)
{
	struct tlfs_gate_dir d;

	tlfs_gate_dir_init(&d, 100 * S, 0);
	tlfs_gate_add(&d, TLFS_GATE_FILE, 100 * S, 100 * S, 1);
	assert(!tlfs_gate_ready(&d, 100 * S));
	prove(&d, 100 * S, 100 * S + 1);
	assert(tlfs_gate_ready(&d, 101 * S));
}

static void fresh_clone(void)
{
	struct tlfs_gate_dir d;
	int i;

	tlfs_gate_dir_init(&d, 100 * S, 0);
	for (i = 0; i < 30; i++)
		tlfs_gate_add(&d, TLFS_GATE_FILE, 100 * S, 100 * S, 1);
	tlfs_gate_add(&d, TLFS_GATE_FILE, 101 * S, 101 * S, 1);
	prove(&d, 101 * S, 101 * S);
	assert(!tlfs_gate_ready(&d, 101 * S));
	assert(!tlfs_gate_ready(&d, 109 * S));
	assert(d.stuck == 0);
	assert(!tlfs_gate_ready(&d, 110 * S));
	assert(d.stuck == 30);
	d.tree_proof = 1000;
	assert(!tlfs_gate_ready(&d, 111 * S));
}

static void old_items_block(void)
{
	struct tlfs_gate_dir d;

	tlfs_gate_dir_init(&d, 100 * S, 5);
	tlfs_gate_add(&d, TLFS_GATE_FILE, 100 * S, 100 * S, 1);
	prove(&d, 100 * S, 100 * S);
	assert(!tlfs_gate_ready(&d, 100 * S));
	tlfs_gate_add(&d, TLFS_GATE_FILE, 50 * S, 100 * S, -1);
	assert(d.stuck == 4);
}

static void roll_up_with_config_files(void)
{
	struct tlfs_gate_dir d;
	int i;

	tlfs_gate_dir_init(&d, 100 * S, 0);
	tlfs_gate_add(&d, TLFS_GATE_FILE, 100 * S, 100 * S, 1);
	tlfs_gate_add(&d, TLFS_GATE_FILE, 100 * S, 100 * S, 1);
	assert(!tlfs_gate_ready(&d, 100 * S));
	d.switched = 1;
	assert(tlfs_gate_ready(&d, 100 * S));
	for (i = 0; i < 3; i++)
		tlfs_gate_add(&d, TLFS_GATE_FILE, 100 * S, 100 * S, 1);
	d.tree_proof = 5;
	assert(!tlfs_gate_ready(&d, 101 * S));
	d.tree_proof = 6;
	assert(tlfs_gate_ready(&d, 101 * S));
}

static void subdirs(void)
{
	struct tlfs_gate_dir d;

	tlfs_gate_dir_init(&d, 100 * S, 0);
	tlfs_gate_add(&d, TLFS_GATE_SUBDIR, 100 * S, 100 * S, 1);
	d.switched = 1;
	assert(tlfs_gate_ready(&d, 105 * S));
	assert(!tlfs_gate_ready(&d, 110 * S));
	tlfs_gate_add(&d, TLFS_GATE_SUBDIR, 100 * S, 110 * S, -1);
	assert(tlfs_gate_ready(&d, 110 * S));
}

static void long_gap(void)
{
	struct tlfs_gate_dir d;

	tlfs_gate_dir_init(&d, 100 * S, 0);
	tlfs_gate_add(&d, TLFS_GATE_FILE, 100 * S, 100 * S, 1);
	tlfs_gate_add(&d, TLFS_GATE_FILE, 104 * S, 104 * S, 1);
	tlfs_gate_roll(&d, 1000 * S);
	assert(d.stuck == 2 && d.ring[TLFS_GATE_FILE].young == 0);
}

int main(void)
{
	file_verdicts();
	fresh_output();
	fresh_clone();
	old_items_block();
	roll_up_with_config_files();
	subdirs();
	long_gap();
	printf("test-gate: all passed\n");
	return 0;
}
