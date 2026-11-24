# tlfs

按行记录版本的内核文件系统：用 C 写成 Linux 内核文件系统，目标是替代 ext4、XFS、Btrfs 这一级的通用文件系统，成熟度对标 ext4（用户 2026-11-18）。在通用文件系统之上，为文本文件提供按行的版本历史、逐行追溯、并发编辑的按行三方合并与冲突通知、多文件原子改动组。

## 规则

- 实验性项目（用户 2026-11-18）：不接入 dopame，也不进 Dopame OS 客户机测试；在本机用 QEMU 起一个只含测试程序的最小系统来测。
- 到一个里程碑就直接按规范拆成执行工作项并开工，不必再向用户确认粒度（用户 2026-11-19）。规范与工作项在总仓 `.scratch/tlfs-kernel/`。
- 设计以 [docs/agents/design.md](docs/agents/design.md) 为准；改设计先和用户确认，再同步改文档。
- 代码不写注释，说明写进 `docs/agents/`。
- 内核代码遵守内核编码风格（`scripts/checkpatch.pl`）。
- 仓库在内网 Gitea（`origin` = `ssh://git@gitea.dopamine:2333/AC/tlfs.git`），远端只有 `main`，不推别的分支，不强制推送。
- 提交走总仓 Guard（`uv run ../.agents/skills/akira/scripts/guard.py commit -m '<message>'`），提交信息按 Guard 格式 `<TYPE>: (<SCOPE>) <英文说明>`，只暂存自己改的路径。
- 2026-11-18 起改为内核 C 实现；此前的 Rust FUSE 演示（版本引擎、合并、存储格式、测试）已删除，在 Git 历史 `d28366f` 及之前可查。

## 文件路由

| 什么时候读 | 文件 |
| --- | --- |
| 第一次接手；理解行管理、合并与冲突、接口 | [docs/agents/design.md](docs/agents/design.md) |
| 内核版的目标、总体结构、系统工作树、权限与测试计划（草稿） | [docs/agents/kernel-design.md](docs/agents/kernel-design.md) |
| 改磁盘格式、树的修改规则、事务提交、`fsck.tlfs` 或测试 | [docs/agents/on-disk.md](docs/agents/on-disk.md) |
| 用 xfstests 测试 | [docs/agents/xfstests.md](docs/agents/xfstests.md) |
| 跑里程碑验收、看验收结果 | [docs/agents/milestone-3.md](docs/agents/milestone-3.md)、[docs/agents/milestone-4.md](docs/agents/milestone-4.md) |
