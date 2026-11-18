# 开发与运行

## 组成

- `crates/tlfs-engine`：版本引擎，纯库，不依赖 FUSE、不做文件读写。负责文本判定与额度估算、行管理文件的版本历史、按行替换。
- `crates/tlfs-proto`：控制套接字的协议：请求与应答类型、按行分隔的 JSON 收发、从 `/proc/self/mounts` 找挂载与套接字。
- `crates/tlfsd`：守护进程 `tlfsd`，用 FUSE（`fuser` 0.18）把一个底层目录挂到挂载点，并提供控制套接字。
- `crates/tlfs`：控制命令行 `tlfs`。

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

- 版本引擎的单元测试：文本判定、换行风格往返、块数估算、按行替换的各种情况与错误。
- `crates/tlfsd/tests/line_edits.rs`：真实挂载后经控制套接字编辑：进入行管理、多处替换、历史与写入方、换行风格、不可管理的文件、错误请求、控制目录不可见。
- `crates/tlfsd/tests/save_patterns.rs`：真实挂载 FUSE，在挂载点与一个普通目录上执行同一串操作（新建、`sed -i`、截断重写、临时文件改名覆盖、改权限、符号链接与硬链接、追加、目录改名与删除，以及本机有的 Python、Vim、`git checkout`），每步比对两边的目录树、权限与内容，最后比对挂载点与底层目录。需要 `/dev/fuse` 与 `fusermount3`。
- 内核直通需要 root，未纳入自动测试；手动验证方法：以 root 用 `scripts/mount.sh ... --passthrough` 挂载，读写后日志中不应出现 `passthrough unavailable`。

## 行管理（当前进度：内存中的版本）

- **控制套接字**：`tlfsd` 在底层目录的 `.tlfs/control.sock` 监听。`.tlfs` 在挂载点里不可见，也不能被新建、改名或删除。挂载来源名写成 `tlfs@<套接字路径>`，命令行据此从 `/proc/self/mounts` 找到套接字，所以底层目录路径不能含逗号。
- **协议**：每条消息一行 JSON。请求有 `status`、`log`、`show`、`edit` 四种。`edit` 带一组文件，每个文件有基版本（可省略，省略时取当前版本；尚未进入行管理的文件以其当前内容为第 0 版）和一组“替换”：从第 `start` 行（从 1 起）起删去 `delete` 行，再插入 `lines`。插入是 `delete` 为 0，删除是 `lines` 为空。一次请求中的多处替换按基版本的行号给出，不得重叠，整体生效。目前一次请求只能写一个文件，多文件见工作项 08。
- **写入方身份**：守护进程从套接字取对方的进程号与用户，从 `/proc/<pid>/comm` 取程序名；Agent 标签取请求里的 `agent`，没有就取对方进程环境变量 `TLFS_AGENT`。
- **权限**：编辑要求调用者对文件有写权限，查看要求读权限（按属主、属组、其他三组位判断，不看附加组）。路径必须是挂载内的相对路径，打开时禁止跟随符号链接、禁止跳出底层目录。
- **当前内容**：行管理文件的当前内容照常写在底层文件里，读取直接读底层文件（开启直通时由内核直接读）。每次编辑写完后通知内核让该文件的缓存失效。版本历史目前只在内存里，守护进程退出即丢失，落盘见工作项 03。
- **外部改动**：编辑前若底层文件内容与当前版本不同（被普通程序改过），先把它记成一个“外部”版本再应用编辑。普通写入的精确处理见工作项 06。
- **错误类别**：`not_text`（非 UTF-8 或含空字节）、`too_large`（行超过 4 KiB 或超出 64 块额度）、`bad_edit`（替换重叠或越界）、`stale_base`（基版本不是当前版本，合并见工作项 04）、`bad_path`、`not_found`、`permission`、`unknown_version`、`not_managed`。

## 控制命令行

```bash
tlfs status <文件>
tlfs log <文件>
tlfs show <文件> [--version N]
tlfs edit <文件> --at 行号 [--delete 行数] [--base N] [--agent 名字] [--line 文本]... [--stdin]
```

`--stdin` 从标准输入按行读入要插入的内容，可与 `--line` 并用（先 `--line`）。
