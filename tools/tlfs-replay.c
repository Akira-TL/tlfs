// SPDX-License-Identifier: GPL-2.0
#include <glob.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../fs/tlfs/core/gate.h"
#include "../fs/tlfs/core/model.h"

#define SEC 1000000000ULL
#define FLIP_WINDOW (600 * SEC)
#define FLIP_MAX 2
#define TARGET_WRITES 8
#define HINDSIGHT_WRITES 64
#define HINDSIGHT_SIZE (1 << 20)
#define HINDSIGHT_CREATES 64
#define QUICK_DELETE (10 * SEC)
#define NOT_YET UINT64_MAX
#define OLD_AGE (86400 * SEC)

enum label { L_NONE, L_ROOT, L_SOURCE, L_BUILD, L_VM, L_DB, L_COUNT };
enum state { S_FULL, S_NO_HISTORY, S_IN_PLACE };
enum policy { P_NONE, P_RULES, P_ORACLE, P_MODEL, P_GATES };

static const char *const label_names[L_COUNT] = { "-", "root", "source", "build-output", "vm-image", "database" };

struct obj {
	u64 ino, parent, created_ns, size;
	u32 id;
	u8 dir, label, state, queued, by_model, frozen, dead, oracle;
	u32 next;
	struct tlfs_file_behave f;
	struct tlfs_dir_behave d;
	struct tlfs_rules rules;
	u64 flip_since, switched_ns, first_ns, effective_ns;
	u32 flips, nonappend, created, quick_deleted, subdirs;
	u64 events, covered;
	struct tlfs_gate_dir g;
	u8 g_on, pre;
	u32 na, nfiles, nsub, nfull;
};

struct replay {
	enum policy policy;
	const char *oracle;
	bool verbose, veto;
	FILE *features, *targets, *scores;
	const char *name;
	struct obj **objs;
	u32 n, room;
	u32 *builds;
	u32 nbuilds, broom;
	u32 *slots;
	u32 mask;
	u32 active, pending;
	bool ticking;
	u64 due, rows, events;
	u64 renamed_into;
	u64 vol_root;
	u64 *labels;
	u8 *label_of;
	u32 nlabels;
};

struct stats {
	u64 *root_ms, *file_ms;
	u32 roots, missed_roots, files, missed_files, wrong;
	double min_cover;
};

static void *grow(void *p, u32 *room, size_t size)
{
	*room = *room ? *room * 2 : 1024;
	p = realloc(p, *room * size);
	if (!p) {
		perror("realloc");
		exit(2);
	}
	return p;
}

static u32 hash(u64 ino, u32 mask)
{
	return (u32)((ino * 0x9e3779b97f4a7c15ULL) >> 32) & mask;
}

static void rehash(struct replay *r)
{
	u32 i;

	r->mask = r->mask ? r->mask * 2 + 1 : 4095;
	free(r->slots);
	r->slots = malloc((r->mask + 1) * sizeof(*r->slots));
	if (!r->slots)
		exit(2);
	memset(r->slots, 0xff, (r->mask + 1) * sizeof(*r->slots));
	for (i = 0; i < r->n; i++) {
		u32 s = hash(r->objs[i]->ino, r->mask);

		while (r->slots[s] != UINT32_MAX)
			s = (s + 1) & r->mask;
		r->slots[s] = i;
	}
}

static u8 own_label(const struct replay *r, u64 ino)
{
	u32 i;

	for (i = 0; i < r->nlabels; i++)
		if (r->labels[i] == ino)
			return r->label_of[i];
	return L_NONE;
}

static struct obj *obj(struct replay *r, u64 ino)
{
	u32 s = r->mask ? hash(ino, r->mask) : 0;
	struct obj *o;

	while (r->mask && r->slots[s] != UINT32_MAX) {
		if (r->objs[r->slots[s]]->ino == ino)
			return r->objs[r->slots[s]];
		s = (s + 1) & r->mask;
	}
	if (r->n == r->room)
		r->objs = grow(r->objs, &r->room, sizeof(*r->objs));
	o = calloc(1, sizeof(*o));
	if (!o)
		exit(2);
	r->objs[r->n] = o;
	o->id = r->n;
	o->ino = ino;
	o->label = own_label(r, ino);
	if (o->label == L_BUILD) {
		if (r->nbuilds == r->broom)
			r->builds = grow(r->builds, &r->broom, sizeof(*r->builds));
		r->builds[r->nbuilds++] = o->id;
	}
	o->switched_ns = o->first_ns = o->effective_ns = NOT_YET;
	r->n++;
	if (r->n * 2 > r->mask)
		rehash(r);
	else
		r->slots[s] = r->n - 1;
	return o;
}

static struct obj *up(struct replay *r, const struct obj *o)
{
	return o->parent && o->parent != o->ino ? obj(r, o->parent) : NULL;
}

static u8 label(struct replay *r, struct obj *o)
{
	int depth = 0;

	for (; o && depth < 256; o = up(r, o), depth++)
		if (o->label != L_NONE)
			return o->label;
	return L_ROOT;
}

static bool switched_above(struct replay *r, struct obj *o)
{
	int depth = 0;

	for (; o && depth < 256; o = up(r, o), depth++)
		if (o->state != S_FULL)
			return true;
	return false;
}

static void mark_roots(struct replay *r, struct obj *x, u64 now)
{
	u32 i;

	for (i = 0; i < r->nbuilds; i++) {
		struct obj *o = r->objs[r->builds[i]];
		int depth = 0;
		struct obj *a;

		if (o->effective_ns != NOT_YET)
			continue;
		for (a = o; a && a != x && depth < 256; a = up(r, a), depth++)
			;
		if (a == x)
			o->effective_ns = now;
	}
}

static u64 born(const struct obj *o)
{
	return o->pre ? 0 : o->created_ns;
}

static bool full(const struct obj *o)
{
	return o->nfiles || o->nsub;
}

static struct tlfs_gate_dir *gate(struct obj *d, u64 now)
{
	if (!d->g_on) {
		tlfs_gate_dir_init(&d->g, now, d->nfiles + d->nfull);
		d->g_on = 1;
	}
	return &d->g;
}

static void prove(struct replay *r, struct obj *d, u64 now, int delta)
{
	int depth = 0;

	for (; d && depth < 256; d = up(r, d), depth++)
		gate(d, now)->tree_proof += delta;
}

static void fullness(struct replay *r, struct obj *d, bool was, u64 now)
{
	struct obj *p = up(r, d);
	int delta = full(d) - was;

	if (!delta || !p || d->state != S_FULL)
		return;
	p->nfull += delta;
	tlfs_gate_add(gate(p, now), TLFS_GATE_SUBDIR, born(d), now, delta);
}

static void file_in(struct replay *r, struct obj *d, struct obj *f, u64 now, int delta)
{
	bool was = full(d);

	d->nfiles += delta;
	if (f->na >= TLFS_GATE_DIR_PROOF) {
		gate(d, now)->proof += delta;
		prove(r, d, now, delta);
	} else if (!f->na) {
		tlfs_gate_add(gate(d, now), TLFS_GATE_FILE, born(f), now, delta);
	}
	fullness(r, d, was, now);
}

static void dir_in(struct replay *r, struct obj *d, struct obj *s, u64 now, int delta)
{
	bool was = full(d);

	d->nsub += delta;
	if (s->state != S_FULL) {
		gate(d, now)->switched += delta;
	} else if (full(s)) {
		d->nfull += delta;
		tlfs_gate_add(gate(d, now), TLFS_GATE_SUBDIR, born(s), now, delta);
	}
	if (s->g_on && s->g.tree_proof)
		prove(r, d, now, delta * (int)s->g.tree_proof);
	fullness(r, d, was, now);
}

static void set_state(struct replay *r, struct obj *o, u8 state, u64 now)
{
	struct obj *p = up(r, o);

	if (o->state == state)
		return;
	if (r->policy == P_GATES && o->dir && p) {
		if (full(o)) {
			p->nfull--;
			tlfs_gate_add(gate(p, now), TLFS_GATE_SUBDIR, born(o), now, -1);
		}
		gate(p, now)->switched++;
	}
	if (o->dir && p) {
		p->d.churning += state != S_FULL ? 1 : o->state != S_FULL ? -1 : 0;
		if (r->ticking && !p->queued) {
			p->queued = 1;
			p->next = r->pending;
			r->pending = p->id;
		}
	}
	if (r->verbose)
		printf("  %" PRIu64 " ms: %s %" PRIu64 " (%s, parent %" PRIu64 ", %u subdirs, %u churning) -> %u\n",
		       now / 1000000, o->dir ? "dir" : "file", o->ino, label_names[label(r, o)], o->parent, o->subdirs,
		       o->d.churning, state);
	o->state = state;
	if (state != S_FULL && o->switched_ns == NOT_YET)
		o->switched_ns = now;
	if (state != S_FULL)
		mark_roots(r, o, now);
}

static u64 age(const struct obj *o, u64 now)
{
	return o->created_ns ? now - o->created_ns : OLD_AGE;
}

static void inputs(const struct obj *o, u64 now, s32 *x)
{
	if (o->dir)
		tlfs_dir_inputs(&o->d, o->subdirs, age(o, now), x);
	else
		tlfs_file_inputs(&o->f, o->size, age(o, now), x);
}

static int next_verdict(struct replay *r, const struct obj *o, u64 now)
{
	s32 x[TLFS_MAX_INPUTS];

	const struct tlfs_net *net = o->dir ? &tlfs_dir_net : &tlfs_file_net;
	int i;

	if (r->policy == P_ORACLE)
		return o->oracle;
	inputs(o, now, x);
	if (r->scores) {
		fprintf(r->scores, "%s\t%" PRIu64 "\t%" PRIu64 "\t%c\t%u\t%.2f\t%.2f\t%.2f", r->name, now / 1000000, o->ino,
			o->dir ? 'd' : 'f', o->state, (double)tlfs_net_logit(net, x), (double)net->on, (double)net->off);
		for (i = 0; i < (int)net->inputs; i++)
			fprintf(r->scores, "\t%d", x[i]);
		fputc('\n', r->scores);
	}
	return tlfs_net_decide(net, x);
}

static void verdict(struct replay *r, struct obj *o, u64 now)
{
	int v = next_verdict(r, o, now);
	u8 want;

	if (v == TLFS_KEEP)
		return;
	want = v == TLFS_NORMAL ? S_FULL : o->dir ? S_NO_HISTORY : S_IN_PLACE;
	if (o->frozen || want == o->state || (want == S_FULL && !o->by_model))
		return;
	if (now > o->flip_since + FLIP_WINDOW) {
		o->flip_since = now;
		o->flips = 0;
	}
	if (++o->flips > FLIP_MAX) {
		o->frozen = 1;
		return;
	}
	o->by_model = 1;
	set_state(r, o, want, now);
}

static void feature_row(struct replay *r, const struct obj *o, u64 now)
{
	s32 x[TLFS_MAX_INPUTS];
	int i, n = o->dir ? TLFS_DIR_INPUTS : TLFS_FILE_INPUTS;

	inputs(o, now, x);
	fprintf(r->features, "%s\t%" PRIu64 "\t%" PRIu64 "\t%c", r->name, now / 1000000, o->ino, o->dir ? 'd' : 'f');
	for (i = 0; i < n; i++)
		fprintf(r->features, "\t%d", x[i]);
	fputc('\n', r->features);
}

static bool agrees(struct replay *r, const struct obj *o, u64 now)
{
	s32 x[TLFS_MAX_INPUTS];

	if (!r->veto)
		return true;
	inputs(o, now, x);
	return tlfs_net_decide(o->dir ? &tlfs_dir_net : &tlfs_file_net, x) == TLFS_SWITCH;
}

static void judge(struct replay *r, struct obj *o, u64 now)
{
	enum tlfs_gate_verdict v;
	u8 want;

	if (o->dir) {
		if (o->state == S_FULL && o->ino != r->vol_root && tlfs_gate_ready(gate(o, now), now) &&
		    agrees(r, o, now))
			set_state(r, o, S_NO_HISTORY, now);
		return;
	}
	v = tlfs_gate_file(o->na);
	if (v != TLFS_GATE_KEEP && !agrees(r, o, now))
		return;
	want = v == TLFS_GATE_IN_PLACE_FILE ? S_IN_PLACE : v == TLFS_GATE_NO_HISTORY ? S_NO_HISTORY : S_FULL;
	if (want != S_FULL && want != o->state)
		set_state(r, o, want, now);
}

static void tick(struct replay *r, u64 now)
{
	r->pending = r->active;
	r->active = UINT32_MAX;
	r->due = 0;
	r->ticking = true;
	while (r->pending != UINT32_MAX) {
		struct obj *o = r->objs[r->pending];

		r->pending = o->next;
		o->queued = 0;
		r->rows++;
		if (r->features)
			feature_row(r, o, now);
		if (r->policy == P_ORACLE || r->policy == P_MODEL)
			verdict(r, o, now);
		else if (r->policy == P_GATES)
			judge(r, o, now);
		if (o->dir)
			tlfs_dir_tick(&o->d);
		else
			tlfs_file_tick(&o->f);
	}
	r->ticking = false;
}

static void activate(struct replay *r, struct obj *o, u64 now)
{
	if (o->queued)
		return;
	o->queued = 1;
	if (r->active == UINT32_MAX)
		r->due = now + SEC;
	o->next = r->active;
	r->active = o->id;
}

static void count_event(struct replay *r, struct obj *dir, struct obj *file, u64 now, bool churn)
{
	bool covered = file && file->state != S_FULL;
	struct obj *a = dir;
	int depth = 0;

	for (; a && depth < 256; a = up(r, a), depth++) {
		covered |= a->state != S_FULL;
		if (a->label == L_BUILD) {
			if (churn && a->first_ns == NOT_YET)
				a->first_ns = now;
			if (a->first_ns != NOT_YET) {
				a->events++;
				a->covered += covered || switched_above(r, up(r, a));
			}
			return;
		}
		if (a->label != L_NONE)
			return;
	}
}

static bool rules_on(const struct replay *r)
{
	return r->policy == P_RULES;
}

static bool made(struct replay *r, struct obj *o, struct obj *p, u64 now, bool dir)
{
	p->subdirs += dir;
	o->dir = dir;
	o->created_ns = now;
	p->dir = 1;
	p->created++;
	if (rules_on(r) && !dir && !switched_above(r, p) && tlfs_rule_created(&p->rules))
		set_state(r, p, S_NO_HISTORY, now);
	return tlfs_dir_made(&p->d, now, dir ? TLFS_CHILD_DIR : TLFS_CHILD_FILE);
}

static bool gone(struct replay *r, struct obj *o, struct obj *p, u64 now, u64 size, bool dir, bool overwritten)
{
	u64 age = o->created_ns ? now - o->created_ns : UINT64_MAX;

	o->dead = 1;
	p->dir = 1;
	p->subdirs -= o->dir && p->subdirs;
	if (o->created_ns && age <= QUICK_DELETE)
		p->quick_deleted++;
	if (rules_on(r) && !dir && !overwritten && !switched_above(r, p))
		tlfs_rule_removed(&p->rules, age, size);
	return tlfs_dir_gone(&p->d, now, dir ? TLFS_CHILD_DIR : TLFS_CHILD_FILE, age, size);
}

static void written(struct replay *r, struct obj *o, struct obj *p, u64 now, u64 off, u64 len, u64 size)
{
	enum tlfs_write_kind k = tlfs_write_kind(&o->f, off, len, size);
	unsigned int told;

	if (k != TLFS_WRITE_APPEND && k != TLFS_WRITE_EXTEND && !o->nonappend++)
		o->first_ns = now;
	told = tlfs_file_write(&o->f, now, off, len, size, age(o, now));
	o->size = off + len > size ? off + len : size;
	if (told && p) {
		tlfs_dir_shapes(&p->d, told);
		activate(r, p, now);
	}
	if (rules_on(r) && tlfs_rule_scattered(&o->rules, off, len, size) && !switched_above(r, o) &&
	    tlfs_rule_random(&o->rules, now, size))
		set_state(r, o, S_NO_HISTORY, now);
}

static void proven(struct replay *r, struct obj *o, struct obj *p, u64 now)
{
	struct obj *a;
	int depth = 0;

	if (o->na < UINT32_MAX)
		o->na++;
	if (o->na == 1)
		tlfs_gate_add(gate(p, now), TLFS_GATE_FILE, born(o), now, -1);
	if (o->na != TLFS_GATE_DIR_PROOF)
		return;
	p->g.proof++;
	prove(r, p, now, 1);
	for (a = p; a && depth < 256; a = up(r, a), depth++)
		activate(r, a, now);
}

static void truncated(struct obj *o, u64 now, u64 size)
{
	tlfs_file_truncate(&o->f, now);
	o->size = size;
}

static u64 parse_ns(const char *s)
{
	char *dot;
	u64 sec = strtoull(s, &dot, 10), frac = 0;
	int digits = 0;

	if (*dot == '.')
		for (dot++; *dot >= '0' && *dot <= '9'; dot++, digits++)
			frac = frac * 10 + (u64)(*dot - '0');
	for (; digits < 9; digits++)
		frac *= 10;
	return sec * SEC + frac;
}

static void event(struct replay *r, const char *line)
{
	char ts[32], kind[16];
	u64 ino, parent, len, size, now;
	s64 off;
	struct obj *o, *p, *old;
	bool burst = false;
	u64 renamed_into = r->renamed_into;

	if (sscanf(line, "%31s dev %*s ino %" SCNu64 " parent %" SCNu64 " %15s off %" SCNd64 " len %" SCNu64
		   " size %" SCNu64, ts, &ino, &parent, kind, &off, &len, &size) != 7)
		return;
	now = parse_ns(ts);
	while (r->due && now >= r->due)
		tick(r, r->due);
	r->events++;
	r->renamed_into = 0;
	o = obj(r, ino);
	o->parent = parent;
	p = obj(r, parent);
	if (r->policy == P_GATES)
		gate(p, now);
	if (!strcmp(kind, "create") || !strcmp(kind, "mkdir")) {
		burst = made(r, o, p, now, kind[0] == 'm');
		if (r->policy == P_GATES && kind[0] == 'm')
			gate(o, now);
		if (r->policy == P_GATES)
			(o->dir ? dir_in : file_in)(r, p, o, now, 1);
		activate(r, p, now);
		count_event(r, p, NULL, now, false);
	} else if (!strcmp(kind, "delete") || !strcmp(kind, "rmdir")) {
		if (r->policy == P_GATES)
			(o->dir ? dir_in : file_in)(r, p, o, now, -1);
		burst = gone(r, o, p, now, size, kind[0] == 'r', renamed_into == parent);
		activate(r, p, now);
		count_event(r, p, NULL, now, true);
	} else if (!strcmp(kind, "rename")) {
		old = obj(r, (u64)off);
		p = obj(r, parent);
		if (r->policy == P_GATES) {
			(o->dir ? dir_in : file_in)(r, old, o, now, -1);
			(o->dir ? dir_in : file_in)(r, p, o, now, 1);
		}
		if (o->dir && old != p) {
			old->subdirs -= old->subdirs > 0;
			p->subdirs++;
		}
		tlfs_dir_renamed(&old->d, now, old == p ? TLFS_RENAME_WITHIN : TLFS_RENAME_OUT);
		activate(r, old, now);
		if (old != p) {
			tlfs_dir_renamed(&p->d, now, TLFS_RENAME_IN);
			activate(r, p, now);
		}
		count_event(r, p, NULL, now, true);
		r->renamed_into = parent;
	} else {
		if (!strcmp(kind, "write"))
			written(r, o, p, now, (u64)off, len, size);
		if (r->policy == P_GATES && !strcmp(kind, "write") && (u64)off != size)
			proven(r, o, p, now);
		else if (!strcmp(kind, "fsync"))
			tlfs_file_fsync(&o->f, now);
		else
			truncated(o, now, (u64)off);
		activate(r, o, now);
		count_event(r, p, o, now, false);
	}
	if (burst)
		tick(r, now);
}

static void load_labels(struct replay *r, const char *path)
{
	FILE *f = fopen(path, "r");
	char name[32];
	u64 ino;
	u32 room = 0;
	int l;

	r->nlabels = 0;
	r->vol_root = 0;
	while (f && fscanf(f, "%" SCNu64 " %31s", &ino, name) == 2) {
		for (l = L_ROOT; l < L_COUNT && strcmp(name, label_names[l]); l++)
			;
		if (l == L_COUNT)
			continue;
		if (r->nlabels == room) {
			u32 lroom = room;

			r->labels = grow(r->labels, &room, sizeof(*r->labels));
			r->label_of = grow(r->label_of, &lroom, 1);
		}
		r->labels[r->nlabels] = ino;
		r->label_of[r->nlabels++] = (u8)l;
		if (l == L_ROOT)
			r->vol_root = ino;
	}
	if (f)
		fclose(f);
}

static void load_oracle(struct replay *r)
{
	FILE *f = fopen(r->oracle, "r");
	char workload[256], type[4], label[32];
	u64 ino;
	int t;

	if (!f) {
		perror(r->oracle);
		exit(2);
	}
	while (fscanf(f, "%255s %" SCNu64 " %3s %31s %d", workload, &ino, type, label, &t) == 5)
		if (!strcmp(workload, r->name))
			obj(r, ino)->oracle = (u8)t;
	fclose(f);
}

static void count_tree(struct replay *r)
{
	u32 i;

	for (i = 0; i < r->n; i++) {
		struct obj *o = r->objs[i], *p = o->pre ? up(r, o) : NULL;

		if (p && o->dir)
			p->nsub++;
		else if (p)
			p->nfiles++;
	}
	for (i = 0; i < r->n; i++) {
		struct obj *o = r->objs[i], *p = o->pre ? up(r, o) : NULL;

		if (p && o->dir && full(o))
			p->nfull++;
	}
}

static void load_tree(struct replay *r, const char *path)
{
	char cmd[4300], line[64];
	u64 ino, parent;
	FILE *in;

	snprintf(cmd, sizeof(cmd), "gzip -dc '%s' 2>/dev/null", path);
	in = popen(cmd, "r");
	while (in && fgets(line, sizeof(line), in))
		if (sscanf(line, "%" SCNu64 " %" SCNu64, &ino, &parent) == 2) {
			struct obj *o = obj(r, ino);

			o->parent = parent;
			o->pre = 1;
			if (r->policy == P_GATES)
				obj(r, parent)->dir = 1;
		}
	if (in)
		pclose(in);
	if (r->policy == P_GATES)
		count_tree(r);
}

static bool target(struct replay *r, struct obj *o)
{
	u8 l = label(r, o);

	if (o->dir)
		return l == L_BUILD || (l == L_ROOT && o->created >= HINDSIGHT_CREATES && o->quick_deleted * 2 >= o->created);
	return ((l == L_DB || l == L_VM) && o->nonappend >= TARGET_WRITES) ||
	       (l == L_ROOT && o->nonappend >= HINDSIGHT_WRITES && o->size >= HINDSIGHT_SIZE);
}

static void push(u64 **a, u32 *n, u64 v)
{
	u64 *p = realloc(*a, (*n + 1) * sizeof(**a));

	if (!p)
		exit(2);
	*a = p;
	p[(*n)++] = v;
}

static u64 since(u64 then, u64 start)
{
	return then > start ? (then - start) / 1000000 : 0;
}

static int cmp_u64(const void *a, const void *b)
{
	u64 x = *(const u64 *)a, y = *(const u64 *)b;

	return x < y ? -1 : x > y;
}

static void summary(const char *what, u64 *ms, u32 n, u32 missed)
{
	qsort(ms, n, sizeof(*ms), cmp_u64);
	printf("%s: %u recognised, %u missed", what, n, missed);
	if (n)
		printf(", median %" PRIu64 " ms, max %" PRIu64 " ms", ms[n / 2], ms[n - 1]);
	printf("\n");
}

static void report(struct replay *r, struct stats *s)
{
	u32 files = s->files, missed = s->missed_files;
	u64 events = 0, covered = 0;
	u32 i, by[L_COUNT] = { 0 };

	printf("%s: %" PRIu64 " events, %" PRIu64 " rows\n", r->name, r->events, r->rows);
	for (i = 0; i < r->n; i++) {
		struct obj *o = r->objs[i];
		u8 l = label(r, o);

		if (r->targets)
			fprintf(r->targets, "%s\t%" PRIu64 "\t%c\t%s\t%d\n", r->name, o->ino, o->dir ? 'd' : 'f',
				label_names[l], target(r, o));
		if (o->switched_ns != NOT_YET)
			by[l]++;
		if (o->switched_ns != NOT_YET && l == L_SOURCE) {
			s->wrong++;
			printf("  wrong: %s %" PRIu64 " switched to %s\n", o->dir ? "dir" : "file", o->ino,
			       o->state == S_IN_PLACE ? "in-place" : "no-history");
		}
		if (o->label == L_BUILD && o->events) {
			double cover = 100.0 * (double)o->covered / (double)o->events;

			events += o->events;
			covered += o->covered;
			if (o->first_ns == NOT_YET) {
				printf("  build root %" PRIu64 ": no churn, %" PRIu64 " events\n", o->ino, o->events);
			} else if (o->effective_ns == NOT_YET) {
				s->missed_roots++;
				printf("  build root %" PRIu64 ": missed, %" PRIu64 " events\n", o->ino, o->events);
			} else {
				u64 ms = since(o->effective_ns, o->first_ns);

				push(&s->root_ms, &s->roots, ms);
				printf("  build root %" PRIu64 ": %" PRIu64 " ms after its first event, %.1f%% of %" PRIu64
				       " events in switched directories\n", o->ino, ms, cover, o->events);
			}
		}
		if (!o->dir && (l == L_DB || l == L_VM) && o->nonappend >= TARGET_WRITES) {
			if (o->state == S_IN_PLACE && o->switched_ns != NOT_YET)
				push(&s->file_ms, &s->files, since(o->switched_ns, o->first_ns));
			else
				s->missed_files++;
		}
	}
	if (events) {
		double cover = 100.0 * (double)covered / (double)events;

		printf("  build events in switched directories: %.1f%% of %" PRIu64 "\n", cover, events);
		if (cover < s->min_cover)
			s->min_cover = cover;
	}
	if (s->files + s->missed_files > files + missed)
		summary("  database and VM files in-place", s->file_ms + files, s->files - files,
			s->missed_files - missed);
	printf("  switched by label: source %u, build-output %u, database %u, vm-image %u, other %u\n", by[L_SOURCE],
	       by[L_BUILD], by[L_DB], by[L_VM], by[L_ROOT]);
}

static void replay_one(struct replay *r, const char *trace, struct stats *s)
{
	char cmd[4200], line[512], labels[4200], tree[4200];
	size_t len = strlen(trace) - strlen(".trace.gz");
	const char *base = strrchr(trace, '/');
	FILE *in;

	snprintf(labels, sizeof(labels), "%.*s.labels", (int)len, trace);
	snprintf(tree, sizeof(tree), "%.*s.tree.gz", (int)len, trace);
	snprintf(cmd, sizeof(cmd), "gzip -dc '%s'", trace);
	load_labels(r, labels);
	r->name = strndup(base ? base + 1 : trace, len - (size_t)(base ? base + 1 - trace : 0));
	for (; r->n; r->n--)
		free(r->objs[r->n - 1]);
	r->nbuilds = 0;
	r->mask = 0;
	r->active = UINT32_MAX;
	r->due = r->rows = r->events = 0;
	load_tree(r, tree);
	if (r->policy == P_ORACLE)
		load_oracle(r);
	in = popen(cmd, "r");
	if (!in) {
		perror(cmd);
		exit(2);
	}
	while (fgets(line, sizeof(line), in))
		event(r, line);
	pclose(in);
	if (r->due)
		tick(r, r->due);
	report(r, s);
}

static int usage(void)
{
	fprintf(stderr, "usage: tlfs-replay [-v] [-p none|rules|model|gates|gates+model|TARGETS] [-f features.tsv] "
			"[-s scores.tsv] [-t targets.tsv] DATASET-DIR\n");
	return 2;
}

int main(int argc, char **argv)
{
	struct replay r = { .policy = P_RULES };
	struct stats s = { .min_cover = 100.0 };
	char pattern[4096];
	glob_t g;
	size_t i;
	int a;

	for (a = 1; a < argc && !strcmp(argv[a], "-v"); a++)
		r.verbose = true;
	for (; a + 1 < argc && argv[a][0] == '-'; a += 2) {
		if (!strcmp(argv[a], "-p") && !strcmp(argv[a + 1], "none"))
			r.policy = P_NONE;
		else if (!strcmp(argv[a], "-p") && !strcmp(argv[a + 1], "model"))
			r.policy = P_MODEL;
		else if (!strcmp(argv[a], "-p") && !strcmp(argv[a + 1], "gates"))
			r.policy = P_GATES;
		else if (!strcmp(argv[a], "-p") && !strcmp(argv[a + 1], "gates+model"))
			r.policy = P_GATES, r.veto = true;
		else if (!strcmp(argv[a], "-p") && strcmp(argv[a + 1], "rules"))
			r.policy = P_ORACLE, r.oracle = argv[a + 1];
		else if (!strcmp(argv[a], "-f"))
			r.features = fopen(argv[a + 1], "w");
		else if (!strcmp(argv[a], "-s"))
			r.scores = fopen(argv[a + 1], "w");
		else if (!strcmp(argv[a], "-t"))
			r.targets = fopen(argv[a + 1], "w");
		else if (strcmp(argv[a], "-p"))
			return usage();
	}
	if (a + 1 != argc)
		return usage();
	snprintf(pattern, sizeof(pattern), "%s/*.trace.gz", argv[a]);
	if (glob(pattern, 0, NULL, &g))
		return usage();
	for (i = 0; i < g.gl_pathc; i++)
		replay_one(&r, g.gl_pathv[i], &s);
	printf("== all\nwrong switches of source: %u\n", s.wrong);
	summary("build output roots", s.root_ms, s.roots, s.missed_roots);
	printf("lowest per-workload share of build events in switched directories: %.1f%%\n", s.min_cover);
	summary("database and VM files in-place", s.file_ms, s.files, s.missed_files);
	globfree(&g);
	return 0;
}
