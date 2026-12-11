// SPDX-License-Identifier: GPL-2.0
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "image.h"

static const char *mkfs, *fsck, *dir;
static char base[512];
static unsigned int failures;

#define CHECK(cond, ...)                                  \
	do {                                              \
		if (!(cond)) {                            \
			printf("test-fsck: FAIL ");       \
			printf(__VA_ARGS__);              \
			printf("\n");                     \
			failures++;                       \
		}                                         \
	} while (0)

static void die(const char *what)
{
	printf("test-fsck: FAIL %s\n", what);
	exit(1);
}

static int run_fsck(const char *path, char *out, size_t len)
{
	char cmd[1200];
	size_t used = 0, n;
	FILE *p;
	int status;

	snprintf(cmd, sizeof(cmd), "%s %s", fsck, path);
	p = popen(cmd, "r");
	if (!p)
		die("popen");
	while (used + 1 < len && (n = fread(out + used, 1, len - 1 - used, p)) > 0)
		used += n;
	out[used] = 0;
	status = pclose(p);
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void copy_base(const char *path)
{
	static u8 buf[1 << 20];
	int in = open(base, O_RDONLY), out = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	ssize_t n;

	if (in < 0 || out < 0)
		die("copy open");
	while ((n = read(in, buf, sizeof(buf))) > 0)
		if (write(out, buf, n) != n)
			die("copy write");
	close(in);
	close(out);
}

static void make_base(void)
{
	char cmd[1200];
	struct image img;
	u8 data[120];
	int fd;

	snprintf(base, sizeof(base), "%s/base.img", dir);
	fd = open(base, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || ftruncate(fd, 64 << 20))
		die("create base image");
	close(fd);
	snprintf(cmd, sizeof(cmd), "%s %s >/dev/null", mkfs, base);
	if (system(cmd))
		die("mkfs");
	if (image_open(&img, base, true))
		die("open base image");
	memset(data, 0x5a, sizeof(data));
	for (u64 i = 0; i < 400; i++) {
		struct tlfs_key key = { TLFS_ROOT_INO, TLFS_XATTR_KEY, (i << 8) | 1 };

		if (tlfs_tree_put(&image_tx_ops, &img, img.generation, &img.main, &key, data, sizeof(data), false))
			die("fill main tree");
	}
	if (image_commit(&img))
		die("commit base image");
	if (img.main.level < 1)
		die("main tree did not grow past one leaf");
	image_close(&img);
}

static void rewrite_block(const char *path, u64 bnr, void (*change)(u8 *block))
{
	static u8 block[TLFS_NODE_SIZE];
	u8 super[TLFS_BLOCK_SIZE];
	const struct tlfs_super *sb = (const struct tlfs_super *)super;
	int fd = open(path, O_RDWR);

	if (fd < 0 || read_block(fd, TLFS_SB_FIRST, super) || read_node(fd, bnr, block))
		die("read node to damage");
	change(block);
	tlfs_node_seal(block);
	for (u64 at = bnr; at < bnr + TLFS_NODE_BLOCKS(le64_to_cpu(sb->feature_incompat)); at += TLFS_NODE_SPAN)
		if (write_node(fd, at, block))
			die("write damaged node");
	close(fd);
}

static void main_root(const char *path, u64 *root, u64 *first_leaf)
{
	struct image img;
	const void *block;
	void *handle;

	if (image_open(&img, path, true))
		die("open image");
	*root = img.main.bnr;
	if (image_block_ops.get(&img, *root, &block, &handle))
		die("read main root");
	*first_leaf = tlfs_node_child(block, 0);
	image_block_ops.put(&img, handle);
	image_close(&img);
}

static void swap_first_keys(u8 *block)
{
	struct tlfs_item *items = (struct tlfs_item *)(block + TLFS_NODE_HEADER);
	struct tlfs_disk_key tmp = items[0].key;

	items[0].key = items[1].key;
	items[1].key = tmp;
}

static void dangle_second_pointer(u8 *block)
{
	struct tlfs_key_ptr *ptrs = (struct tlfs_key_ptr *)(block + TLFS_NODE_HEADER);

	ptrs[1].blockptr = cpu_to_le64(1ULL << 40);
}

static void test_clean(void)
{
	char out[4096];

	CHECK(run_fsck(base, out, sizeof(out)) == 0, "fresh multi-level tree not clean:\n%s", out);
}

static void test_refcount(bool leak)
{
	char path[600], out[4096], want[96];
	struct image img;
	u64 root, leaf, bnr;

	snprintf(path, sizeof(path), "%s/%s.img", dir, leak ? "leak" : "refcount");
	copy_base(path);
	main_root(path, &root, &leaf);
	if (image_open(&img, path, true))
		die("open image");
	bnr = leak ? img.total - 1 : leaf;
	img.rc[bnr]++;
	if (image_commit(&img))
		die("commit damaged refcount");
	image_close(&img);
	snprintf(want, sizeof(want), "block %llu: refcount %u but %u reference(s)%s", (unsigned long long)bnr,
		 leak ? 1 : 2, leak ? 0 : 1, leak ? " (leaked)" : "");
	CHECK(run_fsck(path, out, sizeof(out)) == 4 && strstr(out, want), "%s not found:\n%s", want, out);
}

static void test_key_order(void)
{
	char path[600], out[4096], want[64];
	u64 root, leaf;

	snprintf(path, sizeof(path), "%s/order.img", dir);
	copy_base(path);
	main_root(path, &root, &leaf);
	rewrite_block(path, leaf, swap_first_keys);
	snprintf(want, sizeof(want), "block %llu: ", (unsigned long long)leaf);
	CHECK(run_fsck(path, out, sizeof(out)) == 4 && strstr(out, want), "swapped keys in %s not found:\n%s", want,
	      out);
}

static void test_dangling(void)
{
	char path[600], out[4096];
	u64 root, leaf;

	snprintf(path, sizeof(path), "%s/dangling.img", dir);
	copy_base(path);
	main_root(path, &root, &leaf);
	rewrite_block(path, root, dangle_second_pointer);
	CHECK(run_fsck(path, out, sizeof(out)) == 4 && strstr(out, "pointer outside the data area"),
	      "dangling pointer not found:\n%s", out);
}

static void edit_main(const char *path, int (*change)(struct image *img))
{
	struct image img;

	if (image_open(&img, path, true))
		die("open image");
	if (change(&img) || image_commit(&img))
		die("edit main tree");
	image_close(&img);
}

static int bump_root_nlink(struct image *img)
{
	struct tlfs_key key = { TLFS_ROOT_INO, TLFS_INODE_KEY, 0 };
	struct tlfs_inode_item item;
	u16 size;
	int err = tlfs_tree_lookup(&image_block_ops, img, img->main.bnr, img->main.level, &key, &item, sizeof(item),
				   &size);

	if (err)
		return err;
	item.nlink = cpu_to_le32(3);
	return tlfs_tree_put(&image_tx_ops, img, img->generation, &img->main, &key, &item, sizeof(item), true);
}

static int misplace_root_inode(struct image *img)
{
	struct tlfs_key key = { TLFS_ROOT_INO, TLFS_INODE_KEY, 0 }, moved = { TLFS_ROOT_INO, TLFS_INODE_KEY, 255 };
	struct tlfs_inode_item item;
	u16 size;
	int err = tlfs_tree_lookup(&image_block_ops, img, img->main.bnr, img->main.level, &key, &item, sizeof(item),
				   &size);

	return err ?: tlfs_tree_delete(&image_tx_ops, img, img->generation, &img->main, &key) ?:
		      tlfs_tree_put(&image_tx_ops, img, img->generation, &img->main, &moved, &item, sizeof(item), true);
}

static int add_dangling_entry(struct image *img)
{
	u8 de[sizeof(struct tlfs_dirent) + 1];
	struct tlfs_key hash = { TLFS_ROOT_INO, TLFS_DIRENT_KEY, tlfs_name_hash("x", 1) };
	struct tlfs_key index = { TLFS_ROOT_INO, TLFS_DIRINDEX_KEY, 2 };
	int err;

	tlfs_dirent_fill(de, 999, 2, 8, "x", 1);
	err = tlfs_tree_put(&image_tx_ops, img, img->generation, &img->main, &hash, de, sizeof(de), false);
	return err ? err : tlfs_tree_put(&image_tx_ops, img, img->generation, &img->main, &index, de, sizeof(de), false);
}

static int detach_root_lineage(struct image *img)
{
	struct tlfs_key key = { TLFS_ROOT_INO, TLFS_INODE_KEY, 0 };
	struct tlfs_inode_item item;
	u16 size;
	int err = tlfs_tree_lookup(&image_block_ops, img, img->main.bnr, img->main.level, &key, &item, sizeof(item),
				   &size);

	if (err)
		return err;
	item.lineage = cpu_to_le64(99);
	item.versions = cpu_to_le64(1);
	return tlfs_tree_put(&image_tx_ops, img, img->generation, &img->main, &key, &item, sizeof(item), true);
}

static int add_inline_file_without_data(struct image *img)
{
	struct tlfs_key key = { 999, TLFS_INODE_KEY, 0 };
	struct tlfs_inode_item item;

	memset(&item, 0, sizeof(item));
	item.mode = cpu_to_le32(0100644);
	item.nlink = cpu_to_le32(1);
	item.size = cpu_to_le64(10);
	item.state = cpu_to_le64(TLFS_INODE_INLINE);
	return add_dangling_entry(img) ?:
	       tlfs_tree_put(&image_tx_ops, img, img->generation, &img->main, &key, &item, sizeof(item), false);
}

static int put_item(struct image *img, u64 objectid, u8 type, u64 offset, const void *data, u16 size)
{
	struct tlfs_key key = { objectid, type, offset };

	return tlfs_tree_put(&image_tx_ops, img, img->generation, &img->main, &key, data, size, true);
}

static int add_inline_file_too_long(struct image *img)
{
	__le64 born = cpu_to_le64(1);
	struct tlfs_inode_item item;

	memset(&item, 0, sizeof(item));
	item.mode = cpu_to_le32(0100644);
	item.nlink = cpu_to_le32(1);
	item.size = cpu_to_le64(5000);
	item.state = cpu_to_le64(TLFS_INODE_INLINE);
	return add_dangling_entry(img) ?: put_item(img, 999, TLFS_INODE_KEY, 0, &item, sizeof(item)) ?:
	       put_item(img, 999, TLFS_INLINE_KEY, TLFS_INLINE_BORN, &born, sizeof(born)) ?:
	       put_item(img, 999, TLFS_INLINE_KEY, 0, "hello", 5);
}

static int add_unmarked_acl(struct image *img)
{
	struct {
		struct tlfs_acl hdr;
		struct tlfs_ace e;
	} acl = { { .count = cpu_to_le16(1) }, { .kind = TLFS_ACE_EVERYONE } };

	return put_item(img, TLFS_ROOT_INO, TLFS_ACL_KEY, 0, &acl, sizeof(acl));
}

static int overcount_root_versions(struct image *img)
{
	struct tlfs_lineage_item head = { cpu_to_le64(TLFS_ROOT_INO), cpu_to_le64(1) };
	struct tlfs_key key = { TLFS_ROOT_INO, TLFS_INODE_KEY, 0 };
	struct tlfs_inode_item item;
	u16 size;
	int err = tlfs_tree_lookup(&image_block_ops, img, img->main.bnr, img->main.level, &key, &item, sizeof(item),
				   &size);

	if (err)
		return err;
	item.lineage = cpu_to_le64(5000);
	item.versions = cpu_to_le64(17592186044417ULL);
	return put_item(img, TLFS_ROOT_INO, TLFS_INODE_KEY, 0, &item, sizeof(item)) ?:
	       put_item(img, 5000, TLFS_LINEAGE_KEY, 0, &head, sizeof(head));
}

static void test_repaired(const char *name, int (*change)(struct image *img), const char *want)
{
	char path[600], args[700], out[4096];

	snprintf(path, sizeof(path), "%s/%s.img", dir, name);
	copy_base(path);
	edit_main(path, change);
	CHECK(run_fsck(path, out, sizeof(out)) == 4 && strstr(out, want), "%s not found:\n%s", want, out);
	snprintf(args, sizeof(args), "-y %s", path);
	CHECK(run_fsck(args, out, sizeof(out)) == 1, "repairing %s:\n%s", name, out);
	CHECK(run_fsck(path, out, sizeof(out)) == 0, "%s not clean after repair:\n%s", name, out);
}

static int add_extent_to_dir(struct image *img)
{
	struct tlfs_key key = { TLFS_ROOT_INO, TLFS_EXTENT_KEY, 0 };
	struct tlfs_extent ext = { cpu_to_le64(img->total - 1), cpu_to_le64(1), 0 };

	img->rc[img->total - 1] = 1;
	return tlfs_tree_put(&image_tx_ops, img, img->generation, &img->main, &key, &ext, sizeof(ext), false);
}

static int add_huge_extent(struct image *img)
{
	u64 blocks = 1ULL << 40;
	struct tlfs_key key = { TLFS_ROOT_INO, TLFS_EXTENT_KEY, blocks - 1 };
	struct tlfs_extent ext = { cpu_to_le64(img->data_start), cpu_to_le64(blocks), 0 };

	return tlfs_tree_put(&image_tx_ops, img, img->generation, &img->main, &key, &ext, sizeof(ext), false);
}

static void test_huge_extent(void)
{
	char path[600], args[700], out[4096];

	snprintf(path, sizeof(path), "%s/huge-extent.img", dir);
	copy_base(path);
	edit_main(path, add_huge_extent);
	snprintf(args, sizeof(args), "-c %s", path);
	CHECK(run_fsck(args, out, sizeof(out)) == 4 && strstr(out, "extent outside the data area"),
	      "huge extent with -c:\n%s", out);
}

static int add_unlinked_inode(struct image *img)
{
	struct tlfs_key key = { 999, TLFS_INODE_KEY, 0 };
	struct tlfs_inode_item item;

	memset(&item, 0, sizeof(item));
	item.mode = cpu_to_le32(0100644);
	return tlfs_tree_put(&image_tx_ops, img, img->generation, &img->main, &key, &item, sizeof(item), false);
}

static void test_namespace(const char *name, int (*change)(struct image *img), const char *want)
{
	char path[600], out[4096];

	snprintf(path, sizeof(path), "%s/%s.img", dir, name);
	copy_base(path);
	edit_main(path, change);
	CHECK(run_fsck(path, out, sizeof(out)) == 4 && strstr(out, want), "%s not found:\n%s", want, out);
}

int main(int argc, char **argv)
{
	if (argc != 4) {
		fprintf(stderr, "usage: test-fsck <mkfs.tlfs> <fsck.tlfs> <work dir>\n");
		return 2;
	}
	mkfs = argv[1];
	fsck = argv[2];
	dir = argv[3];
	make_base();
	test_clean();
	test_refcount(false);
	test_refcount(true);
	test_key_order();
	test_dangling();
	test_namespace("nlink", bump_root_nlink, "inode 256: link count 3, expected 2");
	test_namespace("entry", add_dangling_entry, "inode 256: directory entry points to a missing inode");
	test_namespace("extent", add_extent_to_dir, "inode 256: extents on something that is not a regular file");
	test_namespace("orphan", add_unlinked_inode, "inode 999: unlinked inode without an orphan record");
	test_namespace("count", add_unlinked_inode, "branch counts 1 inode(s), found 2");
	test_huge_extent();
	test_repaired("misplaced", misplace_root_inode, "inode 256: inode item at a wrong key offset");
	test_repaired("lineage", detach_root_lineage, "inode 256: versions recorded without their lineage");
	test_repaired("inline", add_inline_file_without_data, "inode 999: inline data disagrees with the inode state");
	test_repaired("inline-size", add_inline_file_too_long, "inode 999: inline data length disagrees with the file size");
	test_repaired("acl-mark", add_unmarked_acl,
		      "inode 256: access control mark disagrees with the access control item");
	test_repaired("versions", overcount_root_versions,
		      "inode 256: version count 17592186044417, version items end at 0");
	if (failures)
		return 1;
	printf("test-fsck: all passed\n");
	return 0;
}
