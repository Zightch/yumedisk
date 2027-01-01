# 后端 I/O 执行

`cache/src/cache/execution.rs` 统一封装对右侧 `byteio::ByteIo` 的同步调用、许可生命周期、错误上下文及测试观测。它不负责缓存准入、2Q 或脏块选择。

| 请求 | 执行者 |
| --- | --- |
| large read 旁路、跨度读 | 前台调用线程 |
| 单块加载、预取、flush 缺口读 | executor |
| 唯一后端写回 | send worker |

## 许可与失败

`heavy_io_gate.rs` 为每个缓存实例提供 4 个共享许可。所有读写都要先获得许可，执行结束或返回错误时由 `Permit` 释放。耗尽时等待条件变量，不持有缓存主锁。
`flush_io_parallelism` 只决定 send 线程数，不是读取许可上限。测试统计按前台和 worker 分别记录等待与操作量。

后端返回 `byteio::Status`，执行入口在 `CacheError::BackendIo` 中添加上下文和操作名。读失败交由读路径处理占位回滚或预取降级；写失败由 send worker 退回 flush，不丢弃数据。
底层会话关闭、协议拆片及不可用事件处理由宿主适配器和传输层负责。

相关：[前台编排](./orchestration.md)、[worker](./worker.md)、[性能验证](./perf.md)。
