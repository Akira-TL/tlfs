/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _TLFS_CORE_MODEL_H
#define _TLFS_CORE_MODEL_H

#include "behave.h"

#define TLFS_FILE_INPUTS 28
#define TLFS_DIR_INPUTS 26
#define TLFS_MAX_INPUTS TLFS_FILE_INPUTS
#define TLFS_HIDDEN 16

enum tlfs_verdict { TLFS_KEEP = -1, TLFS_NORMAL = 0, TLFS_SWITCH = 1 };

struct tlfs_net {
	unsigned int inputs;
	const s16 *w1;
	const s64 *b1;
	const s16 *w2;
	s64 b2;
	s64 on;
	s64 off;
};

#ifndef __KERNEL__
struct tlfs_float_net {
	const double *w1;
	const double *b1;
	const double *w2;
	double b2;
	double scale;
};

extern const struct tlfs_float_net tlfs_file_float;
extern const struct tlfs_float_net tlfs_dir_float;
#endif

extern const struct tlfs_net tlfs_file_net;
extern const struct tlfs_net tlfs_dir_net;

s32 tlfs_log_q4(u64 v);
void tlfs_file_inputs(const struct tlfs_file_behave *b, u64 size, u64 age_ns, s32 *x);
void tlfs_dir_inputs(const struct tlfs_dir_behave *b, u64 subdirs, u64 age_ns, s32 *x);
s64 tlfs_net_logit(const struct tlfs_net *n, const s32 *x);
enum tlfs_verdict tlfs_net_decide(const struct tlfs_net *n, const s32 *x);

#endif
