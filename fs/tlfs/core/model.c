// SPDX-License-Identifier: GPL-2.0
#include "model.h"

s32 tlfs_log_q4(u64 v)
{
	u64 x = v + 1;
	int n;

	if (!x)
		return 64 * 16;
	n = fls64(x) - 1;
	return n * 16 + (s32)((n >= 4 ? x >> (n - 4) : x << (4 - n)) & 15);
}

static s32 *put(s32 *x, const u16 *a, int n)
{
	int i;

	for (i = 0; i < n; i++)
		*x++ = tlfs_log_q4(a[i]);
	return x;
}

void tlfs_file_inputs(const struct tlfs_file_behave *b, u64 size, u64 age_ns, s32 *x)
{
	x = put(x, b->kinds, TLFS_WRITE_KINDS);
	x = put(x, b->sizes, TLFS_SIZE_BUCKETS);
	x = put(x, b->jumps, TLFS_JUMP_BUCKETS);
	x = put(x, b->gaps, TLFS_GAP_BUCKETS);
	x = put(x, &b->fsyncs, 1);
	x = put(x, &b->truncates, 1);
	x = put(x, &b->window_moves, 1);
	*x++ = tlfs_log_q4(size);
	*x = tlfs_log_q4(age_ns / 1000000);
}

void tlfs_dir_inputs(const struct tlfs_dir_behave *b, u64 subdirs, u64 age_ns, s32 *x)
{
	*x++ = b->net < 0 ? -tlfs_log_q4((u64)-(s64)b->net) : tlfs_log_q4((u64)b->net);
	x = put(x, b->made, TLFS_CHILD_KINDS);
	x = put(x, b->gone, TLFS_CHILD_KINDS);
	x = put(x, b->ages, TLFS_AGE_BUCKETS);
	x = put(x, b->gone_sizes, TLFS_GONE_SIZE_BUCKETS);
	x = put(x, b->renames, TLFS_RENAME_KINDS);
	x = put(x, b->gaps, TLFS_GAP_BUCKETS);
	x = put(x, &b->late, 1);
	x = put(x, &b->rewritten, 1);
	x = put(x, &b->churning, 1);
	x = put(x, &b->grew, 1);
	*x++ = tlfs_log_q4(subdirs);
	*x++ = !b->churning ? 0 : b->churning >= subdirs ? 256 : (s32)(b->churning * 256 / subdirs);
	*x = tlfs_log_q4(age_ns / 1000000);
}

s64 tlfs_net_logit(const struct tlfs_net *n, const s32 *x)
{
	s64 out = n->b2;
	unsigned int h, i;

	for (h = 0; h < TLFS_HIDDEN; h++) {
		const s16 *w = n->w1 + h * n->inputs;
		s64 acc = n->b1[h];

		for (i = 0; i < n->inputs; i++)
			acc += (s64)w[i] * x[i];
		if (acc > 0)
			out += n->w2[h] * acc;
	}
	return out;
}

enum tlfs_verdict tlfs_net_decide(const struct tlfs_net *n, const s32 *x)
{
	s64 logit = tlfs_net_logit(n, x);

	return logit > n->on ? TLFS_SWITCH : logit < n->off ? TLFS_NORMAL : TLFS_KEEP;
}
