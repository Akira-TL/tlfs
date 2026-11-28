# 性能对标

里程碑 6 的完成标准：主要基准达到 ext4 的 70% 以上，`fsync` 类与元数据类不低于 50%。

## 怎么跑

1. 编性能内核：`scripts/perf-kernel.sh <内核源码> <测试内核构建目录> <新构建目录>`，以测试内核的配置为底，关掉内存错误检测、锁与链表调试、故障注入等调试选项，打开 XFS 与 btrfs。性能数字只在这个内核上量，测试内核（带调试选项）上的用时不代表性能。
2. 测试机根文件系统要有 `btrfs-progs`（[xfstests.md](xfstests.md) 的包列表已含；之前建的补装：有根目录时 `sudo chroot <根目录> apt-get install -y btrfs-progs` 后再跑一次 `scripts/xfstests.sh setup`；只有 `root.img` 时把它环回挂载，挂上 `proc`、换入宿主机的 `resolv.conf`，在里面同样 `apt-get install`，装完还原 `resolv.conf` 再卸载）。
3. 用它编模块：`TLFS_KBUILD=<新构建目录> scripts/build.sh`。
4. 跑基准：`TLFS_KBUILD=<新构建目录> TLFS_XFSTESTS=<xfstests 工作目录> scripts/bench.sh`。脚本经 xfstests 的测试机（`TLFS_JOB` 作业模式，见 [xfstests.md](xfstests.md)）起一台虚拟机，在同一块 4G 虚拟盘上依次对 tlfs、ext4、XFS、btrfs 跑 `tests/bench/compare.sh`，汇总成对比表写到 `logs/bench/table.md`，四种文件系统轮流测 3 轮、每项取中位数（单轮受机器负载与缓存影响大），一次约 7 分钟。

测量项（`tests/bench/compare.sh`）：fio 顺序写与顺序读（1M 块、512M，写完 `fsync`；fio 写之前会先预分配文件）、4K 随机写（16 秒，结束时 `fsync`；覆盖三次以上 5 秒一次的后台提交，免得结果随提交落在窗口里的位置大幅波动）与随机读（8 秒，先清页缓存）、每次写都 `fsync` 的 4K 顺序写（8 秒，在刚格式化、刚挂载的卷上最先测：排在其他项之后时 ext4 的这一项会因前面留下的日志状态高出数倍，与单独测的结果对不上）；新建、遍历、删除 5 万个空文件（2 万个时遍历只需几十毫秒，计时与启动进程的误差就能让结果相差三成）；把 `/usr/include` 与 `/usr/share/perl` 打成的包解到卷上并读回。比例按“越大越好”换算：用时类为对方用时除以 tlfs 用时。btrfs 同样是写时复制的 B 树文件系统，与 tlfs 设计最接近，表中另列 tlfs 相对 btrfs 的比例，用来区分写时复制本身的代价与 tlfs 实现上的差距；完成标准仍按 ext4 算。

虚拟盘是宿主机上的稀疏文件、`cache=unsafe`，`fsync` 不落到宿主机物理盘，量的是文件系统自身的开销；四种文件系统条件相同，只看相对比例。

## 当前结果

2026-11-25，pc4080，提交 36c0891，内核 7.3.5 的性能配置，测试机 4 核：

| 项目 | tlfs | ext4 | XFS | tlfs 相对 ext4 | 是否达标 |
| --- | --- | --- | --- | --- | --- |
| 顺序写（MiB/s） | 159 | 1100 | 1497 | 14% | 否 |
| 顺序读（MiB/s） | 1349 | 1285 | 1526 | 105% | 是 |
| 随机写（IOPS） | 107106 | 218769 | 228724 | 49% | 否 |
| 随机读（IOPS） | 5221 | 5134 | 7076 | 102% | 是 |
| 每次写都 `fsync`（IOPS） | 248 | 509 | 1607 | 49% | 否（差 1 个百分点） |
| 新建文件（个/秒） | 25316 | 45455 | 47619 | 56% | 是 |
| 遍历文件（个/秒） | 142857 | 400000 | 666667 | 36% | 否 |
| 删除文件（个/秒） | 11905 | 64516 | 23529 | 18% | 否 |
| 解包源码树（秒） | 6.97 | 0.19 | 0.27 | 3% | 否 |
| 读回源码树（秒） | 1.90 | 0.87 | 0.93 | 46% | 否 |

## 跟踪点

查某条路径的次数与耗时用内核跟踪点（定义在 `fs/tlfs/trace.h`，做法同 ext4、btrfs 的跟踪事件），不临时加打印。每个事件在操作结束时触发一次，`ns` 字段是这次操作的耗时；只有打开该事件时才取时间戳，关闭时没有开销。

| 事件 | 在哪里 | 字段 |
| --- | --- | --- |
| `tlfs:tlfs_tree_modify` | 每次树修改（`tlfs_op_put`、`tlfs_op_delete`、`tlfs_op_take`） | 分支、`put`/`delete`/`take`、键（对象号、类型、偏移）、返回值、`ns` |
| `tlfs:tlfs_commit` | 每次调用事务提交（含没有改动直接返回的） | 提交后的代数、返回值、`ns` |
| `tlfs:tlfs_log_inode` | 单文件 `fsync` 日志（退回完整提交时也计，耗时含那次提交） | inode 号、返回值、`ns` |
| `tlfs:tlfs_endio_batch` | 回写完成后一批区段落树 | 分支、这一批的条数、`ns` |
| `tlfs:tlfs_tx_wait` | 操作开始时等提交锁（只在真的要等时触发，次数就是等待次数） | `ns` 为等待时长 |

用法：

- `perf list 'tlfs:*'` 列出事件；`perf stat -a -e 'tlfs:*' -- <命令>` 看次数，`perf record -a -e 'tlfs:*'` 加 `perf script` 看每次的耗时。`perf` 要带 libtraceevent 编译才认跟踪点（xfstests 根镜像里的那份没带）。
- 没有合适的 `perf` 时直接用跟踪文件系统：`echo 1 > /sys/kernel/tracing/events/tlfs/enable`，跑完读 `/sys/kernel/tracing/trace`，按事件名汇总 `ns`。
- 嵌套的路径耗时会重复计入：回写完成批次与事务提交里都包含其中的树修改。

示例（带内存错误检测的测试内核，解包 `/usr/include` 后 `fsync` 一个文件再 `sync`）：树修改 151251 次、平均 35 微秒；回写完成批次 1616 次、平均 3.3 毫秒；事务提交 5 次、平均 121 毫秒；单文件日志 1 次、117 毫秒。
