# BackendRust

`BackendRust` 是用户态宿主运行时的 Rust 实现，crate 名为 `backend_rust`。

它把冻结的 `AppKernel 0.1.2.3` C 接口包装成 `Session` / `Disk` / `Event` 与访问边界
`DiskAccess` / `DiskCallbacks`，只额外承担写数据暂存（保管应用已确认、尚未写进介质的数据，
并按系统裁决提交或丢弃）。它不定义应用层 `Media`、UI、路径选择、具体介质实现或系统盘路径枚举。

## 构建

```bash
cd windows/BackendRust
cargo build
cargo test
cargo build --release
```

## 入口

- 公开面、访问与回调、参数、事件、诊断字段和调用流程：见
  [`BackendRust-SDK文档.md`](./BackendRust-SDK文档.md)。
- 模型说明与职责：见 [`docs/projects/backendrust/model.md`](../../docs/projects/backendrust/model.md)
  与 [`docs/projects/backendrust/README.md`](../../docs/projects/backendrust/README.md)。
- 应用层 `Media` 与 ByteIO 组合：见 [`windows/host-media/src/media.rs`](../host-media/src/media.rs)、
  [`byteio/SPEC.md`](../../byteio/SPEC.md) 与 [`docs/public/byteio-sdk.md`](../../docs/public/byteio-sdk.md)。
- `AppKernel` 的 C ABI：见
  [`../AppKernel/AppKernel-SDK文档.md`](../AppKernel/AppKernel-SDK文档.md)。
