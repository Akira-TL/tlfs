# 验收

每个里程碑的完成标准写成“通过哪些测试组”，每台测试机单次运行不超过 10 分钟。一条命令跑完当前全部组：

```
TLFS_KBUILD=<内核构建目录> TLFS_XFSTESTS=<xfstests 工作目录> scripts/acceptance.sh
```

结果写在 `logs/acceptance/`（`TLFS_ACCEPT_DIR` 可改）：`summary.txt` 是汇总，各组的输出在同目录的 `.log`。

## 测试组成

| 组 | 从哪个里程碑起 | 内容 | 运行方式 |
| --- | --- | --- | --- |
| 行管理场景组 | 3 | `tests/cases/versions/` 与 `tests/cases/lines/` 的 12 个 busybox 用例：`versions`、`versions-off`、`save-patterns`、`lines`、`diff-blame`、`line-edit`、`merge`（合并十种情形）、`watch`、`revert`、`dir-versions`、`snapshots`、`history-gc`，各自覆盖的内容见 [testing.md](testing.md)。每个用例自己在结束前跑 `fsck.tlfs`，测试机入口在每个用例后检查内核日志里有没有警告、锁告警、内存错误 | `scripts/test.sh -g versions lines`，2 台测试机 |
| 工作树场景组 | 4 | `tests/cases/worktree/` 的 4 个用例：`branches`、`worktree`、`branch-history`、`branch-merge` | `scripts/test.sh -g worktree`，2 台测试机 |
| 工作树里的行管理 | 4 | 行管理场景组整组放在系统工作树里再跑一遍（`TLFS_IN_WORKTREE=1`：先建工作树，用例的根目录换成工作树，计数类检查放宽到允许工作树自身的开销） | `scripts/test.sh -g versions lines`，2 台测试机 |
| 通用能力场景组 | 5 | `tests/cases/general/` 的 5 个用例：`acl`、`agent`、`crypt`、`verity`、`xattrs`（加密与完整性要求内核开启 `CONFIG_FS_ENCRYPTION`、`CONFIG_FS_VERITY`） | `scripts/test.sh -g general`，2 台测试机 |
| xfstests | 3（5 起改为 auto 组） | auto 与 log 组（含加密、完整性、配额、权限）和 tlfs/001 至 tlfs/004（见 [xfstests.md](xfstests.md)「tlfs 自己的用例」），去掉 `tests/xfstests/slow.list` 里的慢用例；没有已知失败 | `scripts/xfstests.sh`，按记录的用时分片并行 |

判定：场景组没有失败、没有内核告警；xfstests 除已知失败（`TLFS_KNOWN_FAILURES`，默认为空）外没有新失败，并且每个分片都给出了汇总（分片超时不算通过）。

分片数与并行台数：默认 64 片、同时 6 台、每台 3 核（`TLFS_SHARDS`、`TLFS_PARALLEL`、`TLFS_SMP`），在运行机器上跑，同时运行的核数不超过机器处理器数的一半。同时开 8 台时用例变慢，会有分片超过 10 分钟。

慢用例：`tests/xfstests/slow.list` 里的用例在带内存错误检测（KASAN）的测试内核上单个就超过 10 分钟，按组展开时跳过，不进日常一轮；`TLFS_XFS_SLOW=1` 时保留，也可以按名字单独长跑（`TLFS_TIMEOUT` 放宽时限）。现在只剩 generic/017（约 1050 秒）：它对一个 40 MiB 文件做约一万次折叠区间，每次由新进程完成、关闭即封一版，每版都要把其后几千个被移动区段的旧位置记进历史，总量随次数平方增长；属于“频繁改写的大文件”，在测试配置打开自动判断、它的大文件被自动切到不记历史后解决（里程碑 7 的“自动判断”）。generic/089、204、416 已回到日常一轮（测试内核上约 113、443、487 秒）。generic/168、170（块克隆与并发写入的压力用例）在测试内核上各约 280 秒，单个不超时，但会把同一分片里后面的用例挤出时限，归入慢用例，在最后统一做的长时测试里跑。generic/415（对 10 MiB 文件的 2560 个块逐块起 60 个 `xfs_io` 进程，约 15 万次）与 generic/562（用一个个 2 KiB 文件把卷写满；小文件内联后不占数据块，要建约 6 万个，每个起一次 `xfs_io`）主要耗在起进程上，测试内核上单个 600 秒内没跑完，同样归入慢用例，待长时测试确认能跑完；562 的填满过程另在 64M 盘上核对过能到空间不足、`fsck.tlfs` 干净。

已知问题：`crash-loop` 偶发过一次 `fsck.tlfs` 报“保留的已删文件仍有链接”与“没有版本”，之后没有复现；用例已改为出错时记下相关 inode 的条目、引用与待写日志，待再次出现时分析。

各次验收的结果记在 [../CHANGELOG.md](../CHANGELOG.md)。
