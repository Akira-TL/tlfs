// SPDX-License-Identifier: GPL-2.0
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "space.h"

#define CHUNK_PAGES 256

static void *must_alloc(void *p)
{
	if (!p) {
		fprintf(stderr, "fsck.tlfs: out of memory\n");
		exit(2);
	}
	return p;
}

static int by_first(const void *a, const void *b)
{
	u64 x = le64_to_cpu(((const struct tlfs_intent_range *)a)->first);
	u64 y = le64_to_cpu(((const struct tlfs_intent_range *)b)->first);

	return x < y ? -1 : x > y;
}

static void load_intent(struct space *s)
{
	u8 block[TLFS_BLOCK_SIZE];

	for (u64 i = 0; i < TLFS_INTENT_BLOCKS; i++) {
		const struct tlfs_intent *in = (const struct tlfs_intent *)block;
		u32 n;

		if (read_block(s->fd, TLFS_INTENT(s->rc_pages) + i, block) ||
		    !tlfs_intent_valid(block, s->fsid, s->committed + 1))
			continue;
		if (le32_to_cpu(in->flags) & TLFS_INTENT_ALL)
			s->all_suspect = true;
		n = le32_to_cpu(in->nranges);
		s->suspect = must_alloc(realloc(s->suspect, (s->nsuspect + n) * sizeof(*s->suspect)));
		memcpy(s->suspect + s->nsuspect, in->range, n * sizeof(*s->suspect));
		s->nsuspect += n;
	}
	sort_items(s->suspect, s->nsuspect, sizeof(*s->suspect), by_first);
}

int space_init(struct space *s, int fd, const struct tlfs_super *sb)
{
	memset(s, 0, sizeof(*s));
	s->fd = fd;
	s->total = le64_to_cpu(sb->total_blocks);
	s->rc_pages = le64_to_cpu(sb->rc_pages);
	s->data_start = TLFS_DATA_START(s->rc_pages);
	s->committed = le64_to_cpu(sb->generation);
	s->fsid = tlfs_fsid(sb);
	load_intent(s);
	if (!tlfs_rc_map_load(read_raw, &s->fd, sb, s->fsid, &s->rc_map))
		return 0;
	s->rc_map.pages = s->rc_map.base;
	return -EUCLEAN;
}

void space_free(struct space *s)
{
	free(s->refs);
	free(s->seen);
	free(s->suspect);
	tlfs_rc_map_free(&s->rc_map);
}

void space_add(struct space *s, u64 start, u64 count)
{
	if (s->nrefs == s->cap) {
		s->cap = s->cap ? s->cap * 2 : 1024;
		s->refs = must_alloc(realloc(s->refs, s->cap * sizeof(*s->refs)));
	}
	s->refs[s->nrefs++] = (struct space_ref){ start, count };
	s->sorted = false;
}

static size_t slot_of(u64 key, size_t cap)
{
	return (size_t)((key * 0x9e3779b97f4a7c15ULL) & (cap - 1));
}

bool space_first_visit(struct space *s, u64 bnr)
{
	size_t i;

	if (2 * (s->seen_n + 1) > s->seen_cap) {
		size_t old = s->seen_cap;
		u64 *was = s->seen;

		s->seen_cap = old ? old * 2 : 1024;
		s->seen = must_alloc(calloc(s->seen_cap, sizeof(u64)));
		for (size_t k = 0; k < old; k++)
			for (i = slot_of(was[k], s->seen_cap); was[k]; i = (i + 1) & (s->seen_cap - 1))
				if (!s->seen[i]) {
					s->seen[i] = was[k];
					break;
				}
		free(was);
	}
	for (i = slot_of(bnr, s->seen_cap); s->seen[i]; i = (i + 1) & (s->seen_cap - 1))
		if (s->seen[i] == bnr)
			return false;
	s->seen[i] = bnr;
	s->seen_n++;
	return true;
}

static int by_start(const void *a, const void *b)
{
	const struct space_ref *x = a, *y = b;

	return x->start < y->start ? -1 : x->start > y->start;
}

static void sort_refs(struct space *s)
{
	if (!s->sorted)
		sort_items(s->refs, s->nrefs, sizeof(*s->refs), by_start);
	s->sorted = true;
}

static bool suspect(struct space *s, u64 page)
{
	return s->all_suspect || tlfs_ranges_have(s->suspect, s->nsuspect, page);
}

static int choose(struct space *s, const u8 *slots, u64 page)
{
	bool rewrite;

	return tlfs_rc_choose(slots, slots + TLFS_BLOCK_SIZE, page, s->fsid, s->committed, suspect(s, page),
			      s->committed + 1, &rewrite);
}

int space_stored(struct space *s, u64 bnr, u32 *count)
{
	u8 slots[2 * TLFS_BLOCK_SIZE];
	u64 page = bnr / TLFS_RC_PER_PAGE;
	int r;

	if (read_block(s->fd, tlfs_rc_slot(&s->rc_map, page, 0), slots) ||
	    read_block(s->fd, tlfs_rc_slot(&s->rc_map, page, 1), slots + TLFS_BLOCK_SIZE))
		return -EIO;
	r = choose(s, slots, page);
	if (r < 0)
		return r;
	*count = r == TLFS_RC_EMPTY ? 0 :
		 le32_to_cpu(((const struct tlfs_rc_page *)(slots + r * TLFS_BLOCK_SIZE))->count[bnr % TLFS_RC_PER_PAGE]);
	return 0;
}

bool space_referenced(struct space *s, u64 bnr)
{
	sort_refs(s);
	for (size_t i = 0; i < s->nrefs && s->refs[i].start <= bnr; i++)
		if (bnr < s->refs[i].start + s->refs[i].count)
			return true;
	return false;
}

struct sweep {
	size_t next;
	size_t *active;
	size_t nactive;
	size_t cap;
};

static void expected(struct space *s, struct sweep *w, u64 first, u64 n, u32 *want)
{
	size_t keep = 0;

	for (u64 i = 0; i < n; i++)
		want[i] = first + i < s->data_start || tlfs_rc_region_block(&s->rc_map, first + i) ? 1 : 0;
	while (w->next < s->nrefs && s->refs[w->next].start < first + n) {
		if (w->nactive == w->cap) {
			w->cap = w->cap ? w->cap * 2 : 64;
			w->active = must_alloc(realloc(w->active, w->cap * sizeof(*w->active)));
		}
		w->active[w->nactive++] = w->next++;
	}
	for (size_t k = 0; k < w->nactive; k++) {
		const struct space_ref *r = &s->refs[w->active[k]];
		u64 lo = r->start > first ? r->start : first;
		u64 hi = r->start + r->count < first + n ? r->start + r->count : first + n;

		for (u64 b = lo; b < hi; b++)
			want[b - first]++;
		if (r->start + r->count > first + n)
			w->active[keep++] = w->active[k];
	}
	w->nactive = keep;
}

u64 space_compare(struct space *s, space_report report, void *ctx)
{
	u8 *buf = must_alloc(malloc((size_t)CHUNK_PAGES * 2 * TLFS_BLOCK_SIZE));
	struct sweep w = { 0 };
	u32 want[TLFS_RC_PER_PAGE];
	char what[96];
	u64 free_blocks = 0;

	sort_refs(s);
	for (u64 p0 = 0, pages; p0 < s->rc_map.pages; p0 += pages) {
		ssize_t bytes;

		pages = tlfs_rc_run(&s->rc_map, p0) < CHUNK_PAGES ? tlfs_rc_run(&s->rc_map, p0) : CHUNK_PAGES;
		bytes = (ssize_t)(pages * 2 * TLFS_BLOCK_SIZE);
		if (pread(s->fd, buf, bytes, (off_t)tlfs_rc_slot(&s->rc_map, p0, 0) * TLFS_BLOCK_SIZE) != bytes)
			memset(buf, 0, bytes);
		for (u64 p = p0; p < p0 + pages; p++) {
			const u8 *slots = buf + (p - p0) * 2 * TLFS_BLOCK_SIZE;
			u64 first = p * TLFS_RC_PER_PAGE;
			u64 n = s->total - first < TLFS_RC_PER_PAGE ? s->total - first : TLFS_RC_PER_PAGE;
			int r = choose(s, slots, p);
			const struct tlfs_rc_page *page = r >= 0 && r != TLFS_RC_EMPTY ?
				(const struct tlfs_rc_page *)(slots + r * TLFS_BLOCK_SIZE) : NULL;

			expected(s, &w, first, n, want);
			if (r < 0) {
				report(ctx, tlfs_rc_slot(&s->rc_map, p, 0), "no valid copy of refcount page");
				continue;
			}
			for (u64 i = 0; i < n; i++) {
				u32 have = page ? le32_to_cpu(page->count[i]) : 0;

				if (!have && first + i >= s->data_start)
					free_blocks++;
				if (have == want[i])
					continue;
				snprintf(what, sizeof(what), "refcount %u but %u reference(s)%s", have, want[i],
					 want[i] ? "" : " (leaked)");
				report(ctx, first + i, what);
			}
		}
	}
	free(w.active);
	free(buf);
	return free_blocks;
}

void space_counts(struct space *s, u32 *out)
{
	for (u64 b = 0; b < s->total; b++)
		out[b] = b < s->data_start;
	for (size_t i = 0; i < s->nrefs; i++)
		for (u64 b = s->refs[i].start; b < s->refs[i].start + s->refs[i].count; b++)
			out[b]++;
}
