# 用 xfstests 测试 tlfs

xfstests 需要完整的用户态工具（bash、xfs_io、attr、acl 等），busybox 测试机不够用。这里用一个最小 Ubuntu 24.04 根文件系统做成 ext4 镜像，测试机从它启动，在里面跑 xfstests。所有产物放在总仓 `logs/xfstests/`（可用 `TLFS_XFSTESTS` 改），不进 Git。

## 一次性准备

1. 建根文件系统（需要 `sudo apt-get install debootstrap`）：

```bash
cd ../logs/xfstests
pkgs=bash,gawk,bc,xfsprogs,xfslibs-dev,attr,acl,libacl1-dev,libattr1-dev,uuid-dev,uuid-runtime,libaio-dev,liburing-dev,libgdbm-dev,libtool-bin,automake,autoconf,make,gcc,libc6-dev,pkg-config,e2fsprogs,util-linux,kmod,procps,psmisc,file,python3,perl,sqlite3,libcap2-bin,libcap-dev,quota,fio,dmsetup,xz-utils,hostname,iproute2,udev,libssl-dev,libinih-dev,liburcu-dev
sudo debootstrap --variant=minbase --components=main,universe --include=$pkgs noble root https://mirrors.tuna.tsinghua.edu.cn/ubuntu
```

2. 在 tlfs 仓库根目录执行 `scripts/xfstests.sh setup`：拉取 xfstests 上游源码（已有则复用），打上 `tests/xfstests/tlfs.patch`，复制进根文件系统并在 chroot 里编译，建测试用户 `fsgqa`、`fsgqa2`、`123456-fsgqa`，放入测试机启动脚本，最后打成 `logs/xfstests/root.img`。改了补丁或启动脚本后重跑这一步。

## 运行

```bash
scripts/build.sh
scripts/xfstests.sh                  # 默认跑 quick 组
scripts/xfstests.sh generic/001 generic/002
```

参数原样传给 xfstests 的 `check`。每次运行把本次构建的 `tlfs.ko`、`mkfs.tlfs`、`fsck.tlfs` 和参数打成一个 tar 文件，作为一块只读虚拟盘交给测试机；测试机把结果目录写成 tar 到另一块盘。根镜像以快照方式挂载，运行中的写入不落回镜像，所以每次运行不需要 root 权限，也不用重做镜像。

测试机的盘：`vda` 根镜像，`vdb` 测试设备（4G，`TEST_DEV`），`vdc` 临时设备（4G，`SCRATCH_DEV`），`vdd` 本次运行的文件，`vde` 结果，`vdf` 记录写入用的设备（4G，`LOGWRITES_DEV`）。

同时跑多台测试机时，用 `TLFS_RUN=目录` 给每次运行指定各自的工作目录（默认 `logs/xfstests/run`）。

一次运行不超过 10 分钟：测试机默认 600 秒超时（`TLFS_TIMEOUT` 可改）。完整的 quick 加 log 组串行要五十多分钟，用分片并行跑：

```bash
TLFS_SHARDS=16 scripts/xfstests.sh -g quick -g log generic/620 tlfs/001 tlfs/002 tlfs/003 tlfs/004
```

脚本先把 `-g` 组展开成用例清单（xfstests 的 `generic/group.list` 加本仓的 `tlfs/group.list`），按历史用时（`logs/xfstests/times`，每轮结束后更新）从长到短装进 `TLFS_SHARDS` 份，使各份用时接近；每份起一台测试机（工作目录 `logs/xfstests/shard<N>`，内存默认 2G），同时最多运行 `TLFS_PARALLEL` 台（默认 4），本机负载高于核数一半时等负载降下来再开下一台，避免挤占本机其他工作；全部结束后汇总失败用例、未运行数和没有正常结束的分片；各分片的完整输出在 `logs/xfstests/shard<N>.log`。

结果：控制台中以 `tlfsxfs:` 开头的行就是 `check` 的输出；详细结果（每个用例的 `.full`、`.out.bad`、`.dmesg`）在 `logs/xfstests/run/results/`。xfstests 在每个用例后对测试与临时设备跑 `fsck.tlfs`，并检查内核日志里的警告。

## 补丁

`tests/xfstests/tlfs.patch` 只给 `common/rc` 的 `_try_scratch_mkfs_sized` 加 tlfs 分支（用 `mkfs.tlfs -s 字节数` 按指定大小格式化）。其余调用走 xfstests 对未知文件系统的通用路径：格式化 `mkfs -t tlfs -- 选项 设备`，检查 `fsck -t tlfs 选项 设备`，所以 `mkfs.tlfs` 与 `fsck.tlfs` 接受并忽略常见选项。

排查卡死时设置 `TLFS_WATCH=秒数`：测试机按这个间隔把阻塞任务、各处理器调用栈和进程列表打到控制台（`tlfsxfs-watch:` 开头）。默认关闭，因为它会往内核日志写调用栈。

测试机环境的两点约定：启动脚本补上 `/dev/fd` 等链接（xfstests 用 bash 的进程替换）；运行 udevd 供 `udevadm wait` 判断设备就绪，同时在 `PATH` 最前放一个给 `dmsetup` 加 `--noudevsync` 的包装，因为这个环境里 udev 规则调用 `dmsetup udevcomplete` 会失败，不加的话 `dmsetup create` 会一直等。

## quick 组现状（2026-11-19）

650 个用例：适用的 138 个全部通过，512 个跳过，用时约 27 分钟。每个用例后 `fsck.tlfs` 干净，内核日志无警告。

跳过的原因与归属：

| 原因 | 用例数 | 归属 |
| --- | --- | --- |
| 不支持共享区段复制（reflink）、去重 | 158 | 写时复制共享，随系统工作树一类能力实现 |
| 需要 dm-flakey 模拟掉电 | 57 | 测试内核未开该目标；这些用例主要验证 `fsync` 的崩溃一致性，归里程碑 2 |
| 预分配、打洞、置零、折叠、插入（`fallocate` 一族） | 72 | 未实现 |
| 加密、配额、扩展属性、ACL、fsverity | 90 | 里程碑 5 |
| 强制下线（shutdown）、冻结 | 20 | 未实现 |
| 交换文件、区段报告（fiemap）、`O_TMPFILE`、NFS 导出、文件属性标志（chattr）、改标签、碎片整理 | 约 40 | 未实现 |
| DAX、透明大页、overlay、`scsi_debug`、`dm-snapshot`、原子写、`fio` 的 libaio 引擎等 | 少量 | 测试环境或内核配置 |
| 临时设备小于 16M 的按大小格式化 | 2 | `mkfs.tlfs` 的最小卷大小 |

## 测试内核配置

测试内核（`logs/kbuild-tlfs`，ackernel 7.3.5，x86_64_defconfig 加 kvm_guest、KASAN、lockdep）在此基础上打开 xfstests 用来模拟掉电、记录写入和制造错误的设施，2026-11-19 起：

```bash
cd ../logs/kbuild-tlfs
../../.worktrees/ackernel-tlfs/scripts/config --file .config -e DM_FLAKEY -e DM_LOG_WRITES -e DM_SNAPSHOT \
  -e DM_DELAY -e DM_THIN_PROVISIONING -e DM_DUST -m SCSI_DEBUG -e FAULT_INJECTION -e FAULT_INJECTION_DEBUG_FS \
  -e FAIL_MAKE_REQUEST
make olddefconfig && make -j8 bzImage modules
```

`scsi_debug` 编成模块（xfstests 带参数加载它），其余直接编进内核。运行脚本每次把内核模块装进带入测试机的文件，`modprobe` 能找到。改了内核配置后要重跑 `scripts/build.sh`，让 tlfs 模块按新内核重新编译。

## tlfs 自己的用例

`tests/xfstests/tlfs/` 下的用例在运行时装进测试机的 `tests/tlfs/`（`FSTYP=tlfs` 时 xfstests 自动把这个目录当成本文件系统的专属用例，`group.list` 手写维护）：

| 用例 | 内容 | 参数（环境变量） |
| --- | --- | --- |
| `tlfs/001` | 用 `dm-log-writes` 记录 fsstress 负载的全部写入，逐个强制落盘点重放、挂载、跑 `fsck.tlfs`（方法与 generic/482 相同；482 用 512 步、单次要 8 到 9 分钟，加了文件版本后难以稳定在 10 分钟内跑完，不放进常规回归，由本用例代替，需要时单独跑）；每个落盘点从头重放，用时随步数平方增长 | `TLFS_REPLAY_SEEDS`（默认 `1`，一个种子 300 步约 4 到 5 分钟（400 步时已到 8 到 9 分钟，超过单台测试机 10 分钟上限的余量太小）；多个种子按种子分到不同测试机）、`TLFS_REPLAY_OPS`（默认 300） |
| `tlfs/003` | 按行编辑改动组的崩溃原子性：在 `dm-log-writes` 上建三个文本文件，用 `tlfs edit` 连做若干个改动组（每组把三个文件的第一行同时改成组号），再连续 5 次回退最新的改动组、按时间点把目录回退到一半时的状态，然后打一个快照、用过时的基版本编辑第一个文件留下一个未解决冲突、把一个二进制文件改写 8 次、全部清理一次（快照与冲突保住的版本留下）、删除快照再全部清理一次，逐个强制落盘点重放、挂载，核对三个文件第一行一致（整组全有或全无），并跑 `fsck.tlfs`（每个落盘点都检查快照与冲突需要的版本还在） | `TLFS_EDIT_GROUPS`（默认 20） |
| `tlfs/004` | 系统工作树与分支合并的崩溃原子性：在 `dm-log-writes` 上建源目录（9 个文件与一个 6 行文本），开工作树，在工作树里改这 9 个文件、新建目录与文件、对一个文件 `fsync`（分支日志），两边各改文本的不同行，合回源目录（按行合并一个文件），再从源目录合回工作树，去掉工作树、删掉分支；逐个强制落盘点重放、挂载，核对源目录 9 个文件全旧或全新，全新时新建的文件、目录与按行合并的结果都在，工作树里的文件只能是旧或新内容，并跑 `fsck.tlfs` | 无 |
| `tlfs/002` | 在 `generic/455` 的基础上换成多个非零种子、更多步数：四个文件并发 fsx，每次 `fsync` 打标记，重放到每个标记核对内容 | `TLFS_FSX_SEEDS`（默认 `11 22 33 44`，四个）、`TLFS_FSX_OPS`（默认 600：有了文件版本后每次 `fsync` 多一个版本事务，1000 步会超过 10 分钟） |

运行脚本把以 `TLFS_REPLAY_`、`TLFS_FSX_` 开头的环境变量带进测试机。
