# 驱动与 AppKernel

这里放 `YumeDiskKMDF`、`YumeDiskSCSI` 和 `AppKernel` 的实现规则与组件入口。协议结构、命令和 I/O 生命周期以 [`docs/protocols/driver-app/`](../../protocols/driver-app/README.md) 为准。

## 索引

- [KMDF README](../../../windows/YumeDiskKMDF/README.md)
- [SCSI README](../../../windows/YumeDiskSCSI/README.md)
- [AppKernel SDK](../../../windows/AppKernel/AppKernel-SDK文档.md)
- [AppKernel 设计](../../../windows/AppKernel/AppKernel设计文档.md)

## 长期实现规则

1. `KMDF` 只做 session/watchdog/direct-IO transport，不做自己的数据面状态机。
2. `SCSI` 只用 per-target 单盘队列推进请求，不回到 adapter 级共享数据面锁。
3. `App` 只按盘并发，不共享全局数据面 worker 池。
4. `WRITE_ACK_BATCH` 是唯一写 ACK 入口，不恢复 piggyback ACK。
5. 热路径 print 只用于短期定位，定位完成后删除，否则性能数据不可信。
6. 锁内只做状态转移，copy、complete、free、wait、`IoCallDriver` 都放到锁外。
7. 热路径不做 per-slot alloc/free IRP/work item，优先用 session-owned 对象池和长期 worker。

## 排查与验证

- 历史问题现象和实测结果见 [Windows 驱动问题排查笔记](../../validation/Windows驱动问题排查笔记.md)。
- 驱动构建、签名与打包步骤见各组件 README 和 [setup README](../../../windows/setup/README.md)。
