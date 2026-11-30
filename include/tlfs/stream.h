/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef TLFS_STREAM_H
#define TLFS_STREAM_H

#include <linux/types.h>

#define TLFS_STREAM_MAGIC	"tlfssnd1"
#define TLFS_STREAM_VERSION	1
#define TLFS_STREAM_INCREMENTAL	1
#define TLFS_STREAM_DATA_MAX	(48 * 1024)

struct tlfs_stream_head {
	char magic[8];
	__le32 version;
	__le32 flags;
	__u8 name_len;
	__u8 parent_len;
	__u8 reserved[6];
};

struct tlfs_stream_cmd {
	__le16 cmd;
	__le16 reserved;
	__le32 len;
};

struct tlfs_stream_attr {
	__le16 type;
	__le16 reserved;
	__le32 len;
};

enum {
	TLFS_CMD_MKFILE = 1,
	TLFS_CMD_MKDIR,
	TLFS_CMD_MKNOD,
	TLFS_CMD_SYMLINK,
	TLFS_CMD_RENAME,
	TLFS_CMD_LINK,
	TLFS_CMD_UNLINK,
	TLFS_CMD_RMTREE,
	TLFS_CMD_WRITE,
	TLFS_CMD_PUNCH,
	TLFS_CMD_TRUNCATE,
	TLFS_CMD_CHOWN,
	TLFS_CMD_CHMOD,
	TLFS_CMD_UTIMES,
	TLFS_CMD_SETXATTR,
	TLFS_CMD_RMXATTR,
	TLFS_CMD_END,
	TLFS_CMD_MAX
};

enum {
	TLFS_ATTR_PATH = 1,
	TLFS_ATTR_PATH2,
	TLFS_ATTR_MODE,
	TLFS_ATTR_UID,
	TLFS_ATTR_GID,
	TLFS_ATTR_RDEV,
	TLFS_ATTR_SIZE,
	TLFS_ATTR_OFFSET,
	TLFS_ATTR_DATA,
	TLFS_ATTR_ATIME,
	TLFS_ATTR_MTIME,
	TLFS_ATTR_XNAME,
	TLFS_ATTR_MAX
};

struct tlfs_stream_time {
	__le64 sec;
	__le32 nsec;
	__le32 reserved;
};

#endif
