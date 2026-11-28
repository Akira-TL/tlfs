# 控制命令行 `tlfs` 一览

与 docs/agents 同步于 2026-11-24

`tlfs` 是查看和操纵 tlfs 特有能力的命令行，源码在 `tools/tlfs/tlfs.c`，构建后在 `logs/build/tools/`。它只调用文件系统的 `ioctl`，所以能做的事情程序都能直接做。路径参数写“卷上任意路径”的，给卷上任何一个文件或目录都行，命令只用它找到所在的卷。参数不对时打印全部用法并以 2 退出，操作失败以 1 退出并打印原因。

## 版本与历史

| 命令 | 作用 | 详见 |
| --- | --- | --- |
| `tlfs log 文件` | 文件的版本列表：版本号、时间、写入方、改动组号 | [文件版本](versions.md) |
| `tlfs log 目录` | 目录的改动列表 | [文件版本](versions.md) |
| `tlfs cat [-v 版本] 文件` | 读某个版本（默认最新） | [文件版本](versions.md) |
| `tlfs ls [-c 改动号 \| -t 秒数] 目录` | 目录在某条改动之后或某个时间点有哪些项 | [文件版本](versions.md) |
| `tlfs cat -r 改动号 目录` | 读出这条改动里被移除的文件的最后一个版本 | [文件版本](versions.md) |
| `tlfs defrag [-v] 文件` | 立刻整理一个文件的碎片 | [文件系统](filesystem.md) |
| `tlfs changes 代数 路径` | 列出自某个代数以来改过的文件（新建、内容或属性改动），第一行是下次用的代数；代数给 0 列出全卷所有文件。每行：inode 号、父目录 inode 号、类型与权限（八进制）、大小、最后改动的代数（需要 root） | [文件系统](filesystem.md) |
| `tlfs owners 块号 路径` | 列出持有某个数据块的分支、对象（文件或历史对象的 inode 号）与文件内块号，以及引用份数（需要 root） | [文件系统](filesystem.md) |
| `tlfs scrub 挂载点` | 在线巡检全卷：核对每个树节点的两份与全部有校验和的数据块，坏了的元数据副本当场改写，坏的数据块报出文件与偏移；发现无法修复的损坏时退出码为 1（需要 root） | [文件系统](filesystem.md) |
| `tlfs memory [空目录 上限 \| --off 目录]` | 在目录上挂 tmpfs 并写开机配置、撤销、列出 | [文件版本](versions.md) |
| `tlfs policy [full\|no-history\|volatile\|inherit] 文件或目录` | 查看或设置记不记历史、`fsync` 是否直接返回 | [文件版本](versions.md) |
| `tlfs diff [-v 旧 [-v 新]] 文件` | 按行差异（默认上一版对最新版） | [按行记录](lines.md) |
| `tlfs blame [-v 版本] 文件` | 每一行的引入版本、时间、写入方 | [按行记录](lines.md) |

## 按行编辑与冲突

| 命令 | 作用 | 详见 |
| --- | --- | --- |
| `tlfs edit [-a Agent标签] 文件 基版本 起始行 删去行数 新内容文件\|- ...` | 一次按行编辑，可多处、多文件，成为一个改动组 | [按行编辑](editing.md) |
| `tlfs group 组号 卷上任意路径` | 查看一个改动组 | [按行编辑](editing.md) |
| `tlfs conflicts 文件` | 列出文件的全部冲突 | [按行编辑](editing.md) |
| `tlfs resolve 冲突号 ours\|theirs 文件` | 选一方解决冲突 | [按行编辑](editing.md) |
| `tlfs watch [-n 条数] [-t 等待秒数] [-d 延迟] 卷上任意路径` | 订阅并打印冲突事件 | [按行编辑](editing.md) |

## 回退与快照

| 命令 | 作用 | 详见 |
| --- | --- | --- |
| `tlfs revert -v 版本\|-t 秒数 文件` | 文件回到某版或某时刻 | [回退与快照](revert-and-snapshots.md) |
| `tlfs revert -v 改动号\|-t 秒数 目录` | 目录回到某条改动或某时刻 | [回退与快照](revert-and-snapshots.md) |
| `tlfs revert -g 组号 卷上任意路径` | 撤销一个改动组 | [回退与快照](revert-and-snapshots.md) |
| `tlfs revert -s 快照名 文件或目录` | 回到快照 | [回退与快照](revert-and-snapshots.md) |
| `tlfs snapshot create\|delete 名字 目录` | 打或删命名快照 | [回退与快照](revert-and-snapshots.md) |
| `tlfs snapshot list 卷上任意路径` | 列出快照 | [回退与快照](revert-and-snapshots.md) |
| `tlfs cat -s 快照名 路径` | 按快照读文件 | [回退与快照](revert-and-snapshots.md) |
| `tlfs ls -s 快照名 目录` | 按快照列目录 | [回退与快照](revert-and-snapshots.md) |

## 空间与历史规则

| 命令 | 作用 | 详见 |
| --- | --- | --- |
| `tlfs df 卷上任意路径` | 历史占用、上限、比例、每文件保留数、快照数 | [历史与空间](history.md) |
| `tlfs gc [-a] 卷上任意路径` | 手动清理（`-a` 删掉所有不受保护的旧版本） | [历史与空间](history.md) |
| `tlfs gc [-p 百分比] [-k 版本数] 卷上任意路径` | 修改历史比例、每个文件至少保留的版本数 | [历史与空间](history.md) |

## 工作树与分支

| 命令 | 作用 | 详见 |
| --- | --- | --- |
| `tlfs worktree add [-b 分支名] 源目录 新目录` | 开一个系统工作树 | [工作树](worktree.md) |
| `tlfs worktree remove 工作树目录` | 去掉入口（分支保留） | [工作树](worktree.md) |
| `tlfs worktree list 卷上任意路径` | 列出工作树 | [工作树](worktree.md) |
| `tlfs worktree merge [-n] 来源目录 目标目录` | 合并（`-n` 只检查） | [工作树](worktree.md) |
| `tlfs branch create [-p 父分支号] 名字 卷上任意路径` | 建卷级分支 | [工作树](worktree.md) |
| `tlfs branch delete 名字 卷上任意路径` | 删分支 | [工作树](worktree.md) |
| `tlfs branch list 卷上任意路径` | 列出分支 | [工作树](worktree.md) |

## 访问控制

| 命令 | 作用 | 详见 |
| --- | --- | --- |
| `tlfs acl get 文件` | 查看列表和级别 | [通用文件系统](filesystem.md) |
| `tlfs acl drop 文件` | 删掉列表，回到按权限位检查 | [通用文件系统](filesystem.md) |
| `tlfs acl set [-l 级别] 种类:编号:权利[+i] ... 文件` | 设列表和级别 | [通用文件系统](filesystem.md) |

## 别的工具

- `mkfs.tlfs`、`fsck.tlfs`：见 [通用文件系统](filesystem.md)。
- `tlfs-debug`：离线查看磁盘镜像（待回放的日志、引用计数页、某个对象的全部条目、谁引用了某个 inode），给开发和排错用，见 [testing.md](../../agents/testing.md)。

## 权限

- 查看类命令（`log`、`cat`、`diff`、`blame`、`conflicts`、`df`、各种 `list`）只要能读对应的文件或卷。
- 改内容的命令（`edit`、`resolve`、`revert`）要对文件有写权限，目录回退要写和进入权限；打、删快照要对目录有写权限。
- 修改历史规则、手动清理、建删卷级分支、设保护级别要 `CAP_SYS_ADMIN`；开工作树不需要。
