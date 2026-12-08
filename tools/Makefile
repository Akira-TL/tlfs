CC ?= gcc
OUT ?= ../logs/build/tools
CFLAGS += -O2 -g -Wall -Wextra -Werror -std=gnu11 -I../include -Icommon
LDFLAGS += -static
CORE := ../fs/tlfs/core/node.c ../fs/tlfs/core/tree.c ../fs/tlfs/core/dirent.c ../fs/tlfs/core/backref.c \
	../fs/tlfs/core/region.c
COMMON := common/disk.c common/crc32c.c common/size.c $(CORE)
UNIT := ../tests/unit
HEADERS := $(wildcard ../include/tlfs/*.h ../fs/tlfs/core/*.h */*.h $(UNIT)/*.h)

UNITS := $(OUT)/test-core $(OUT)/test-tree $(OUT)/test-fsck $(OUT)/test-behave $(OUT)/test-model $(OUT)/test-gate

all: $(OUT)/mkfs.tlfs $(OUT)/fsck.tlfs $(UNITS) \
	$(OUT)/tlfs-test $(OUT)/tlfs-debug $(OUT)/tlfs $(OUT)/tlfs-fuzz $(OUT)/fsck-asan $(OUT)/tlfs-replay

$(OUT):
	mkdir -p $@

$(OUT)/mkfs.tlfs $(OUT)/fsck.tlfs $(UNITS): $(HEADERS)
$(OUT)/tlfs-test $(OUT)/tlfs-debug $(OUT)/tlfs $(OUT)/tlfs-fuzz $(OUT)/fsck-asan $(OUT)/tlfs-replay: $(HEADERS)

$(OUT)/mkfs.tlfs: mkfs.c $(COMMON) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDFLAGS)

$(OUT)/fsck.tlfs: fsck/fsck.c fsck/space.c fsck/backrefs.c fsck/repair.c common/image.c $(COMMON) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDFLAGS)

$(OUT)/test-core: $(UNIT)/test-core.c $(COMMON) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

$(OUT)/test-behave: $(UNIT)/test-behave.c ../fs/tlfs/core/behave.c ../fs/tlfs/core/rules.c | $(OUT)
	$(CC) $(CFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all -o $@ $(filter %.c,$^)

$(OUT)/test-model: $(UNIT)/test-model.c ../fs/tlfs/core/model.c ../fs/tlfs/core/weights.c | $(OUT)
	$(CC) $(CFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all -o $@ $(filter %.c,$^) -lm

$(OUT)/test-gate: $(UNIT)/test-gate.c ../fs/tlfs/core/gate.c | $(OUT)
	$(CC) $(CFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all -o $@ $(filter %.c,$^)

$(OUT)/test-tree: $(UNIT)/test-tree.c $(COMMON) | $(OUT)
	$(CC) $(CFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all -o $@ $(filter %.c,$^)

$(OUT)/test-fsck: $(UNIT)/test-fsck.c common/image.c $(COMMON) | $(OUT)
	$(CC) $(CFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=all -o $@ $(filter %.c,$^)

$(OUT)/tlfs-test: ../tests/vm/tlfs-test.c | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDFLAGS)

$(OUT)/tlfs-replay: tlfs-replay.c ../fs/tlfs/core/behave.c ../fs/tlfs/core/rules.c ../fs/tlfs/core/model.c \
	../fs/tlfs/core/weights.c ../fs/tlfs/core/gate.c | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^)

$(OUT)/tlfs-debug: tlfs-debug.c $(COMMON) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDFLAGS)

$(OUT)/tlfs: tlfs/tlfs.c tlfs/tlfs-lines.c tlfs/tlfs-lines.h tlfs/tlfs-memory.c tlfs/tlfs-memory.h \
		tlfs/tlfs-scrub.c tlfs/tlfs-scrub.h tlfs/tlfs-changes.c tlfs/tlfs-changes.h \
		tlfs/tlfs-owners.c tlfs/tlfs-owners.h tlfs/tlfs-send.c tlfs/tlfs-send.h common/size.c | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDFLAGS)

.PHONY: all

$(OUT)/tlfs-fuzz: ../tests/fuzz/tlfs-fuzz.c $(COMMON) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDFLAGS)

$(OUT)/fsck-asan: fsck/fsck.c fsck/space.c fsck/backrefs.c fsck/repair.c common/image.c $(COMMON) | $(OUT)
	$(CC) $(CFLAGS) -fsanitize=address,undefined -fno-sanitize=alignment -fno-sanitize-recover=all -o $@ $(filter %.c,$^)
