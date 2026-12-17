# tauri-client

YumeDisk 的 Windows 桌面客户端。前端使用 Tauri 2、Vue 3 和 TypeScript，`src-tauri` 使用 Rust。

## 构建与运行

```powershell
pnpm install
pnpm tauri dev                    # 开发运行
pnpm tauri build --no-bundle      # 发布构建
```

发布产物为 `src-tauri/target/release/tauri-client.exe`。构建脚本会按 Cargo profile 编译
`windows/yddr` 的 `yddr-winapi.dll` 并内嵌进 EXE。只跑 `cargo build --release` 不会产出前端资源，
启动后请求本地页面会失败。

## 目录

目录职责、命名、分层依赖与前后端约定见
[结构与开发约定](../../docs/projects/tauri-client/structure.md)。

## 文档

- [子项目文档](../../docs/projects/tauri-client/README.md)
- [结构与开发约定](../../docs/projects/tauri-client/structure.md)
- [网络实现](../../docs/projects/tauri-client/network.md)
- [诊断日志](../../docs/projects/tauri-client/diagnostics.md)
