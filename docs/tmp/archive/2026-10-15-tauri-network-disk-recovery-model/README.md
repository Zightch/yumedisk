# 网络盘恢复模型归档

归档日期：2026-10-15

本目录保存上一轮的 `tauri-client` 网络盘状态分层、无效盘恢复意图和 Auto session 恢复方案。该轮目标已经把磁盘状态、物理连接、逻辑会话和恢复意图分层，并删除了全局重扫语义，A1–A9 与 M1–M14 两组验收都已通过。文档用于追溯设计演进，不再作为当前实现、开发或联调依据。

当前替代文档为：

- [`docs/tmp/archive/2026-10-19-memory-disk-io-latency/todo-memory-disk-io-latency.md`](../2026-10-19-memory-disk-io-latency/todo-memory-disk-io-latency.md)
- [`docs/development/workflow.md`](../../../development/workflow.md)

本轮模型的关键变化是：内存盘和文件盘在 App Session 初始化完成后只保留已挂载/未挂载语义；文件打开失败只返回本次操作错误；网络盘无效状态只用于不可恢复会话故障或尚未建立初始会话且后台仍在恢复的情形。恢复意图只提交给无效盘，worker 按 endpoint 持有 active acquire lease 后逐个执行 Auto auth/open/describe，不再使用全局重扫。
