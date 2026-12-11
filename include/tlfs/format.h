/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _TLFS_FORMAT_H
#define _TLFS_FORMAT_H

#include <linux/types.h>

#define TLFS_SUPER_MAGIC	0x53464c54
#define TLFS_NODE_MAGIC		0x444e4c54
#define TLFS_RC_MAGIC		0x43524c54
#define TLFS_ANCHOR_MAGIC	0x41474c54
#define TLFS_LOG_MAGIC		0x474c4c54
#define TLFS_INTENT_MAGIC	0x4e494c54
#define TLFS_REGION_MAGIC	0x47524c54
#define TLFS_VERSION		1

#define TLFS_FEATURE_COMPAT_POLICY	(1ULL << 0)
#define TLFS_FEATURE_COMPAT_TRANSID	(1ULL << 1)
#define TLFS_FEATURE_COMPAT_SUPP	(TLFS_FEATURE_COMPAT_POLICY | TLFS_FEATURE_COMPAT_TRANSID)
#define TLFS_FEATURE_RO_COMPAT_BACKREFS	(1ULL << 0)
#define TLFS_FEATURE_RO_COMPAT_ACL_MARK	(1ULL << 1)
#define TLFS_FEATURE_RO_COMPAT_SUPP	(TLFS_FEATURE_RO_COMPAT_BACKREFS | TLFS_FEATURE_RO_COMPAT_ACL_MARK)
#define TLFS_FEATURE_INCOMPAT_NAME_LOG	(1ULL << 0)
#define TLFS_FEATURE_INCOMPAT_INLINE	(1ULL << 1)
#define TLFS_FEATURE_INCOMPAT_DATA_CSUM	(1ULL << 2)
#define TLFS_FEATURE_INCOMPAT_DUP_META	(1ULL << 3)
#define TLFS_FEATURE_INCOMPAT_GROWN	(1ULL << 4)
#define TLFS_FEATURE_INCOMPAT_COMPRESSED	(1ULL << 5)
#define TLFS_FEATURE_INCOMPAT_LOG_RANGE	(1ULL << 6)
#define TLFS_FEATURE_INCOMPAT_NODE16K	(1ULL << 7)
#define TLFS_FEATURE_INCOMPAT_DIR_FILES	(1ULL << 8)
#define TLFS_FEATURE_INCOMPAT_CONFLICT_IDS	(1ULL << 9)
#define TLFS_FEATURE_INCOMPAT_SUPP	(TLFS_FEATURE_INCOMPAT_NAME_LOG | TLFS_FEATURE_INCOMPAT_INLINE | \
				 TLFS_FEATURE_INCOMPAT_DATA_CSUM | TLFS_FEATURE_INCOMPAT_DUP_META | \
				 TLFS_FEATURE_INCOMPAT_GROWN | TLFS_FEATURE_INCOMPAT_COMPRESSED | \
				 TLFS_FEATURE_INCOMPAT_LOG_RANGE | TLFS_FEATURE_INCOMPAT_NODE16K | \
				 TLFS_FEATURE_INCOMPAT_DIR_FILES | TLFS_FEATURE_INCOMPAT_CONFLICT_IDS)
#define TLFS_NODE_BLOCKS(incompat)	(TLFS_NODE_SPAN * ((incompat) & TLFS_FEATURE_INCOMPAT_DUP_META ? 2 : 1))

#define TLFS_BLOCK_SHIFT	12
#define TLFS_BLOCK_SIZE		(1U << TLFS_BLOCK_SHIFT)
#define TLFS_NODE_SHIFT		14
#define TLFS_NODE_SIZE		(1U << TLFS_NODE_SHIFT)
#define TLFS_NODE_SPAN		(TLFS_NODE_SIZE / TLFS_BLOCK_SIZE)
#define TLFS_SB_FIRST		1
#define TLFS_SB_SLOTS		2
#define TLFS_RC_START		(TLFS_SB_FIRST + TLFS_SB_SLOTS)
#define TLFS_RC_HEADER		32
#define TLFS_RC_PER_PAGE	((TLFS_BLOCK_SIZE - TLFS_RC_HEADER) / 4)
#define TLFS_LOG_ANCHORS	2
#define TLFS_LOG_ANCHOR(rc_pages)	(TLFS_RC_START + 2 * (rc_pages))
#define TLFS_INTENT_BLOCKS	16
#define TLFS_INTENT(rc_pages)		(TLFS_LOG_ANCHOR(rc_pages) + TLFS_LOG_ANCHORS)
#define TLFS_DATA_START(rc_pages)	(TLFS_INTENT(rc_pages) + TLFS_INTENT_BLOCKS)
#define TLFS_RC_PAGES(total)		(((total) + TLFS_RC_PER_PAGE - 1) / TLFS_RC_PER_PAGE)
#define TLFS_REGION_BLOCKS(pages)	(1 + 2 * (pages))

#define TLFS_ROOT_INO		256
#define TLFS_FIRST_INO		257
#define TLFS_MAIN_BRANCH	1
#define TLFS_ROOT_TREE		0
#define TLFS_ORPHAN_OBJECTID	2
#define TLFS_HISTORY_OBJECTID	3
#define TLFS_GROUP_OBJECTID	4
#define TLFS_SNAP_OBJECTID	5
#define TLFS_WORKTREE_OBJECTID	6
#define TLFS_AUTO_OBJECTID	7
#define TLFS_CSUM_OBJECTID	8
#define TLFS_BACKREF_OBJECTID	9
#define TLFS_HISTORY_PERCENT	10
#define TLFS_MAX_LEVEL		8
#define TLFS_NAME_LEN		255
#define TLFS_BRANCH_NAME_LEN	63
#define TLFS_BRANCH_READONLY	1
#define TLFS_INLINE_CHUNK	512
#define TLFS_INLINE_MAX		2048
#define TLFS_INLINE_BORN	(~0ULL)

#define TLFS_INODE_KEY		1
#define TLFS_DIRENT_KEY		2
#define TLFS_DIRINDEX_KEY	3
#define TLFS_EXTENT_KEY		4
#define TLFS_INLINE_KEY		5
#define TLFS_XATTR_KEY		6
#define TLFS_ORPHAN_KEY		7
#define TLFS_VERSION_KEY	8
#define TLFS_HISTORY_KEY	9
#define TLFS_GRAVE_KEY		10
#define TLFS_LINEAGE_KEY	11
#define TLFS_DIRLOG_KEY		12
#define TLFS_LINE_KEY		13
#define TLFS_LINEVER_KEY	14
#define TLFS_LINESTATE_KEY	15
#define TLFS_GROUP_KEY		16
#define TLFS_CONFLICT_KEY	17
#define TLFS_SNAP_KEY		18
#define TLFS_WORKTREE_KEY	19
#define TLFS_ACL_KEY		20
#define TLFS_CRYPT_KEY		21
#define TLFS_VERITY_KEY		22
#define TLFS_VERITY_DESC_KEY	23
#define TLFS_AUTO_KEY		24
#define TLFS_CSUM_KEY		26
#define TLFS_BACKREF_KEY	27
#define TLFS_BRANCH_KEY		32

struct tlfs_disk_key {
	__le64 objectid;
	__u8 type;
	__le64 offset;
} __attribute__((__packed__));

struct tlfs_timespec {
	__le64 sec;
	__le32 nsec;
	__le32 reserved;
};

struct tlfs_super {
	__le32 csum;
	__le32 magic;
	__le32 version;
	__le32 block_size;
	__le64 generation;
	__le64 total_blocks;
	__le64 rc_pages;
	__le64 root_tree;
	__u8 root_level;
	__u8 reserved0[7];
	__le64 next_ino;
	__le64 next_branch;
	__le64 free_blocks;
	__le64 feature_incompat;
	__u8 uuid[16];
	char label[64];
	__le64 inode_count;
	__le64 history_blocks;
	__le64 next_seq;
	__le64 history_percent;
	__le64 line_bytes;
	__le64 next_group;
	__le64 next_conflict;
	__le64 next_snapshot;
	__le64 keep_versions;
	__le64 quota_ino[3];
	__le64 feature_compat;
	__le64 feature_ro_compat;
	__le64 rc_ext;
	__le64 lines_max;
	__le64 reserved[16];
};

struct tlfs_rc_region {
	__le32 csum;
	__le32 magic;
	__le64 fsid;
	__le64 first_page;
	__le64 pages;
	__le64 prev;
};

struct tlfs_rc_page {
	__le32 csum;
	__le32 magic;
	__le64 generation;
	__le64 index;
	__le64 fsid;
	__le32 count[TLFS_RC_PER_PAGE];
};

#define TLFS_INTENT_ALL		1
#define TLFS_INTENT_RANGES	((TLFS_BLOCK_SIZE - 40) / sizeof(struct tlfs_intent_range))

struct tlfs_intent_range {
	__le64 first;
	__le64 count;
};

struct tlfs_intent {
	__le32 csum;
	__le32 magic;
	__le64 generation;
	__le64 fsid;
	__le32 index;
	__le32 nranges;
	__le32 flags;
	__le32 reserved;
	struct tlfs_intent_range range[];
};

struct tlfs_log_anchor {
	__le32 csum;
	__le32 magic;
	__le64 committed;
	__le64 seq;
	__le64 head;
	__le64 reserved[4];
};

struct tlfs_log_block {
	__le32 csum;
	__le32 magic;
	__le64 bytenr;
	__le64 committed;
	__le64 seq;
	__le64 prev;
	__le32 used;
	__le32 reserved;
};

#define TLFS_LOG_INODE		1
#define TLFS_LOG_DROP_EXTENTS	2
#define TLFS_LOG_EXTENTS	3
#define TLFS_LOG_VERSION	4

struct tlfs_log_record {
	__le16 type;
	__le16 len;
	__le32 branch;
	__le64 ino;
};

struct tlfs_log_extent {
	__le64 first;
	__le64 count;
	__le64 bytenr;
	__le64 flags;
};

struct tlfs_node_header {
	__le32 csum;
	__le32 magic;
	__le64 bytenr;
	__le64 generation;
	__le64 owner;
	__le16 nritems;
	__u8 level;
	__u8 reserved[5];
};

struct tlfs_item {
	struct tlfs_disk_key key;
	__le16 offset;
	__le16 size;
} __attribute__((__packed__));

struct tlfs_key_ptr {
	struct tlfs_disk_key key;
	__le64 blockptr;
	__le64 generation;
} __attribute__((__packed__));

struct tlfs_inode_item {
	__le64 size;
	__le64 blocks;
	__le64 generation;
	__le64 flags;
	__le64 parent;
	__le64 dir_seq;
	__le32 mode;
	__le32 uid;
	__le32 gid;
	__le32 nlink;
	__le32 rdev;
	__le32 projid;
	struct tlfs_timespec atime;
	struct tlfs_timespec mtime;
	struct tlfs_timespec ctime;
	struct tlfs_timespec btime;
	__le64 versions;
	__le64 history;
	__le64 lineage;
	__le64 state;
	__le64 changes;
	__le64 policy;
	__le64 transid;
	__le32 files;
	__le32 reserved;
};

#define TLFS_CSUM_PER_ITEM	64

#define TLFS_BACKREF_BLOCKS	64
#define TLFS_BACKREF_SLOT_BITS	24
#define TLFS_BACKREF_OFFSET(bnr, slot) \
	((((bnr) / TLFS_BACKREF_BLOCKS) << TLFS_BACKREF_SLOT_BITS) | (slot))

struct tlfs_backref {
	__le64 objectid;
	__le64 shift;
	__le64 mask;
	__le32 refs;
	__le32 reserved;
};

struct tlfs_csum_item {
	__le64 present;
	__le32 crc[TLFS_CSUM_PER_ITEM];
};

struct tlfs_dirent {
	__le64 ino;
	__le64 index;
	__le16 name_len;
	__u8 type;
	__u8 reserved[5];
};

#define TLFS_EXTENT_UNWRITTEN	1
#define TLFS_EXTENT_COMPRESSED	2
#define TLFS_COMPRESS_ZSTD	1
#define TLFS_ZUNIT_BLOCKS	32
#define TLFS_UNIT_HEADER	4
#define TLFS_EXTENT_FLAG_MASK	0xffffULL
#define TLFS_EXTENT_BORN_SHIFT	16

struct tlfs_extent {
	__le64 bytenr;
	__le64 blocks;
	__le64 flags;
};

struct tlfs_zextent {
	struct tlfs_extent ext;
	__le16 disk_blocks;
	__le16 ram_blocks;
	__le16 skip;
	__u8 algo;
	__u8 reserved;
};

struct tlfs_version_item {
	__le64 size;
	__le64 history;
	struct tlfs_timespec time;
	__le32 uid;
	__le32 gid;
	__le32 pid;
	__le32 reserved0;
	char comm[16];
	__le64 seq;
	__le64 flags;
	__le64 first_rec;
	__le64 group;
};

#define TLFS_VERSION_LINES	1

struct tlfs_history_item {
	__le64 lineage;
	__le64 version;
};

#define TLFS_INODE_RETIRED	1
#define TLFS_INODE_WORKTREE	2
#define TLFS_INODE_SYSTEM	4
#define TLFS_INODE_ENCRYPTED	8
#define TLFS_INODE_VERITY	16
#define TLFS_INODE_INLINE	32
#define TLFS_INODE_UNSEALED	64
#define TLFS_INODE_ACL		128
#define TLFS_POLICY_TIER	0xff
#define TLFS_POLICY_LOCAL	0x100
#define TLFS_POLICY_AUTO	0x200
#define TLFS_POLICY_PINNED	0x400
#define TLFS_POLICY_FORCE	0x800
#define TLFS_POLICY_IN_PLACE_BIT	0x1000
#define TLFS_POLICY_COMPRESS_BIT	0x2000
#define TLFS_POLICY_FORCE_ALL	0x4000
#define TLFS_POLICY_REASON_SHIFT	16
#define TLFS_CRYPT_CONTEXT_MAX	40

struct tlfs_lineage_item {
	__le64 owner;
	__le64 born;
};

struct tlfs_grave {
	__le64 ino;
	__le16 name_len;
	__u8 reserved[6];
};

#define TLFS_DIR_ADD		1
#define TLFS_DIR_REMOVE		2
#define TLFS_DIR_RENAME		3
#define TLFS_DIR_REPLACE	4
#define TLFS_DIR_EXCHANGE	5
#define TLFS_DIR_MOVE_OUT	6
#define TLFS_DIR_MOVE_IN	7
#define TLFS_DIR_CHANGES_KEPT	4096

struct tlfs_dir_change {
	__u8 op;
	__u8 type1;
	__u8 type2;
	__u8 reserved0;
	__le32 uid;
	__le32 pid;
	__le16 len1;
	__le16 len2;
	struct tlfs_timespec time;
	char comm[16];
	__le64 ino1;
	__le64 ino2;
	__le64 lineage;
	__le64 version;
};

#define TLFS_LINE_CONT		1
#define TLFS_LINE_MAX		512
#define TLFS_LINE_PARTS		8
#define TLFS_LINES_FILE_MAX	(256 * 1024)
#define TLFS_LINES_FILE_MIN	4096

struct tlfs_line_rec {
	__le32 line_id;
	__le16 len;
	__u8 flags;
	__u8 reserved;
};

#define TLFS_LINEVER_DELTA	1
#define TLFS_LINEVER_CHECKPOINT	2
#define TLFS_LINES_CRLF		1
#define TLFS_LINES_NOEOL	2

struct tlfs_linever {
	__u8 kind;
	__u8 flags;
	__le16 count;
	__le32 lines;
};

struct tlfs_line_hunk {
	__le32 pos;
	__le32 del;
	__le32 ins;
};

struct tlfs_line_state {
	__le64 next_rec;
	__le64 next_line;
	__le64 converted;
	__le64 since_checkpoint;
};

#define TLFS_GROUP_FILES	64
#define TLFS_GROUP_AGENT	64
#define TLFS_GROUPS_KEPT	100000

struct tlfs_group_file {
	__le64 ino;
	__le64 lineage;
	__le64 version;
};

struct tlfs_group {
	struct tlfs_timespec time;
	__le32 uid;
	__le32 pid;
	char comm[16];
	__le16 nfiles;
	__le16 agent_len;
	__u8 reserved[4];
};

#define TLFS_CONFLICT_OPEN	1
#define TLFS_CONFLICT_RESOLVED	2
#define TLFS_CONFLICT_CONFLICT	1
#define TLFS_CONFLICT_HINT	2
#define TLFS_CONFLICT_PART	896

#define TLFS_CONFLICT_LINE	12

struct tlfs_conflict {
	__u8 state;
	__u8 kind;
	__le16 reserved0;
	__le32 base_start;
	__le32 base_count;
	__le32 nlines;
	__le64 base;
	__le64 theirs;
	__le64 ours;
	__le64 group;
	__le64 resolver;
	__le32 before;
	__le32 after;
	struct tlfs_timespec time;
	__le32 uid;
	__le32 pid;
	char comm[16];
	__le32 ours_len;
	__le32 theirs_len;
};

#define TLFS_ACL_MAX		64
#define TLFS_ACL_ITEM_MAX	(8 + TLFS_ACL_MAX * 8)
#define TLFS_ACE_USER		1
#define TLFS_ACE_GROUP		2
#define TLFS_ACE_OWNER		3
#define TLFS_ACE_OWNER_GROUP	4
#define TLFS_ACE_EVERYONE	5
#define TLFS_ACE_INHERIT	1
#define TLFS_RIGHT_READ		1
#define TLFS_RIGHT_WRITE	2
#define TLFS_RIGHT_EXEC		4
#define TLFS_RIGHT_LIST		8
#define TLFS_RIGHT_DELETE	16
#define TLFS_RIGHT_ADMIN	32
#define TLFS_LEVEL_SYSTEM	5

struct tlfs_ace {
	__u8 kind;
	__u8 flags;
	__le16 rights;
	__le32 id;
};

struct tlfs_acl {
	__u8 level;
	__u8 reserved;
	__le16 count;
	__le32 reserved1;
};

#define TLFS_XATTR_USER		1
#define TLFS_XATTR_TRUSTED	2
#define TLFS_XATTR_SECURITY	3
#define TLFS_XATTR_PART		768

struct tlfs_xattr {
	__u8 index;
	__u8 name_len;
	__le16 reserved;
	__le32 value_len;
};

#define TLFS_WORKTREE_PATH	512

struct tlfs_worktree {
	__le64 branch;
	__le64 root;
	__le64 home;
	__le16 path_len;
	__u8 reserved[6];
};

#define TLFS_SNAP_NAME		64

struct tlfs_snapshot {
	__le64 seq;
	struct tlfs_timespec time;
	__le64 scope;
	__le32 uid;
	__le16 name_len;
	__u8 reserved[2];
};

struct tlfs_log_version {
	__le64 version;
	struct tlfs_version_item item;
};

#define TLFS_LOG_DROP_ITEMS	5
#define TLFS_LOG_ITEM		6
#define TLFS_LOG_DIR_OP		7
#define TLFS_LOG_INLINE		8
#define TLFS_LOG_CSUM		9
#define TLFS_LOG_DROP_RANGE	10

struct tlfs_log_range {
	__le64 first;
	__le64 end;
};

#define TLFS_DROP_KEEP_DIR	1

struct tlfs_log_drop_items {
	__le32 flags;
	__le32 reserved;
};

struct tlfs_log_csum {
	__le64 bytenr;
	__le32 crc[];
};

struct tlfs_log_item {
	struct tlfs_disk_key key;
} __attribute__((__packed__));

#define TLFS_DIR_OP_ADD		1
#define TLFS_DIR_OP_DEL		2
#define TLFS_DIR_OP_NOTE	3

struct tlfs_log_dir_op {
	__le64 id;
	__le64 dir;
	__le64 index;
	__le64 dir_seq;
	__le64 changes;
	struct tlfs_timespec mtime;
	struct tlfs_timespec ctime;
	__u8 kind;
	__u8 birth;
	__le16 len;
	__le32 reserved;
};

struct tlfs_branch_item {
	__le64 root;
	__u8 level;
	__u8 reserved0[7];
	__le64 parent;
	__le64 flags;
	__le64 generation;
	struct tlfs_timespec ctime;
	__le64 base_root;
	__u8 base_level;
	__u8 reserved1[7];
	__le64 inode_count;
	__le64 history_blocks;
	__u8 name_len;
	char name[TLFS_BRANCH_NAME_LEN];
	__le64 line_bytes;
	__le64 fork_seq;
	__le64 inherited_inodes;
	__le64 inherited_history;
	__le64 inherited_lines;
};

#define TLFS_NODE_HEADER	sizeof(struct tlfs_node_header)
#define TLFS_LEAF_SPACE		(TLFS_NODE_SIZE - TLFS_NODE_HEADER)
#define TLFS_PTRS_PER_NODE	(TLFS_LEAF_SPACE / sizeof(struct tlfs_key_ptr))

#endif
