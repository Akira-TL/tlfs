// SPDX-License-Identifier: GPL-2.0
#include <fcntl.h>
#include <linux/fs.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "disk.h"
#include "size.h"

#define MIN_BLOCKS 64

#define INCOMPAT                                                                                              \
	(TLFS_FEATURE_INCOMPAT_NAME_LOG | TLFS_FEATURE_INCOMPAT_INLINE | TLFS_FEATURE_INCOMPAT_DATA_CSUM |        \
	 TLFS_FEATURE_INCOMPAT_DUP_META | TLFS_FEATURE_INCOMPAT_LOG_RANGE | TLFS_FEATURE_INCOMPAT_NODE16K |        \
	 TLFS_FEATURE_INCOMPAT_DIR_FILES | TLFS_FEATURE_INCOMPAT_CONFLICT_IDS)
#define NODE_BLOCKS TLFS_NODE_BLOCKS(INCOMPAT)
#define META_END(l) ((l)->main_tree + NODE_BLOCKS)
#define META_USED(l, bnr) ((bnr) < (l)->data_start || ((bnr) >= (l)->root_tree && (bnr) < META_END(l)))

struct layout {
	u64 total;
	u64 rc_pages;
	u64 data_start;
	u64 root_tree;
	u64 main_tree;
	u8 uuid[16];
	u64 fsid;
};

static int device_size(int fd, u64 *bytes)
{
	struct stat st;

	if (fstat(fd, &st))
		return -errno;
	if (S_ISBLK(st.st_mode))
		return ioctl(fd, BLKGETSIZE64, bytes) ? -errno : 0;
	*bytes = (u64)st.st_size;
	return 0;
}

static void plan(struct layout *l, u64 bytes)
{
	struct tlfs_super sb;
	int urandom = open("/dev/urandom", O_RDONLY);

	memset(l->uuid, 0, sizeof(l->uuid));
	if (urandom >= 0) {
		if (read(urandom, l->uuid, sizeof(l->uuid)) != sizeof(l->uuid))
			memset(l->uuid, 0, sizeof(l->uuid));
		close(urandom);
	}
	memcpy(sb.uuid, l->uuid, sizeof(sb.uuid));
	l->fsid = tlfs_fsid(&sb);
	l->total = bytes / TLFS_BLOCK_SIZE;
	l->rc_pages = (l->total + TLFS_RC_PER_PAGE - 1) / TLFS_RC_PER_PAGE;
	l->data_start = TLFS_DATA_START(l->rc_pages);
	l->root_tree = round_up(l->data_start, TLFS_NODE_SPAN);
	l->main_tree = l->root_tree + NODE_BLOCKS;
}

static void now(struct tlfs_timespec *ts)
{
	struct timespec t;

	clock_gettime(CLOCK_REALTIME, &t);
	ts->sec = cpu_to_le64((u64)t.tv_sec);
	ts->nsec = cpu_to_le32((u32)t.tv_nsec);
}

static int write_refcounts(int fd, const struct layout *l)
{
	static u8 zero[TLFS_BLOCK_SIZE];

	for (u64 p = 0; p * TLFS_RC_PER_PAGE < META_END(l); p++) {
		struct tlfs_rc_page page;
		int err;

		memset(&page, 0, sizeof(page));
		page.magic = cpu_to_le32(TLFS_RC_MAGIC);
		page.fsid = cpu_to_le64(l->fsid);
		page.generation = cpu_to_le64(1);
		page.index = cpu_to_le64(p);
		for (u32 i = 0; i < TLFS_RC_PER_PAGE; i++) {
			u64 bnr = p * TLFS_RC_PER_PAGE + i;

			if (META_USED(l, bnr))
				page.count[i] = cpu_to_le32(1);
		}
		tlfs_block_seal(&page);
		err = write_block(fd, TLFS_RC_START + 2 * p + 1, &page);
		if (!err)
			err = write_block(fd, TLFS_RC_START + 2 * p, zero);
		if (err)
			return err;
	}
	for (u64 a = 0; a < TLFS_LOG_ANCHORS; a++)
		if (write_block(fd, TLFS_LOG_ANCHOR(l->rc_pages) + a, zero))
			return -EIO;
	for (u64 i = 0; i < TLFS_INTENT_BLOCKS; i++)
		if (write_block(fd, TLFS_INTENT(l->rc_pages) + i, zero))
			return -EIO;
	return 0;
}

static int write_tree_node(int fd, u64 bnr, const void *node)
{
	int err = 0;

	for (u64 copy = 0; !err && copy < NODE_BLOCKS / TLFS_NODE_SPAN; copy++)
		err = write_node(fd, bnr + copy * TLFS_NODE_SPAN, node);
	return err;
}

static int write_trees(int fd, const struct layout *l)
{
	struct leaf_builder b;
	struct tlfs_branch_item branch;
	struct tlfs_inode_item root;
	struct tlfs_key key;
	int err;

	memset(&branch, 0, sizeof(branch));
	branch.root = cpu_to_le64(l->main_tree);
	branch.generation = cpu_to_le64(1);
	now(&branch.ctime);
	branch.name_len = 4;
	memcpy(branch.name, "main", 4);
	leaf_init(&b, l->root_tree, 1, TLFS_ROOT_TREE);
	key = (struct tlfs_key){ TLFS_MAIN_BRANCH, TLFS_BRANCH_KEY, 0 };
	err = leaf_add(&b, &key, &branch, sizeof(branch));
	if (err)
		return err;
	leaf_finish(&b);
	err = write_tree_node(fd, l->root_tree, b.block);
	if (err)
		return err;

	memset(&root, 0, sizeof(root));
	root.generation = cpu_to_le64(1);
	root.parent = cpu_to_le64(TLFS_ROOT_INO);
	root.dir_seq = cpu_to_le64(2);
	root.mode = cpu_to_le32(S_IFDIR | 0755);
	root.nlink = cpu_to_le32(2);
	now(&root.atime);
	root.mtime = root.ctime = root.btime = root.atime;
	leaf_init(&b, l->main_tree, 1, TLFS_MAIN_BRANCH);
	key = (struct tlfs_key){ TLFS_ROOT_INO, TLFS_INODE_KEY, 0 };
	err = leaf_add(&b, &key, &root, sizeof(root));
	if (err)
		return err;
	leaf_finish(&b);
	return write_tree_node(fd, l->main_tree, b.block);
}

struct options {
	const char *label;
	const char *path;
	u64 size;
	u64 lines_max;
	bool force;
	bool keep;
};

static int write_super(int fd, const struct layout *l, const struct options *o)
{
	static u8 zero[TLFS_BLOCK_SIZE];
	u8 block[TLFS_BLOCK_SIZE];
	struct tlfs_super *sb = (struct tlfs_super *)block;
	int err;

	memset(block, 0, sizeof(block));
	sb->magic = cpu_to_le32(TLFS_SUPER_MAGIC);
	sb->version = cpu_to_le32(TLFS_VERSION);
	sb->feature_compat = cpu_to_le64(TLFS_FEATURE_COMPAT_TRANSID);
	sb->feature_ro_compat = cpu_to_le64(TLFS_FEATURE_RO_COMPAT_BACKREFS | TLFS_FEATURE_RO_COMPAT_ACL_MARK);
	sb->feature_incompat = cpu_to_le64(INCOMPAT);
	sb->block_size = cpu_to_le32(TLFS_BLOCK_SIZE);
	sb->generation = cpu_to_le64(1);
	sb->total_blocks = cpu_to_le64(l->total);
	sb->rc_pages = cpu_to_le64(l->rc_pages);
	sb->root_tree = cpu_to_le64(l->root_tree);
	sb->root_level = 0;
	sb->next_ino = cpu_to_le64(TLFS_FIRST_INO);
	sb->inode_count = cpu_to_le64(1);
	sb->next_seq = cpu_to_le64(1);
	sb->next_snapshot = cpu_to_le64(1);
	sb->history_percent = cpu_to_le64(TLFS_HISTORY_PERCENT);
	sb->next_branch = cpu_to_le64(TLFS_MAIN_BRANCH + 1);
	sb->free_blocks = cpu_to_le64(l->total - META_END(l) + l->root_tree - l->data_start);
	memcpy(sb->uuid, l->uuid, sizeof(sb->uuid));
	sb->lines_max = cpu_to_le64(o->lines_max);
	if (o->label)
		strncpy(sb->label, o->label, sizeof(sb->label) - 1);
	tlfs_block_seal(block);
	err = write_block(fd, TLFS_SB_FIRST + 1, block);
	return err ? err : write_block(fd, TLFS_SB_FIRST, zero);
}

struct signature {
	const char *name;
	u32 offset;
	u8 len;
	const char *bytes;
};

static const struct signature signatures[] = {
	{ "ext2/3/4", 0x438, 2, "\x53\xef" },
	{ "xfs", 0, 4, "XFSB" },
	{ "btrfs", 0x10040, 8, "_BHRfS_M" },
	{ "minix", 0x410, 2, "\x7f\x13" },
	{ "minix", 0x410, 2, "\x8f\x13" },
	{ "minix", 0x410, 2, "\x68\x24" },
	{ "minix", 0x410, 2, "\x78\x24" },
	{ "minix", 0x418, 2, "\x5a\x4d" },
	{ "cramfs", 0, 4, "\x45\x3d\xcd\x28" },
	{ "cramfs", 0x200, 4, "\x45\x3d\xcd\x28" },
	{ "bfs", 0, 4, "\xce\xfa\xad\x1b" },
	{ "vfat", 0x52, 5, "FAT32" },
	{ "vfat", 0x36, 3, "FAT" },
	{ "f2fs", 0x400, 4, "\x10\x20\xf5\xf2" },
	{ "swap", 0xff6, 10, "SWAPSPACE2" },
	{ "squashfs", 0, 4, "hsqs" },
	{ "ntfs", 3, 8, "NTFS    " },
	{ "jfs", 0x8000, 4, "JFS1" },
	{ "gfs2", 0x10000, 4, "\x01\x16\x19\x70" },
	{ "reiserfs", 0x10034, 6, "ReIsEr" },
	{ "iso9660", 0x8001, 5, "CD001" },
};

static const char *existing_fs(int fd)
{
	u8 buf[16];

	for (size_t i = 0; i < sizeof(signatures) / sizeof(signatures[0]); i++) {
		const struct signature *s = &signatures[i];

		if (pread(fd, buf, s->len, s->offset) == s->len && !memcmp(buf, s->bytes, s->len))
			return s->name;
	}
	return NULL;
}

static int wipe_signatures(int fd)
{
	static const u8 zero[TLFS_BLOCK_SIZE];

	if (pwrite(fd, zero, sizeof(zero), 0) != sizeof(zero))
		return -errno;
	for (size_t i = 0; i < sizeof(signatures) / sizeof(signatures[0]); i++)
		if (pwrite(fd, zero, signatures[i].len, signatures[i].offset) != signatures[i].len)
			return -errno;
	return 0;
}

static bool bad_lines_max(const char *s, u64 *out)
{
	unsigned long long n;

	if (parse_size(s, &n) || n < TLFS_LINES_FILE_MIN || n > TLFS_LINES_FILE_MAX)
		return true;
	*out = n;
	return false;
}

static bool takes_value(const char *a)
{
	return !strcmp(a, "-L") || !strcmp(a, "-s") || !strcmp(a, "-l") || !strcmp(a, "-b");
}

static int parse_args(int argc, char **argv, struct options *o)
{
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		unsigned long long n;

		if (!strcmp(a, "-f") || !strcmp(a, "-F"))
			o->force = true;
		else if (!strcmp(a, "-K"))
			o->keep = true;
		else if (a[0] == '-' && !takes_value(a))
			continue;
		else if (a[0] != '-' && !o->path)
			o->path = a;
		else if (a[0] != '-' || ++i == argc)
			return -1;
		else if (!strcmp(a, "-L"))
			o->label = argv[i];
		else if (!strcmp(a, "-s") && !parse_number(argv[i], &n) && n)
			o->size = n;
		else if (!strcmp(a, "-l") && !bad_lines_max(argv[i], &o->lines_max))
			continue;
		else if (strcmp(a, "-b") || parse_number(argv[i], &n) || n != TLFS_BLOCK_SIZE)
			return -1;
	}
	return o->path ? 0 : -1;
}

static void discard_device(int fd, u64 bytes)
{
	struct stat st;
	u64 range[2] = { 0, bytes };

	if (!fstat(fd, &st) && S_ISBLK(st.st_mode))
		ioctl(fd, BLKDISCARD, range);
}

int main(int argc, char **argv)
{
	struct options o = { 0 };
	const char *other, *path;
	u64 bytes;
	struct layout l;
	int fd, err;

	if (parse_args(argc, argv, &o)) {
		fprintf(stderr, "usage: mkfs.tlfs [-f] [-K] [-q] [-b 4096] [-s bytes] [-l line-limit] [-L label] "
				"<device>\n");
		return 2;
	}
	path = o.path;
	fd = open_device(path, O_RDWR);
	if (fd < 0) {
		perror(path);
		return 1;
	}
	other = o.force ? NULL : existing_fs(fd);
	if (other) {
		fprintf(stderr, "mkfs.tlfs: %s holds an existing %s filesystem; use -f to overwrite it\n", path, other);
		return 1;
	}
	err = device_size(fd, &bytes);
	if (err) {
		fprintf(stderr, "mkfs.tlfs: %s: %s\n", path, strerror(-err));
		return 1;
	}
	if (o.size && o.size > bytes) {
		fprintf(stderr, "mkfs.tlfs: %s is smaller than %llu bytes\n", path, (unsigned long long)o.size);
		return 1;
	}
	if (o.size)
		bytes = o.size;
	plan(&l, bytes);
	if (l.total < MIN_BLOCKS || META_END(&l) > l.total) {
		fprintf(stderr, "mkfs.tlfs: %s is too small\n", path);
		return 1;
	}
	if (!o.keep)
		discard_device(fd, bytes);
	err = wipe_signatures(fd);
	if (!err)
		err = write_refcounts(fd, &l);
	if (!err)
		err = write_trees(fd, &l);
	if (!err && fsync(fd))
		err = -errno;
	if (!err)
		err = write_super(fd, &l, &o);
	if (!err && fsync(fd))
		err = -errno;
	if (err) {
		fprintf(stderr, "mkfs.tlfs: %s: %s\n", path, strerror(-err));
		return 1;
	}
	printf("blocks %llu\nrefcount pages %llu\nroot tree %llu\nmain branch tree %llu\n",
	       (unsigned long long)l.total, (unsigned long long)l.rc_pages,
	       (unsigned long long)l.root_tree, (unsigned long long)l.main_tree);
	close(fd);
	return 0;
}
