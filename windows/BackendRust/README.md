# BackendRust

`BackendRust` 是用户态宿主运行时的 Rust 实现，crate 名为 `backend_rust`。

它把冻结的 `AppKernel 0.1.2.3` C 接口包装成 `Session` / `Disk` / `Media` / `Event` 四个公开概念，
只额外承担写数据暂存（保管应用已确认、尚未写进介质的数据，并按系统裁决提交或丢弃）。
它不提供 UI、路径选择、具体介质实现或系统盘路径枚举。

## 构建

```bash
cd windows/BackendRust
cargo build
cargo test
cargo build --release
```

## 入口

- 公开面、参数、事件、诊断字段和调用流程：见
  [`BackendRust-SDK文档.md`](./BackendRust-SDK文档.md)。
- 模型说明与职责：见 [`docs/projects/backendrust/model.md`](../../docs/projects/backendrust/model.md)
  与 [`docs/projects/backendrust/README.md`](../../docs/projects/backendrust/README.md)。
- `AppKernel` 的 C ABI：见
  [`../AppKernel/AppKernel-SDK文档.md`](../AppKernel/AppKernel-SDK文档.md)。
