# BackendRust

`docs/projects/backendrust` 记录 `windows/BackendRust`（crate `backend_rust`）的职责、目录组织与开发约束。模型说明见 [model.md](./model.md)，公开面、参数和调用流程见 [BackendRust SDK 文档](../../../windows/BackendRust/BackendRust-SDK文档.md)，构建入口见 [BackendRust README](../../../windows/BackendRust/README.md)。

## 职责与范围

- `BackendRust` 是把 `AppKernel` 的 C 接口包装成安全、易读、易维护的 Rust 公开面的库；除了包装，自身只多一项功能：暂存（保管已被应用确认、但尚未写进介质的写数据，并在确定后写进介质或丢弃）。
- `BackendRust` 是用户态宿主运行时的 Rust 实现，直接承接 `AppKernel` 的会话通知、盘级事件与数据面回调。
- 公开对象是 `Session`、`Disk`、`Event`，访问与生命周期边界是 `DiskAccess`（互斥的 `Slot(Arc<dyn ByteIo>)` 或 `Page(Section)`）和独立的 `DiskCallbacks`。`BackendRust` 不定义也不依赖应用层 `Media` 类型。
- `windows/host-media` 的 `Media` 组合 `ByteIo + DiskCallbacks`，代表应用持有的单盘资源；应用通过 `attach_media` 提供访问能力和独立回调，并在 `Disk` 拆除后继续持有并完成接管写回或丢弃。
- `BackendRust` 是“已被应用确认、但尚未写入介质”的写数据的唯一保管与提交者；`AppKernel` 不再持有暂存字节。
- `BackendRust` 只按 ByteIO 四操作或 Page Section 访问介质，不感知介质内部的文件、内存、网络、缓存、压缩或预读细节；`source_ptr`/`target_ptr` 是 Slot 回调提供的可选性能能力，不属于 ByteIO。
- `BackendRust` 负责会话级运行时编排、磁盘对象与生命周期、暂存与提交、停止准备与裁决写回、删除/关闭/系统冷拔的统一拆除流程、诊断快照，以及 `AppKernel` FFI 接入。
- `BackendRust` 不负责系统可见盘路径枚举，也不输出系统盘路径文本；运行状态以 `device_id`、生命周期和在线状态为准。
- 系统弹出、应用删除、系统冷拔和会话关闭共用一条拆除流程；停止请求在 `on_event` 内同步完成可逆准备，裁决结果由 `StopResult` 交付；有暂存的裁决写回在 `StopResult` 交付前完成，没有暂存时当场完成状态迁移（Page 盘同时确认 `flush_page`）。

## 目录组织

- `src/lib.rs`：crate 对外导出面，只做模块汇总和 re-export。
- `src/types.rs`：公开配置、建盘参数、事件、`Disk` 句柄、快照 DTO 与常量。
- `src/error.rs`：公开错误类型。
- `src/device.rs`：`DiskAccess`、`Section`、`DiskCallbacks` 边界定义。
- `src/config.rs`：配置校验与 `AppKernel` 参数构造。
- `src/appkernel.rs`：`AppKernel` FFI 定义与内部 backend 抽象。
- `src/session.rs`：会话对象、盘表、建盘、事件读取入口与关闭协调。
- `src/events.rs`：通知线程、事件队列和会话失效。
- `src/disk.rs`：`Disk` 对外方法、盘身份、AK 句柄绑定、生命周期及停止准备。
- `src/disk/io.rs`：读写准入、ByteIO 访问与写终态交接。
- `src/disk/access.rs`：介质租约与读拷贝准入。无直写目标的 Slot 盘提交普通片段时，允许与该片段不重叠的读拷贝并行；重叠的新读等待。直写租约和停止接管仍按盘协调。
- `src/disk/staging.rs`：暂存记录、读覆盖和背压水位。
- `src/disk/commit.rs`：每盘惰性提交线程及裁决写回。
- `src/disk/teardown.rs`：本地回收、显式/关闭/冷拔拆除和失败恢复。
- `src/callbacks.rs`：`AK_DISK_OPS` 回调和槽缓冲区所有权交接。
- `src/diagnostics.rs`：日志、诊断缓存、非阻塞快照与版本/状态文本。
- `src/tests/`：按职责组织的单元测试与模拟 AK、访问/回调实现。
- `build.rs`：编译并链接 `AppKernel` C 源码。

## 命名规范

- Rust 模块文件使用 `snake_case`。
- 类型、trait、enum 使用 `UpperCamelCase`。
- 函数、字段、局部变量使用 `snake_case`。
- 常量使用 `UPPER_SNAKE_CASE`。

## 实现原则

- 使用同步线程模型、锁和显式状态，不引入 async runtime。
- 公开对象只保留 `Session` / `Disk` / `Event`，访问与回调边界为 `DiskAccess` / `DiskCallbacks`，错误类型化，不返回“布尔 + 错误文本”。
- 暂存字节、盘身份、拆除流程各自只有一个持有者；应用持有访问资源与 `Media`，建盘失败不转移所有权，`Disk::remove` 不返回应用类型。
- 不为未来场景过度抽象，先走通当前最小流程。
- `AppKernel` FFI 定义集中在 `src/appkernel.rs`，不把 FFI 细节散落到模型主线。
- 旧公开面一次删干净，不保留兼容层或双 API。
- 消费 ByteIO 的标准绑定和导出约束见 [ByteIO 规范](../../../byteio/SPEC.md)，不在本 crate 内复制语言私有适配。
