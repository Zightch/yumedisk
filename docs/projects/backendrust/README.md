# BackendRust

`docs/projects/backendrust` 记录 `windows/BackendRust`（crate `backend_rust`）的职责、目录组织与开发约束。模型口径见 [model.md](./model.md)，公开面、参数和调用流程见 [BackendRust SDK 文档](../../../windows/BackendRust/BackendRust-SDK文档.md)，构建入口见 [BackendRust README](../../../windows/BackendRust/README.md)。

## 职责与范围

- `BackendRust` 是把 `AppKernel` 的 C 接口包装成安全、易读、易维护的 Rust 公开面的库；除了包装，自身只多一项功能：暂存（保管已被应用确认、但尚未写进介质的写数据，并在确定后写进介质或丢弃）。
- `BackendRust` 是用户态宿主运行时的 Rust 实现，直接承接 `AppKernel` 的会话通知、盘级事件与数据面回调。
- 公开面只有四个概念：`Session`、`Disk`、`Media`、`Event`。驱动与 `AppKernel` 冻结在 `0.1.2.2`，模型与契约边界见 [model.md](./model.md)。
- `BackendRust` 是“已被应用确认、但尚未写入介质”的写数据的唯一保管与提交者；`AppKernel` 不再持有暂存字节。
- `BackendRust` 只把 `Media` 当作随机读写逻辑块设备，不感知介质内部的文件、内存、网络、缓存、压缩或预读细节；介质以 `Arc<dyn Media>` 在建盘时移交、在删除时交还。
- `BackendRust` 负责会话级运行时编排、磁盘对象与生命周期、暂存与提交、停止准备与裁决写回、删除/关闭/系统冷拔的统一拆除流程、诊断快照，以及 `AppKernel` FFI 接入。
- `BackendRust` 不负责系统可见盘路径枚举，也不输出系统盘路径文本；运行状态以 `device_id`、生命周期和在线状态为准。
- 系统弹出、应用删除、系统冷拔和会话关闭共用一条拆除流程；停止请求在 `on_event` 内同步完成可逆准备，裁决结果由 `StopResult` 交付，提交后的写回在裁决路径内完成。

## 目录组织

- `src/lib.rs`：crate 对外导出面，只做模块汇总和 re-export。
- `src/types.rs`：公开配置、建盘参数、快照 DTO、常量。
- `src/error.rs`：公开错误类型。
- `src/config.rs`：配置校验与 `AppKernel` 参数构造。
- `src/appkernel.rs`：`AppKernel` FFI 定义。
- `src/media.rs`：`Media` trait 抽象。
- `src/session.rs` 管理会话、盘表、建盘和关闭。
- `src/events.rs` 负责收集通知、事件队列和会话失效。
- `src/disk.rs` 管理盘身份、AK 句柄绑定及停止准备。
- `src/disk/io.rs` 负责读写准入与写终态交接。
- `src/disk/access.rs` 负责介质租约、读拷贝及提交互斥。
- `src/disk/staging.rs` 管理暂存记录、读覆盖和背压水位。
- `src/disk/commit.rs` 管理每盘惰性提交线程及裁决写回。
- `src/disk/teardown.rs` 负责解除绑定、介质回收和失败恢复。
- `src/callbacks.rs` 负责 `AK_DISK_OPS` 回调和槽缓冲区所有权交接。
- `src/diagnostics.rs` 负责日志、诊断缓存和非阻塞快照。
- `src/tests/` 包含按职责组织的单元测试与模拟 AK、介质。
- `build.rs`：编译并链接 `AppKernel` C 源码。

## 命名规范

- Rust 模块文件使用 `snake_case`。
- 类型、trait、enum 使用 `UpperCamelCase`。
- 函数、字段、局部变量使用 `snake_case`。
- 常量使用 `UPPER_SNAKE_CASE`。

## 实现原则

- 使用同步线程模型、锁和显式状态，不引入 async runtime。
- 公开面只保留 `Session` / `Disk` / `Media` / `Event`，错误类型化，不返回“布尔 + 错误文本”。
- 暂存字节、盘身份、拆除流程各自只有一个持有者；介质实例不借出。
- 不为未来场景过度抽象，先走通当前最小流程。
- `AppKernel` FFI 定义集中在 `src/appkernel.rs`，不把 FFI 细节散落到模型主线。
- 旧公开面一次删干净，不保留兼容层或双 API。
