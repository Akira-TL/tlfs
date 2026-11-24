# tlfs

按行记录版本的内核文件系统：用 C 写成 Linux 内核文件系统，目标是替代 ext4、XFS、Btrfs 这一级的通用文件系统，成熟度对标 ext4。在通用文件系统之上，为文本文件提供按行的版本历史、逐行追溯、并发编辑的按行三方合并与冲突通知、多文件原子改动组，以及系统工作树。

## 规则

- 实验性项目：不接入 dopame，也不进 Dopame OS 客户机测试；用 QEMU 起一个只含测试程序的最小系统来测。
- 行管理的设计以 [docs/agents/design.md](docs/agents/design.md) 为准，内核版的总体设计见 [docs/agents/kernel-design.md](docs/agents/kernel-design.md)；改设计先和用户确认，再同步改文档。
- 代码不写注释，说明写进 `docs/agents/`。
- 内核代码遵守内核编码风格（`scripts/checkpatch.pl`）。
- 仓库在内网 Gitea（`origin` = `ssh://git@gitea.dopamine:2333/AC/tlfs.git`），远端只有 `main`，不推别的分支，不强制推送。
- 提交信息 `<TYPE>: (<SCOPE>) <英文说明>`（`TYPE` 为 `FIX`、`FEAT`、`REFACTOR`、`TEST`、`DOCS`、`CHORE`），只暂存自己改的路径。
- 早期的 Rust FUSE 演示已删，在 Git 历史 `d28366f` 及之前可查。

## 文件路由

每篇什么时候读见 [docs/agents.md](docs/agents.md)。第一次接手先读 `docs/agents/design.md`，再读 `docs/agents/kernel-design.md`。
