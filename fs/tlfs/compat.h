/* SPDX-License-Identifier: GPL-2.0 */
#ifndef TLFS_COMPAT_H
#define TLFS_COMPAT_H

#include <linux/bio.h>
#include <linux/version.h>

#if __has_include(<linux/fs_dirent.h>)
#include <linux/fs_dirent.h>
#endif

#define TLFS_NEW_IO (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0))

#ifndef FS_IOC_SHUTDOWN
#define FS_IOC_SHUTDOWN _IOR('X', 125, __u32)
#define FS_SHUTDOWN_FLAGS_DEFAULT 0x0
#define FS_SHUTDOWN_FLAGS_LOGFLUSH 0x1
#define FS_SHUTDOWN_FLAGS_NOLOGFLUSH 0x2
#endif

#if !TLFS_NEW_IO
static inline void blk_crypto_submit_bio(struct bio *bio)
{
	submit_bio(bio);
}
#endif

#endif
