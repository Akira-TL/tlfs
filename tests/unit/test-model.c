// SPDX-License-Identifier: GPL-2.0
#include <assert.h>
#include <math.h>
#include <stdio.h>

#include "../../fs/tlfs/core/model.h"

static double float_logit(const struct tlfs_float_net *f, unsigned int inputs, const s32 *x)
{
	double out = f->b2;
	unsigned int h, i;

	for (h = 0; h < TLFS_HIDDEN; h++) {
		double acc = f->b1[h];

		for (i = 0; i < inputs; i++)
			acc += f->w1[h * inputs + i] * x[i];
		if (acc > 0)
			out += f->w2[h] * acc;
	}
	return out;
}

static void matches_float(const struct tlfs_net *n, const struct tlfs_float_net *f, unsigned int seed)
{
	double worst = 0;
	s32 x[TLFS_MAX_INPUTS];
	unsigned int k, i;

	for (k = 0; k < 2000; k++) {
		for (i = 0; i < n->inputs; i++) {
			seed = seed * 1103515245 + 12345;
			x[i] = (s32)((seed >> 16) % 4 ? 0 : (seed >> 8) % 400);
		}
		double want = float_logit(f, n->inputs, x);

		worst = fmax(worst, fabs((double)tlfs_net_logit(n, x) / f->scale - want) / (1 + fabs(want)));
	}
	printf("test-model: %u inputs, worst logit error %.4f of the logit\n", n->inputs, worst);
	assert(worst < 0.01);
}

static void log_scale(void)
{
	assert(tlfs_log_q4(0) == 0);
	assert(tlfs_log_q4(1) == 16);
	assert(tlfs_log_q4(2) == 16 + 8);
	assert(tlfs_log_q4(3) == 32);
	assert(tlfs_log_q4(1023) == 160);
	assert(tlfs_log_q4(~0ULL) == 1024);
}

int main(void)
{
	size_t bytes = sizeof(s16) * TLFS_HIDDEN * (TLFS_FILE_INPUTS + TLFS_DIR_INPUTS + 2) + sizeof(s64) * 2 * TLFS_HIDDEN;

	log_scale();
	matches_float(&tlfs_file_net, &tlfs_file_float, 1);
	matches_float(&tlfs_dir_net, &tlfs_dir_float, 2);
	assert(bytes <= 16 << 10);
	printf("test-model: weights %zu bytes, all passed\n", bytes);
	return 0;
}
