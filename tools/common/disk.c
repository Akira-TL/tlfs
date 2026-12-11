// SPDX-License-Identifier: GPL-2.0
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include "disk.h"

int open_device(const char *path, int flags)
{
	struct stat st;
	int fd;

	if ((flags & O_ACCMODE) != O_RDONLY && !stat(path, &st) && S_ISBLK(st.st_mode))
		flags |= O_EXCL;
	fd = open(path, flags);

	if (fd >= 0)
		posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
	return fd;
}

void leaf_init(struct leaf_builder *b, u64 bytenr, u64 generation, u64 owner)
{
	struct tlfs_node_header *h = (struct tlfs_node_header *)b->block;

	memset(b, 0, sizeof(*b));
	h->magic = cpu_to_le32(TLFS_NODE_MAGIC);
	h->bytenr = cpu_to_le64(bytenr);
	h->generation = cpu_to_le64(generation);
	h->owner = cpu_to_le64(owner);
	b->data_start = TLFS_NODE_SIZE;
}

int leaf_add(struct leaf_builder *b, const struct tlfs_key *key, const void *data, u16 size)
{
	struct tlfs_item *items = (struct tlfs_item *)(b->block + TLFS_NODE_HEADER);
	unsigned int items_end = TLFS_NODE_HEADER + (b->nritems + 1) * sizeof(struct tlfs_item);

	if (b->nritems) {
		struct tlfs_key last;

		tlfs_key_from_disk(&last, &items[b->nritems - 1].key);
		if (tlfs_key_cmp(&last, key) >= 0)
			return -EINVAL;
	}
	if (items_end + size > b->data_start)
		return -ENOSPC;
	b->data_start -= size;
	memcpy(b->block + b->data_start, data, size);
	tlfs_key_to_disk(&items[b->nritems].key, key);
	items[b->nritems].offset = cpu_to_le16(b->data_start);
	items[b->nritems].size = cpu_to_le16(size);
	b->nritems++;
	return 0;
}

void leaf_finish(struct leaf_builder *b)
{
	struct tlfs_node_header *h = (struct tlfs_node_header *)b->block;

	h->nritems = cpu_to_le16(b->nritems);
	tlfs_node_seal(b->block);
}

int read_block(int fd, u64 nr, void *buf)
{
	ssize_t n = pread(fd, buf, TLFS_BLOCK_SIZE, (off_t)(nr * TLFS_BLOCK_SIZE));

	return n == TLFS_BLOCK_SIZE ? 0 : (n < 0 ? -errno : -EIO);
}

int read_node(int fd, u64 nr, void *buf)
{
	ssize_t n = pread(fd, buf, TLFS_NODE_SIZE, (off_t)(nr * TLFS_BLOCK_SIZE));

	return n == TLFS_NODE_SIZE ? 0 : (n < 0 ? -errno : -EIO);
}

int write_node(int fd, u64 nr, const void *buf)
{
	ssize_t n = pwrite(fd, buf, TLFS_NODE_SIZE, (off_t)(nr * TLFS_BLOCK_SIZE));

	return n == TLFS_NODE_SIZE ? 0 : (n < 0 ? -errno : -EIO);
}

int read_raw(void *ctx, u64 nr, void *buf)
{
	return read_block(*(int *)ctx, nr, buf);
}

int write_block(int fd, u64 nr, const void *buf)
{
	ssize_t n = pwrite(fd, buf, TLFS_BLOCK_SIZE, (off_t)(nr * TLFS_BLOCK_SIZE));

	return n == TLFS_BLOCK_SIZE ? 0 : (n < 0 ? -errno : -EIO);
}

static int file_get(void *ctx, u64 bnr, const void **data, void **handle)
{
	void *buf = malloc(TLFS_NODE_SIZE);
	int err;

	if (!buf)
		return -ENOMEM;
	err = read_node(*(int *)ctx, bnr, buf);
	if (err || tlfs_node_read_problem(buf, bnr))
		err = read_node(*(int *)ctx, bnr + TLFS_NODE_SPAN, buf) ?:
		      (tlfs_node_read_problem(buf, bnr) ? -EUCLEAN : 0);
	if (err) {
		free(buf);
		return err;
	}
	*data = buf;
	*handle = buf;
	return 0;
}

static void file_put(void *ctx, void *handle)
{
	(void)ctx;
	free(handle);
}

const struct tlfs_block_ops file_block_ops = { .get = file_get, .put = file_put };
