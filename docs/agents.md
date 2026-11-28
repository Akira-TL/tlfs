# 给 Agent 的文档目录

`docs/agents/` 是权威版本，随代码一起改。每篇什么时候读：

| 什么时候读 | 文件 |
| --- | --- |
| 第一次接手；理解行管理、合并与冲突、按行编辑接口 | [agents/design.md](agents/design.md) |
| 理解内核版的目标、总体结构、系统工作树、权限模型、支持的内核版本、里程碑 | [agents/kernel-design.md](agents/kernel-design.md) |
| 改磁盘格式、树与分支、写时复制规则、事务提交、空间与孤儿、`fsync` 日志、锁或 `fsck.tlfs` | [agents/on-disk.md](agents/on-disk.md) |
| 改名字空间、文件数据、扩展属性、配额、访问控制、加密、完整性、挂载选项或强制下线 | [agents/files.md](agents/files.md) |
| 改文件版本、按行记录、按行编辑与冲突、回退与快照、目录历史、关闭版本或保存方式识别 | [agents/versions.md](agents/versions.md) |
| 加或改测试工具、QEMU 用例、模糊测试与混合压力 | [agents/testing.md](agents/testing.md) |
| 用 xfstests 测试、改补丁或测试内核配置、加 tlfs 自己的 xfstests 用例 | [agents/xfstests.md](agents/xfstests.md) |
| 量性能、和 ext4、XFS 对比，或看当前性能数字 | [agents/performance.md](agents/performance.md) |
| 跑里程碑验收、判定通过与否 | [agents/acceptance.md](agents/acceptance.md) |
| 改说明或新增说明文档 | [agents/writing-docs.md](agents/writing-docs.md) |

历次验收的结果记在 [CHANGELOG.md](CHANGELOG.md)。
