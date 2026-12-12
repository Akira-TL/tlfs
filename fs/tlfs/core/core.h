/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _TLFS_CORE_H
#define _TLFS_CORE_H

#include "compat.h"

struct tlfs_key {
	u64 objectid;
	u8 type;
	u64 offset;
};

enum tlfs_lock_mode { TLFS_LOCK_READ, TLFS_LOCK_WRITE, TLFS_LOCK_SIBLING };

struct tlfs_lock_ops {
	void (*lock)(void *ctx, u64 bnr, unsigned int level, enum tlfs_lock_mode mode);
	void (*unlock)(void *ctx, u64 bnr, unsigned int level, enum tlfs_lock_mode mode);
};

static inline void tlfs_node_lock(const struct tlfs_lock_ops *l, void *ctx, u64 bnr, unsigned int level,
				  enum tlfs_lock_mode mode)
{
	if (l)
		l->lock(ctx, bnr, level, mode);
}

static inline void tlfs_node_unlock(const struct tlfs_lock_ops *l, void *ctx, u64 bnr, unsigned int level,
				    enum tlfs_lock_mode mode)
{
	if (l)
		l->unlock(ctx, bnr, level, mode);
}

struct tlfs_block_ops {
	int (*get)(void *ctx, u64 bnr, const void **data, void **handle);
	void (*put)(void *ctx, void *handle);
	void (*readahead)(void *ctx, u64 bnr);
	bool (*cached)(void *ctx, u64 bnr);
	const struct tlfs_lock_ops *locks;
};

int tlfs_key_cmp(const struct tlfs_key *a, const struct tlfs_key *b);
void tlfs_key_to_disk(struct tlfs_disk_key *d, const struct tlfs_key *k);
void tlfs_key_from_disk(struct tlfs_key *k, const struct tlfs_disk_key *d);

u32 tlfs_block_csum(const void *block);
struct tlfs_rc_span {
	u64 first;
	u64 pages;
	u64 block;
};

struct tlfs_rc_map {
	u64 base;
	u64 pages;
	unsigned int n;
	unsigned int room;
	struct tlfs_rc_span *spans;
};

typedef int (*tlfs_read_fn)(void *ctx, u64 bnr, void *buf);

int tlfs_rc_map_load(tlfs_read_fn read, void *ctx, const struct tlfs_super *sb, u64 fsid, struct tlfs_rc_map *m);
int tlfs_rc_map_add(struct tlfs_rc_map *m, u64 pages, u64 block);
void tlfs_rc_map_free(struct tlfs_rc_map *m);
u64 tlfs_rc_slot(const struct tlfs_rc_map *m, u64 page, unsigned int slot);
u64 tlfs_rc_run(const struct tlfs_rc_map *m, u64 page);
bool tlfs_rc_region_block(const struct tlfs_rc_map *m, u64 bnr);
void tlfs_block_seal(void *block);
void tlfs_node_seal(void *node);
bool tlfs_node_csum_ok(const void *node);
bool tlfs_block_csum_ok(const void *block);

u64 tlfs_unknown_compat(const struct tlfs_super *sb);
u64 tlfs_unknown_ro_compat(const struct tlfs_super *sb);
u64 tlfs_unknown_incompat(const struct tlfs_super *sb);
const char *tlfs_super_problem(const struct tlfs_super *sb);
u64 tlfs_fsid(const struct tlfs_super *sb);

#define TLFS_RC_EMPTY 2

int tlfs_rc_choose(const void *slot0, const void *slot1, u64 page, u64 fsid, u64 committed, bool suspect,
		   u64 stale_gen, bool *rewrite);
bool tlfs_intent_valid(const void *block, u64 fsid, u64 generation);
bool tlfs_ranges_have(const struct tlfs_intent_range *r, u32 n, u64 page);
const char *tlfs_node_problem(const void *block, u64 bnr, int level);
const char *tlfs_node_read_problem(const void *block, u64 bnr);
bool tlfs_node_level_ok(const void *block, int level);

unsigned int tlfs_node_nritems(const void *block);
unsigned int tlfs_node_level(const void *block);
void tlfs_node_key(const void *block, unsigned int slot, struct tlfs_key *key);
u64 tlfs_node_child(const void *block, unsigned int slot);
u64 tlfs_node_child_gen(const void *block, unsigned int slot);
void tlfs_node_remove_ptr(void *block, unsigned int slot);
const void *tlfs_item_data(const void *block, unsigned int slot, u16 *size);
int tlfs_node_search(const void *block, const struct tlfs_key *key, unsigned int *slot);

int tlfs_tree_lookup(const struct tlfs_block_ops *ops, void *ctx, u64 root, unsigned int level,
		     const struct tlfs_key *key, void *out, u16 room, u16 *size);
int tlfs_tree_lookup_near(const struct tlfs_block_ops *ops, void *ctx, u64 root, unsigned int level,
			  const struct tlfs_key *key, void *out, u16 room, u16 *size);
typedef int (*tlfs_visit_fn)(void *arg, const struct tlfs_key *key, const void *data, u16 size);

int tlfs_tree_next(const struct tlfs_block_ops *ops, void *ctx, u64 root, unsigned int level,
		   const struct tlfs_key *after, struct tlfs_key *key, void *out, u16 room, u16 *size);
int tlfs_tree_scan(const struct tlfs_block_ops *ops, void *ctx, u64 root, unsigned int level,
		   const struct tlfs_key *after, tlfs_visit_fn visit, void *arg);
int tlfs_tree_scan_since(const struct tlfs_block_ops *ops, void *ctx, u64 root, unsigned int level,
			 const struct tlfs_key *after, u64 since, tlfs_visit_fn visit, void *arg);

struct tlfs_root {
	u64 bnr;
	u8 level;
	u64 owner;
	u32 seq;
};

void tlfs_root_read(const struct tlfs_root *root, u64 *bnr, unsigned int *level);
void tlfs_root_publish(struct tlfs_root *root, u64 bnr, unsigned int level);
struct tlfs_root tlfs_root_snapshot(const struct tlfs_root *root);
int tlfs_root_enter(const struct tlfs_lock_ops *l, void *ctx, const struct tlfs_root *root,
		    enum tlfs_lock_mode mode, u64 *bnr, unsigned int *level);
int tlfs_tree_lookup_at(const struct tlfs_block_ops *ops, void *ctx, const struct tlfs_root *root,
			const struct tlfs_key *key, void *out, u16 room, u16 *size);
int tlfs_tree_lookup_near_at(const struct tlfs_block_ops *ops, void *ctx, const struct tlfs_root *root,
			     const struct tlfs_key *key, void *out, u16 room, u16 *size);
void tlfs_node_read_ahead(const struct tlfs_block_ops *ops, void *ctx, const void *block, unsigned int from);
int tlfs_tree_scan_at(const struct tlfs_block_ops *ops, void *ctx, const struct tlfs_root *root,
		      const struct tlfs_key *after, u64 since, tlfs_visit_fn visit, void *arg);
int tlfs_tree_range_at(const struct tlfs_block_ops *ops, void *ctx, const struct tlfs_root *root,
		       const struct tlfs_key *after, const struct tlfs_key *end, tlfs_visit_fn visit, void *arg);
int tlfs_tree_next_at(const struct tlfs_block_ops *ops, void *ctx, const struct tlfs_root *root,
		      const struct tlfs_key *after, struct tlfs_key *key, void *out, u16 room, u16 *size);

struct tlfs_tx_ops {
	int (*get)(void *ctx, u64 bnr, void **data, void **handle);
	int (*alloc)(void *ctx, u64 *bnr, void **data, void **handle);
	void (*put)(void *ctx, void *handle);
	void (*dirty)(void *ctx, void *handle);
	bool (*fresh)(void *ctx, u64 bnr);
	int (*refcount)(void *ctx, u64 bnr, u32 *count);
	int (*ref)(void *ctx, u64 bnr, int delta);
	int (*item_refs)(void *ctx, const struct tlfs_key *key, const void *data, u16 size,
			 int delta);
	int (*backref)(void *ctx, const struct tlfs_key *key, const void *data, u16 size, int delta);
	const struct tlfs_lock_ops *locks;
};

#define TLFS_MAX_ITEM	((TLFS_BLOCK_SIZE - TLFS_NODE_HEADER) / 4 - sizeof(struct tlfs_item))

int tlfs_tree_create(const struct tlfs_tx_ops *ops, void *ctx, u64 generation, u64 owner,
		     struct tlfs_root *root);
int tlfs_tree_put(const struct tlfs_tx_ops *ops, void *ctx, u64 generation, struct tlfs_root *root,
		  const struct tlfs_key *key, const void *data, u16 size, bool replace);
int tlfs_tree_delete(const struct tlfs_tx_ops *ops, void *ctx, u64 generation,
		     struct tlfs_root *root, const struct tlfs_key *key);
int tlfs_tree_take(const struct tlfs_tx_ops *ops, void *ctx, u64 generation, struct tlfs_root *root,
		   const struct tlfs_key *key);

struct tlfs_batch_item {
	struct tlfs_key key;
	const void *data;
	u16 size;
	bool remove;
};

int tlfs_tree_batch(const struct tlfs_tx_ops *ops, void *ctx, u64 generation, struct tlfs_root *root,
		    const struct tlfs_batch_item *items, unsigned int n);
int tlfs_tree_drop(const struct tlfs_tx_ops *ops, void *ctx, const struct tlfs_root *root);

typedef int (*tlfs_diff_fn)(void *arg, const struct tlfs_key *key, const void *a, u16 asize, const void *b,
			    u16 bsize);
int tlfs_tree_diff(const struct tlfs_block_ops *ops, void *ctx, u64 a, unsigned int la, u64 b, unsigned int lb,
		   tlfs_diff_fn fn, void *arg);

u64 tlfs_name_hash(const char *name, u16 len);
u16 tlfs_dirent_size(u16 name_len);
int tlfs_dirent_next(const void *item, u16 size, u16 *pos, const struct tlfs_dirent **de, const char **name);
int tlfs_dirent_find(const void *item, u16 size, const char *name, u16 len, u16 *at);
void tlfs_dirent_fill(void *out, u64 ino, u64 index, u8 type, const char *name, u16 len);

struct tlfs_holder {
	u64 objectid;
	u64 shift;
	u32 refs[TLFS_BACKREF_BLOCKS];
};

struct tlfs_holders {
	struct tlfs_holder *h;
	unsigned int n;
	unsigned int cap;
};

int tlfs_holders_add(struct tlfs_holders *s, u64 objectid, u64 shift, u64 mask, s64 delta);
int tlfs_holders_merge(struct tlfs_holders *dst, const struct tlfs_holders *src, int sign);
int tlfs_holders_load(struct tlfs_holders *s, const struct tlfs_backref *e, unsigned int n);
const char *tlfs_extent_problem(const struct tlfs_key *key, const void *data, u16 size);
int tlfs_extent_disk(const struct tlfs_key *key, const void *data, u16 size, u64 *bnr, u64 *n, u64 *shift);
unsigned int tlfs_holders_store(const struct tlfs_holders *s, struct tlfs_backref *out);
void tlfs_holders_free(struct tlfs_holders *s);
struct tlfs_backref_slot {
	unsigned int slot;
	unsigned int used;
	bool dirty;
	struct tlfs_backref *raw;
	struct tlfs_holders h;
};

int tlfs_backref_slots(const struct tlfs_block_ops *ops, void *ctx, u64 root, unsigned int level, u64 group,
		       struct tlfs_backref_slot **out, unsigned int *n);
void tlfs_backref_slots_free(struct tlfs_backref_slot *v, unsigned int n);
int tlfs_backref_read(const struct tlfs_block_ops *ops, void *ctx, u64 root, unsigned int level, u64 group,
		      struct tlfs_holders *h, unsigned int *items);
int tlfs_backref_update(struct tlfs_backref_slot **v, unsigned int *n, const struct tlfs_holders *adds,
			const struct tlfs_holders *drops);
int tlfs_backref_write_slots(const struct tlfs_tx_ops *ops, void *ctx, u64 generation, struct tlfs_root *root,
			     u64 group, const struct tlfs_backref_slot *v, unsigned int n);

#endif
