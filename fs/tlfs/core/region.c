// SPDX-License-Identifier: GPL-2.0
#include "core.h"

static int add_span(struct tlfs_rc_map *m, u64 first, u64 pages, u64 block)
{
	if (m->n == m->room) {
		unsigned int room = m->room ? 2 * m->room : 4;
		struct tlfs_rc_span *spans = tlfs_malloc(room * sizeof(*spans));

		if (!spans)
			return -ENOMEM;
		if (m->n)
			memcpy(spans, m->spans, m->n * sizeof(*spans));
		tlfs_free(m->spans);
		m->spans = spans;
		m->room = room;
	}
	m->spans[m->n++] = (struct tlfs_rc_span){ first, pages, block };
	return 0;
}

int tlfs_rc_map_add(struct tlfs_rc_map *m, u64 pages, u64 block)
{
	int err = add_span(m, m->pages, pages, block);

	if (!err)
		m->pages += pages;
	return err;
}

static void reverse(struct tlfs_rc_map *m)
{
	unsigned int i;

	for (i = 0; i < m->n / 2; i++) {
		struct tlfs_rc_span t = m->spans[i];

		m->spans[i] = m->spans[m->n - 1 - i];
		m->spans[m->n - 1 - i] = t;
	}
}

int tlfs_rc_map_load(tlfs_read_fn read, void *ctx, const struct tlfs_super *sb, u64 fsid, struct tlfs_rc_map *m)
{
	u64 total = le64_to_cpu(sb->total_blocks), end = TLFS_RC_PAGES(total), at = le64_to_cpu(sb->rc_ext);
	struct tlfs_rc_region *r = at ? tlfs_malloc(TLFS_BLOCK_SIZE) : NULL;
	int err = at && !r ? -ENOMEM : 0;

	*m = (struct tlfs_rc_map){ .base = le64_to_cpu(sb->rc_pages), .pages = end };
	while (!err && at) {
		u64 first, pages;

		if (at >= total)
			err = -EUCLEAN;
		if (!err)
			err = read(ctx, at, r);
		if (err)
			break;
		first = le64_to_cpu(r->first_page);
		pages = le64_to_cpu(r->pages);
		if (le32_to_cpu(r->magic) != TLFS_REGION_MAGIC || le64_to_cpu(r->fsid) != fsid ||
		    !tlfs_block_csum_ok(r) || !pages || first + pages != end || first < m->base ||
		    at + TLFS_REGION_BLOCKS(pages) > total)
			err = -EUCLEAN;
		if (!err)
			err = add_span(m, first, pages, at);
		at = le64_to_cpu(r->prev);
		end = first;
	}
	tlfs_free(r);
	if (!err && end != m->base)
		err = -EUCLEAN;
	if (err)
		tlfs_rc_map_free(m);
	else
		reverse(m);
	return err;
}

void tlfs_rc_map_free(struct tlfs_rc_map *m)
{
	tlfs_free(m->spans);
	m->spans = NULL;
	m->n = m->room = 0;
}

u64 tlfs_rc_slot(const struct tlfs_rc_map *m, u64 page, unsigned int slot)
{
	unsigned int i;

	if (page < m->base)
		return TLFS_RC_START + 2 * page + slot;
	for (i = 0; i < m->n; i++)
		if (page >= m->spans[i].first && page < m->spans[i].first + m->spans[i].pages)
			return m->spans[i].block + 1 + 2 * (page - m->spans[i].first) + slot;
	return 0;
}

u64 tlfs_rc_run(const struct tlfs_rc_map *m, u64 page)
{
	unsigned int i;

	if (page < m->base)
		return m->base - page;
	for (i = 0; i < m->n; i++)
		if (page >= m->spans[i].first && page < m->spans[i].first + m->spans[i].pages)
			return m->spans[i].first + m->spans[i].pages - page;
	return 0;
}

bool tlfs_rc_region_block(const struct tlfs_rc_map *m, u64 bnr)
{
	unsigned int i;

	for (i = 0; i < m->n; i++)
		if (bnr >= m->spans[i].block && bnr < m->spans[i].block + TLFS_REGION_BLOCKS(m->spans[i].pages))
			return true;
	return false;
}
