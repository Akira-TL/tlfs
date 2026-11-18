# 开发与运行

## 组成

- `crates/tlfsd`：守护进程 `tlfsd`，用 FUSE（`fuser` 0.18）把一个底层目录挂到挂载点。目前所有文件都是普通模式，读写原样落到底层目录。

## 守护进程的结构

- **节点表**：每个被内核查找到的文件或目录持有一个 `O_PATH` 文件描述符，按底层文件的（设备号，索引节点号）去重；内核的 `forget` 把查找计数减到零时释放。查找、建档、改名、删除都相对父目录的描述符进行，不拼接路径，因此底层目录里的改名不会让节点失效。打开、改属性、读写扩展属性时经 `/proc/self/fd/<n>` 重新打开该描述符。
- **句柄表**：打开的文件与目录各占一个句柄号；目录在打开时一次读出全部条目。
- **内核直通**：加 `--passthrough` 时，守护进程在初始化时向内核申请 `FUSE_PASSTHROUGH`，每个文件首次打开时登记一个可读写的底层文件，此后同一文件的读写由内核直接转给底层文件，不经过守护进程。登记需要 `CAP_SYS_ADMIN`，所以只有以 root 运行时生效；内核不提供或登记失败时退回由守护进程转发读写。Dopame OS 客户机内核（7.3.4-1-ackernel）内置 `CONFIG_FUSE_PASSTHROUGH=y`。
- **以 root 运行**：新建的文件、目录、符号链接、设备节点改归调用者的用户与组。多用户访问要加 `--allow-other`。
- 权限检查交给内核（`default_permissions`）。

## 构建与运行

```bash
CARGO_TARGET_DIR=../logs/cargo-target/tlfs cargo build
```

```bash
TLFSD=../logs/cargo-target/tlfs/debug/tlfsd scripts/mount.sh <底层目录> <挂载点>
```

```bash
scripts/umount.sh <挂载点>
```

- `scripts/mount.sh` 在后台启动 `tlfsd`，等挂载出现后返回；其余参数（`--passthrough`、`--allow-other`）原样传给 `tlfsd`。日志与进程号文件在仓库 `logs/` 下，按挂载点命名。
- 以 root 挂载时 `/proc/mounts` 里的类型是 `fuse`，经 `fusermount3` 挂载时是 `fuse.tlfs`；脚本与测试都按挂载点和 `fuse` 前缀判断。

## 测试

- `crates/tlfsd/tests/save_patterns.rs`：真实挂载 FUSE，在挂载点与一个普通目录上执行同一串操作（新建、`sed -i`、截断重写、临时文件改名覆盖、改权限、符号链接与硬链接、追加、目录改名与删除，以及本机有的 Python、Vim、`git checkout`），每步比对两边的目录树、权限与内容，最后比对挂载点与底层目录。需要 `/dev/fuse` 与 `fusermount3`。
- 内核直通需要 root，未纳入自动测试；手动验证方法：以 root 用 `scripts/mount.sh ... --passthrough` 挂载，读写后日志中不应出现 `passthrough unavailable`。
