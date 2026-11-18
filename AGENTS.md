# tlfs

按行记录版本的文件系统：底层按块存储，为正在被 Agent 修改的纯文本文件维护行级版本，按行三方合并多个 Agent 对同一文件的并发修改。现阶段用 FUSE 在用户态实现 demo，未来进入内核态。

## 规则

- 实验性项目（用户 2026-11-18）：不接入 dopame，也不进 Dopame OS 客户机测试；构建、测试只在本机做。`scripts/guest-acceptance.sh` 只在本机以 root 试跑。
- 设计以 [docs/design.md](docs/design.md) 为准；改设计先和用户确认，再同步改文档。
- 代码不写注释，说明写进 `docs/`。
- Rust：工具链见 `rust-toolchain.toml`，行宽 120（`rustfmt.toml`）；提交前只格式化自己改的文件。
- 产物目录用总仓 `logs/cargo-target/tlfs`（经 `CARGO_TARGET_DIR`）。
- 仓库在内网 Gitea（`origin` = `ssh://git@gitea.dopamine:2333/AC/tlfs.git`），远端只有 `main`，不推别的分支，不强制推送。
- 提交走总仓 Guard（`uv run ../.agents/skills/akira/scripts/guard.py commit -m '<message>'`），提交信息按 Guard 格式 `<TYPE>: (<SCOPE>) <英文说明>`，只暂存自己改的路径。

## 文件路由

| 什么时候读 | 文件 |
| --- | --- |
| 第一次接手；理解行管理、存储布局、合并与冲突、接口和测试接缝 | [docs/design.md](docs/design.md) |
| 构建、挂载与卸载、跑测试；改守护进程的节点表、句柄表或内核直通 | [docs/development.md](docs/development.md) |
| 改版本引擎、控制套接字协议、控制命令行，或排查按行编辑 | [docs/development.md](docs/development.md)「行管理」「控制命令行」 |
| 改版本存储格式、写盘时机或崩溃恢复 | [docs/development.md](docs/development.md)「版本存储」 |
| 量占用、比较存储布局改动前后的磁盘占用 | [docs/footprint.md](docs/footprint.md) |
| 跑端到端验收脚本 | [docs/development.md](docs/development.md)「端到端验收脚本」 |
