# 里程碑 4 验收：卷级分支与系统工作树

里程碑 4 的完成标准是下面四组测试全部通过，每台测试机单次运行不超过 10 分钟。一条命令跑完：

```
TLFS_KBUILD=<内核构建目录> TLFS_XFSTESTS=<xfstests 工作目录> scripts/acceptance.sh
```

结果写在 `logs/acceptance/`（`TLFS_ACCEPT_DIR` 可改），`summary.txt` 是汇总。

## 测试组成

| 组 | 内容 | 运行方式 |
| --- | --- | --- |
| 行管理场景组 | `tests/groups/lines` 的 12 个用例，同里程碑 3 | `scripts/test.sh -g lines`，2 台测试机 |
| 工作树场景组 | `tests/groups/worktree` 的 4 个用例：`branches`、`worktree`、`branch-history`、`branch-merge`，各自覆盖的内容见 `docs/agents/on-disk.md` 的“测试”一节 | `scripts/test.sh -g worktree`，2 台测试机 |
| 工作树里的行管理 | 行管理场景组整组放在系统工作树里再跑一遍（`TLFS_IN_WORKTREE=1`：先建工作树，用例的根目录换成工作树，计数类检查放宽到允许工作树自身的开销） | `scripts/test.sh -g lines`，2 台测试机 |
| xfstests | quick 与 log 组、generic/620、tlfs/001 至 tlfs/004（tlfs/004 在 `dm-log-writes` 上逐点重放工作树新建、修改、合并）；已知失败只有 generic/417（扩展属性，属里程碑 5） | `scripts/xfstests.sh` |

判定同里程碑 3：场景组没有失败、没有内核告警；xfstests 除已知失败外没有新失败，并且每个分片都给出了汇总。

## 结果

2026-11-22，提交 3483936（含工单 37 至 43），内核 7.3.5，本机 QEMU：

| 组 | 结果 | 用时 |
| --- | --- | --- |
| 行管理场景组 | 12 个用例全部通过，无内核告警 | 100 秒、132 秒 |
| 工作树场景组 | 4 个用例全部通过 | 57 秒、60 秒 |
| 工作树里的行管理 | 12 个用例全部通过 | 116 秒、156 秒 |
| xfstests | 668 个用例中 357 个因功能不支持或环境条件未运行，其余除 generic/417 外全部通过；tlfs/001 345 秒、tlfs/002 427 秒、tlfs/003 51 秒、tlfs/004 17 秒 | 32 个分片，同时 6 台各 2 核，共 2300 秒 |

本机当时还有别的会话在编译与测试（负载常在 20 至 30），按 16 个分片跑时 9 个分片超过时限（没有失败、没有内核告警，只是没跑完），改成 32 个分片后每片都在时限内跑完。

已知问题：`crash-loop` 偶发过一次 `fsck.tlfs` 报“保留的已删文件仍有链接”与“没有版本”，之后没有复现；用例已改为出错时记下相关 inode 的条目、引用与待写日志，待再次出现时分析。
