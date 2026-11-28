# tlfs

按行记录版本的内核文件系统：用 C 写成 Linux 内核文件系统，目标是替代 ext4、XFS、Btrfs 这一级的通用文件系统，成熟度对标 ext4。在通用文件系统之上，为文本文件提供按行的版本历史、逐行追溯、并发编辑的按行三方合并与冲突通知、多文件原子改动组，以及系统工作树。

## 规则

- 实验性项目：不接入 dopame，也不进 Dopame OS 客户机测试；用 QEMU 起一个只含测试程序的最小系统来测。
- 行管理的设计以 [docs/agents/design.md](docs/agents/design.md) 为准，内核版的总体设计见 [docs/agents/kernel-design.md](docs/agents/kernel-design.md)；改设计先和用户确认，再同步改文档。
- 代码不写注释，说明写进 `docs/agents/`。
- 内核代码遵守内核编码风格（`scripts/checkpatch.pl`）。
- 仓库在 GitHub 私有仓库（`origin` = `git@github.com:Akira-TL/tlfs.git`），远端只有 `main`，不推别的分支，不强制推送。
- 提交信息 `<TYPE>: (<SCOPE>) <英文说明>`（`TYPE` 为 `FIX`、`FEAT`、`REFACTOR`、`TEST`、`DOCS`、`CHORE`），只暂存自己改的路径。
- 早期的 Rust FUSE 演示已删，在 Git 历史 `d28366f` 及之前可查。

## 文件放哪

| 目录 | 放什么 |
| --- | --- |
| `fs/tlfs/` | 内核模块，按内核惯例平铺；`core/` 是内核与用户态工具共用的树核心 |
| `include/tlfs/` | 内核与工具共用的头文件：磁盘格式、用户接口 |
| `tools/` | 用户工具：`mkfs.c`、`tlfs-debug.c` 与 `Makefile` 在顶层，`common/` 放工具共用的代码，`fsck/`、`tlfs/` 各放一个工具的全部源码 |
| `scripts/` | 宿主机上直接运行的入口：构建、用例、xfstests、验收、基准；长时间测试的入口在 `scripts/soak/` |
| `tests/` | 只用于测试的东西：`unit/` 单元测试程序，`vm/` busybox 测试机公共件，`cases/<领域>/` 用例，`bench/`、`fuzz/`、`stress/` 测试机里跑的任务，`xfstests/`、`syzkaller/`、`tl-stub/` 各自的补丁、描述与替身 |
| `docs/` | 说明：`agents/` 是规范，`humans/` 是讲解 |

- 新文件先问“在哪里运行”：内核里的放 `fs/tlfs/`，用户工具放 `tools/`，宿主机入口放 `scripts/`，测试机里跑的任务和只给测试用的程序放 `tests/`。
- 新用例放进对应领域的 `tests/cases/<领域>/`，用例名在全部领域里唯一；放不进现有领域时再开新目录。
- 不往仓库根目录加文件；不建 `utils`、`misc` 这类杂物箱目录；`logs/` 不进 Git，脚本不放在那里。
- 命名：目录与脚本用小写加中划线，内核 C 文件按内核惯例。
- 我们自己的目录一个目录直接放的文件不超过 8 个，超了按职责分子目录；`fs/tlfs/` 按内核惯例平铺，不受此限。

## 文件路由

每篇什么时候读见 [docs/agents.md](docs/agents.md)。第一次接手先读 `docs/agents/design.md`，再读 `docs/agents/kernel-design.md`。
