/* SPDX-License-Identifier: GPL-2.0 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM tlfs

#if !defined(_TLFS_TRACE_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TLFS_TRACE_H

#include <linux/tracepoint.h>
#include <linux/ktime.h>

#include "core/gate.h"

#define TLFS_TRACE_START(event) (trace_##event##_enabled() ? ktime_get_ns() : 0)
#define TLFS_TRACE_SINCE(start) ((start) ? ktime_get_ns() - (start) : 0)

#ifndef _TLFS_TRACE_TYPES
#define _TLFS_TRACE_TYPES
enum tlfs_tree_op { TLFS_TREE_PUT, TLFS_TREE_DELETE, TLFS_TREE_TAKE, TLFS_TREE_BATCH };
#endif

TRACE_DEFINE_ENUM(TLFS_TREE_PUT);
TRACE_DEFINE_ENUM(TLFS_TREE_DELETE);
TRACE_DEFINE_ENUM(TLFS_TREE_TAKE);
TRACE_DEFINE_ENUM(TLFS_TREE_BATCH);

#define tlfs_tree_ops { TLFS_TREE_PUT, "put" }, { TLFS_TREE_DELETE, "delete" }, { TLFS_TREE_TAKE, "take" }, \
		      { TLFS_TREE_BATCH, "batch" }

TRACE_EVENT(tlfs_tree_modify,
	TP_PROTO(dev_t dev, u64 branch, int op, const struct tlfs_key *key, int ret, u64 start),
	TP_ARGS(dev, branch, op, key, ret, start),
	TP_STRUCT__entry(
		__field(dev_t, dev)
		__field(u64, branch)
		__field(int, op)
		__field(u64, objectid)
		__field(u8, type)
		__field(u64, offset)
		__field(int, ret)
		__field(u64, ns)
	),
	TP_fast_assign(
		__entry->dev = dev;
		__entry->branch = branch;
		__entry->op = op;
		__entry->objectid = key->objectid;
		__entry->type = key->type;
		__entry->offset = key->offset;
		__entry->ret = ret;
		__entry->ns = TLFS_TRACE_SINCE(start);
	),
	TP_printk("dev %d:%d branch %llu %s key (%llu %u %llu) ret %d ns %llu", MAJOR(__entry->dev), MINOR(__entry->dev),
		  __entry->branch, __print_symbolic(__entry->op, tlfs_tree_ops), __entry->objectid, __entry->type,
		  __entry->offset, __entry->ret, __entry->ns)
);

TRACE_EVENT(tlfs_commit,
	TP_PROTO(dev_t dev, u64 generation, int ret, u64 start),
	TP_ARGS(dev, generation, ret, start),
	TP_STRUCT__entry(
		__field(dev_t, dev)
		__field(u64, generation)
		__field(int, ret)
		__field(u64, ns)
	),
	TP_fast_assign(
		__entry->dev = dev;
		__entry->generation = generation;
		__entry->ret = ret;
		__entry->ns = TLFS_TRACE_SINCE(start);
	),
	TP_printk("dev %d:%d generation %llu ret %d ns %llu", MAJOR(__entry->dev), MINOR(__entry->dev),
		  __entry->generation, __entry->ret, __entry->ns)
);

TRACE_EVENT(tlfs_log_inode,
	TP_PROTO(dev_t dev, u64 ino, int ret, u64 start),
	TP_ARGS(dev, ino, ret, start),
	TP_STRUCT__entry(
		__field(dev_t, dev)
		__field(u64, ino)
		__field(int, ret)
		__field(u64, ns)
	),
	TP_fast_assign(
		__entry->dev = dev;
		__entry->ino = ino;
		__entry->ret = ret;
		__entry->ns = TLFS_TRACE_SINCE(start);
	),
	TP_printk("dev %d:%d ino %llu ret %d ns %llu", MAJOR(__entry->dev), MINOR(__entry->dev), __entry->ino,
		  __entry->ret, __entry->ns)
);

TRACE_EVENT(tlfs_tx_wait,
	TP_PROTO(dev_t dev, u64 start),
	TP_ARGS(dev, start),
	TP_STRUCT__entry(
		__field(dev_t, dev)
		__field(u64, ns)
	),
	TP_fast_assign(
		__entry->dev = dev;
		__entry->ns = TLFS_TRACE_SINCE(start);
	),
	TP_printk("dev %d:%d ns %llu", MAJOR(__entry->dev), MINOR(__entry->dev), __entry->ns)
);

TRACE_EVENT(tlfs_tree_wait,
	TP_PROTO(dev_t dev, u64 branch, bool shared, u64 start),
	TP_ARGS(dev, branch, shared, start),
	TP_STRUCT__entry(
		__field(dev_t, dev)
		__field(u64, branch)
		__field(bool, shared)
		__field(u64, ns)
	),
	TP_fast_assign(
		__entry->dev = dev;
		__entry->branch = branch;
		__entry->shared = shared;
		__entry->ns = TLFS_TRACE_SINCE(start);
	),
	TP_printk("dev %d:%d branch %llu %s ns %llu", MAJOR(__entry->dev), MINOR(__entry->dev), __entry->branch,
		  __entry->shared ? "shared" : "exclusive", __entry->ns)
);

TRACE_EVENT(tlfs_endio_batch,
	TP_PROTO(dev_t dev, u64 branch, unsigned int count, u64 start),
	TP_ARGS(dev, branch, count, start),
	TP_STRUCT__entry(
		__field(dev_t, dev)
		__field(u64, branch)
		__field(unsigned int, count)
		__field(u64, ns)
	),
	TP_fast_assign(
		__entry->dev = dev;
		__entry->branch = branch;
		__entry->count = count;
		__entry->ns = TLFS_TRACE_SINCE(start);
	),
	TP_printk("dev %d:%d branch %llu count %u ns %llu", MAJOR(__entry->dev), MINOR(__entry->dev), __entry->branch,
		  __entry->count, __entry->ns)
);

TRACE_EVENT(tlfs_activity,
	TP_PROTO(struct inode *inode, u64 parent, unsigned int kind, s64 offset, u64 len),
	TP_ARGS(inode, parent, kind, offset, len),
	TP_STRUCT__entry(
		__field(dev_t, dev)
		__field(u64, ino)
		__field(u64, parent)
		__field(unsigned int, kind)
		__field(s64, offset)
		__field(u64, len)
		__field(s64, size)
	),
	TP_fast_assign(
		__entry->dev = inode->i_sb->s_dev;
		__entry->ino = inode->i_ino;
		__entry->parent = parent;
		__entry->kind = kind;
		__entry->offset = offset;
		__entry->len = len;
		__entry->size = i_size_read(inode);
	),
	TP_printk("dev %d:%d ino %llu parent %llu %s off %lld len %llu size %lld", MAJOR(__entry->dev),
		  MINOR(__entry->dev), __entry->ino, __entry->parent,
		  __print_symbolic(__entry->kind, { TLFS_ACT_CREATE, "create" }, { TLFS_ACT_MKDIR, "mkdir" },
				   { TLFS_ACT_DELETE, "delete" }, { TLFS_ACT_RMDIR, "rmdir" },
				   { TLFS_ACT_RENAME, "rename" }, { TLFS_ACT_WRITE, "write" },
				   { TLFS_ACT_FSYNC, "fsync" }, { TLFS_ACT_TRUNCATE, "truncate" }),
		  __entry->offset, __entry->len, __entry->size)
);

TRACE_EVENT(tlfs_auto_apply,
	TP_PROTO(struct inode *inode, u8 reason),
	TP_ARGS(inode, reason),
	TP_STRUCT__entry(
		__field(dev_t, dev)
		__field(u64, ino)
		__field(u8, reason)
	),
	TP_fast_assign(
		__entry->dev = inode->i_sb->s_dev;
		__entry->ino = inode->i_ino;
		__entry->reason = reason;
	),
	TP_printk("dev %d:%d ino %llu reason %u", MAJOR(__entry->dev), MINOR(__entry->dev), __entry->ino,
		  __entry->reason)
);

TRACE_EVENT(tlfs_file_behave,
	TP_PROTO(struct super_block *sb, u64 ino, const struct tlfs_file_behave *b),
	TP_ARGS(sb, ino, b),
	TP_STRUCT__entry(
		__field(dev_t, dev)
		__field(u64, ino)
		__array(u16, kinds, TLFS_WRITE_KINDS)
		__array(u16, sizes, TLFS_SIZE_BUCKETS)
		__array(u16, jumps, TLFS_JUMP_BUCKETS)
		__array(u16, gaps, TLFS_GAP_BUCKETS)
		__field(u16, fsyncs)
		__field(u16, truncates)
		__field(u16, window_moves)
	),
	TP_fast_assign(
		__entry->dev = sb->s_dev;
		__entry->ino = ino;
		memcpy(__entry->kinds, b->kinds, sizeof(b->kinds));
		memcpy(__entry->sizes, b->sizes, sizeof(b->sizes));
		memcpy(__entry->jumps, b->jumps, sizeof(b->jumps));
		memcpy(__entry->gaps, b->gaps, sizeof(b->gaps));
		__entry->fsyncs = b->fsyncs;
		__entry->truncates = b->truncates;
		__entry->window_moves = b->window_moves;
	),
	TP_printk("dev %d:%d ino %llu kinds %s sizes %s jumps %s gaps %s fsyncs %u truncates %u window_moves %u",
		  MAJOR(__entry->dev), MINOR(__entry->dev), __entry->ino,
		  __print_array(__entry->kinds, TLFS_WRITE_KINDS, sizeof(u16)),
		  __print_array(__entry->sizes, TLFS_SIZE_BUCKETS, sizeof(u16)),
		  __print_array(__entry->jumps, TLFS_JUMP_BUCKETS, sizeof(u16)),
		  __print_array(__entry->gaps, TLFS_GAP_BUCKETS, sizeof(u16)), __entry->fsyncs, __entry->truncates,
		  __entry->window_moves)
);

TRACE_EVENT(tlfs_dir_behave,
	TP_PROTO(struct super_block *sb, u64 ino, const struct tlfs_dir_behave *b),
	TP_ARGS(sb, ino, b),
	TP_STRUCT__entry(
		__field(dev_t, dev)
		__field(u64, ino)
		__field(s32, net)
		__field(u16, grew)
		__array(u16, made, TLFS_CHILD_KINDS)
		__array(u16, gone, TLFS_CHILD_KINDS)
		__array(u16, ages, TLFS_AGE_BUCKETS)
		__array(u16, gone_sizes, TLFS_GONE_SIZE_BUCKETS)
		__array(u16, renames, TLFS_RENAME_KINDS)
		__array(u16, gaps, TLFS_GAP_BUCKETS)
		__field(u16, late)
		__field(u16, rewritten)
		__field(u16, churning)
	),
	TP_fast_assign(
		__entry->dev = sb->s_dev;
		__entry->ino = ino;
		__entry->net = b->net;
		__entry->grew = b->grew;
		memcpy(__entry->made, b->made, sizeof(b->made));
		memcpy(__entry->gone, b->gone, sizeof(b->gone));
		memcpy(__entry->ages, b->ages, sizeof(b->ages));
		memcpy(__entry->gone_sizes, b->gone_sizes, sizeof(b->gone_sizes));
		memcpy(__entry->renames, b->renames, sizeof(b->renames));
		memcpy(__entry->gaps, b->gaps, sizeof(b->gaps));
		__entry->late = b->late;
		__entry->rewritten = b->rewritten;
		__entry->churning = b->churning;
	),
	TP_printk("dev %d:%d ino %llu net %d grew %u made %s gone %s ages %s gone_sizes %s renames %s gaps %s "
		  "late %u rewritten %u churning %u",
		  MAJOR(__entry->dev), MINOR(__entry->dev), __entry->ino, __entry->net, __entry->grew,
		  __print_array(__entry->made, TLFS_CHILD_KINDS, sizeof(u16)),
		  __print_array(__entry->gone, TLFS_CHILD_KINDS, sizeof(u16)),
		  __print_array(__entry->ages, TLFS_AGE_BUCKETS, sizeof(u16)),
		  __print_array(__entry->gone_sizes, TLFS_GONE_SIZE_BUCKETS, sizeof(u16)),
		  __print_array(__entry->renames, TLFS_RENAME_KINDS, sizeof(u16)),
		  __print_array(__entry->gaps, TLFS_GAP_BUCKETS, sizeof(u16)), __entry->late, __entry->rewritten,
		  __entry->churning)
);

TRACE_EVENT(tlfs_gate_dir,
	TP_PROTO(struct super_block *sb, u64 ino, const struct tlfs_gate_dir *g),
	TP_ARGS(sb, ino, g),
	TP_STRUCT__entry(
		__field(dev_t, dev)
		__field(u64, ino)
		__field(u32, stuck)
		__field(u32, files)
		__field(u32, subdirs)
		__field(u32, proof)
		__field(u32, tree_proof)
		__field(u32, switched)
	),
	TP_fast_assign(
		__entry->dev = sb->s_dev;
		__entry->ino = ino;
		__entry->stuck = g->stuck;
		__entry->files = g->ring[TLFS_GATE_FILE].young;
		__entry->subdirs = g->ring[TLFS_GATE_SUBDIR].young;
		__entry->proof = g->proof;
		__entry->tree_proof = g->tree_proof;
		__entry->switched = g->switched;
	),
	TP_printk("dev %d:%d ino %llu stuck %u files %u subdirs %u proof %u tree_proof %u switched %u",
		  MAJOR(__entry->dev), MINOR(__entry->dev), __entry->ino, __entry->stuck, __entry->files,
		  __entry->subdirs, __entry->proof, __entry->tree_proof, __entry->switched)
);

TRACE_EVENT(tlfs_defrag_file,
	TP_PROTO(dev_t dev, u64 ino, u64 moved, int ret, u64 start),
	TP_ARGS(dev, ino, moved, ret, start),
	TP_STRUCT__entry(
		__field(dev_t, dev)
		__field(u64, ino)
		__field(u64, moved)
		__field(int, ret)
		__field(u64, ns)
	),
	TP_fast_assign(
		__entry->dev = dev;
		__entry->ino = ino;
		__entry->moved = moved;
		__entry->ret = ret;
		__entry->ns = TLFS_TRACE_SINCE(start);
	),
	TP_printk("dev %d:%d ino %llu moved %llu ret %d ns %llu", MAJOR(__entry->dev), MINOR(__entry->dev),
		  __entry->ino, __entry->moved, __entry->ret, __entry->ns)
);

#endif

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH .
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE trace
#include <trace/define_trace.h>
