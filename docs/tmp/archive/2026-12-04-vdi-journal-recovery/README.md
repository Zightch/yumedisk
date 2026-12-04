# VDI 日志恢复问题（归档）

本目录保存 2026-12-04 讨论中暂缓的 VDI 日志恢复问题，只用于追溯，不作为执行依据。

| 文件 | 内容 | 状态 |
| --- | --- | --- |
| [`vdi-journal-recovery-findings.md`](./vdi-journal-recovery-findings.md) | VDI 日志恢复的四个具体问题、安全性边界和后续方向 | 暂缓；本轮不改代码 |

## 状态

- 讨论中曾把这里的日志误认为 YDDR 日志；确认实际对象是 `imgfmt` 的 VDI 日志后，用户决定本轮暂缓。
- 不整体回滚第三轮、第四轮对 `imgfmt/src/vdi/journal.c` 的修改；回滚会恢复“尾部未落地就拒绝打开”的旧问题。
- 后续若继续，先定“坏日志的安全处理矩阵”和只读诊断入口，再改打开策略。

## 相关位置

- 日志写入与恢复：`imgfmt/src/vdi/journal.c`
- 丢弃/填充计划：`imgfmt/src/vdi/repair.c`
- 当前打开路径：`imgfmt/src/vdi/open.c`
