# 给人看的文档目录

细节都链接到 [agents.md](agents.md) 列出的 `docs/agents/`, 那里是权威版本. 建议先读讲解, 再按需要读功能说明, 动手时做教程.

## 教程

- [humans/tutorials/getting-started.md](humans/tutorials/getting-started.md): 构建 tlfs 并在 QEMU 里跑一组测试.

## 讲解

- [humans/explanation/design.md](humans/explanation/design.md): tlfs 要解决什么问题、整体怎么搭、版本怎么记.

## 功能说明

每项功能做什么、怎么用、默认值、可调的设置和边界. 建议先读“文件版本与目录历史”和“按行编辑、合并与冲突”, 其余按需要读.

- [humans/features/versions.md](humans/features/versions.md): 默认每次保存都记版本、什么算保存、查看和读回版本、编辑器各种保存方式下历史保持连续、删除的文件被保留、目录历史、关闭版本.
- [humans/features/lines.md](humans/features/lines.md): 哪些文件按行记录、后台转换、换行风格、`tlfs diff` 差异与 `tlfs blame` 逐行追溯.
- [humans/features/editing.md](humans/features/editing.md): 按行编辑接口与 `tlfs edit`、改动组、三方合并的十种情形、普通写入为何不冲突、冲突的查看与解决、冲突通知.
- [humans/features/revert-and-snapshots.md](humans/features/revert-and-snapshots.md): 文件、目录、改动组的回退, 命名快照的创建、保护、按快照读与列目录.
- [humans/features/history.md](humans/features/history.md): 历史比例 `history_percent`、不会被清理的版本、`tlfs df` 与 `tlfs gc`、`df` 看到的空间.
- [humans/features/worktree.md](humans/features/worktree.md): 系统工作树的创建、与普通目录的区别、三方合并、卷级分支.
- [humans/features/filesystem.md](humans/features/filesystem.md): 作为通用文件系统: 崩溃一致性与单文件 `fsync`、挂载选项、扩展属性、访问控制与保护级别、配额、加密、完整性、其他标准接口、`mkfs.tlfs` 与 `fsck.tlfs`.
- [humans/features/command-line.md](humans/features/command-line.md): `tlfs` 全部子命令一览与所需权限.
