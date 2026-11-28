# 上手: 构建 tlfs 并在 QEMU 里跑一组测试

与 docs/agents 同步于 2026-11-24

做完这篇, 你会编出 tlfs 内核模块和工具, 并在一台只含测试程序的 QEMU 小系统里跑通行管理场景组. 需要: 一份编好的 ackernel 内核构建目录、`qemu-system-x86_64`、`busybox`.

## 1. 准备内核构建目录

脚本默认用仓库上一级的 `logs/kbuild-tlfs`, 可用 `TLFS_KBUILD` 指到别处. 测试内核要打开的配置见 [xfstests.md](../../agents/xfstests.md)「测试内核配置」.

## 2. 编模块和工具

```sh
TLFS_KBUILD=<内核构建目录> scripts/build.sh
```

它编 `tools/` 下的 `mkfs.tlfs`、`fsck.tlfs`、`tlfs` 等 (产物在 `logs/build/tools/`), 跑工具自带的单测, 再按内核编 `tlfs.ko`.

## 3. 跑一组场景用例

```sh
TLFS_KBUILD=<内核构建目录> scripts/test.sh -g versions lines
```

`-g` 后跟 `tests/cases/` 下的一个或几个领域目录 (如 `versions lines`、`worktree`), 不给参数就跑全部用例. 默认分两台测试机并行, 输出里每个用例一行 `tlfstest: PASS` 或 `FAIL`, 结果目录在 `logs/test-*`.

## 下一步

- 跑 xfstests: 一次性准备与运行见 [xfstests.md](../../agents/xfstests.md).
- 一次跑完验收: `scripts/acceptance.sh`, 判定见 [acceptance.md](../../agents/acceptance.md).
- 为什么这样设计: [设计讲解](../explanation/design.md).
