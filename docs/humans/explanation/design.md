# tlfs 的设计讲解

与 docs/agents 同步于 2026-11-24

## 要解决的问题

多个 Agent 会频繁、直接地修改同一个工作区里的同一批文本文件。普通文件系统下，后保存的会整份覆盖先保存的，前者的改动无声丢失；Git 要等显式提交才有记录，管不了秒级的并发修改。tlfs 在文件系统这一层记下每次保存的版本，文本文件按行记录，两个 Agent 改不同位置时两边都保留，改了同一行才算冲突。完整的问题陈述、用户故事和冲突规则见 [design.md](../../agents/design.md)。

## 整体怎么搭

- 一个 Linux 内核文件系统，核心是写时复制的 B+ 树；普通程序看到的是标准 POSIX 文件系统。
- 每次保存自动成为一个版本；文本文件由后台转成按行记录，支持差异、逐行追溯和三方合并。
- 系统工作树：像 `git worktree` 一样开一个目录的分支，不复制文件，合并时按行合并。
- 控制命令行 `tlfs` 和 `mkfs.tlfs`、`fsck.tlfs` 在 `tools/`。

结构与里程碑见 [kernel-design.md](../../agents/kernel-design.md)，磁盘格式与各功能的实现见 [on-disk.md](../../agents/on-disk.md)。

## 版本怎么记

```mermaid
flowchart LR
  save["程序保存文件<br/>(关闭写句柄、fsync)"] --> seal["封版: 按区段记一个新版本"]
  seal --> bg["后台转换"]
  bg -->|文本、≤256 KiB| lines["按行记录<br/>差异、逐行追溯、三方合并"]
  bg -->|其他| extent["仍按区段记录"]
  lines --> gc["全卷历史超过 history_percent<br/>从最旧的版本清理"]
  extent --> gc
```

保存时只做最快的一步 (按区段封版), 按行转换放到后台, 所以保存不变慢. 历史按全卷比例保留, 而不是每个文件一份额度, 这样常改的文件能留更多版本. 具体规则见 [design.md](../../agents/design.md)「版本的开关」「保留与回收」.

构建和测试见 [上手教程](../tutorials/getting-started.md).
