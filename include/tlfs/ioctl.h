/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _TLFS_IOCTL_H
#define _TLFS_IOCTL_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define TLFS_COMM_LEN 16

struct tlfs_version_info {
	__u64 version;
	__u64 size;
	__s64 time_sec;
	__u32 time_nsec;
	__u32 uid;
	__u32 gid;
	__u32 pid;
	char comm[TLFS_COMM_LEN];
};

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

#define TLFS_IOC_VERSIONS	_IOWR('T', 0xe0, struct tlfs_versions_arg)
#define TLFS_IOC_READ_VERSION	_IOW('T', 0xe1, struct tlfs_read_version_arg)

#endif
