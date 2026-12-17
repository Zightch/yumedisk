# BackendRust

`docs/projects/backendrust` 记录 `windows/BackendRust`（crate `backend_rust`）的职责、目录组织与开发约束。公开面、参数和调用流程见 [BackendRust SDK 文档](../../../windows/BackendRust/BackendRust-SDK文档.md)，构建入口见 [BackendRust README](../../../windows/BackendRust/README.md)。

## 职责与范围

- `BackendRust` 是用户态宿主运行时的 Rust 实现，直接承接 `AppKernel`。
- 仓库没有 `BackendCore` 目录，也没有并行的 C++ 参考实现；当前实现以 `windows/BackendRust/src` 和 SDK 文档为准。
- `BackendRust` 只把 `Media` 当作随机读写逻辑块设备，不感知介质内部的文件、内存、网络、缓存、压缩或预读细节。
- `Media` 实例由外部创建，创建后把所有权移交给 `BackendRust`。
- `BackendRust` 负责 session 级运行时编排、N 盘 runtime 持有、staging 生命周期、快照与统计、`AppKernel` FFI 接入。
- `BackendRust` 不负责系统可见盘路径枚举，也不输出系统盘路径文本；运行状态以 devid、lifecycle、online 为准。
- 系统弹出由内置 `on_event` 在 `StopRequest` 里接管 staging 做可逆准备并保持缓存不动；`AppKernel` 回 `StopResponse` 后用 `StopResult` 通知提交结果：成功走 cache→staging 两步写回，失败把 staging 按正常写路径写回介质并恢复挂载状态。`settle_stop_pending()` 只作为低层兼容入口保留。

## 目录组织

- `src/lib.rs`：crate 对外导出面，只做模块汇总和 re-export。
- `src/types.rs`：对外基础类型、常量、快照 DTO。
- `src/error.rs`：核心错误枚举与错误文本。
- `src/config.rs`：session / disk 配置校验。
- `src/appkernel.rs`：`AppKernel` FFI 定义。
- `src/media.rs`：`Media` trait 抽象。
- `src/staging.rs`：staged write / commit / reject 相关数据结构和状态机。
- `src/runtime/`：运行时实现
  - `mod.rs`：`BackendContext`、常量、probe。
  - `model.rs`：`Inner`、`DiskRuntime`、`CommitJob`、staging backlog 等运行时状态。
  - `lifecycle.rs`：session 配置、`open` / `close`、日志与版本查询。
  - `dispatch.rs`：响应/通知分发、信令线程与提交线程。
  - `disks.rs`：盘 registry、创建/删除、快照，`StopRequest`/`StopResult` 的接管准备、写回与回滚，以及低层 `settle_stop_pending()` / `StopSettleOutcome` 和 `STOP_ADOPT_TIMEOUT`。
  - `staging.rs`：写回压、slot buffer 池、media 租约与提交。
  - `callbacks.rs`：`AppKernel` FFI 回调与 `AK_DISK_OPS`。
  - `format.rs`：状态文本与类型映射。
  - `diagnostics.rs`：`BackendDiagnosticHandle` 与快照填充。
  - `tests.rs`：`#[cfg(test)]` 测试，由 `mod.rs` 以 `mod tests;` 引入。
- `src/win32.rs`：自声明的最小 Win32 FFI。
- `build.rs`：编译并链接 `AppKernel` C 源码。

## 命名规范

- Rust 模块文件使用 `snake_case`。
- 类型、trait、enum 使用 `UpperCamelCase`。
- 函数、字段、局部变量使用 `snake_case`。
- 常量使用 `UPPER_SNAKE_CASE`。

## 实现原则

- 使用同步线程模型、锁和显式状态，不引入 async runtime。
- 不为未来场景过度抽象，先走通当前最小流程。
- `AppKernel` FFI 定义集中在 `src/appkernel.rs`，不把 FFI 细节散落到 runtime 主线。
