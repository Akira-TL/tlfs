# tlfs

按行记录版本的 Linux 内核文件系统：在通用文件系统之上，为文本文件提供按行的版本历史、逐行追溯、并发编辑的按行三方合并与冲突通知、多文件原子改动组和系统工作树。

- 第一次接触：读 [docs/humans.md](docs/humans.md)。
- 构建与测试：`scripts/build.sh`、`scripts/test.sh`、`scripts/xfstests.sh`，见 [docs/agents/xfstests.md](docs/agents/xfstests.md)。
- 给 Agent 的规则和路由：[AGENTS.md](AGENTS.md)。

## 许可证

tlfs 以 GNU 通用公共许可证第 2 版（`GPL-2.0-only`）发布，全文见 [LICENSE](LICENSE)。`include/tlfs/` 下给用户态程序用的接口头文件另加系统调用例外（[LICENSES/Linux-syscall-note](LICENSES/Linux-syscall-note)），任何许可证的程序都可以包含它们来调用 tlfs。贡献代码前需要签署[贡献者许可协议](CLA.md)，流程见 [CONTRIBUTING.md](CONTRIBUTING.md)。

Copyright (C) 2026 Akira-TL and the tlfs contributors.
