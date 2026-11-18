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

测试机的盘：`vda` 根镜像，`vdb` 测试设备（4G，`TEST_DEV`），`vdc` 临时设备（4G，`SCRATCH_DEV`），`vdd` 本次运行的文件，`vde` 结果。

结果：控制台中以 `tlfsxfs:` 开头的行就是 `check` 的输出；详细结果（每个用例的 `.full`、`.out.bad`、`.dmesg`）在 `logs/xfstests/run/results/`。xfstests 在每个用例后对测试与临时设备跑 `fsck.tlfs`，并检查内核日志里的警告。

## 补丁

`tests/xfstests/tlfs.patch` 只给 `common/rc` 的 `_try_scratch_mkfs_sized` 加 tlfs 分支（用 `mkfs.tlfs -s 字节数` 按指定大小格式化）。其余调用走 xfstests 对未知文件系统的通用路径：格式化 `mkfs -t tlfs -- 选项 设备`，检查 `fsck -t tlfs 选项 设备`，所以 `mkfs.tlfs` 与 `fsck.tlfs` 接受并忽略常见选项。
