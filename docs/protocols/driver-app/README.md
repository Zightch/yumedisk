# 驱动 / App 协议

## 定位

`docs/protocols/driver-app/` 定义 `AppKernel`、`YumeDiskKMDF`、`YumeDiskSCSI` 之间的正式契约。

这里只收口跨边界事实：

- session 建立、保活与销毁
- `POST_READ_SLOT`
- `POST_WRITE_SLOT`
- `READ_ACK`
- `WRITE_ACK_BATCH`
- 磁盘暴露、移除与清理
- 取消、late ACK、失效事实
- 并发与锁边界

这里不定义：

- `tauri-client`、`BackendRust`、`rust-cli` 的宿主编排
- 网络协议
- `cache`、`mkfs`、UI 或 CLI 规则

## 文档索引

- [体系与边界](./architecture.md)
- [命令与结构](./command-set.md)
- [I/O 与生命周期](./io-lifecycle.md)
- [并发与锁](./concurrency.md)

## 固定口径

- 数据面只保留一条 app-owned slot queue
- 当前正式数据面命令只保留 `POST_READ_SLOT`、`POST_WRITE_SLOT`、`READ_ACK`、`WRITE_ACK_BATCH`
- `POST_WRITE_SLOT` 只提交写槽，不捎带 ACK trailer
- 系统侧取消统一收在 `YumeDiskSCSI`
- late `READ_ACK` / `WRITE_ACK_BATCH` 由 `YumeDiskSCSI` 按 stale、cancelled、not found 处理
- session close 的收束顺序固定为 `RemoveAllDisks | SessionClose -> drain in-flight slot I/O -> close miniport handle`
- `YumeDiskKMDF` 只持有 session、watchdog、miniport transport
- `YumeDiskSCSI` 只持有 per-target request、slot 和 SRB completion
- 介质真状态只在用户态宿主
