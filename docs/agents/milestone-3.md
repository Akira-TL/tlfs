# 里程碑 3 验收：行管理

里程碑 3 的完成标准是下面三组测试全部通过，每台测试机单次运行不超过 10 分钟。一条命令跑完：

```
TLFS_KBUILD=<内核构建目录> TLFS_XFSTESTS=<xfstests 工作目录> scripts/acceptance.sh
```

（里程碑 4 起这个脚本还会跑系统工作树场景组与工作树模式下的行管理场景组，见 `docs/agents/milestone-4.md`。）

```
```

结果写在 `logs/acceptance/`（`TLFS_ACCEPT_DIR` 可改）：`summary.txt` 是汇总，`lines.log`、`xfstests.log` 是两组的输出。

## 测试组成

| 组 | 内容 | 运行方式 |
| --- | --- | --- |
| 行管理场景组 | `tests/groups/lines` 列出的 12 个 busybox 用例：`versions`、`versions-off`、`save-patterns`、`lines`、`diff-blame`、`line-edit`、`merge`（合并十种情形）、`watch`、`revert`、`dir-versions`、`snapshots`、`history-gc`，各自覆盖的内容见 `docs/agents/on-disk.md` 的“测试”一节。每个用例自己在结束前跑 `fsck.tlfs`，测试机入口在每个用例后检查内核日志里有没有警告、锁告警、内存错误 | `scripts/test.sh -g lines`，分给 2 台测试机 |
| xfstests | quick 与 log 组、generic/620 和 tlfs 自带的三个用例，按记录的用时分成 16 片，同时开 4 台、每台 4 核（试过 8 台各 2 核，用例变慢，一半分片超过 10 分钟）；已知失败只有 generic/417（扩展属性，属里程碑 5） | `scripts/xfstests.sh`，见 `docs/agents/xfstests.md` |
| 逐点重放 | xfstests 里的 tlfs/001（fsstress 负载，默认全部文件带版本）、tlfs/002（四个文件并发 fsx、每次 `fsync` 后重放核对内容）、tlfs/003（改动组、回退、快照、未解决冲突、全部清理），在 `dm-log-writes` 上逐个强制落盘点重放、挂载、跑 `fsck.tlfs` | 随 xfstests 一起跑 |

判定：场景组没有失败、没有内核告警；xfstests 除已知失败外没有新失败，并且每个分片都给出了汇总（分片超时不算通过）。

## 结果

2026-11-20，分支 `Akira/history-gc`（含工单 34 命名快照、35 历史清理、36 本次验收的改动），内核 7.3.5，本机 QEMU：

| 组 | 结果 | 用时 |
| --- | --- | --- |
| 行管理场景组 | 12 个用例全部通过，无内核告警 | 两台测试机各 68 秒、95 秒 |
| xfstests | 667 个用例中 357 个因功能不支持（如 reflink、原地写）或环境条件未运行，其余除 generic/417 外全部通过 | 见下 |
| 逐点重放 | tlfs/001（300 步）224 秒、tlfs/002 279 秒、tlfs/003 31 秒，全部通过 | 含在 xfstests 内 |

这一次的 xfstests 先按 8 台各 2 核跑，用时 1129 秒，7 个分片因用例变慢超过 10 分钟被结束（没有失败，只是没跑完）；把这些分片里没出结果的 84 个用例按 4 台各 4 核补跑，269 秒全部通过。`scripts/acceptance.sh` 已改回 4 台各 4 核，完整一轮约 25 到 30 分钟。
