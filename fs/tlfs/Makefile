# SPDX-License-Identifier: GPL-2.0
obj-m += tlfs.o
tlfs-y := super.o tx.o nodes.o space.o op.o log.o inode.o dir.o file.o falloc.o export.o version.o save.o \
	dirlog.o pending.o lines.o merge.o watch.o revert.o snap.o gc.o branch.o worktree.o bmerge.o xattr.o quota.o \
	perm.o crypt.o verity.o sysfs.o namelog.o inline.o policy.o auto.o behave.o gate.o clone.o defrag.o csum.o scrub.o \
	changes.o backref.o grow.o compress.o pack.o unpack.o view.o stream.o send.o sendinode.o swap.o core/node.o \
	core/tree.o core/dirent.o core/backref.o core/region.o core/behave.o core/gate.o core/rules.o
ccflags-y += -I$(src)/../../include -I$(src)
