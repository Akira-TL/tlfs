// SPDX-License-Identifier: GPL-2.0
#include "core.h"

u64 tlfs_name_hash(const char *name, u16 len)
{
	return crc32c(~0U, name, len);
}

u16 tlfs_dirent_size(u16 name_len)
{
	return sizeof(struct tlfs_dirent) + name_len;
}

int tlfs_dirent_next(const void *item, u16 size, u16 *pos, const struct tlfs_dirent **de, const char **name)
{
	const struct tlfs_dirent *d;
	u16 len;

	if (*pos == size)
		return 0;
	if (size < *pos + sizeof(*d))
		return -EUCLEAN;
	d = (const struct tlfs_dirent *)((const u8 *)item + *pos);
	len = le16_to_cpu(d->name_len);
	if (!len || len > TLFS_NAME_LEN || len > (u16)(size - *pos - sizeof(*d)))
		return -EUCLEAN;
	*de = d;
	*name = (const char *)(d + 1);
	*pos += tlfs_dirent_size(len);
	return 1;
}

int tlfs_dirent_find(const void *item, u16 size, const char *name, u16 len, u16 *at)
{
	const struct tlfs_dirent *de;
	const char *n;
	u16 pos = 0, start;
	int ret;

	for (;;) {
		start = pos;
		ret = tlfs_dirent_next(item, size, &pos, &de, &n);
		if (ret <= 0)
			return ret ? ret : -ENOENT;
		if (le16_to_cpu(de->name_len) == len && !memcmp(n, name, len)) {
			*at = start;
			return 0;
		}
	}
}

void tlfs_dirent_fill(void *out, u64 ino, u64 index, u8 type, const char *name, u16 len)
{
	struct tlfs_dirent *de = out;

	memset(de, 0, sizeof(*de));
	de->ino = cpu_to_le64(ino);
	de->index = cpu_to_le64(index);
	de->name_len = cpu_to_le16(len);
	de->type = type;
	memcpy(de + 1, name, len);
}
