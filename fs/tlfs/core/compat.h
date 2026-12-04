/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _TLFS_CORE_COMPAT_H
#define _TLFS_CORE_COMPAT_H

#ifdef __KERNEL__
#include <linux/crc32.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/slab.h>
#include <asm/barrier.h>
#include <asm/byteorder.h>

#define tlfs_malloc(n) kvmalloc(n, GFP_NOFS)
#define tlfs_free(p) kvfree(p)
#else
#include <endian.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;

#define le16_to_cpu(x) le16toh(x)
#define le32_to_cpu(x) le32toh(x)
#define le64_to_cpu(x) le64toh(x)
#define cpu_to_le16(x) htole16(x)
#define cpu_to_le32(x) htole32(x)
#define cpu_to_le64(x) htole64(x)

#ifndef EUCLEAN
#define EUCLEAN 117
#endif

#include <stdlib.h>

#define READ_ONCE(x) (*(const volatile __typeof__(x) *)&(x))
#define WRITE_ONCE(x, v) (*(volatile __typeof__(x) *)&(x) = (v))
#define smp_rmb() __atomic_thread_fence(__ATOMIC_ACQUIRE)
#define smp_wmb() __atomic_thread_fence(__ATOMIC_RELEASE)

#define tlfs_malloc(n) malloc(n)
#define tlfs_free(p) free(p)
#define round_up(x, y) ((((x) - 1) | ((y) - 1)) + 1)

static inline int fls64(u64 x)
{
	return x ? 64 - __builtin_clzll(x) : 0;
}

u32 crc32c(u32 crc, const void *data, size_t len);
#endif

#include <tlfs/format.h>

#endif
