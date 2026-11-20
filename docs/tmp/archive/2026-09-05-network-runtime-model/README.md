# 网络运行时旧方案归档

归档日期：2026-09-05

本目录保存上一轮网络连接、逻辑会话、自动重连、Tauri 矩阵迁移和人工联调方案的历史文档。它们用于追溯设计演进，不再作为当前实现、开发或联调依据。

当前替代文档为：

- [`docs/tmp/archive/2026-10-15-tauri-network-disk-recovery-model/todo-tauri-network-disk-recovery-model.md`](../2026-10-15-tauri-network-disk-recovery-model/todo-tauri-network-disk-recovery-model.md)
- [`docs/development/workflow.md`](../../../development/workflow.md)

本轮模型的关键变化是：内存盘和文件盘在 App Session 初始化完成后只保留已挂载/未挂载语义；文件打开失败只返回本次操作错误；网络盘无效恢复通过全局“重试无效网络盘”提交恢复意图，由后台按 endpoint 去重并进入 Auto session 恢复，不再使用旧的全局重扫语义。
