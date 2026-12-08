// SPDX-License-Identifier: GPL-2.0
#include "gate.h"

#define SEC 1000000000ULL

enum tlfs_gate_verdict tlfs_gate_file(u32 nonappend)
{
	if (nonappend >= TLFS_GATE_IN_PLACE)
		return TLFS_GATE_IN_PLACE_FILE;
	return nonappend ? TLFS_GATE_NO_HISTORY : TLFS_GATE_KEEP;
}

void tlfs_gate_dir_init(struct tlfs_gate_dir *d, u64 now_ns, u32 old_items)
{
	memset(d, 0, sizeof(*d));
	d->alloc_sec = now_ns / SEC;
	d->now_sec = d->alloc_sec;
	d->stuck = old_items;
}

void tlfs_gate_roll(struct tlfs_gate_dir *d, u64 now_ns)
{
	u64 sec = now_ns / SEC;
	int k;

	if (sec <= d->now_sec)
		return;
	if (sec - d->now_sec > TLFS_GATE_GRACE)
		d->now_sec = sec - TLFS_GATE_GRACE;
	for (; d->now_sec < sec; d->now_sec++) {
		u32 slot = (u32)((d->now_sec + 1) % TLFS_GATE_GRACE);

		for (k = 0; k < TLFS_GATE_ITEMS; k++) {
			struct tlfs_gate_ring *r = &d->ring[k];

			d->stuck += r->n[slot];
			r->young -= r->n[slot];
			r->n[slot] = 0;
		}
	}
}

void tlfs_gate_add(struct tlfs_gate_dir *d, enum tlfs_gate_item kind, u64 born_ns, u64 now_ns, int delta)
{
	u64 born = born_ns / SEC;
	struct tlfs_gate_ring *r = &d->ring[kind];

	u16 *slot = &r->n[born % TLFS_GATE_GRACE];

	tlfs_gate_roll(d, now_ns);
	if (born < d->alloc_sec || born + TLFS_GATE_GRACE <= d->now_sec) {
		if (delta > 0 || d->stuck)
			d->stuck += delta;
		return;
	}
	if (delta < 0 && !*slot)
		return;
	*slot += delta;
	r->young += delta;
}

bool tlfs_gate_ready(struct tlfs_gate_dir *d, u64 now_ns)
{
	u32 grace;

	tlfs_gate_roll(d, now_ns);
	grace = d->ring[TLFS_GATE_FILE].young;
	if (d->stuck || !(d->proof || d->switched))
		return false;
	return grace <= TLFS_GATE_GRACE_FILES || d->tree_proof > grace;
}
