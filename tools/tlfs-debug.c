// SPDX-License-Identifier: GPL-2.0
#include <fcntl.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "disk.h"

static int read_super(int fd, struct tlfs_super *out)
{
	u8 block[TLFS_BLOCK_SIZE];
	int found = 0;

	for (int slot = 0; slot < TLFS_SB_SLOTS; slot++) {
		const struct tlfs_super *sb = (const struct tlfs_super *)block;

		if (read_block(fd, TLFS_SB_FIRST + slot, block) || tlfs_super_problem(sb))
			continue;
		if (!found || le64_to_cpu(sb->generation) > le64_to_cpu(out->generation)) {
			memcpy(out, block, sizeof(*out));
			found = 1;
		}
	}
	return found ? 0 : -1;
}

static int write_intent(int fd, const struct tlfs_super *sb, u64 page)
{
	u8 block[TLFS_BLOCK_SIZE];
	struct tlfs_intent *in = (struct tlfs_intent *)block;

	memset(block, 0, sizeof(block));
	in->magic = cpu_to_le32(TLFS_INTENT_MAGIC);
	in->generation = cpu_to_le64(le64_to_cpu(sb->generation) + 1);
	in->fsid = cpu_to_le64(tlfs_fsid(sb));
	in->nranges = cpu_to_le32(1);
	in->range[0].first = cpu_to_le64(page);
	in->range[0].count = cpu_to_le64(1);
	tlfs_block_seal(block);
	return write_block(fd, TLFS_INTENT(le64_to_cpu(sb->rc_pages)), block);
}

static int load_map(int fd, struct tlfs_super *sb, struct tlfs_rc_map *map)
{
	return read_super(fd, sb) || tlfs_rc_map_load(read_raw, &fd, sb, tlfs_fsid(sb), map);
}

static int stale_refcount(int fd, u64 page)
{
	u8 slots[2 * TLFS_BLOCK_SIZE], block[TLFS_BLOCK_SIZE];
	struct tlfs_rc_page *rp = (struct tlfs_rc_page *)block;
	struct tlfs_rc_map map;
	struct tlfs_super sb;
	bool rewrite, read;
	u64 target;
	int best;

	if (load_map(fd, &sb, &map))
		return 1;
	target = tlfs_rc_slot(&map, page, 0);
	read = page < map.pages && !read_block(fd, target, slots) && !read_block(fd, target + 1, slots + TLFS_BLOCK_SIZE);
	tlfs_rc_map_free(&map);
	if (!read)
		return 1;
	best = tlfs_rc_choose(slots, slots + TLFS_BLOCK_SIZE, page, tlfs_fsid(&sb), le64_to_cpu(sb.generation),
			      false, 0, &rewrite);
	if (best < 0)
		return 1;
	if (write_intent(fd, &sb, page))
		return 1;
	memset(block, 0, sizeof(block));
	rp->magic = cpu_to_le32(TLFS_RC_MAGIC);
	rp->generation = cpu_to_le64(le64_to_cpu(sb.generation) + 1);
	rp->index = cpu_to_le64(page);
	rp->fsid = cpu_to_le64(tlfs_fsid(&sb));
	tlfs_block_seal(block);
	return write_block(fd, target + (best == 0 ? 1 : 0), block) ? 1 : 0;
}

static void dump_block(const u8 *block, u64 bnr)
{
	const struct tlfs_log_block *lb = (const struct tlfs_log_block *)block;
	u32 used = le32_to_cpu(lb->used), pos = sizeof(*lb);

	printf("log block %llu seq %llu\n", (unsigned long long)bnr, (unsigned long long)le64_to_cpu(lb->seq));
	while (pos + sizeof(struct tlfs_log_record) <= used) {
		const struct tlfs_log_record *rec = (const struct tlfs_log_record *)(block + pos);
		u16 type = le16_to_cpu(rec->type), len = le16_to_cpu(rec->len);
		unsigned long long ino = le64_to_cpu(rec->ino);

		if (type == TLFS_LOG_INODE) {
			const struct tlfs_inode_item *it = (const void *)(rec + 1);

			printf("  inode %llu size %llu blocks %llu\n", ino, (unsigned long long)le64_to_cpu(it->size),
			       (unsigned long long)le64_to_cpu(it->blocks));
		} else if (type == TLFS_LOG_VERSION) {
			const struct tlfs_log_version *v = (const void *)(rec + 1);

			printf("  version %llu of %llu history %llu\n", (unsigned long long)le64_to_cpu(v->version), ino,
			       (unsigned long long)le64_to_cpu(v->item.history));
		} else if (type == TLFS_LOG_DROP_EXTENTS) {
			printf("  drop extents of %llu\n", ino);
		} else if (type == TLFS_LOG_DROP_RANGE) {
			const struct tlfs_log_range *r = (const void *)(rec + 1);

			printf("  drop extents of %llu ending in %llu..%llu\n", ino, (unsigned long long)le64_to_cpu(r->first),
			       (unsigned long long)le64_to_cpu(r->end));
		} else {
			const struct tlfs_log_extent *x = (const void *)(rec + 1);

			for (u32 i = 0; i < len / sizeof(*x); i++)
				printf("  extent %llu: %llu+%llu at %llu flags %llu\n", ino,
				       (unsigned long long)le64_to_cpu(x[i].first), (unsigned long long)le64_to_cpu(x[i].count),
				       (unsigned long long)le64_to_cpu(x[i].bytenr), (unsigned long long)le64_to_cpu(x[i].flags));
		}
		pos += sizeof(*rec) + len;
	}
}

static int dump_log(int fd)
{
	u8 block[TLFS_BLOCK_SIZE], *chain = NULL;
	struct tlfs_super sb;
	u64 anchor, seq = 0, head = 0, n = 0;
	int found = 0;

	if (read_super(fd, &sb))
		return 1;
	anchor = TLFS_LOG_ANCHOR(le64_to_cpu(sb.rc_pages));
	for (int s = 0; s < TLFS_LOG_ANCHORS; s++) {
		const struct tlfs_log_anchor *a = (const struct tlfs_log_anchor *)block;

		if (read_block(fd, anchor + s, block) || le32_to_cpu(a->magic) != TLFS_ANCHOR_MAGIC ||
		    !tlfs_block_csum_ok(block) || le64_to_cpu(a->committed) != le64_to_cpu(sb.generation))
			continue;
		if (!found || le64_to_cpu(a->seq) > seq) {
			seq = le64_to_cpu(a->seq);
			head = le64_to_cpu(a->head);
			found = 1;
		}
	}
	printf("anchor: %s seq %llu head %llu\n", found ? "valid" : "none", (unsigned long long)seq,
	       (unsigned long long)head);
	for (u64 b = head; found && b; n++) {
		chain = realloc(chain, (n + 1) * TLFS_BLOCK_SIZE);
		if (!chain || read_block(fd, b, chain + n * TLFS_BLOCK_SIZE))
			return 1;
		b = le64_to_cpu(((const struct tlfs_log_block *)(chain + n * TLFS_BLOCK_SIZE))->prev);
	}
	for (u64 i = n; i > 0; i--)
		dump_block(chain + (i - 1) * TLFS_BLOCK_SIZE,
			   le64_to_cpu(((const struct tlfs_log_block *)(chain + (i - 1) * TLFS_BLOCK_SIZE))->bytenr));
	free(chain);
	return 0;
}

static int dump_rc(int fd)
{
	u8 block[TLFS_BLOCK_SIZE];
	struct tlfs_rc_map map;
	struct tlfs_super sb;
	u64 pages, fsid;
	int rc = 0;

	if (load_map(fd, &sb, &map))
		return 1;
	pages = le64_to_cpu(sb.rc_pages);
	fsid = tlfs_fsid(&sb);
	printf("super generation %llu free %llu\n", (unsigned long long)le64_to_cpu(sb.generation),
	       (unsigned long long)le64_to_cpu(sb.free_blocks));
	for (u64 i = 0; i < TLFS_INTENT_BLOCKS; i++) {
		const struct tlfs_intent *in = (const struct tlfs_intent *)block;

		if (read_block(fd, TLFS_INTENT(pages) + i, block) || le32_to_cpu(in->magic) != TLFS_INTENT_MAGIC)
			continue;
		printf("intent block %llu generation %llu ranges %u flags %u:", (unsigned long long)i,
		       (unsigned long long)le64_to_cpu(in->generation), le32_to_cpu(in->nranges), le32_to_cpu(in->flags));
		for (u32 r = 0; r < le32_to_cpu(in->nranges) && r < TLFS_INTENT_RANGES; r++)
			printf(" %llu+%llu", (unsigned long long)le64_to_cpu(in->range[r].first),
			       (unsigned long long)le64_to_cpu(in->range[r].count));
		printf("\n");
	}
	for (u64 p = 0; !rc && p < map.pages; p++) {
		printf("page %llu:", (unsigned long long)p);
		for (int s = 0; !rc && s < 2; s++) {
			const struct tlfs_rc_page *rp = (const struct tlfs_rc_page *)block;
			bool ours;

			rc = read_block(fd, tlfs_rc_slot(&map, p, s), block) ? 1 : 0;
			if (rc)
				break;
			ours = le32_to_cpu(rp->magic) == TLFS_RC_MAGIC && le64_to_cpu(rp->fsid) == fsid;
			printf(" slot%d %s gen %llu%s", s, ours ? "ours" : "empty",
			       (unsigned long long)le64_to_cpu(rp->generation), tlfs_block_csum_ok(block) ? "" : " badsum");
		}
		printf("\n");
	}
	tlfs_rc_map_free(&map);
	return rc;
}

static int main_root(int fd, u64 *bnr, unsigned int *level)
{
	struct tlfs_key key = { TLFS_MAIN_BRANCH, TLFS_BRANCH_KEY, 0 };
	struct tlfs_branch_item branch;
	struct tlfs_super sb;
	u16 size;

	if (read_super(fd, &sb) || tlfs_tree_lookup(&file_block_ops, &fd, le64_to_cpu(sb.root_tree), sb.root_level,
						    &key, &branch, sizeof(branch), &size)) {
		fprintf(stderr, "cannot find the main branch\n");
		return -1;
	}
	*bnr = le64_to_cpu(branch.root);
	*level = branch.level;
	return 0;
}

static int list_nodes(int fd, u64 bnr)
{
	const void *block;
	void *handle;
	int err = file_block_ops.get(&fd, bnr, &block, &handle);

	if (err)
		return err;
	printf("%llu %u\n", (unsigned long long)bnr, tlfs_node_level(block));
	for (unsigned int i = 0; !err && tlfs_node_level(block) && i < tlfs_node_nritems(block); i++)
		err = list_nodes(fd, tlfs_node_child(block, i));
	file_block_ops.put(&fd, handle);
	return err;
}

static int dump_nodes(int fd)
{
	unsigned int level;
	u64 root;

	return main_root(fd, &root, &level) || list_nodes(fd, root) ? 1 : 0;
}

static void branch_owners(int fd, u64 branch, u64 root, unsigned int level, u64 bnr)
{
	struct tlfs_key after = { 0, 0, 0 }, key;
	struct tlfs_zextent x;
	u16 size;
	int err;

	while (!(err = tlfs_tree_next(&file_block_ops, &fd, root, level, &after, &key, &x, sizeof(x), &size)) ||
	       err == -EOVERFLOW) {
		u64 start, n, shift;

		after = key;
		if (key.type != TLFS_EXTENT_KEY || tlfs_extent_disk(&key, &x, size, &start, &n, &shift))
			continue;
		if (start <= bnr && bnr < start + n)
			printf("branch %llu object %llu block %llu\n", (unsigned long long)branch,
			       (unsigned long long)key.objectid, (unsigned long long)(bnr + shift));
	}
}

static int dump_owners(int fd, u64 bnr)
{
	struct tlfs_key after = { 0, TLFS_BRANCH_KEY - 1, ~0ULL }, key;
	struct tlfs_branch_item br;
	struct tlfs_super sb;
	u16 size;
	int err;

	if (read_super(fd, &sb))
		return 1;
	while (!(err = tlfs_tree_next(&file_block_ops, &fd, le64_to_cpu(sb.root_tree), sb.root_level, &after, &key,
				      &br, sizeof(br), &size)) ||
	       err == -EOVERFLOW) {
		after = key;
		if (key.type == TLFS_BRANCH_KEY && size == sizeof(br))
			branch_owners(fd, key.objectid, le64_to_cpu(br.root), br.level, bnr);
	}
	return 0;
}

static void show_item(const struct tlfs_key *key, const u8 *data, u16 size)
{
	printf("(%llu %u %llu) size %u", (unsigned long long)key->objectid, key->type, (unsigned long long)key->offset,
	       size);
	if (key->type == TLFS_INODE_KEY && size == sizeof(struct tlfs_inode_item)) {
		const struct tlfs_inode_item *it = (const void *)data;

		printf(" mode %o nlink %u size %llu versions %llu lineage %llu state %llu parent %llu",
		       le32_to_cpu(it->mode), le32_to_cpu(it->nlink), (unsigned long long)le64_to_cpu(it->size),
		       (unsigned long long)le64_to_cpu(it->versions), (unsigned long long)le64_to_cpu(it->lineage),
		       (unsigned long long)le64_to_cpu(it->state), (unsigned long long)le64_to_cpu(it->parent));
	} else if (key->type == TLFS_EXTENT_KEY && !tlfs_extent_problem(key, data, size)) {
		const struct tlfs_zextent *x = (const void *)data;

		printf(" bytenr %llu blocks %llu flags %#llx", (unsigned long long)le64_to_cpu(x->ext.bytenr),
		       (unsigned long long)le64_to_cpu(x->ext.blocks), (unsigned long long)le64_to_cpu(x->ext.flags));
		if (size == sizeof(*x))
			printf(" disk %u ram %u skip %u", le16_to_cpu(x->disk_blocks), le16_to_cpu(x->ram_blocks),
			       le16_to_cpu(x->skip));
	} else if (key->type == TLFS_DIRLOG_KEY && size >= sizeof(struct tlfs_dir_change)) {
		const struct tlfs_dir_change *c = (const void *)data;
		const char *names = (const char *)(c + 1);

		printf(" op %u %.*s -> %.*s ino %llu ino2 %llu lineage %llu version %llu comm %.16s", c->op,
		       le16_to_cpu(c->len1), names, le16_to_cpu(c->len2), names + le16_to_cpu(c->len1),
		       (unsigned long long)le64_to_cpu(c->ino1), (unsigned long long)le64_to_cpu(c->ino2),
		       (unsigned long long)le64_to_cpu(c->lineage), (unsigned long long)le64_to_cpu(c->version), c->comm);
	} else if (key->type == TLFS_LINEAGE_KEY && size == sizeof(struct tlfs_lineage_item)) {
		printf(" owner %llu born %llu", (unsigned long long)le64_to_cpu(((const struct tlfs_lineage_item *)data)->owner),
		       (unsigned long long)le64_to_cpu(((const struct tlfs_lineage_item *)data)->born));
	}
	printf("\n");
}

static int dump_items(int fd, u64 objectid, u64 ref)
{
	struct tlfs_key after = { ref ? 0 : objectid, 0, 0 }, key;
	static u8 data[TLFS_BLOCK_SIZE];
	unsigned int level;
	u64 root;
	u16 size;

	if (main_root(fd, &root, &level))
		return 1;
	if (!ref && objectid)
		after = (struct tlfs_key){ objectid - 1, 255, ~0ULL };
	while (!tlfs_tree_next(&file_block_ops, &fd, root, level, &after, &key, data, sizeof(data), &size)) {
		after = key;
		if (!ref && key.objectid != objectid)
			break;
		if (!ref) {
			show_item(&key, data, size);
			continue;
		}
		if (key.type == TLFS_DIRENT_KEY || key.type == TLFS_DIRINDEX_KEY) {
			const struct tlfs_dirent *de;
			const char *name;
			u16 pos = 0;

			while (tlfs_dirent_next(data, size, &pos, &de, &name) == 1)
				if (le64_to_cpu(de->ino) == ref)
					printf("dir %llu type %u name %.*s\n", (unsigned long long)key.objectid, key.type,
					       le16_to_cpu(de->name_len), name);
		} else if (key.type == TLFS_GRAVE_KEY && size >= sizeof(struct tlfs_grave) &&
			   le64_to_cpu(((const struct tlfs_grave *)data)->ino) == ref) {
			printf("grave in dir %llu\n", (unsigned long long)key.objectid);
		} else if (key.type == TLFS_LINEAGE_KEY && size == sizeof(struct tlfs_lineage_item) &&
			   le64_to_cpu(((const struct tlfs_lineage_item *)data)->owner) == ref) {
			printf("owns lineage %llu\n", (unsigned long long)key.objectid);
		} else if (key.type == TLFS_DIRLOG_KEY && size >= sizeof(struct tlfs_dir_change) &&
			   (le64_to_cpu(((const struct tlfs_dir_change *)data)->ino1) == ref ||
			    le64_to_cpu(((const struct tlfs_dir_change *)data)->ino2) == ref)) {
			show_item(&key, data, size);
		} else if (key.objectid == TLFS_ORPHAN_OBJECTID && key.offset == ref) {
			printf("orphan record\n");
		} else if (key.type == TLFS_VERSION_KEY && size >= sizeof(struct tlfs_version_item) &&
			   le64_to_cpu(((const struct tlfs_version_item *)data)->history) == ref) {
			printf("history of lineage %llu version %llu\n", (unsigned long long)key.objectid,
			       (unsigned long long)key.offset);
		} else if (key.type == TLFS_INODE_KEY && size >= sizeof(struct tlfs_inode_item) &&
			   le64_to_cpu(((const struct tlfs_inode_item *)data)->history) == ref) {
			printf("current history of inode %llu\n", (unsigned long long)key.objectid);
		}
	}
	return 0;
}

static __le64 *feature_field(struct tlfs_super *sb, const char *kind)
{
	if (!strcmp(kind, "compat"))
		return &sb->feature_compat;
	if (!strcmp(kind, "ro_compat"))
		return &sb->feature_ro_compat;
	return strcmp(kind, "incompat") ? NULL : &sb->feature_incompat;
}

static int set_feature(int fd, const char *kind, unsigned long bit)
{
	u8 block[TLFS_BLOCK_SIZE];
	struct tlfs_super *sb = (struct tlfs_super *)block;
	int written = 0;

	if (!feature_field(sb, kind) || bit > 63) {
		fprintf(stderr, "set-feature: kind is compat, ro_compat or incompat and bit is 0 to 63\n");
		return 2;
	}
	for (int slot = 0; slot < TLFS_SB_SLOTS; slot++) {
		__le64 *field = feature_field(sb, kind);

		if (read_block(fd, TLFS_SB_FIRST + slot, block) || tlfs_super_problem(sb))
			continue;
		*field = cpu_to_le64(le64_to_cpu(*field) | 1ULL << bit);
		tlfs_block_seal(block);
		if (write_block(fd, TLFS_SB_FIRST + slot, block))
			return 1;
		written++;
	}
	return written ? 0 : 1;
}

static const struct command {
	const char *name;
	int args;
	bool write;
	const char *usage;
} commands[] = {
	{ "stale-refcount", 1, true, "<device> <page>" },
	{ "dump-log", 0, false, "<device>" },
	{ "dump-rc", 0, false, "<device>" },
	{ "dump-items", 1, false, "<device> <objectid>" },
	{ "find-refs", 1, false, "<device> <objectid>" },
	{ "set-feature", 2, true, "<device> compat|ro_compat|incompat <bit>" },
	{ "nodes", 0, false, "<device>" },
	{ "owners", 1, false, "<device> <block>" },
};

static const struct command *find_command(int argc, char **argv)
{
	for (size_t i = 0; argc >= 3 && i < sizeof(commands) / sizeof(commands[0]); i++)
		if (!strcmp(argv[1], commands[i].name) && argc == 3 + commands[i].args)
			return &commands[i];
	for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++)
		fprintf(stderr, "%s tlfs-debug %s %s\n", i ? "      " : "usage:", commands[i].name, commands[i].usage);
	return NULL;
}

int main(int argc, char **argv)
{
	const struct command *cmd = find_command(argc, argv);
	int fd;

	if (!cmd)
		return 2;
	fd = open_device(argv[2], cmd->write ? O_RDWR : O_RDONLY);
	if (fd < 0) {
		perror(argv[2]);
		return 2;
	}
	if (!strcmp(cmd->name, "dump-log"))
		return dump_log(fd);
	if (!strcmp(cmd->name, "dump-rc"))
		return dump_rc(fd);
	if (!strcmp(cmd->name, "nodes"))
		return dump_nodes(fd);
	if (!strcmp(cmd->name, "owners"))
		return dump_owners(fd, strtoull(argv[3], NULL, 0));
	if (!strcmp(cmd->name, "dump-items") || !strcmp(cmd->name, "find-refs"))
		return dump_items(fd, strtoull(argv[3], NULL, 0), !strcmp(cmd->name, "find-refs") ? strtoull(argv[3], NULL, 0) : 0);
	if (!strcmp(cmd->name, "set-feature"))
		return set_feature(fd, argv[3], strtoul(argv[4], NULL, 0));
	return stale_refcount(fd, strtoull(argv[3], NULL, 0));
}
