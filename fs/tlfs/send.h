/* SPDX-License-Identifier: GPL-2.0 */
#ifndef TLFS_SEND_H
#define TLFS_SEND_H

#include <tlfs/stream.h>

#include "tlfs.h"

#define CH_INODE 1UL
#define CH_DATA 2UL
#define CH_XATTR 4UL
#define CH_NAMES 8UL
#define CH_NEW 16UL

struct entry {
	u64 dir;
	u64 ino;
	u32 depth;
	u16 len;
	char name[TLFS_NAME_LEN];
};

struct entries {
	struct entry *e;
	u32 n;
	u32 cap;
};

struct sender {
	struct tlfs_fs *fs;
	struct tlfs_view old;
	struct tlfs_view new;
	bool incremental;
	u64 root;
	struct tlfs_stream out;
	char stage[TLFS_NAME_LEN + 1];
	struct xarray changed;
	struct xarray staged;
	struct xarray made;
	struct xarray whole;
	struct xarray finish;
	struct xarray lists[2];
	struct entries gone;
	struct entries added;
	struct entries links;
	char *path;
	char *path2;
	u8 *data;
};

int tlfs_send_create(struct sender *s, u64 ino, const struct tlfs_inode_item *it, const char *path);
int tlfs_send_content(struct sender *s, u64 ino, const char *path, const struct tlfs_inode_item *old,
		      const struct tlfs_inode_item *new);

#endif
