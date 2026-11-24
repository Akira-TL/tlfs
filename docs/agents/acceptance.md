# 验收

每个里程碑的完成标准写成“通过哪些测试组”，每台测试机单次运行不超过 10 分钟。一条命令跑完当前全部组：

```
TLFS_KBUILD=<内核构建目录> TLFS_XFSTESTS=<xfstests 工作目录> scripts/acceptance.sh
```

结果写在 `logs/acceptance/`（`TLFS_ACCEPT_DIR` 可改）：`summary.txt` 是汇总，各组的输出在同目录的 `.log`。

## 测试组成

| 组 | 从哪个里程碑起 | 内容 | 运行方式 |
| --- | --- | --- | --- |
| 行管理场景组 | 3 | `tests/groups/lines` 的 12 个 busybox 用例：`versions`、`versions-off`、`save-patterns`、`lines`、`diff-blame`、`line-edit`、`merge`（合并十种情形）、`watch`、`revert`、`dir-versions`、`snapshots`、`history-gc`，各自覆盖的内容见 [on-disk.md](on-disk.md)「测试」。每个用例自己在结束前跑 `fsck.tlfs`，测试机入口在每个用例后检查内核日志里有没有警告、锁告警、内存错误 | `scripts/test.sh -g lines`，2 台测试机 |
| 工作树场景组 | 4 | `tests/groups/worktree` 的 4 个用例：`branches`、`worktree`、`branch-history`、`branch-merge` | `scripts/test.sh -g worktree`，2 台测试机 |
| 工作树里的行管理 | 4 | 行管理场景组整组放在系统工作树里再跑一遍（`TLFS_IN_WORKTREE=1`：先建工作树，用例的根目录换成工作树，计数类检查放宽到允许工作树自身的开销） | `scripts/test.sh -g lines`，2 台测试机 |
| xfstests | 3 | quick 与 log 组、generic/620、tlfs/001 至 tlfs/004（见 [xfstests.md](xfstests.md)「tlfs 自己的用例」）；已知失败只有 generic/417（扩展属性） | `scripts/xfstests.sh`，按记录的用时分片并行 |

判定：场景组没有失败、没有内核告警；xfstests 除已知失败（`TLFS_KNOWN_FAILURES`，默认 `generic/417`）外没有新失败，并且每个分片都给出了汇总（分片超时不算通过）。

分片数与并行台数：默认 16 片、同时 4 台、每台 4 核（`TLFS_SHARDS`、`TLFS_PARALLEL`、`TLFS_SMP`）。8 台各 2 核时用例变慢，会有分片超过 10 分钟；本机负载高时加分片数（如 32 片）让每片在时限内跑完。

已知问题：`crash-loop` 偶发过一次 `fsck.tlfs` 报“保留的已删文件仍有链接”与“没有版本”，之后没有复现；用例已改为出错时记下相关 inode 的条目、引用与待写日志，待再次出现时分析。

各次验收的结果记在 [../CHANGELOG.md](../CHANGELOG.md)。
