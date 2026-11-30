// SPDX-License-Identifier: GPL-2.0
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/unaligned.h>

#include <tlfs/stream.h>

#include "tlfs.h"

#define FLUSH_AT (64 * 1024)
#define ROOM (FLUSH_AT + TLFS_STREAM_DATA_MAX + 4 * PATH_MAX + 1024)

static void put(struct tlfs_stream *s, const void *data, u32 len)
{
	if (s->err)
		return;
	if (s->len + len > ROOM) {
		s->err = -EOVERFLOW;
		return;
	}
	memcpy(s->buf + s->len, data, len);
	s->len += len;
}

static void flush(struct tlfs_stream *s)
{
	u32 done = 0;

	while (!s->err && done < s->len) {
		ssize_t n = kernel_write(s->file, s->buf + done, s->len - done, &s->pos);

		if (n <= 0)
			s->err = n ? n : -EIO;
		else
			done += n;
	}
	s->len = 0;
}

int tlfs_stream_open(struct tlfs_stream *s, struct file *file, bool incremental, const char *name, u8 name_len,
		     const char *parent, u8 parent_len)
{
	struct tlfs_stream_head h = { .version = cpu_to_le32(TLFS_STREAM_VERSION),
				      .flags = cpu_to_le32(incremental ? TLFS_STREAM_INCREMENTAL : 0),
				      .name_len = name_len, .parent_len = parent_len };

	memset(s, 0, sizeof(*s));
	s->file = file;
	s->buf = kvmalloc(ROOM, GFP_KERNEL);
	if (!s->buf)
		return -ENOMEM;
	memcpy(h.magic, TLFS_STREAM_MAGIC, sizeof(h.magic));
	put(s, &h, sizeof(h));
	put(s, name, name_len);
	put(s, parent, parent_len);
	return s->err;
}

void tlfs_stream_cmd(struct tlfs_stream *s, u16 cmd)
{
	struct tlfs_stream_cmd c = { .cmd = cpu_to_le16(cmd) };

	if (s->len >= FLUSH_AT)
		flush(s);
	s->cmd = s->len;
	put(s, &c, sizeof(c));
}

void tlfs_stream_attr(struct tlfs_stream *s, u16 type, const void *data, u32 len)
{
	struct tlfs_stream_attr a = { .type = cpu_to_le16(type), .len = cpu_to_le32(len) };

	put(s, &a, sizeof(a));
	put(s, data, len);
	if (!s->err)
		put_unaligned_le32(s->len - s->cmd - sizeof(struct tlfs_stream_cmd), s->buf + s->cmd + 4);
}

void tlfs_stream_u32(struct tlfs_stream *s, u16 type, u32 v)
{
	__le32 x = cpu_to_le32(v);

	tlfs_stream_attr(s, type, &x, sizeof(x));
}

void tlfs_stream_u64(struct tlfs_stream *s, u16 type, u64 v)
{
	__le64 x = cpu_to_le64(v);

	tlfs_stream_attr(s, type, &x, sizeof(x));
}

void tlfs_stream_time(struct tlfs_stream *s, u16 type, const struct tlfs_timespec *t)
{
	struct tlfs_stream_time x = { .sec = t->sec, .nsec = t->nsec };

	tlfs_stream_attr(s, type, &x, sizeof(x));
}

void tlfs_stream_path(struct tlfs_stream *s, u16 type, const char *path)
{
	tlfs_stream_attr(s, type, path, strlen(path));
}

int tlfs_stream_close(struct tlfs_stream *s)
{
	int err;

	tlfs_stream_cmd(s, TLFS_CMD_END);
	flush(s);
	err = s->err;
	kvfree(s->buf);
	s->buf = NULL;
	return err;
}
