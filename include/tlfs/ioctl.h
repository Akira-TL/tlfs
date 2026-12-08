/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _TLFS_IOCTL_H
#define _TLFS_IOCTL_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define TLFS_COMM_LEN 16

#define TLFS_POLICY_FULL	0
#define TLFS_POLICY_NO_HISTORY	1
#define TLFS_POLICY_VOLATILE	2
#define TLFS_POLICY_SET_HERE	1
#define TLFS_POLICY_IN_PLACE	2
#define TLFS_POLICY_INACTIVE	4
#define TLFS_POLICY_INHERIT	8
#define TLFS_POLICY_AUTO_SET	16
#define TLFS_POLICY_RECURSIVE	32
#define TLFS_POLICY_FORCED	64
#define TLFS_POLICY_SET_IN_PLACE	128
#define TLFS_POLICY_IN_PLACE_INACTIVE	256
#define TLFS_POLICY_SET_COMPRESS	512
#define TLFS_POLICY_COMPRESS	1024
#define TLFS_POLICY_FLAG_REASON(flags)	((flags) >> 24)
#define TLFS_AUTO_NAME_LIST	1
#define TLFS_AUTO_SHORT_LIVED	2
#define TLFS_AUTO_RANDOM_WRITES	3
#define TLFS_AUTO_GATE_DIR	4
#define TLFS_AUTO_GATE_FILE	5
#define TLFS_AUTO_GATE_IN_PLACE	6
#define TLFS_AUTO_PATH_MAX	1024

struct tlfs_auto_arg {
	__u64 ino;
	__u32 reason;
	__u32 len;
	char path[TLFS_AUTO_PATH_MAX];
};

struct tlfs_policy_arg {
	__u32 tier;
	__u32 flags;
	__u64 source;
};

struct tlfs_version_info {
	__u64 version;
	__u64 size;
	__s64 time_sec;
	__u32 time_nsec;
	__u32 uid;
	__u32 gid;
	__u32 pid;
	char comm[TLFS_COMM_LEN];
	__u32 flags;
	__u32 reserved;
	__u64 group;
};

#define TLFS_VERSION_INFO_LINES 1

struct tlfs_versions_arg {
	__u64 start;
	__u64 buf;
	__u32 count;
	__u32 filled;
	__u64 latest;
};

struct tlfs_read_version_arg {
	__u64 version;
	__u64 offset;
	__u64 len;
	__u64 buf;
};

struct tlfs_dir_change_info {
	__u64 change;
	__s64 time_sec;
	__u32 time_nsec;
	__u32 uid;
	__u32 pid;
	__u8 op;
	__u8 type1;
	__u8 type2;
	__u8 reserved0;
	char comm[TLFS_COMM_LEN];
	__u64 ino1;
	__u64 ino2;
	__u64 lineage;
	__u64 version;
	__u16 len1;
	__u16 len2;
	__u32 reserved1;
	char name1[256];
	char name2[256];
};

struct tlfs_dir_changes_arg {
	__u64 start;
	__u64 buf;
	__u32 count;
	__u32 filled;
	__u64 latest;
};

struct tlfs_read_removed_arg {
	__u64 change;
	__u64 offset;
	__u64 len;
	__u64 buf;
};

struct tlfs_line_info {
	__u64 rec;
	__u64 version;
	__u32 line_id;
	__u32 offset;
	__u32 len;
	__u32 reserved;
};

struct tlfs_lines_arg {
	__u64 version;
	__u32 start;
	__u32 count;
	__u64 info;
	__u64 text;
	__u32 text_len;
	__u32 filled;
	__u32 total;
	__u32 flags;
};

#define TLFS_LINES_INFO_CRLF	1
#define TLFS_LINES_INFO_NOEOL	2

struct tlfs_edit_range {
	__u32 start;
	__u32 count;
	__u32 lines;
	__u32 len;
	__u64 text;
};

struct tlfs_edit_file {
	__s32 fd;
	__u32 nranges;
	__u64 base;
	__u64 ranges;
	__u64 version;
	__u64 conflicts;
	__u32 max_conflicts;
	__u32 nconflicts;
};

struct tlfs_edit_arg {
	__u64 files;
	__u32 nfiles;
	__u32 agent_len;
	__u64 agent;
	__u64 group;
};

struct tlfs_group_info {
	__u64 group;
	__s64 time_sec;
	__u32 time_nsec;
	__u32 uid;
	__u32 pid;
	__u32 nfiles;
	char comm[TLFS_COMM_LEN];
	char agent[64];
	__u64 ino[64];
	__u64 version[64];
};

struct tlfs_conflict_info {
	__u64 id;
	__u64 base;
	__u64 theirs;
	__u64 ours;
	__u64 group;
	__s64 time_sec;
	__u32 uid;
	__u32 pid;
	__u32 base_start;
	__u32 base_count;
	__u32 ours_off;
	__u32 ours_len;
	__u32 theirs_off;
	__u32 theirs_len;
	__u8 state;
	__u8 kind;
	__u8 reserved[6];
	char comm[TLFS_COMM_LEN];
};

struct tlfs_conflicts_arg {
	__u64 start;
	__u64 info;
	__u64 text;
	__u32 count;
	__u32 filled;
	__u32 text_len;
	__u32 reserved;
};

#define TLFS_EVENT_NEW		1
#define TLFS_EVENT_RESOLVED	2
#define TLFS_EVENT_LOST		3

struct tlfs_event {
	__u32 size;
	__u16 type;
	__u16 kind;
	__u64 conflict;
	__u64 ino;
	__u64 base;
	__u64 theirs;
	__u64 ours;
	__u64 lost;
	__u32 our_uid;
	__u32 our_pid;
	__u32 their_uid;
	__u32 their_pid;
	char our_comm[TLFS_COMM_LEN];
	char their_comm[TLFS_COMM_LEN];
	__u32 base_start;
	__u32 base_count;
	__u32 path_len;
	__u32 agent_len;
	__u32 ours_len;
	__u32 theirs_len;
};

#define TLFS_REVERT_FILE	1
#define TLFS_REVERT_DIR		2
#define TLFS_REVERT_GROUP	3
#define TLFS_REVERT_BY_VERSION	1
#define TLFS_REVERT_BY_TIME	2
#define TLFS_REVERT_BY_SNAPSHOT	3

struct tlfs_revert_arg {
	__u32 kind;
	__u32 by;
	__u64 target;
	__u64 version;
	__u64 group;
	__u64 conflicts;
	__u32 max_conflicts;
	__u32 nconflicts;
	__u32 restored;
	__u32 removed;
	__u32 reverted;
	__u32 skipped;
};

#define TLFS_SNAPSHOT_CREATE	1
#define TLFS_SNAPSHOT_DELETE	2
#define TLFS_SNAPSHOT_LIST	3

struct tlfs_snapshot_info {
	__u64 id;
	__s64 time_sec;
	__u64 scope;
	__u64 seq;
	__u32 time_nsec;
	__u32 uid;
	__u32 name_len;
	__u32 reserved;
	char name[64];
};

struct tlfs_snapshot_arg {
	__u32 op;
	__u32 name_len;
	__u64 name;
	__u64 id;
	__u64 list;
	__u32 count;
	__u32 filled;
};

struct tlfs_read_at_arg {
	__u64 ino;
	__u64 snapshot;
	__u64 offset;
	__u64 len;
	__u64 buf;
};

#define TLFS_HISTORY_GET	1
#define TLFS_HISTORY_SET	2
#define TLFS_HISTORY_GC		3
#define TLFS_HISTORY_GC_ALL	1

struct tlfs_history_arg {
	__u32 op;
	__u32 flags;
	__u64 percent;
	__u64 keep_versions;
	__u64 total_blocks;
	__u64 free_blocks;
	__u64 history_blocks;
	__u64 line_bytes;
	__u64 limit_blocks;
	__u64 snapshots;
	__u64 freed_blocks;
	__u64 lines_max;
};

#define TLFS_BRANCH_CREATE	1
#define TLFS_BRANCH_DELETE	2
#define TLFS_BRANCH_LIST	3
#define TLFS_BRANCH_FREEZE	4
#define TLFS_BRANCH_INFO_READONLY	1

struct tlfs_branch_info {
	__u64 id;
	__u64 parent;
	__s64 ctime_sec;
	__u32 name_len;
	__u32 flags;
	char name[64];
};

struct tlfs_branch_arg {
	__u32 op;
	__u32 name_len;
	__u64 name;
	__u64 parent;
	__u64 id;
	__u64 list;
	__u32 count;
	__u32 filled;
};

#define TLFS_WORKTREE_ADD	1
#define TLFS_WORKTREE_REMOVE	2
#define TLFS_WORKTREE_LIST	3
#define TLFS_WORKTREE_GIT	1
#define TLFS_WORKTREE_DELETE_BRANCH	2

struct tlfs_send_arg {
	__u64 snap;
	__u64 parent;
	__s32 out_fd;
	__u32 flags;
};

struct tlfs_resize_arg {
	__u64 blocks;
};

struct tlfs_worktree_info {
	__u64 ino;
	__u64 branch;
	__u64 root;
	__u64 link_branch;
	__u32 path_len;
	__u32 reserved;
	char path[512];
};

struct tlfs_worktree_arg {
	__u32 op;
	__u32 flags;
	__s32 src_fd;
	__u32 name_len;
	__u64 name;
	__u64 path;
	__u32 path_len;
	__u32 count;
	__u64 branch;
	__u64 list;
	__u64 start;
	__u32 filled;
	__u32 reserved;
};

#define TLFS_MERGE_CHECK		1
#define TLFS_MERGE_CONFLICT_NAME	1
#define TLFS_MERGE_CONFLICT_DELETE	2
#define TLFS_MERGE_CONFLICT_CONTENT	3
#define TLFS_MERGE_CONFLICT_LINES	4

struct tlfs_merge_conflict {
	__u64 ino;
	__u32 kind;
	__u32 reserved;
};

struct tlfs_merge_arg {
	__s32 src_fd;
	__u32 flags;
	__u64 conflicts;
	__u32 max_conflicts;
	__u32 nconflicts;
	__u32 created;
	__u32 added;
	__u32 removed;
	__u32 updated;
	__u32 merged;
	__u32 reserved;
};

#define TLFS_ACL_GET	1
#define TLFS_ACL_SET	2
#define TLFS_ACL_DROP	3

struct tlfs_ace_info {
	__u8 kind;
	__u8 flags;
	__u16 rights;
	__u32 id;
};

struct tlfs_acl_arg {
	__u32 op;
	__u32 count;
	__u32 level;
	__u32 present;
	__u64 entries;
};

struct tlfs_resolve_arg {
	__u64 id;
	__u32 choice;
	__u32 reserved;
};

#define TLFS_RESOLVE_OURS	1
#define TLFS_RESOLVE_THEIRS	2

struct tlfs_owner {
	__u64 branch;
	__u64 objectid;
	__u64 block;
	__u32 refs;
	__u32 reserved;
};

struct tlfs_owners_arg {
	__u64 bnr;
	__u64 entries;
	__u32 count;
	__u32 total;
};

struct tlfs_change {
	__u64 ino;
	__u64 parent;
	__u64 size;
	__u64 transid;
	__u32 mode;
	__u32 nlink;
};

struct tlfs_changes_arg {
	__u64 since;
	__u64 after;
	__u64 generation;
	__u64 entries;
	__u32 count;
	__u32 done;
};

#define TLFS_SCRUB_BAD_MAX 32

struct tlfs_scrub_bad {
	__u64 branch;
	__u64 ino;
	__u64 block;
	__u64 bytenr;
};

struct tlfs_scrub_arg {
	__u64 nodes;
	__u64 node_repaired;
	__u64 node_failed;
	__u64 data_blocks;
	__u64 data_errors;
	__u32 nbad;
	__u32 reserved;
	struct tlfs_scrub_bad bad[TLFS_SCRUB_BAD_MAX];
};

#define TLFS_IOC_VERSIONS	_IOWR('T', 0xe0, struct tlfs_versions_arg)
#define TLFS_IOC_READ_VERSION	_IOW('T', 0xe1, struct tlfs_read_version_arg)
#define TLFS_IOC_LINES		_IOWR('T', 0xe4, struct tlfs_lines_arg)
#define TLFS_IOC_EDIT		_IOWR('T', 0xe5, struct tlfs_edit_arg)
#define TLFS_IOC_GROUP		_IOWR('T', 0xe6, struct tlfs_group_info)
#define TLFS_IOC_CONFLICTS	_IOWR('T', 0xe7, struct tlfs_conflicts_arg)
#define TLFS_IOC_RESOLVE	_IOW('T', 0xe8, struct tlfs_resolve_arg)
#define TLFS_IOC_WATCH		_IO('T', 0xe9)
#define TLFS_IOC_REVERT		_IOWR('T', 0xea, struct tlfs_revert_arg)
#define TLFS_IOC_SNAPSHOT	_IOWR('T', 0xeb, struct tlfs_snapshot_arg)
#define TLFS_IOC_READ_AT	_IOW('T', 0xec, struct tlfs_read_at_arg)
#define TLFS_IOC_HISTORY	_IOWR('T', 0xed, struct tlfs_history_arg)
#define TLFS_IOC_BRANCH		_IOWR('T', 0xee, struct tlfs_branch_arg)
#define TLFS_IOC_WORKTREE	_IOWR('T', 0xef, struct tlfs_worktree_arg)
#define TLFS_IOC_SEND		_IOW('T', 0xfa, struct tlfs_send_arg)
#define TLFS_IOC_MERGE		_IOWR('T', 0xf0, struct tlfs_merge_arg)
#define TLFS_IOC_ACL		_IOWR('T', 0xf1, struct tlfs_acl_arg)
#define TLFS_IOC_GET_POLICY	_IOR('T', 0xf2, struct tlfs_policy_arg)
#define TLFS_IOC_SET_POLICY	_IOW('T', 0xf3, struct tlfs_policy_arg)
#define TLFS_IOC_AUTO_NEXT	_IOWR('T', 0xf4, struct tlfs_auto_arg)
#define TLFS_IOC_DEFRAG		_IO('T', 0xf5)
#define TLFS_IOC_RESIZE		_IOWR('T', 0xf9, struct tlfs_resize_arg)
#define TLFS_IOC_SCRUB		_IOR('T', 0xf6, struct tlfs_scrub_arg)
#define TLFS_IOC_CHANGES	_IOWR('T', 0xf7, struct tlfs_changes_arg)
#define TLFS_IOC_OWNERS		_IOWR('T', 0xf8, struct tlfs_owners_arg)
#define TLFS_IOC_DIR_CHANGES	_IOWR('T', 0xe2, struct tlfs_dir_changes_arg)
#define TLFS_IOC_READ_REMOVED	_IOW('T', 0xe3, struct tlfs_read_removed_arg)

#endif
