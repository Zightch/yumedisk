# 驱动 / App 协议

## 定位

`docs/protocols/driver-app/` 定义 `AppKernel`、`YumeDiskKMDF`、`YumeDiskSCSI` 之间的交互。

这里只记录跨模块事实：

- session 建立、保活与销毁
- `READ_BATCH`
- `WRITE_BATCH`（写 ack 随它携带）
- `POST_EVENT_SLOT`
- `StopResponse`
- 磁盘暴露、移除与清理
- 取消、late ACK、失效事实
- 并发与锁

这里不定义：

- `tauri-client`、`BackendRust`、`rust-cli` 的宿主编排
- 网络协议
- `cache`、`mkfs`、UI 或 CLI 规则

## 文档索引

- [体系与分工](./architecture.md)
- [命令与结构](./command-set.md)
- [I/O 与生命周期](./io-lifecycle.md)
- [并发与锁](./concurrency.md)

## 固定约定

- 数据面每块盘只保留一条 app-owned slot 队列
- 数据面命令只以 [命令与结构](./command-set.md) 为准
- `WRITE_BATCH` 的请求携带上一批写 fragment 的 ack；独立 `WRITE_ACK_BATCH` 已删除（命令号 23 保留为空洞）
- 系统弹出先排空在途写，应用做可逆准备后回 `StopResponse`，同意答复成功时已提交移除，`DeviceRemoved` 确认收尾
- 系统侧取消只在 `YumeDiskSCSI` 处理
- late `READ_BATCH` ack / `WRITE_BATCH` ack 由 `YumeDiskSCSI` 按 stale、cancelled、not found 处理
- session close 由 `SessionLock` 内一次状态选举选出的单个 owner 推进：翻到 `Closing`、唤醒并等控制操作归零、逐盘冷拔并等各自子设备消失、取消应用事件提交、撤销仍活动的槽 owner、等 `InFlightRequests` / `PendingSlots` 归零；所有构建一致，不设超时、不保留请求、不放弃端点，结清失败表现为硬挂。契约见 [关闭承诺、安全不变式与审计基线](./close-invariants.md)
- `YumeDiskKMDF` 只持有 session、盘行、子设备总线、watchdog 和 miniport transport
- `YumeDiskSCSI` 每块盘一个子适配器、一个单元，只持有该单元的 request、slot 和 SRB completion
- 介质状态只由用户态宿主持有
