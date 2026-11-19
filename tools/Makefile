CC ?= gcc
OUT ?= ../logs/build/tools
CFLAGS += -O2 -g -Wall -Wextra -Werror -std=gnu11 -I../include
LDFLAGS += -static
CORE := ../fs/tlfs/core/node.c ../fs/tlfs/core/tree.c ../fs/tlfs/core/dirent.c
COMMON := disk.c crc32c.c $(CORE)

all: $(OUT)/mkfs.tlfs $(OUT)/fsck.tlfs $(OUT)/test-core $(OUT)/test-tree $(OUT)/test-fsck \
	$(OUT)/tlfs-test $(OUT)/tlfs-debug $(OUT)/tlfs

$(OUT):
	mkdir -p $@

$(OUT)/mkfs.tlfs: mkfs.c $(COMMON) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDFLAGS)

$(OUT)/fsck.tlfs: fsck.c space.c $(COMMON) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDFLAGS)

$(OUT)/test-core: test-core.c $(COMMON) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $^

$(OUT)/test-tree: test-tree.c $(COMMON) | $(OUT)
	$(CC) $(CFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all -o $@ $^

$(OUT)/test-fsck: test-fsck.c image.c $(COMMON) | $(OUT)
	$(CC) $(CFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all -o $@ $^

$(OUT)/tlfs-test: ../tests/tlfs-test.c | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDFLAGS)

$(OUT)/tlfs-debug: tlfs-debug.c $(COMMON) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDFLAGS)

$(OUT)/tlfs: tlfs.c tlfs-lines.c tlfs-lines.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDFLAGS)

.PHONY: all
