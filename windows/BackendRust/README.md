# BackendRust

`BackendRust` 是用户态宿主运行时的 Rust 实现，crate 名为 `backend_rust`。

它只做块设备编排核心：session / runtime / staging、`Media` 所有权、`AppKernel` FFI 接入，
不做 UI、表单、路径选择、具体介质实现，也不枚举系统可见盘路径。

## 构建

```bash
cd windows/BackendRust
cargo build
cargo test
```

## 入口

- 宿主接入、公开面、参数和调用流程：见
  [`BackendRust-SDK文档.md`](./BackendRust-SDK文档.md)。
- 目录职责与开发约束：见 [`docs/projects/backendrust/README.md`](../../docs/projects/backendrust/README.md)。
- `AppKernel` 的 C ABI：见
  [`../AppKernel/AppKernel-SDK文档.md`](../AppKernel/AppKernel-SDK文档.md)。

具体导出符号、类型字段和方法签名以 crate 根 `src/lib.rs` 与 SDK 文档为准；本文件不再
重复列公开面。
