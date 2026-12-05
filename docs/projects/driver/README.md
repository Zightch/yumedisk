# 驱动与 AppKernel

这里放 `YumeDiskKMDF`、`YumeDiskSCSI` 和 `AppKernel` 的实现规则与组件入口。协议结构、命令和 I/O 生命周期以 [`docs/protocols/driver-app/`](../../protocols/driver-app/README.md) 为准。

## 索引

- [KMDF README](../../../windows/YumeDiskKMDF/README.md)
- [SCSI README](../../../windows/YumeDiskSCSI/README.md)
- [AppKernel SDK](../../../windows/AppKernel/AppKernel-SDK文档.md)
- [AppKernel 设计](../../../windows/AppKernel/AppKernel设计文档.md)
- [生命周期保证与设计取舍](./lifecycle-guarantees.md)
- [内核组件测试范围](./testing.md)

## 长期实现规则

1. `KMDF` 只做 session/watchdog/direct-IO transport，不做自己的数据面状态机。
2. `SCSI` 只用 per-target 单盘队列推进请求，不回到 adapter 级共享数据面锁。
3. `App` 只按盘并发，不共享全局数据面 worker 池。
4. `WRITE_BATCH` 携带的 ack 是唯一写 ACK 入口；独立 `WRITE_ACK_BATCH` 已删除（命令号 23 保留为空洞）。
5. 热路径 print 只用于短期定位，定位完成后删除，否则性能数据不可信。
6. 锁内只做状态转移，copy、complete、free、wait、`IoCallDriver` 都放到锁外。
7. 热路径不做 per-slot alloc/free IRP/work item，优先用 session-owned 对象池和长期 worker。
8. 宿主指针的地址空间由传输路径决定：KMDF proxy 填内核 VA，直连端点是用户 VA；
   SCSI 不对 batch 指针做 `ProbeFor*`，拷贝一律在 `__try` 内完成。契约见
   [ACK 中的宿主指针](../../protocols/driver-app/io-lifecycle.md#ack-中的宿主指针)。
9. 关闭路径不做超时兜底，**所有构建一致**：等到 owner 结清，失败表现为硬挂，不保留
   请求、缓冲或句柄；唯一的 debug-only 检查是 SCSI sweep 的残留断言。契约见
   [关闭承诺、安全不变式与审计基线](../../protocols/driver-app/close-invariants.md) 的 `I1`-`I9`。
10. `SCSI` 的生命周期操作（建盘、拆盘、清扫、系统移除）一律排进每 adapter 一个的
    作业槽，由 PASSIVE worker 串行执行；不再有 per-target 生命周期栅栏，也不再
    返回"稍后重试"式的 `DEVICE_BUSY`。等待方等的是自己的作业，不是别人释放的锁。
    契约见 [生命周期保证](./lifecycle-guarantees.md)。
11. 控制命令不设驱动自造的超时：`HwStartIo` 里不等待，生命周期 SRB 交给 worker
    完成后 `RequestComplete`；`SRB_IO_CONTROL.Timeout` 是端口驱动的兜底，不是驱动
    的活性判断。
12. 读写 SRB 允许无限：它等的是宿主媒体，属于跨不可控边界；活性靠心跳，回收靠
    关闭会话。驱动不发明时间。

## 停机与拆盘边界

AppKernel 拆除磁盘时，如果 worker 超出 join 预算仍未退出，会先关闭宿主回调闸门，再等待已经进入宿主回调（`read_bytes` / `read_source` / `release_read_sources` / `on_event`）的线程返回。这个等待是无期限的：

- **拆盘 / 停机等待宿主回调排空是无期限的。** 慢读会完成；不允许用超时把仍在执行的回调当成泄漏对象。回调可能还要访问 `disk_ctx` 和 runtime，提前返回只会让宿主在释放 runtime 后发生 UAF，所以宁可把停机等到它返回。
- 闸门关闭后，迟到的 I/O 完成不会再调用宿主（完成路径先看 stop 标志）；在途回调返回后，剩下的 worker 会走到退出点。
- 资源回收依赖“关闭会话”而不是单笔读超时：会话关闭会让在途 I/O 失败并返回，从而让回调自己走完。
- 数据面读写不做超时，链路活性由心跳 / 保活证明；完整语义见 [rust-cli 网络实现的数据面超时边界](../rust-cli/network.md#数据面超时边界)。

## 排查与验证

- 历史问题现象和实测结果见 [Windows 驱动问题排查笔记](../../tmp/archive/2026-12-03-windows-driver-troubleshooting/Windows驱动问题排查笔记.md)。
- 驱动构建、签名与打包步骤见各组件 README 和 [setup README](../../../windows/setup/README.md)。
