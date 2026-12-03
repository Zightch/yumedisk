# Windows 驱动问题排查笔记（历史归档）

状态：已归档（2026-12-03）。原文件是 `docs/validation/Windows驱动问题排查笔记.md`，记录的是 `POST_READ_SLOT` 时代的模型，正文中的 `WRITE_ACK_BATCH`、单线程 slot engine 等说法不代表当前实现。

仍然有效的排查与回归步骤已整理到 [`docs/projects/driver/testing.md`](../../../projects/driver/testing.md)；当前协议与生命周期以 `docs/protocols/driver-app/` 为准。保留本文件只用于追溯当时的日志、根因和实测数据，不再作为执行依据。
