// SPDX-License-Identifier: GPL-2.0
#include "behave.h"

#define SHORT_SAMPLE 256
#define SHORT_AGE_NS (120 * 1000000000ULL)
#define SMALL_FILE (64 << 10)
#define RANDOM_FILE_MIN (64ULL << 20)
#define RANDOM_WRITE_MAX (64 << 10)
#define RANDOM_WINDOW_NS (60 * 1000000000ULL)
#define RANDOM_HITS 256

bool tlfs_rule_scattered(struct tlfs_rules *r, u64 pos, u64 len, u64 size)
{
	bool scattered = pos != r->last_end && pos + len <= size;

	r->last_end = pos + len;
	return scattered && len <= RANDOM_WRITE_MAX;
}

bool tlfs_rule_random(struct tlfs_rules *r, u64 now_ns, u64 size)
{
	if (size < RANDOM_FILE_MIN)
		return false;
	if (now_ns > r->since_ns + RANDOM_WINDOW_NS) {
		r->since_ns = now_ns;
		r->hits = 0;
	}
	if (++r->hits < RANDOM_HITS)
		return false;
	r->hits = 0;
	return true;
}

bool tlfs_rule_created(struct tlfs_rules *r)
{
	bool short_lived;

	if (++r->seen < SHORT_SAMPLE)
		return false;
	short_lived = r->hits * 2 >= r->seen;
	r->seen = 0;
	r->hits = 0;
	return short_lived;
}

void tlfs_rule_removed(struct tlfs_rules *r, u64 age_ns, u64 size)
{
	if (size <= SMALL_FILE && age_ns <= SHORT_AGE_NS)
		r->hits++;
}
