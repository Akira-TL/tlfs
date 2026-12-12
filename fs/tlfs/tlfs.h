/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _FS_TLFS_H
#define _FS_TLFS_H

#include <linux/buffer_head.h>
#include <linux/fs.h>
#include <linux/fscrypt.h>
#include <linux/fsverity.h>
#include <linux/list_lru.h>
#include <linux/llist.h>
#include <linux/maple_tree.h>
#include <linux/quota.h>
#include <linux/mutex.h>
#include <linux/rwsem.h>
#include <linux/seqlock.h>
#include <linux/timekeeping.h>
#include <linux/workqueue.h>
#include <linux/xarray.h>

#include <tlfs/ioctl.h>

#include "compat.h"
#include "core/behave.h"
#include "core/core.h"

struct iomap_ops;
struct iomap;
struct readahead_control;
struct fiemap_extent_info;
struct file_kattr;

#define TLFS_COMMIT_SECS 5
#define TLFS_RECENT_GROUPS 256
#define TLFS_LINES_XATTR "tlfs.lines"
#define TLFS_ZEROOUT_BLOCKS 8

enum {
	TLFS_ACT_CREATE,
	TLFS_ACT_MKDIR,
	TLFS_ACT_DELETE,
	TLFS_ACT_RMDIR,
	TLFS_ACT_RENAME,
	TLFS_ACT_WRITE,
	TLFS_ACT_FSYNC,
	TLFS_ACT_TRUNCATE,
};
#define TLFS_WRITE_CHUNK 256
#define TLFS_UNSEALED 0
#define TLFS_SEAL_QUEUED 1
#define TLFS_NO_INLINE 2
#define TLFS_NO_PACK 3
#define TLFS_PREALLOCATED 4
#define TLFS_NO_GRAVES 5
#define TLFS_SEEN_BITS 4096
#define TLFS_SEEN_MAX 1024

struct tlfs_names_seen {
	u32 count;
	DECLARE_BITMAP(bits, TLFS_SEEN_BITS);
};
#define TLFS_PACK_LEVEL 3
#define TLFS_ZUNIT_BYTES (TLFS_ZUNIT_BLOCKS * TLFS_BLOCK_SIZE)
#define TLFS_SAVE_WINDOW (10 * HZ)
#define TLFS_LINES_DELAY HZ
#define TLFS_LACKS_EXTENTS 1
#define TLFS_LACKS_XATTRS 2
#define TLFS_MOVED_MAX 64
#define TLFS_FL_MASK \
	(FS_APPEND_FL | FS_IMMUTABLE_FL | FS_NOATIME_FL | FS_SYNC_FL | FS_NODUMP_FL | FS_DIRSYNC_FL | FS_NOCOW_FL | \
	 FS_PROJINHERIT_FL)

struct tlfs_tree {
	struct rw_semaphore lock;
	struct tlfs_root root;
	bool moved;
};

struct tlfs_fs;
struct tlfs_line_snap;

enum { TLFS_TALLY_INODES, TLFS_TALLY_HISTORY, TLFS_TALLY_LINES, TLFS_TALLIES };

struct tlfs_branch {
	struct tlfs_fs *fs;
	u64 id;
	u64 parent;
	u64 view;
	struct tlfs_tree tree;
	struct tlfs_root base;
	struct timespec64 ctime;
	u8 name_len;
	char name[TLFS_BRANCH_NAME_LEN];
	bool fresh;
	bool readonly;
	atomic_t inodes;
	dev_t dev;
	u64 inode_count;
	u64 history_blocks;
	u64 line_bytes;
	u64 line_trims;
	spinlock_t count_lock;
	u64 fork_seq;
	u64 inherited_inodes;
	u64 inherited_history;
	u64 inherited_lines;
	u64 counted[TLFS_TALLIES];
	struct rcu_head rcu;
	struct xarray name_changed;
	struct xarray vers_changed;
	struct xarray ext_changed;
	struct xarray lines_pending;
	struct xarray delayed;
	struct xarray dir_pending;
	struct mutex pending_lock;
	struct list_head name_ops;
	struct xarray name_by_ino;
	struct xarray name_by_dir;
	struct mutex names_lock;
	unsigned int nname_ops;
	struct xarray orphans;
	struct xarray released;
	struct mutex delayed_lock;
	unsigned int ndelayed;
	struct xarray bare;
	struct xarray maps;
};

struct tlfs_writeout {
	u64 generation;
	struct xarray nodes;
	struct buffer_head *intent[TLFS_INTENT_BLOCKS];
	unsigned int nintent;
	struct buffer_head **pages;
	unsigned int npages;
	struct buffer_head *super;
};

struct tlfs_fs {
	atomic64_t totals[TLFS_TALLIES];
	struct super_block *sb;
	struct tlfs_super super;

	struct rw_semaphore commit_lock;
	struct mutex commit_mutex;
	struct mutex grow_lock;
	bool writing;
	wait_queue_head_t writeout_wait;
	u64 committed;
	u64 fsid;
	u64 generation;
	bool changed;
	int error;
	bool shutdown;
	bool frozen;
	bool discard;
	bool allow_volatile;
	bool norecovery;
	bool allow_in_place;
	bool data_csum;
	bool packed;
	unsigned int node_blocks;
	unsigned int zeroout_blocks;
	atomic64_t node_fixes;
	bool backrefs_on;
	bool acl_marked;
	spinlock_t id_lock;
	struct mutex backref_lock;
	struct xarray backrefs[2];
	unsigned int backref_cur;
	struct xarray csums;
	atomic_t policy_gen;
	bool auto_policy;
	bool advice_closed;
	bool defrag_closed;
	spinlock_t defrag_lock;
	struct list_head defrag_list;
	struct delayed_work defrag_work;
	spinlock_t advice_lock;
	struct list_head advice_list;
	struct work_struct advice_work;
	spinlock_t behave_lock;
	struct llist_head active;
	struct delayed_work behave_tick;
	struct kobject kobj;
	struct completion kobj_done;
	unsigned int commit_secs;
	struct delayed_work commit_work;

	struct tlfs_tree roots;
	struct tlfs_branch main;
	struct xarray branches;
	struct xarray gone;
	struct mutex branch_lock;
	struct mutex merge_lock;
	struct task_struct *merging;
	wait_queue_head_t merge_wait;
	u64 next_branch;

	struct mutex alloc_lock;
	u64 total_blocks;
	u64 free_blocks;
	u64 rc_pages;
	struct tlfs_rc_map rc_map;
	u64 data_start;
	u64 next_ino;
	atomic64_t next_name_op;
	u64 next_group;
	u64 next_conflict;
	u64 next_snapshot;
	u32 snapshots;
	struct list_head watchers;
	struct delayed_work lines_work;
	struct work_struct seal_work;
	spinlock_t seal_lock;
	struct list_head seal_list;
	u64 next_seq;
	u64 history_limit;
	u64 keep_versions;
	u64 lines_max;
	u64 quota_ino[MAXQUOTAS];
	struct work_struct history_work;
	atomic64_t history_events;
	atomic64_t line_cache;
	u64 trim_resume[2];
	u64 reserve_blocks;
	u64 alloc_hint;
	struct xarray goals;
	struct xarray owed_groups;
	atomic_t dir_rotor;
	struct xarray rc_cache;
	struct xarray rc_full;
	u64 pinned_count;
	atomic64_t may_use;
	atomic64_t debt;
	u64 debt_frozen;
	bool freezing;
	atomic64_t rsv_overdraft;
	atomic64_t commit_overdraft;
	u64 retiring_count;
	u64 reserved_count;
	atomic64_t charged;
	u64 rc_cached;
	unsigned long evict_cursor;
	u64 free_spans;
	u64 span_cursor;

	struct xarray nodes;
	struct list_lru node_lru;
	struct shrinker *node_shrinker;
	struct xarray dirty;
	struct xarray node_locks[TLFS_MAX_LEVEL];
	struct mutex log_lock;
	u64 log_seq;
	u64 log_head;
	u64 *log_blocks;
	unsigned int log_nblocks;
	unsigned int log_cap;
	bool names_lost;
	bool stopping;

	spinlock_t moved_lock;
	struct list_head moved;
	unsigned int nmoved;

	struct workqueue_struct *endio_wq;
	struct workqueue_struct *pack_wq;
	atomic_t packing;
	spinlock_t pack_lock;
	struct list_head pack_done;
	struct work_struct pack_done_work;
	struct tlfs_zpool {
		spinlock_t lock;
		struct list_head idle;
		unsigned int n;
	} zpool[2];
	spinlock_t endio_lock;
	struct list_head endio_list;
	struct work_struct endio_work;
};

struct tlfs_author {
	kuid_t uid;
	kgid_t gid;
	pid_t pid;
	struct timespec64 time;
	char comm[TASK_COMM_LEN];
};

struct tlfs_extmap {
	struct mutex lock;
	struct maple_tree tree;
	struct list_head op_link;
	atomic_t pins;
	bool loaded;
};

struct tlfs_logged {
	u64 gen;
	u64 size;
	u64 versions;
	bool unsealed;
};

struct tlfs_inode {
	struct mutex obj_lock;
	struct inode vfs;
	struct tlfs_branch *br;
	u32 flags;
	u32 policy;
	u64 policy_cache;
	struct list_head defrag_link;
	struct xarray defrag_spans;
	unsigned long defrag_due;
	unsigned long defrag_done;
	unsigned long defrag_backoff;
	u64 defrag_first;
	u64 defrag_end;
	u64 defrag_bnr;
	u64 defrag_last;
	u32 files;
	struct tlfs_behave *behave;
	struct tlfs_names_seen *seen;
	u64 disk_size;
	struct tlfs_logged logged;
	struct timespec64 btime;
	u64 parent;
	u64 goal;
	u64 dir_seq;
	struct xarray pending;
	atomic_long_t npending;
	unsigned long state;
	u64 versions;
	u64 history;
	u64 lineage;
	bool retired;
	bool worktree;
	bool system;
	u32 projid;
	u64 changes;
	struct dquot __rcu *i_dquot[MAXQUOTAS];
	qsize_t reserved_quota;
	struct tlfs_acl_mem __rcu *acl;
	struct fscrypt_inode_info *crypt_info;
	bool encrypted;
	bool inlined;
	bool verity;
	bool verity_building;
	struct rw_semaphore xattr_sem;
	struct rw_semaphore zero_sem;
	struct mutex seal_mutex;
	struct list_head seal_link;
	struct tlfs_author closer;
	atomic64_t map_seq;
	struct tlfs_extmap map;
	spinlock_t snap_lock;
	struct tlfs_line_snap *snap[2];
};

struct tlfs_fname {
	struct fscrypt_name f;
	struct qstr q;
	char buf[TLFS_NAME_LEN];
};

struct tlfs_heir {
	u64 ino;
	u64 lineage;
	u64 versions;
	u64 history;
};

struct tlfs_ext {
	u64 first;
	u64 count;
	u64 bytenr;
	u64 flags;
	u16 disk;
	u16 ram;
	u16 skip;
	u8 algo;
	struct tlfs_key key;
};

static inline bool tlfs_packed(const struct tlfs_ext *x)
{
	return x->flags & TLFS_EXTENT_COMPRESSED;
}

struct tlfs_op {
	struct tlfs_fs *fs;
	struct tlfs_branch *br;
	u64 before;
	bool changed;
	bool shared;
	unsigned int nheld;
	struct inode **held;
	struct inode *pair[2];
	struct list_head maps;
	u64 rsv;
	void *outer;
};

#define TLFS_RSV_DELETE (1U << 30)
#define TLFS_RSV_FORCE (1U << 31)
#define TLFS_RSV_ITEMS(n) (n)
#define TLFS_RSV_COUNT(r) ((r) & ~(TLFS_RSV_DELETE | TLFS_RSV_FORCE))
#define TLFS_RSV_BATCH 32

struct tlfs_lock_set {
	struct lockdep_map dep_map;
	struct inode **v;
	u32 n;
	u32 mapped;
};

static inline struct tlfs_fs *TLFS_FS(struct super_block *sb)
{
	return sb->s_fs_info;
}

static inline struct tlfs_inode *TLFS_I(struct inode *inode)
{
	return container_of(inode, struct tlfs_inode, vfs);
}

static inline u64 tlfs_age_ns(struct inode *inode)
{
	s64 ns = ktime_get_real_ns() - timespec64_to_ns(&TLFS_I(inode)->btime);

	return max_t(s64, ns, 0);
}

u8 tlfs_tier(struct inode *inode);
u32 tlfs_policy_gen(struct tlfs_fs *fs);
void tlfs_policy_changed(struct tlfs_fs *fs);
u32 tlfs_effective_policy(struct inode *inode, struct tlfs_op *op);
bool tlfs_op_no_history(struct tlfs_op *op, struct inode *inode);
bool tlfs_in_place(struct inode *inode);
bool tlfs_op_in_place(struct tlfs_op *op, struct inode *inode);
bool tlfs_in_place_set(struct tlfs_op *op, struct inode *inode);
bool tlfs_compress_set(struct inode *inode);
int tlfs_op_set_nocow(struct tlfs_op *op, struct inode *inode, bool on);

static inline bool tlfs_no_history(struct inode *inode)
{
	return tlfs_tier(inode) != TLFS_POLICY_FULL;
}

static inline bool tlfs_volatile(struct inode *inode)
{
	return tlfs_tier(inode) == TLFS_POLICY_VOLATILE && READ_ONCE(TLFS_FS(inode->i_sb)->allow_volatile);
}

static inline struct tlfs_branch *TLFS_BR(struct inode *inode)
{
	return TLFS_I(inode)->br;
}

#define tlfs_err(sb, fmt, ...) pr_err("tlfs (%s): " fmt "\n", (sb)->s_id, ##__VA_ARGS__)

extern const struct tlfs_block_ops tlfs_node_ops;
extern const struct tlfs_lock_ops tlfs_node_lock_ops;
extern const struct tlfs_tx_ops tlfs_tx_ops;
extern const struct inode_operations tlfs_dir_inode_operations;
extern const struct file_operations tlfs_dir_operations;
extern const struct file_operations tlfs_file_operations;
extern const struct address_space_operations tlfs_aops;
extern const struct iomap_ops tlfs_iomap_ops;
extern const struct iomap_write_ops tlfs_write_ops;
int tlfs_read_sync(struct inode *inode, struct block_device *bdev, sector_t sector, struct folio *folio,
		   size_t off, size_t len, loff_t pos);
extern const struct export_operations tlfs_export_ops;

int tlfs_tx_load(struct tlfs_fs *fs);
void tlfs_tx_free(struct tlfs_fs *fs);
int tlfs_nodes_init(struct tlfs_fs *fs);
void tlfs_nodes_exit(struct tlfs_fs *fs);
int tlfs_node_read(struct tlfs_fs *fs, u64 bnr, void **data, void **handle);
int tlfs_node_new(struct tlfs_fs *fs, u64 bnr, void **data, void **handle);
void tlfs_node_hold(void *handle);
void tlfs_node_put(void *handle);
u64 tlfs_node_bnr(void *handle);
int tlfs_nodes_write(struct tlfs_fs *fs, struct xarray *nodes);
int tlfs_node_io(struct tlfs_fs *fs, void *buf, u64 at, blk_opf_t op);
void tlfs_node_locks_init(struct tlfs_fs *fs);
void tlfs_node_locks_trim(struct tlfs_fs *fs);
void tlfs_node_locks_free(struct tlfs_fs *fs);
int tlfs_tx_begin(struct tlfs_fs *fs);
int tlfs_tx_begin_settled(struct tlfs_fs *fs);
void tlfs_tx_end(struct tlfs_fs *fs);
int tlfs_commit(struct tlfs_fs *fs);
bool tlfs_wait_merge(struct tlfs_fs *fs);
void tlfs_commit_work(struct work_struct *work);
void tlfs_abort(struct tlfs_fs *fs, int err);
int tlfs_ref_range(struct tlfs_fs *fs, u64 bnr, u64 count, int delta);

static inline unsigned int tlfs_node_copies(struct tlfs_fs *fs)
{
	return fs->node_blocks / TLFS_NODE_SPAN;
}

static inline int tlfs_ref_node(struct tlfs_fs *fs, u64 bnr, int delta)
{
	return tlfs_ref_range(fs, bnr, fs->node_blocks, delta);
}

int tlfs_space_load(struct tlfs_fs *fs);
int tlfs_space_grow(struct tlfs_fs *fs, u64 blocks, u64 at, u64 pages);
long tlfs_resize_ioctl(struct file *file, void __user *uarg);
void tlfs_space_free(struct tlfs_fs *fs);
int tlfs_space_alloc(struct tlfs_fs *fs, u64 *bnr);
int tlfs_refcount(struct tlfs_fs *fs, u64 bnr, u32 *count);
bool tlfs_is_fresh(struct tlfs_fs *fs, u64 bnr);
bool tlfs_sole_owner(struct tlfs_fs *fs, u64 bnr, u64 count);
void tlfs_forget_dirty(struct tlfs_fs *fs, u64 bnr);
int tlfs_mark_logged(struct tlfs_fs *fs, u64 start, u64 count);
void tlfs_clear_logged(struct tlfs_fs *fs);
u64 tlfs_space_disk_free(struct tlfs_fs *fs);
void tlfs_for_each_pinned(struct tlfs_fs *fs, void (*fn)(struct tlfs_fs *fs, u64 bnr));
int tlfs_space_freeze(struct tlfs_fs *fs, struct tlfs_writeout *w);
int tlfs_space_write(struct tlfs_fs *fs, struct tlfs_writeout *w);
void tlfs_space_retire(struct tlfs_fs *fs);
int tlfs_space_trim(struct tlfs_fs *fs, u64 first, u64 end, u64 minlen, u64 *trimmed);
int tlfs_reserve_run(struct tlfs_fs *fs, u64 want, u64 *start, u64 *got);
u64 tlfs_shared_run(struct tlfs_fs *fs, u64 bnr, u64 count, bool *shared);
int tlfs_reserve(struct tlfs_fs *fs, u64 goal, u64 want, u64 *start, u64 *got);
u64 tlfs_data_goal(struct inode *inode);
void tlfs_data_placed(struct inode *inode, u64 end);
void tlfs_unreserve(struct tlfs_fs *fs, u64 start, u64 count);
int tlfs_reserve_range(struct tlfs_fs *fs, u64 start, u64 count);
void tlfs_claim(struct tlfs_fs *fs, u64 start, u64 count);
s64 tlfs_avail_blocks(struct tlfs_fs *fs);
void tlfs_space_audit(struct tlfs_fs *fs);
void tlfs_charge(struct tlfs_fs *fs, u64 blocks);
u64 tlfs_uncharge(struct tlfs_fs *fs, u64 blocks);
int tlfs_charge_room(struct tlfs_fs *fs, u64 blocks);
s64 tlfs_avail_after_commit(struct tlfs_fs *fs, s64 need);
int tlfs_space_reserve(struct tlfs_branch *br, u32 rsv, u64 *blocks);
void tlfs_space_unreserve(struct tlfs_fs *fs, u64 blocks);
bool tlfs_space_tight(struct tlfs_fs *fs);
u64 tlfs_leaf_blocks(const struct tlfs_fs *fs);
void tlfs_debt(struct tlfs_fs *fs, u64 blocks);
bool tlfs_debt_full(struct tlfs_fs *fs, unsigned int times);
void tlfs_debt_freeze(struct tlfs_fs *fs);
void tlfs_debt_settle(struct tlfs_fs *fs);

int tlfs_op_begin(struct tlfs_branch *br, struct tlfs_op *op, u32 rsv);
int tlfs_op_begin_shared(struct tlfs_branch *br, struct tlfs_op *op, u32 rsv, struct inode *a, struct inode *b);
int tlfs_op_begin_set(struct tlfs_branch *br, struct tlfs_op *op, u32 rsv, struct tlfs_lock_set *s);
void tlfs_op_hold(struct tlfs_op *op, struct inode *a, struct inode *b);
void tlfs_op_unhold(struct tlfs_op *op);
void tlfs_file_lock(struct inode *inode);
void tlfs_file_unlock(struct inode *inode);
void tlfs_op_enter(struct tlfs_branch *br, struct tlfs_op *op);
int tlfs_op_leave(struct tlfs_op *op, int err);
void tlfs_op_publish(struct tlfs_op *op);
void tlfs_op_yield(struct tlfs_op *op);
int tlfs_op_end(struct tlfs_op *op, int err);
int tlfs_op_lookup(struct tlfs_op *op, const struct tlfs_key *key, void *out, u16 room, u16 *size);
int tlfs_op_next(struct tlfs_op *op, const struct tlfs_key *after, struct tlfs_key *key, void *out, u16 room,
		 u16 *size);
int tlfs_op_put(struct tlfs_op *op, const struct tlfs_key *key, const void *data, u16 size, bool replace);
void tlfs_bare_mark(struct tlfs_op *op, struct inode *inode);
bool tlfs_bare(struct tlfs_branch *br, u64 ino, unsigned long lacks);
int tlfs_op_delete(struct tlfs_op *op, const struct tlfs_key *key);
int tlfs_op_take(struct tlfs_op *op, const struct tlfs_key *key);
int tlfs_op_batch(struct tlfs_op *op, const struct tlfs_batch_item *items, unsigned int n);
int tlfs_br_lookup(struct tlfs_branch *br, const struct tlfs_key *key, void *out, u16 room, u16 *size);
int tlfs_br_lookup_item(struct tlfs_branch *br, const struct tlfs_key *key, void *out, u16 len);
int tlfs_op_lookup_item(struct tlfs_op *op, const struct tlfs_key *key, void *out, u16 len);
int tlfs_br_lookup_near(struct tlfs_branch *br, const struct tlfs_key *key, void *out, u16 room, u16 *size);
int tlfs_br_next_nested(struct tlfs_branch *br, const struct tlfs_key *after, struct tlfs_key *key, void *out,
			u16 room, u16 *size);
int tlfs_br_next(struct tlfs_branch *br, const struct tlfs_key *after, struct tlfs_key *key, void *out, u16 room,
		   u16 *size);
int tlfs_br_scan(struct tlfs_branch *br, const struct tlfs_key *after, tlfs_visit_fn visit, void *arg);

struct inode *tlfs_iget(struct super_block *sb, u64 ino);
struct inode *tlfs_iget_br(struct tlfs_branch *br, u64 ino);
int tlfs_lock_order(const void *a, const void *b);
void tlfs_lock_set_begin(struct tlfs_lock_set *s, struct inode **v, u32 n);
void tlfs_lock_set_mappings(struct tlfs_lock_set *s);
void tlfs_lock_set_end(struct tlfs_lock_set *s);
struct inode *tlfs_ilookup(struct tlfs_branch *br, u64 ino);
struct inode *tlfs_ilookup_rcu(struct tlfs_branch *br, u64 ino);
struct inode *tlfs_ilookup_nowait(struct tlfs_branch *br, u64 ino);
bool tlfs_in_memory(struct tlfs_branch *br, u64 ino);
struct inode *tlfs_clone_inode(struct tlfs_branch *br, u64 ino, const struct tlfs_inode_item *it, u64 parent);
struct inode *tlfs_new_inode(struct mnt_idmap *idmap, struct inode *dir, umode_t mode, dev_t rdev);
void tlfs_discard_inode(struct inode *inode);
int tlfs_op_write_inode(struct tlfs_op *op, struct inode *inode, bool create);
int tlfs_delay_inode(struct tlfs_branch *br, struct inode *inode);
void tlfs_delayed_fresh(struct tlfs_branch *br, const struct tlfs_key *key, void *out, u16 size);
void tlfs_delayed_forget(struct tlfs_branch *br, u64 ino);
int tlfs_op_flush_delayed(struct tlfs_op *op);
int tlfs_flush_all_delayed(struct tlfs_fs *fs);
void tlfs_delayed_free(struct tlfs_branch *br);
int tlfs_dir_delay_index(struct tlfs_op *op, u64 dir, u64 seq, const u8 *dirent, u16 len);
int tlfs_dir_drop_index(struct tlfs_op *op, u64 dir, u64 seq);
int tlfs_grave_pending(struct tlfs_branch *br, u64 dir, u64 from, bool live, u64 *at, void *out, u16 room,
		       u16 *size);
int tlfs_grave_delay(struct tlfs_op *op, u64 dir, u64 hash, const void *data, u16 len, bool on_tree);
int tlfs_dir_delay_change(struct tlfs_op *op, u64 dir, u64 change, const void *c, u16 len, u64 trim);
void tlfs_dir_forget(struct tlfs_branch *br, u64 dir);
int tlfs_op_flush_dir_index(struct tlfs_op *op, u64 dir);
int tlfs_op_flush_all_dir_index(struct tlfs_op *op);
int tlfs_dir_settle(struct inode *dir);
void tlfs_dir_pending_free(struct tlfs_branch *br);
void tlfs_namelog_dirent(struct tlfs_op *op, u8 kind, struct inode *dir, const void *dirent, u16 len,
			 struct inode *born);
void tlfs_namelog_note(struct tlfs_op *op, struct inode *dir, u64 change, const void *item, u16 size, u64 ino1,
		       u64 ino2, u64 removed);
void tlfs_namelog_reset(struct tlfs_branch *br);
#define TLFS_ORPHAN_OPEN 1
#define TLFS_ORPHAN_EVICTED 2
int tlfs_op_add_orphan(struct tlfs_op *op, struct inode *inode);
bool tlfs_evicted(struct tlfs_branch *br, u64 ino);
int tlfs_op_delete_evicted(struct tlfs_op *op);
int tlfs_op_put_orphan(struct tlfs_op *op, u64 ino);
bool tlfs_orphaned(struct tlfs_branch *br, struct tlfs_op *op, u64 ino);
int tlfs_op_drop_orphan(struct tlfs_op *op, u64 ino);
int tlfs_op_write_symlink(struct tlfs_op *op, struct inode *inode, const char *target, unsigned int len);
void tlfs_evict_inode(struct inode *inode);
int tlfs_update_inode(struct inode *inode);
int tlfs_write_inode(struct inode *inode, struct writeback_control *wbc);
int tlfs_truncate(struct inode *inode, loff_t size);
int tlfs_ext_decode(const struct tlfs_key *key, const void *data, u16 size, struct tlfs_ext *x);
u16 tlfs_ext_encode(const struct tlfs_ext *x, struct tlfs_zextent *z);
void tlfs_ext_span(const struct tlfs_ext *x, u64 lo, u64 hi, u64 *bnr, u64 *n);
int tlfs_ext_hold(struct tlfs_fs *fs, const struct tlfs_ext *x, u64 lo, u64 hi, int delta);
int tlfs_ext_cut(struct tlfs_fs *fs, const struct tlfs_ext *x, u64 lo, u64 hi);
int tlfs_put_moved(struct tlfs_op *op, u64 ino, const struct tlfs_ext *x, u64 lo, u64 hi, u64 at, u64 flags);
int tlfs_put_piece(struct tlfs_op *op, u64 ino, const struct tlfs_ext *x, u64 lo, u64 hi);
int tlfs_ext_read(struct tlfs_fs *fs, const struct tlfs_ext *x, u64 block, unsigned int n, void *out);
bool tlfs_packed_in(struct inode *inode, u64 first, u64 end);
void tlfs_packed_read_folio(struct folio *folio);
void tlfs_packed_readahead(struct readahead_control *rac);
void tlfs_bio_add_buf(struct bio *bio, void *buf, size_t len);
bool tlfs_packing(struct inode *inode);
int tlfs_pack_writepages(struct address_space *mapping, struct writeback_control *wbc);
int tlfs_pack_init(struct tlfs_fs *fs);
void tlfs_pack_exit(struct tlfs_fs *fs);
void tlfs_zpool_init(struct tlfs_fs *fs);
void tlfs_zpool_free(struct tlfs_fs *fs);
unsigned int tlfs_unit_pack(struct tlfs_fs *fs, const void *src, unsigned int blocks, void *dst);
int tlfs_unit_decode(struct tlfs_fs *fs, const struct tlfs_ext *x, const u8 *disk, void *ram);
int tlfs_disk_check(struct tlfs_fs *fs, u64 bnr, unsigned int n, const u8 *buf);
int tlfs_find_extent(struct tlfs_branch *br, struct tlfs_op *op, u64 ino, u64 block, struct tlfs_ext *x);
int tlfs_file_extent(struct inode *inode, u64 block, struct tlfs_ext *x);
void tlfs_extmap_forget(struct inode *inode);
int tlfs_put_extent(struct tlfs_op *op, u64 ino, u64 first, u64 count, u64 bytenr, u64 flags);
int tlfs_set_ext(struct tlfs_op *op, struct inode *inode, u64 first, u64 end, const struct tlfs_ext *nx);
int tlfs_set_range(struct tlfs_op *op, struct inode *inode, u64 first, u64 end, u64 bytenr, u64 flags);
void tlfs_unpend(struct inode *inode, u64 first, u64 end);
u64 tlfs_born(u64 flags);
u64 tlfs_stamp(struct inode *inode, u64 flags);
void tlfs_mark_unsealed(struct inode *inode);
bool tlfs_kept(struct inode *inode, u64 flags);
int tlfs_keep_old(struct tlfs_op *op, struct inode *inode, const struct tlfs_ext *x, u64 lo, u64 hi);
void tlfs_note_kept(struct tlfs_op *op, struct inode *inode, u64 blocks);
typedef int (*tlfs_lookup_fn)(const void *src, const struct tlfs_key *key, void *out, u16 room, u16 *size);
int tlfs_inline_read(tlfs_lookup_fn get, const void *src, u64 oid, void *buf, u64 *born);
int tlfs_br_get(const void *src, const struct tlfs_key *key, void *out, u16 room, u16 *size);
struct tlfs_runs;
int tlfs_runs_inline(tlfs_lookup_fn get, const void *src, u64 oid, struct tlfs_runs *r);
int tlfs_inline_load(struct tlfs_branch *br, struct tlfs_op *op, u64 oid, void *buf, u64 *born);
int tlfs_op_put_inline(struct tlfs_op *op, u64 oid, const void *data, u16 len, u64 born);
int tlfs_op_drop_inline(struct tlfs_op *op, u64 oid);
int tlfs_op_set_inline(struct tlfs_op *op, struct inode *inode, const void *data, u16 len);
int tlfs_op_clear_inline(struct tlfs_op *op, struct inode *inode);
int tlfs_op_trim_inline(struct tlfs_op *op, struct inode *inode, u64 size);
int tlfs_op_copy_inline(struct tlfs_op *op, u64 from, u64 to, u64 version);
int tlfs_op_restamp_inline(struct tlfs_op *op, u64 oid, u64 born);
bool tlfs_may_inline(struct inode *inode, u64 pos, u64 end_pos);
int tlfs_writeback_inline(struct inode *inode, struct folio *folio, u64 size);
int tlfs_unline(struct inode *inode);
int tlfs_defrag_file(struct inode *inode);
void tlfs_csum_written(struct tlfs_fs *fs, struct bio *bio, u64 bnr, u64 count, bool keep);
void tlfs_csum_buf(struct tlfs_fs *fs, const void *buf, u64 bnr, u64 count);
bool tlfs_csum_absent(struct tlfs_fs *fs, u64 bnr, u64 count);
void tlfs_csum_forget(struct tlfs_fs *fs, u64 bnr);
#define TLFS_CSUM_PRESENT (1ULL << 32)
u64 *tlfs_csum_fetch(struct tlfs_fs *fs, u64 bnr, unsigned int count);
bool tlfs_csum_ok(u64 sum, const void *block);
long tlfs_scrub_ioctl(struct file *file, struct tlfs_scrub_arg __user *arg);
long tlfs_changes_ioctl(struct file *file, struct tlfs_changes_arg __user *arg);
int tlfs_backref_note(struct tlfs_fs *fs, const struct tlfs_key *key, const void *data, u16 size, int delta);
int tlfs_backref_save(struct tlfs_fs *fs);
void tlfs_backref_free(struct tlfs_fs *fs);
long tlfs_owners_ioctl(struct file *file, struct tlfs_owners_arg __user *arg);
int tlfs_held_only_by(struct tlfs_fs *fs, struct tlfs_branch *br, u64 bnr, u64 n, const u64 *objs,
		      unsigned int nobjs);
struct swap_info_struct;
int tlfs_swap_activate(struct swap_info_struct *sis, struct file *file, sector_t *span);
bool tlfs_br_maps(struct tlfs_branch *br, u64 objectid, u64 block, u64 bnr);
int tlfs_sync_volume(struct super_block *sb);
u64 tlfs_take_id(struct tlfs_fs *fs, u64 *counter);
int tlfs_csum_check(struct tlfs_fs *fs, const u64 *sums, struct folio *folio, size_t offset, size_t length,
		    u64 bnr, unsigned int first);
int tlfs_csum_save(struct tlfs_fs *fs);
void tlfs_csum_free(struct tlfs_fs *fs);
void tlfs_defrag_written(struct inode *inode, loff_t pos, size_t len);
void tlfs_defrag_work(struct work_struct *work);
void tlfs_defrag_init(struct tlfs_fs *fs);
void tlfs_defrag_close(struct tlfs_fs *fs);
long tlfs_defrag_ioctl(struct file *file);
bool tlfs_defrag_map(struct inode *inode, u64 pos, struct iomap *map);
void tlfs_defrag_release(struct inode *inode);
bool tlfs_defrag_owns(struct inode *inode, u64 first, u64 bytenr);
int tlfs_op_relocate(struct tlfs_op *op, struct inode *inode, u64 first, u64 end, u64 bytenr);
loff_t tlfs_remap_file_range(struct file *file_in, loff_t pos_in, struct file *file_out, loff_t pos_out, loff_t len,
			     unsigned int flags);
void tlfs_seal_later(struct inode *inode);
void tlfs_seal_settle(struct inode *inode);
void tlfs_seal_work(struct work_struct *work);
void tlfs_seal_flush(struct tlfs_fs *fs);
int tlfs_version_seal(struct inode *inode);
int tlfs_op_seal(struct tlfs_op *op, struct inode *inode, u64 group);
int tlfs_op_delete_object(struct tlfs_op *op, u64 oid, u64 *blocks);
long tlfs_version_ioctl(struct file *file, unsigned int cmd, unsigned long arg);
struct tlfs_read_version_arg;
long tlfs_read_inode_version(struct inode *inode, const struct tlfs_read_version_arg *arg);
bool tlfs_dir_change_ok(const struct tlfs_dir_change *c, u16 size);
bool tlfs_dir_had(struct inode *dir, struct inode *inode);
long tlfs_dir_ioctl(struct file *file, unsigned int cmd, unsigned long arg);
int tlfs_op_note_dir(struct tlfs_op *op, struct inode *dir, u8 kind, const struct qstr *n1, struct inode *i1,
		     const struct qstr *n2, struct inode *i2, struct inode *removed);
void tlfs_history_check(struct tlfs_fs *fs);
u64 tlfs_history_trim(struct tlfs_fs *fs, u64 want, bool urgent);
struct tlfs_history_arg;
struct tlfs_branch_arg;
void tlfs_branch_init(struct tlfs_fs *fs, struct tlfs_branch *br, u64 id);
void tlfs_br_add(struct tlfs_branch *br, u64 *count, s64 delta);
void tlfs_br_recount(struct tlfs_branch *br);
int tlfs_branches_load(struct tlfs_fs *fs);
int tlfs_branches_save(struct tlfs_fs *fs);
void tlfs_branches_free(struct tlfs_fs *fs);
long tlfs_branch_ioctl(struct file *file, struct tlfs_branch_arg __user *uarg);
int tlfs_branch_create(struct tlfs_fs *fs, struct tlfs_branch *parent, const char *name, u32 len, u64 *id);
int tlfs_branch_drop(struct tlfs_fs *fs, u64 id);
struct tlfs_worktree_arg;
struct tlfs_merge_arg;
int tlfs_merge_text(struct inode *target, u64 base, char *text, u64 len, u32 *conflicts);
struct xattr_handler;
extern const struct xattr_handler * const tlfs_xattr_handlers[];
#define TLFS_SIDE_TYPES 3
extern const u8 tlfs_side_item_types[TLFS_SIDE_TYPES];
int tlfs_op_replace_side_items(struct tlfs_op *op, u64 ino, const u8 *packed, u32 len);
ssize_t tlfs_listxattr(struct dentry *dentry, char *buffer, size_t size);
struct dquot __rcu **tlfs_get_dquots(struct inode *inode);
ssize_t tlfs_quota_read(struct super_block *sb, int type, char *data, size_t len, loff_t off);
ssize_t tlfs_quota_write(struct super_block *sb, int type, const char *data, size_t len, loff_t off);
void tlfs_quota_setup(struct super_block *sb);
int tlfs_quota_on_mount(struct tlfs_fs *fs, unsigned int types);
void tlfs_quota_off(struct tlfs_fs *fs);
void tlfs_statfs_project(struct inode *inode, struct kstatfs *buf);
int tlfs_quota_branch(struct tlfs_branch *br, bool add);
long tlfs_merge_ioctl(struct file *file, struct tlfs_merge_arg __user *uarg);
long tlfs_worktree_ioctl(struct file *file, struct tlfs_worktree_arg __user *uarg);
struct tlfs_send_arg;
long tlfs_send_ioctl(struct file *file, struct tlfs_send_arg __user *uarg);
struct inode *tlfs_worktree_enter(struct inode *link);
bool tlfs_worktree_uses(struct tlfs_fs *fs, u64 branch);
long tlfs_history_ioctl(struct file *file, struct tlfs_history_arg __user *uarg);
void tlfs_snapshot_load(struct tlfs_fs *fs);
u32 tlfs_snapshot_count(struct tlfs_fs *fs);
void tlfs_history_work(struct work_struct *work);
int tlfs_op_drop_version(struct tlfs_op *op, u64 lineage, u64 version, const struct tlfs_version_item *item);
int tlfs_op_drop_lineage(struct tlfs_op *op, u64 lineage);
int tlfs_op_drop_released(struct tlfs_op *op);
int tlfs_op_release_later(struct tlfs_op *op, u64 ino, u64 lineage);
int tlfs_op_put_lineage(struct tlfs_op *op, u64 lineage, u64 owner, u64 born);
u64 tlfs_history_used(struct tlfs_fs *fs);
int tlfs_lookup_version(struct tlfs_branch *br, u64 lineage, u64 version, struct tlfs_version_item *item);
int tlfs_read_version_kernel(struct inode *inode, u64 version, void *buf, u64 size);
long tlfs_read_lines(struct tlfs_branch *br, u64 lineage, u64 version, u64 size,
		     const struct tlfs_read_version_arg *arg);
void tlfs_lines_queue(struct inode *inode);
void tlfs_snap_drop(struct inode *inode);
int tlfs_lines_convert(struct inode *inode);
int tlfs_lines_convert_as(struct inode *inode, u64 from);
struct tlfs_lines_arg;
long tlfs_lines_ioctl(struct file *file, struct tlfs_lines_arg __user *uarg);
struct tlfs_edit_arg;
struct tlfs_group_info;
long tlfs_edit_ioctl(struct file *file, struct tlfs_edit_arg __user *uarg);
long tlfs_group_ioctl(struct file *file, struct tlfs_group_info __user *uarg);
struct tlfs_conflicts_arg;
struct tlfs_resolve_arg;
long tlfs_conflicts_ioctl(struct file *file, struct tlfs_conflicts_arg __user *uarg);
long tlfs_resolve_ioctl(struct file *file, struct tlfs_resolve_arg __user *uarg);
long tlfs_watch_ioctl(struct file *file);
int tlfs_op_snapshot_seqs(struct tlfs_op *op, u64 **seqs, u32 *n);
struct tlfs_snapshot_arg;
struct tlfs_read_at_arg;
long tlfs_snapshot_ioctl(struct file *file, struct tlfs_snapshot_arg __user *uarg);
long tlfs_read_at_ioctl(struct file *file, struct tlfs_read_at_arg __user *uarg);
struct tlfs_point {
	u64 ns;
	u64 seq;
};

static inline u64 tlfs_ns(const struct tlfs_timespec *t)
{
	return le64_to_cpu(t->sec) * NSEC_PER_SEC + le32_to_cpu(t->nsec);
}

int tlfs_version_before(struct tlfs_branch *br, u64 lineage, const struct tlfs_point *at, u64 *version,
			struct tlfs_version_item *out);
int tlfs_snapshot_point(struct tlfs_fs *fs, u64 id, struct tlfs_point *at);
struct tlfs_runs {
	struct tlfs_ext *runs;
	u32 n;
	u64 size;
	char *inl;
	u16 inl_len;
};

struct tlfs_view {
	struct tlfs_fs *fs;
	struct tlfs_root root;
	struct tlfs_branch *live;
};

struct tlfs_dir_name {
	u64 ino;
	u16 len;
	char name[TLFS_NAME_LEN];
};

struct tlfs_dir_names {
	struct tlfs_dir_name *e;
	u32 n;
	u32 cap;
};

int tlfs_view_lookup(const struct tlfs_view *v, const struct tlfs_key *key, void *out, u16 room, u16 *size);
int tlfs_view_next(const struct tlfs_view *v, const struct tlfs_key *after, struct tlfs_key *key, void *out, u16 room,
		   u16 *size);
int tlfs_view_inode(const struct tlfs_view *v, u64 ino, struct tlfs_inode_item *it);
bool tlfs_view_has(const struct tlfs_view *v, u64 ino, struct tlfs_inode_item *it);
int tlfs_view_names(const struct tlfs_view *v, u64 dir, struct tlfs_dir_names *l);
u64 tlfs_dir_names_find(const struct tlfs_dir_names *l, const char *name, u16 len);
int tlfs_view_runs(const struct tlfs_view *v, u64 ino, u64 size, struct tlfs_runs *r);
int tlfs_view_link(const struct tlfs_view *v, u64 ino, u64 len, char **out);
typedef int (*tlfs_xattr_fn)(void *arg, const char *name, const void *value, u32 len);
int tlfs_view_xattrs(const struct tlfs_view *v, u64 ino, tlfs_xattr_fn fn, void *arg);
const char *tlfs_xattr_prefix(u8 index);
bool tlfs_lines_off(struct inode *inode);
bool tlfs_same_extent(const struct tlfs_zextent *x, const struct tlfs_zextent *y, u16 size);

struct tlfs_stream {
	struct file *file;
	loff_t pos;
	u8 *buf;
	u32 len;
	u32 cmd;
	int err;
};

int tlfs_stream_open(struct tlfs_stream *s, struct file *file, bool incremental, const char *name, u8 name_len,
		     const char *parent, u8 parent_len);
void tlfs_stream_cmd(struct tlfs_stream *s, u16 cmd);
void tlfs_stream_attr(struct tlfs_stream *s, u16 type, const void *data, u32 len);
void tlfs_stream_u32(struct tlfs_stream *s, u16 type, u32 v);
void tlfs_stream_u64(struct tlfs_stream *s, u16 type, u64 v);
void tlfs_stream_time(struct tlfs_stream *s, u16 type, const struct tlfs_timespec *t);
void tlfs_stream_path(struct tlfs_stream *s, u16 type, const char *path);
int tlfs_stream_close(struct tlfs_stream *s);

int tlfs_revert_extents(struct inode *inode, u64 version, u64 size);
int tlfs_dir_find(struct inode *dir, const struct qstr *name, u64 *ino);
int tlfs_op_drop_name(struct tlfs_op *op, struct inode *dir, const struct qstr *name, struct inode *inode, u8 *buf);
int tlfs_op_merge_add(struct tlfs_op *op, struct inode *dir, const struct qstr *name, struct inode *inode, u8 *buf,
		      bool fresh);
int tlfs_op_merge_move_out(struct tlfs_op *op, struct inode *dir, const struct qstr *name, struct inode *inode,
			   u8 *buf);
int tlfs_op_link_name(struct tlfs_op *op, struct inode *dir, const struct qstr *name, struct inode *inode, u8 *buf);
int tlfs_op_unretire(struct tlfs_op *op, struct inode *dir, struct inode *inode);
int tlfs_revert_prepare(struct inode *inode, u64 version, u64 size, struct tlfs_runs *r);
int tlfs_op_apply_runs(struct tlfs_op *op, struct inode *inode, struct tlfs_runs *r);
void tlfs_free_runs(struct tlfs_runs *r);
struct tlfs_revert_arg;
long tlfs_revert_ioctl(struct file *file, struct tlfs_revert_arg __user *uarg);
void tlfs_watch_detach(struct tlfs_fs *fs);
void tlfs_conflict_event(struct tlfs_op *op, struct inode *inode, u16 type, u64 id, const u8 *blob);

static inline const u8 *tlfs_conflict_ours(const struct tlfs_conflict *h)
{
	return (const u8 *)(h + 1) + le32_to_cpu(h->nlines) * (u64)TLFS_CONFLICT_LINE;
}
void tlfs_lines_work(struct work_struct *work);
int tlfs_op_trim_lines(struct tlfs_op *op, u64 lineage, u64 version);
void tlfs_op_count_line_item(struct tlfs_op *op, const struct tlfs_key *key, u16 size, int sign);
u64 tlfs_new_oid(struct tlfs_fs *fs);
bool tlfs_set_feature(struct tlfs_fs *fs, __le64 *word, u64 bit);
u64 tlfs_new_seq(struct tlfs_fs *fs);
void tlfs_heir_of(struct tlfs_heir *h, struct inode *inode);
int tlfs_op_take_lineage(struct tlfs_op *op, const struct tlfs_heir *from, struct inode *to);
int tlfs_op_leave_lineage(struct tlfs_op *op, struct inode *inode);
int tlfs_op_delete_inode(struct tlfs_op *op, u64 ino, u64 lineage, bool history);
void tlfs_moved_note(struct tlfs_fs *fs, u64 dir, const struct qstr *name, u64 ino);
u64 tlfs_moved_take(struct tlfs_fs *fs, u64 dir, const struct qstr *name);
void tlfs_moved_free(struct tlfs_fs *fs);
int tlfs_op_bury(struct tlfs_op *op, struct inode *dir, const struct qstr *name, struct inode *inode);
int tlfs_op_inherit_grave(struct tlfs_op *op, struct inode *dir, const struct qstr *name, struct inode *inode);
bool tlfs_fresh(struct inode *inode);
int tlfs_retire(struct inode *inode);
int tlfs_release_graves(struct inode *dir);
int tlfs_zero_eof(struct inode *inode, loff_t old, loff_t upto);
long tlfs_fallocate(struct file *file, int mode, loff_t offset, loff_t len);
loff_t tlfs_llseek(struct file *file, loff_t offset, int whence);
int tlfs_fiemap(struct inode *inode, struct fiemap_extent_info *fieinfo, u64 start, u64 len);
long tlfs_ioctl(struct file *file, unsigned int cmd, unsigned long arg);
void tlfs_submit_bhs(struct buffer_head **bhs, unsigned int n);
int tlfs_wait_bhs(struct buffer_head **bhs, unsigned int n);
int tlfs_write_bhs(struct buffer_head **bhs, unsigned int n);
void tlfs_fill_item(struct tlfs_inode_item *item, struct inode *inode);
int tlfs_log_inode(struct inode *inode);
bool tlfs_log_covers_data(struct inode *inode);
int tlfs_log_replay(struct tlfs_fs *fs);
void tlfs_log_release(struct tlfs_fs *fs);
void tlfs_log_needs_commit(struct tlfs_branch *br, struct inode *inode);
void tlfs_log_new_tx(struct tlfs_fs *fs);
void tlfs_log_free(struct tlfs_fs *fs);
void tlfs_log_note_extent(struct tlfs_branch *br, const struct tlfs_key *key);
void tlfs_log_forget_extents(struct tlfs_branch *br);
int tlfs_endio_init(struct tlfs_fs *fs);
void tlfs_endio_exit(struct tlfs_fs *fs);
int tlfs_setattr(struct mnt_idmap *idmap, struct dentry *dentry, struct iattr *attr);

struct tlfs_acl_arg;
void tlfs_perm_init(void);
void tlfs_perm_exit(void);
int tlfs_load_acl(struct inode *inode);
void tlfs_free_acl(struct inode *inode);
int tlfs_permission(struct mnt_idmap *idmap, struct inode *inode, int mask);
int tlfs_op_put_acl(struct tlfs_op *op, struct inode *inode);
int tlfs_op_take_acl(struct tlfs_op *op, struct inode *inode, const u8 *raw, u16 len);
int tlfs_op_acl_chmod(struct tlfs_op *op, struct inode *inode);
int tlfs_inherit_acl(struct inode *dir, struct inode *inode);
bool tlfs_acl_system(struct inode *inode);
int tlfs_may_rewrite(struct inode *inode);
int tlfs_may_unlink(struct mnt_idmap *idmap, struct inode *dir, struct inode *inode);
long tlfs_acl_ioctl(struct file *file, struct tlfs_acl_arg __user *uarg);
struct tlfs_policy_arg;
long tlfs_policy_ioctl(struct file *file, unsigned int cmd, struct tlfs_policy_arg __user *uarg);
struct tlfs_auto_arg;
long tlfs_auto_ioctl(struct file *file, struct tlfs_auto_arg __user *uarg);
void tlfs_auto_init(struct tlfs_fs *fs);
void tlfs_auto_flush(struct tlfs_fs *fs);
void tlfs_auto_close(struct tlfs_fs *fs);
void tlfs_auto_work(struct work_struct *work);
bool tlfs_auto_wants(struct inode *inode, bool in_place);
void tlfs_auto_suggest(struct dentry *dentry, struct inode *inode, u8 reason);
void tlfs_behave_file(struct inode *inode, unsigned int kind, s64 offset, u64 len);
void tlfs_behave_write(struct file *file, loff_t pos, size_t len);
void tlfs_behave_child(struct inode *dir, struct inode *child, unsigned int kind);
void tlfs_behave_rename(struct inode *old_dir, struct inode *new_dir, struct inode *old, struct inode *new);
void tlfs_behave_release(struct inode *inode);
void tlfs_behave_init(struct tlfs_fs *fs);
void tlfs_behave_free(struct tlfs_fs *fs);
int tlfs_op_drop_auto(struct tlfs_op *op, u64 ino);
int tlfs_sysfs_add(struct tlfs_fs *fs);
void tlfs_sysfs_del(struct tlfs_fs *fs);

void tlfs_crypt_setup(struct super_block *sb);
extern const struct inode_operations tlfs_crypt_symlink_inode_operations;
int tlfs_sysfs_init(void);
void tlfs_sysfs_exit(void);
int tlfs_read_init(void);
void tlfs_read_exit(void);
void tlfs_verity_setup(struct super_block *sb);
long tlfs_verity_ioctl(struct file *file, unsigned int cmd, unsigned long arg);
int tlfs_fname_setup(struct inode *dir, const struct qstr *name, int lookup, struct tlfs_fname *n);
int tlfs_fname_lookup(struct inode *dir, struct dentry *dentry, struct tlfs_fname *n);
void tlfs_fname_free(struct tlfs_fname *n);
int tlfs_fname_show(struct inode *dir, const char *name, u16 len, struct fscrypt_str *out);
int tlfs_read_link(struct inode *inode, char **out);
long tlfs_crypt_ioctl(struct file *file, unsigned int cmd, unsigned long arg);
int tlfs_fileattr_get(struct dentry *dentry, struct file_kattr *fa);
int tlfs_fileattr_set(struct mnt_idmap *idmap, struct dentry *dentry, struct file_kattr *fa);
int tlfs_getattr(struct mnt_idmap *idmap, const struct path *path, struct kstat *stat, u32 request_mask,
		 unsigned int query_flags);
struct inode *tlfs_alloc_inode(struct super_block *sb);
void tlfs_destroy_inode(struct inode *inode);
void tlfs_free_inode(struct inode *inode);
int tlfs_inode_cache_init(void);
void tlfs_inode_cache_exit(void);

#endif
