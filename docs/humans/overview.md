# tlfs 概览

与 docs/agents 同步于 2026-11-24

## 要解决的问题

多个 Agent 会频繁、直接地修改同一个工作区里的同一批文本文件。普通文件系统下，后保存的会整份覆盖先保存的，前者的改动无声丢失；Git 要等显式提交才有记录，管不了秒级的并发修改。tlfs 在文件系统这一层记下每次保存的版本，文本文件按行记录，两个 Agent 改不同位置时两边都保留，改了同一行才算冲突。完整的问题陈述、用户故事和冲突规则见 [design.md](../agents/design.md)。

## 整体怎么搭

- 一个 Linux 内核文件系统，核心是写时复制的 B+ 树；普通程序看到的是标准 POSIX 文件系统。
- 每次保存自动成为一个版本；文本文件由后台转成按行记录，支持差异、逐行追溯和三方合并。
- 系统工作树：像 `git worktree` 一样开一个目录的分支，不复制文件，合并时按行合并。
- 控制命令行 `tlfs` 和 `mkfs.tlfs`、`fsck.tlfs` 在 `tools/`。

结构与里程碑见 [kernel-design.md](../agents/kernel-design.md)，磁盘格式与各功能的实现见 [on-disk.md](../agents/on-disk.md)。

## 怎么构建和测试

`scripts/build.sh` 编内核模块与工具，`scripts/test.sh` 在 QEMU 的 busybox 测试机里跑场景用例，`scripts/xfstests.sh` 跑 xfstests（准备步骤见 [xfstests.md](../agents/xfstests.md)），`scripts/acceptance.sh` 一次跑完验收（见 [acceptance.md](../agents/acceptance.md)）。
