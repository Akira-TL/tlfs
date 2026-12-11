# 用 xfstests 测试 tlfs

xfstests 需要完整的用户态工具（bash、xfs_io、attr、acl 等），busybox 测试机不够用。这里用一个最小 Ubuntu 24.04 根文件系统做成 ext4 镜像，测试机从它启动，在里面跑 xfstests。所有产物放在仓库上一级的 `logs/xfstests/`（`scripts/xfstests.sh` 的默认值，可用 `TLFS_XFSTESTS` 改），不进 Git。

## 一次性准备

1. 建根文件系统（需要 `sudo apt-get install debootstrap`）：

```bash
cd ../logs/xfstests
pkgs=gettext,autopoint,bash,gawk,bc,xfsprogs,xfslibs-dev,attr,acl,libacl1-dev,libattr1-dev,uuid-dev,uuid-runtime,libaio-dev,liburing-dev,libgdbm-dev,libtool-bin,automake,autoconf,make,gcc,libc6-dev,pkg-config,e2fsprogs,util-linux,kmod,procps,psmisc,file,python3,perl,sqlite3,libcap2-bin,libcap-dev,quota,fio,dmsetup,btrfs-progs,xz-utils,hostname,iproute2,udev,libssl-dev,libinih-dev,liburcu-dev
sudo debootstrap --variant=minbase --components=main,universe --include=$pkgs noble root https://mirrors.tuna.tsinghua.edu.cn/ubuntu
```

真实场景（`scripts/scenarios.sh`）另外要在根目录里装 git、PostgreSQL、编译依赖、Rust 工具链（cargo、rustc）与 qemu-utils，并放进源码包（git、内核，以及带全部依赖、可离线编译的 ripgrep：`cargo vendor` 在 chroot 里执行，测试机里没有网络），装完重建根镜像（`scripts/xfstests.sh image`，从仓库外运行时设 `TLFS_XFSTESTS` 指向 xfstests 工作目录）：

```bash
printf '#!/bin/sh\nexit 101\n' | sudo tee root/usr/sbin/policy-rc.d && sudo chmod +x root/usr/sbin/policy-rc.d
sudo cp /etc/resolv.conf root/etc/resolv.conf && sudo mount -t proc proc root/proc
sudo chroot root env DEBIAN_FRONTEND=noninteractive apt-get install -y git postgresql postgresql-contrib flex bison libelf-dev zlib1g-dev bc cpio libssl-dev cargo rustc qemu-utils
sudo umount root/proc && sudo mkdir -p root/opt/src
curl -L -o /tmp/git.tar.gz https://github.com/git/git/archive/refs/tags/v2.47.1.tar.gz && sudo cp /tmp/git.tar.gz root/opt/src/
sudo tar -C <内核源码的上一级> --exclude=<目录名>/.git -czf root/opt/src/linux.tar.gz <目录名>
curl -L -o /tmp/rg.tar.gz https://github.com/BurntSushi/ripgrep/archive/refs/tags/14.1.1.tar.gz && sudo mkdir -p root/opt/src/rg && sudo tar -C root/opt/src/rg --strip-components=1 -xzf /tmp/rg.tar.gz
sudo chroot root sh -c "cd /opt/src/rg && mkdir -p .cargo && cargo vendor > .cargo/config.toml"
sudo tar -C root/opt/src -czf root/opt/src/ripgrep.tar.gz rg && sudo rm -rf root/opt/src/rg
../../tlfs/scripts/xfstests.sh image
```

`capture` 场景的 npm 式构建另要 nodejs 与 npm，以及一个能离线安装的小项目与包缓存（`/opt/src/web.tar.gz`、`/opt/src/npm-cache.tar.gz`）：在 chroot 里 `apt-get install -y nodejs npm`；`/opt/src/web` 放 `package.json`（依赖 react、react-dom、lodash，开发依赖 typescript、webpack、webpack-cli、eslint 与对应的 `@types`，`build` 脚本为 `tsc -p . && webpack --mode production`）、`tsconfig.json`（`skipLibCheck` 打开，否则新版 `@types/node` 与 TypeScript 5.4 不兼容）、`webpack.config.js` 与 `src/` 下几个 TypeScript 文件，然后：

```bash
sudo chroot root sh -c "cd /opt/src/web && npm install --cache /opt/src/npm-cache && npm run build && rm -rf node_modules out dist"
sudo chroot root sh -c "cd /opt/src && tar czf web.tar.gz web && tar czf npm-cache.tar.gz npm-cache && rm -rf web npm-cache"
../../tlfs/scripts/xfstests.sh image
```

tlfs#116 另加：在 chroot 里 `apt-get install -y cmake`；fd 9.0.0（10.x 要 rustc 1.77，根目录里是 1.75）照 ripgrep 的做法 `cargo vendor` 后打成 `/opt/src/fd.tar.gz`；zstd 1.5.6 发布包原样放成 `/opt/src/zstd.tar.gz`；第二个 npm 项目 `/opt/src/app.tar.gz`（依赖 preact、date-fns，开发依赖 rollup、`@rollup/plugin-node-resolve`、TypeScript、prettier，`build` 为 `tsc -p . && rollup -c && prettier --write out`，`tsconfig.json` 同样打开 `skipLibCheck`），把它的依赖装进同一份 npm 缓存再重新打包 `npm-cache.tar.gz`；git 的源码树内构建用已有的 `git.tar.gz`（`make NO_CURL=1 NO_OPENSSL=1 NO_GETTEXT=1 NO_TCLTK=1 NO_EXPAT=1 NO_PERL=1 NO_PYTHON=1 git`），然后重建根镜像。

2. 在 tlfs 仓库根目录执行 `scripts/xfstests.sh setup`：拉取 xfstests 上游源码（已有则复用），打上 `tests/xfstests/tlfs.patch`，复制进根文件系统并在 chroot 里编译，建测试用户 `fsgqa`、`fsgqa2`、`123456-fsgqa`，放入测试机启动脚本，最后打成 `logs/xfstests/root.img`。改了补丁或启动脚本后重跑这一步。只改了根目录里的其他内容（如补装软件包、构建基准的 `/opt/bench`）时，`scripts/xfstests.sh image` 只重建根镜像，不重编 xfstests。

## 运行

```bash
scripts/build.sh
scripts/xfstests.sh                  # 默认跑 quick 组
scripts/xfstests.sh generic/001 generic/002
```

参数原样传给 xfstests 的 `check`。每次运行把本次构建的 `tlfs.ko`、`mkfs.tlfs`、`fsck.tlfs` 和参数打成一个 tar 文件，作为一块只读虚拟盘交给测试机；测试机把结果目录写成 tar 到另一块盘。根镜像以快照方式挂载，运行中的写入不落回镜像，所以每次运行不需要 root 权限，也不用重做镜像。

测试机的盘：`vda` 根镜像，`vdb` 测试设备（4G，`TEST_DEV`），`vdc` 临时设备（4G，`SCRATCH_DEV`），`vdd` 本次运行的文件，`vde` 结果，`vdf` 记录写入用的设备（4G，`LOGWRITES_DEV`）。 运行成功（控制台出现完成标记）后删除这三块盘与结果盘文件，只留控制台日志与解开的结果；失败的运行保留它们供排查。虚拟机外的超时用 `timeout --foreground`，不另建进程组，所以外层再套的 `timeout`（如分片总时限）到时能连带结束全部虚拟机，不留残余。

同时跑多台测试机时，用 `TLFS_RUN=目录` 给每次运行指定各自的工作目录（默认 `logs/xfstests/run`）。

一次运行不超过 10 分钟：测试机默认 600 秒超时（`TLFS_TIMEOUT` 可改）。完整的 quick 加 log 组串行要五十多分钟，用分片并行跑：

日常回归 = quick 组 + log 组 + `generic/620 tlfs/001 tlfs/002 tlfs/003 tlfs/004`，按用例清单交替分成四份，每份一次运行：

```bash
TLFS_SHARDS=6 TLFS_PARALLEL=6 TLFS_SMP=2 scripts/xfstests.sh <这一份的用例>
```

同时 6 台、每台 2 核（共 12 核），quick 组与 log 组各分两半，每半约 3 到 7 分钟。八台同时跑或分两份时互相争 CPU，单次会超过 10 分钟。分片数等于同时运行数，不留第二批：第二批开始得晚，最先超时。某次仍有分片没跑完时，从它的 `shardN/payload/opt/tlfs/args` 里去掉控制台已列出的用例，把剩下的再跑一次。

同时运行的测试机数（`TLFS_PARALLEL`，默认 4）乘每台的处理器数（`TLFS_SMP`，默认 4）不要超过运行机器处理器数的一半（与他人共用时）：超订后单个用例会慢到数倍，16 片也跑不进 10 分钟。完整的 auto 组属于验收长跑（见 [acceptance.md](acceptance.md)），不要放进 10 分钟的单次运行。

脚本先把 `-g` 组展开成用例清单（xfstests 的 `generic/group.list` 加本仓的 `tlfs/group.list`，去掉 `tests/xfstests/slow.list` 里的慢用例，见 [acceptance.md](acceptance.md)「慢用例」），按历史用时（`logs/xfstests/times`，每轮结束后更新）从长到短装进 `TLFS_SHARDS` 份，使各份用时接近；每份起一台测试机（工作目录 `logs/xfstests/shard<N>`，内存默认 2G），同时最多运行 `TLFS_PARALLEL` 台（默认 4），本机负载高于核数一半时等负载降下来再开下一台，避免挤占本机其他工作；全部结束后汇总失败用例、未运行数和没有正常结束的分片；各分片的完整输出在 `logs/xfstests/shard<N>.log`。

结果：控制台中以 `tlfsxfs:` 开头的行就是 `check` 的输出；详细结果（每个用例的 `.full`、`.out.bad`、`.dmesg`）在 `logs/xfstests/run/results/`。xfstests 在每个用例后对测试与临时设备跑 `fsck.tlfs`，并检查内核日志里的警告。

## 补丁

`tests/xfstests/tlfs.patch` 给 xfstests 里按文件系统分支的地方加上 tlfs：`common/rc` 的 `_try_scratch_mkfs_sized`（用 `mkfs.tlfs -s 字节数` 按指定大小格式化）、`common/defrag`（整理用 `tlfs defrag`）、`common/encrypt` 与 `common/verity` 的格式化与改坏校验树、generic/009（同 ext4 关掉顺带清零：sysfs 的 `extent_max_zeroout_kb` 写 0）、generic/050（同 btrfs，日志不是传统日志）、generic/500（排除 tlfs）、`common/quota`（tlfs 与 gfs2、bcachefs 同列：配额文件由文件系统管理，用量核对走 VFS 配额的路径）、generic/681 与 generic/682（排除 tlfs：目录项是树里的条目，目录不按数据块增长，往目录里加名字不计块配额）。其余调用走 xfstests 对未知文件系统的通用路径：格式化 `mkfs -t tlfs -- 选项 设备`，检查 `fsck -t tlfs 选项 设备`，所以 `mkfs.tlfs` 与 `fsck.tlfs` 接受并忽略常见选项。

排查卡死时设置 `TLFS_WATCH=秒数`：测试机按这个间隔把阻塞任务、各处理器调用栈和进程列表打到控制台（`tlfsxfs-watch:` 开头）。默认关闭，因为它会往内核日志写调用栈。

测试机环境的两点约定：启动脚本补上 `/dev/fd` 等链接（xfstests 用 bash 的进程替换）；运行 udevd 供 `udevadm wait` 判断设备就绪，同时在 `PATH` 最前放一个给 `dmsetup` 加 `--noudevsync` 的包装，因为这个环境里 udev 规则调用 `dmsetup udevcomplete` 会失败，不加的话 `dmsetup create` 会一直等。

## 配额工具

上游 quota-tools 只对名单里的文件系统（ext4、f2fs、ocfs2、tmpfs、bcachefs、zfs）认“配额文件是文件系统隐藏管理的系统文件”，其他类型一律去卷上找 `aquota.user` 等文件；tlfs 的配额文件是隐藏的系统 inode，于是 `repquota`、`setquota`、`quotaon` 都报“没有开启配额”。`tests/xfstests/quota-tools.patch` 把 `quotasys.c` 的 `hasquota` 里原来只给 ext4、f2fs 做的 `Q_GETINFO` 检查放开到所有非 NFS 的文件系统：内核报出 `DQF_SYS_FILE` 就按系统文件处理。`scripts/xfstests.sh setup` 把 quota-tools 固定在提交 `59061fd`，打上补丁，在根文件系统里编译安装到 `/usr`，盖过 Ubuntu 自带的 4.06（需要 `gettext`、`autopoint`）。这个补丁只为让调用 `repquota`、`setquota` 的用例能跑，属于测试环境；tlfs 本身走内核标准配额接口，系统上不需要它（`xfs_quota -f` 原样可用，generic/379 至 386、566 在未打补丁时就已通过）。正式发布前不提交上游。

## 测试内核配置

测试内核（默认在仓库上一级的 `logs/kbuild-tlfs`，`TLFS_KBUILD` 可改；ackernel 7.3.5，x86_64_defconfig 加 kvm_guest、KASAN、lockdep）在此基础上打开 xfstests 用来模拟掉电、记录写入和制造错误的设施：

```bash
cd ../logs/kbuild-tlfs
<ackernel 源码树>/scripts/config --file .config -e DM_FLAKEY -e DM_LOG_WRITES -e DM_SNAPSHOT \
  -e DM_DELAY -e DM_THIN_PROVISIONING -e DM_DUST -m SCSI_DEBUG -e FAULT_INJECTION -e FAULT_INJECTION_DEBUG_FS \
  -e FAIL_MAKE_REQUEST -e CRYPTO_ZSTD
make olddefconfig && make -j8 bzImage modules
```

`scsi_debug` 编成模块（xfstests 带参数加载它），其余直接编进内核；`CRYPTO_ZSTD` 只为选中透明压缩要用的 `ZSTD_COMPRESS`（它没有单独的配置项，解压默认已开）。运行脚本每次把内核模块装进带入测试机的文件，`modprobe` 能找到。改了内核配置后要重跑 `scripts/build.sh`，让 tlfs 模块按新内核重新编译。

## tlfs 自己的用例

`tests/xfstests/tlfs/` 下的用例在运行时装进测试机的 `tests/tlfs/`（`FSTYP=tlfs` 时 xfstests 自动把这个目录当成本文件系统的专属用例，`group.list` 手写维护）：

| 用例 | 内容 | 参数（环境变量） |
| --- | --- | --- |
| `tlfs/001` | 用 `dm-log-writes` 记录 fsstress 负载的全部写入，逐个强制落盘点重放、挂载、跑 `fsck.tlfs`（方法与 generic/482 相同；482 用 512 步、单次要 8 到 9 分钟，加了文件版本后难以稳定在 10 分钟内跑完，不放进常规回归，由本用例代替，需要时单独跑）；每个落盘点从头重放，用时随步数平方增长 | `TLFS_REPLAY_SEEDS`（默认 `1`，一个种子 300 步约 4 到 5 分钟（400 步时已到 8 到 9 分钟，超过单台测试机 10 分钟上限的余量太小）；多个种子按种子分到不同测试机）、`TLFS_REPLAY_OPS`（默认 300） |
| `tlfs/003` | 按行编辑改动组的崩溃原子性：在 `dm-log-writes` 上建三个文本文件，用 `tlfs edit` 连做若干个改动组（每组把三个文件的第一行同时改成组号），再连续 5 次回退最新的改动组、按时间点把目录回退到一半时的状态，然后打一个快照、用过时的基版本编辑第一个文件留下一个未解决冲突、把一个二进制文件改写 8 次、全部清理一次（快照与冲突保住的版本留下）、删除快照再全部清理一次，逐个强制落盘点重放、挂载，核对三个文件第一行一致（整组全有或全无），并跑 `fsck.tlfs`（每个落盘点都检查快照与冲突需要的版本还在） | `TLFS_EDIT_GROUPS`（默认 20） |
| `tlfs/004` | 系统工作树与分支合并的崩溃原子性：在 `dm-log-writes` 上建源目录（9 个文件与一个 6 行文本），开工作树，在工作树里改这 9 个文件、新建目录与文件、对一个文件 `fsync`（分支日志），两边各改文本的不同行，合回源目录（按行合并一个文件），再从源目录合回工作树，去掉工作树、删掉分支；逐个强制落盘点重放、挂载，核对源目录 9 个文件全旧或全新，全新时新建的文件、目录与按行合并的结果都在，工作树里的文件只能是旧或新内容，并跑 `fsck.tlfs` | 无 |
| `tlfs/002` | 在 `generic/455` 的基础上换成多个非零种子、更多步数：四个文件并发 fsx，每次 `fsync` 打标记，重放到每个标记核对内容 | `TLFS_FSX_SEEDS`（默认 `11 22 33 44`，四个）、`TLFS_FSX_OPS`（默认 600：有了文件版本后每次 `fsync` 多一个版本事务，1000 步会超过 10 分钟） |

运行脚本把以 `TLFS_REPLAY_`、`TLFS_FSX_` 开头的环境变量带进测试机。

作业模式：设 `TLFS_JOB=<脚本>` 时，测试机启动后用 bash 跑这个脚本而不是 `check`，输出同样以 `tlfsxfs:` 开头写到控制台，测试盘、临时盘与 xfstests 的设备布局不变；`scripts/bench.sh` 用它跑性能对标（见 [performance.md](performance.md)）。
