# 驱动 / App 协议

## 定位

`docs/protocols/driver-app/` 定义 `AppKernel`、`YumeDiskKMDF`、`YumeDiskSCSI` 之间的交互。

这里只记录跨模块事实：

- session 建立、保活与销毁
- `READ_BATCH`
- `WRITE_BATCH`（写 ack 随它携带）
- `POST_EVENT_SLOT` / `SUBMIT_EVENT_SLOT`
- `AdoptStagingAck`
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

- 数据面只保留一条 app-owned slot queue
- 数据面命令只以 [命令与结构](./command-set.md) 为准
- `WRITE_BATCH` 的请求携带上一批写 fragment 的 ack；独立 `WRITE_ACK_BATCH` 已删除（命令号 23 保留为空洞）
- 系统弹出先排空在途写，再由应用接管 staging 并回 `AdoptStagingAck`
- 系统侧取消只在 `YumeDiskSCSI` 处理
- late `READ_BATCH` ack / `WRITE_BATCH` ack 由 `YumeDiskSCSI` 按 stale、cancelled、not found 处理
- session close 由单个 CAS owner 在锁外发送 `RemoveAllDisks | SessionClose`，同时等待 in-flight slot 与 pending slot 归零；预算内归零且 detach 成功才关闭 miniport handle，预算用完或 detach 超时则 abandon 剩余请求，只丢弃 miniport handle 与文件对象引用，不关闭句柄、不解引用文件对象
- `YumeDiskKMDF` 只持有 session、watchdog、miniport transport
- `YumeDiskSCSI` 只持有 per-target request、slot 和 SRB completion
- 介质状态只由用户态宿主持有
