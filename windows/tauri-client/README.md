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

- `src/app`：应用入口、App 壳、全局 provider、主题装配。
- `src/pages`：页面级视图。
- `src/widgets`：页面内可复用的大块 UI。
- `src/features`：单个用户动作，例如创建盘、删除盘、恢复盘。
- `src/entities`：领域对象、类型和展示模型。
- `src/shared`：通用 UI、工具、样式和 API 封装。
- `src-tauri/src/commands`：Tauri command，按能力拆分。
- `src-tauri/src/state`：Rust 侧运行态和 service 装配。
- `src-tauri/src/backend`：BackendRust、network-core 和 cache 的适配层。

## 文档

- [子项目文档](../../docs/projects/tauri-client/README.md)
- [网络实现](../../docs/projects/tauri-client/network.md)
- [诊断日志](../../docs/projects/tauri-client/diagnostics.md)
- [开发约束](./AGENTS.md)
