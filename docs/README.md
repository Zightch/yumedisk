# YumeDisk 文档

本文档集按层级和归属对象组织。

## 主入口

- [项目总览](./overview/README.md)
- [开发文档](./development/README.md)
- [长期规范](./rules/README.md)
- [协议文档](./protocols/README.md)
- [公共文档](./public/README.md)
- [子项目文档](./projects/README.md)
- [验证与排障](./validation/README.md)
- [进度归档](./progress/README.md)

## 专项文档

- [Windows驱动问题排查笔记（历史归档）](tmp/archive/2026-12-03-windows-driver-troubleshooting/Windows驱动问题排查笔记.md)

## 当前主线

- 驱动与数据面：
  - `YumeDiskKMDF`
  - `YumeDiskSCSI`
  - `AppKernel`
- 宿主：
  - `tauri-client`
  - `rust-cli`
  - `BackendRust`
  - `host-media`
  - `img-host`
  - `network-core`
- 服务端：
  - `server/`
- 诊断：
  - `yddr/`
- 共享组件与工具：
  - `compact/`
  - `cache/`
  - `mkfs/`（含 `yumedisk-img.<format>` 格式插件）

## 核心约定

- 用户态宿主持有唯一实际介质。
- `AppKernel` 只打开 `YumeDiskKMDF` 自定义设备接口。
- `YumeDiskKMDF` 负责 session/watchdog/transport。
- `YumeDiskSCSI` 负责系统可见磁盘和 SRB completion。
- 数据面命令与结构见 [command-set](./protocols/driver-app/command-set.md)。
- `mkfs` 是独立离线工具，不参与运行期介质面。
