# `windows/BackendRust` 开发约束

本文件作用域为 `windows/BackendRust` 整个目录树。

## 目标

- 本项目是用户态宿主运行时的 Rust 实现，crate 名为 `backend_rust`。
- 仓库里没有 `BackendCore` 目录，也没有并行的 C++ 参考实现；`BackendRust` 直接承接 `AppKernel`，当前实现以本目录代码和 [`BackendRust-SDK文档.md`](./BackendRust-SDK文档.md) 为准。
- 保持核心抽象极简，不为未来 `NetworkMedia` 提前补确认链。

## 目录组织

- `src/lib.rs`
  - crate 对外导出面，只做模块汇总和 re-export。
- `src/types.rs`
  - 对外基础类型、常量、快照 DTO。
- `src/error.rs`
  - core 错误枚举与错误文本。
- `src/config.rs`
  - session / disk 配置校验。
- `src/appkernel.rs`
  - `AppKernel` FFI 定义。
- `src/media.rs`
  - `Media` trait 抽象。
- `src/staging.rs`
  - staged write / commit / reject 相关数据结构和状态机。
- `src/runtime/`
  - `mod.rs`：`BackendContext`、常量、probe。
  - `model.rs`：`Inner`、`DiskRuntime`、`CommitJob`、staging backlog 等运行时状态。
  - `lifecycle.rs`：session 配置、`open` / `close`、日志与版本查询。
  - `dispatch.rs`：响应/通知分发、信令线程与提交线程。
  - `disks.rs`：盘 registry、创建/删除、快照，以及 `settle_stop_pending()` / `StopSettleOutcome` 和 `STOP_ADOPT_TIMEOUT`。
  - `staging.rs`：写回压、slot buffer 池、media 租约与提交。
  - `callbacks.rs`：AppKernel FFI 回调与 `AK_DISK_OPS`。
  - `format.rs`：状态文本与类型映射。
  - `diagnostics.rs`：`BackendDiagnosticHandle` 与快照填充。
  - `tests.rs`：`#[cfg(test)]` 测试，由 `mod.rs` 以 `mod tests;` 引入。
- `src/win32.rs`
  - 当前阶段自行声明的最小 Win32 FFI。
- `build.rs`
  - 编译并链接 `AppKernel` C 源码。

## 命名规范

- Rust 模块文件使用 `snake_case`。
- 类型、trait、enum 使用 `UpperCamelCase`。
- 函数、字段、局部变量使用 `snake_case`。
- 常量使用 `UPPER_SNAKE_CASE`。

## 抽象与范围原则

- `BackendRust` 只把 `Media` 当作随机读写逻辑块设备。
- `BackendRust` 不理解 `Media` 内部的文件、内存、网络、缓存、压缩、预读细节。
- 具体 `Media` 实例由外部创建，再把所有权移交给 `BackendRust`。
- `BackendRust` 只负责：
  - session 级运行时编排
  - N 盘 runtime 持有
  - staging 生命周期
  - 快照与统计
  - `AppKernel` FFI 接入
- `BackendRust` 不负责系统可见盘路径枚举，也不输出系统盘路径文本；运行状态以 devid、lifecycle、online 为准。
- 系统弹出由内置 `on_event` 接管 staging，AppKernel 在回调返回后统一回 `StopResponse`；`settle_stop_pending()` 只做接管/刷盘收尾，宿主不再单独回 ack，只映射 `StopSettleOutcome`。
- 当前不提前补 `NetworkMedia` 确认链。

## 实现原则

- 先用同步线程模型、锁和显式状态，不先引入 async runtime。
- 不为未来场景过度抽象，先把当前最小流程走通。
- 如果后续接 `AppKernel`，优先通过清晰的 FFI 模块集中处理，不把 FFI 细节散落到 runtime 主线。
