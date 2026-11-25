# 给 Agent 的文档目录

`docs/agents/` 是权威版本，随代码一起改。每篇什么时候读：

| 什么时候读 | 文件 |
| --- | --- |
| 第一次接手；理解行管理、合并与冲突、按行编辑接口 | [agents/design.md](agents/design.md) |
| 理解内核版的目标、总体结构、系统工作树、权限模型、支持的内核版本、里程碑 | [agents/kernel-design.md](agents/kernel-design.md) |
| 改磁盘格式、树的修改规则、事务提交、各功能的实现、`fsck.tlfs` 或测试 | [agents/on-disk.md](agents/on-disk.md) |
| 用 xfstests 测试、改补丁或测试内核配置、加 tlfs 自己的 xfstests 用例 | [agents/xfstests.md](agents/xfstests.md) |
| 量性能、和 ext4、XFS 对比，或看当前性能数字 | [agents/performance.md](agents/performance.md) |
| 跑里程碑验收、判定通过与否 | [agents/acceptance.md](agents/acceptance.md) |
| 改说明或新增说明文档 | [agents/writing-docs.md](agents/writing-docs.md) |

历次验收的结果记在 [CHANGELOG.md](CHANGELOG.md)。
