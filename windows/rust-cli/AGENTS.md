# `windows/rust-cli` 开发约束

本文件作用域为 `windows/rust-cli` 整个目录树。

## 目标

- 本项目是 `BackendRust` 的最小宿主 CLI。
- 负责通过 stdio 提供启动、网络盘挂载、建盘、查询、删盘和退出控制。
- `denseMem`、文件盘和网络盘都复用各自模块；网络连接、认证、会话和重连统一由 `network-core` 管理。
- CLI 不维护第二套 connection/session 状态机，也不把网络协议编排复制到宿主层。

## 目录组织

- `src/main.rs`
  - CLI 入口、命令分发、生命周期控制。
- `src/dense_mem.rs`
  - `denseMem` 介质实现。
- `src/network/`
  - `network_media.rs`：`NetworkMedia` 到 logical session 的 BackendRust 适配。
  - `network_media_test.rs`：`#[cfg(test)]` 测试，由 `network_media.rs` 以 `#[path]` 引入。
- `src/cli/host/`
  - `mod.rs`：`CliHost` 定义、session 开关、查询与配置入口。
  - `types.rs`：宿主层请求、选择器与结果 DTO。
  - `disk.rs`：本地盘创建、网络盘挂载、删盘与 target 清理。
  - `poll.rs`：响应/事件/notice 轮询与共享内存调试读写。
  - `mount.rs`：`NetworkMountRegistry`、网络会话与连接清理。
  - `media.rs`：容量换算与 raw file 介质打开。
- `src/cli/host_test.rs`
  - `#[cfg(test)]` 测试，由 `cli/host/mod.rs` 以 `#[path]` 引入。
- `src/cli/shell/`
  - `mod.rs`：交互循环与命令执行。
  - `parse.rs`：命令解析与参数校验。
  - `output.rs`：帮助、状态与调试输出。
  - `reap.rs`：轮询后端响应、事件与网络盘清理。
- `src/cli/shell_test.rs`
  - `#[cfg(test)]` 测试，由 `cli/shell/mod.rs` 以 `#[path]` 引入。

## 命名规范

- Rust 模块文件使用 `snake_case`。
- 类型、trait、enum 使用 `UpperCamelCase`。
- 函数、字段、局部变量使用 `snake_case`。
- 常量使用 `UPPER_SNAKE_CASE`。

## 实现原则

- 先确保最小流程可运行，不加交互式花样抽象。
- CLI 输出优先面向调试与验收，保持直接。
- 优先复用 `BackendRust` 的公开面，不直接侵入其私有实现。
- 网络盘通过 `network_core::client::NetworkRuntime` 的统一 endpoint/session 入口连接；CLI 不直接调用 auth/open/describe 编排重连。
- target 与 `NetworkMedia` 绑定 logical session，不绑定某一代 `GatewayConnection`；断线期间保持 target，只有终态或主动删除才清理。
- CLI 不枚举系统可见盘路径，不等待系统盘路径出现，不承担系统盘读写压测入口。
