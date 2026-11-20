# 模块职责边界整理 TODO 归档

归档日期：2026-11-14（完成日）

本目录保存 `模块职责边界整理 TODO` 的原文。该轮已完成，原文只用于追溯，不再作为执行依据。

完成情况：

- 服务端拆成 `internal/frame`（纯帧定界）和 `internal/sessionio`（连接级会话运行时）。
- 客户端 `transport_client` 只保留帧、socket/TLS readiness 和带宽采样；队列、pause、版本、
  改写移到 `gateway_connection/outbound`。
- `internal/session` 的 `Service` 移到 `internal/storer/session`；`cmd/gateway` 不再依赖
  `internal/storage/file`。
- 带宽估计按连接持有；60 KiB、pause 超时、cache 默认值各保留一处定义。
- `NetworkMedia` 保留两份实现，并在公开文档写明同步要求；denseMem 直通写成明确例外。

替代文档：

- [`docs/development/runtime-structure.md`](../../../development/runtime-structure.md)
- [`docs/protocols/network/`](../../../protocols/network/)
- [`docs/projects/server/network.md`](../../../projects/server/network.md)
- [`docs/public/network-media/structure.md`](../../../public/network-media/structure.md)

当前活跃 TODO 见 [`docs/tmp/todo-audit-round2.md`](../../todo-audit-round2.md)。
