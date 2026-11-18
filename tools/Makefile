CC ?= gcc
OUT ?= ../logs/build/tools
CFLAGS += -O2 -g -Wall -Wextra -Werror -std=gnu11 -I../include
LDFLAGS += -static
CORE := ../fs/tlfs/core/node.c
COMMON := disk.c crc32c.c $(CORE)

all: $(OUT)/mkfs.tlfs $(OUT)/fsck.tlfs $(OUT)/test-core

$(OUT):
	mkdir -p $@

$(OUT)/mkfs.tlfs: mkfs.c $(COMMON) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(OUT)/fsck.tlfs: fsck.c $(COMMON) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(OUT)/test-core: test-core.c $(COMMON) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $^

.PHONY: all
