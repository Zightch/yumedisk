# YumeDisk 文档

本文档集按层级和归属对象组织。

## 主入口

- [项目总览](./overview/README.md)
- [架构总览：App-owned 与 ByteIO](./overview/architecture.md)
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
  - `byteio/`（行为规范、C/Rust/Go 绑定与跨语言示例）
  - `compact/`
  - `cache/`
  - `mkfs/`（含 `yumedisk-img.<format>` 格式插件与独立分区/文件系统组件）

## 核心约定

- 应用持有单盘 `Media` 与 `Disk`；`BackendRust` 消费 ByteIO 或 Page Section 以及独立回调，不依赖 `Media` 类型。
- `AppKernel` 只打开 `YumeDiskKMDF` 自定义设备接口。
- `YumeDiskKMDF` 负责 session/watchdog/transport。
- `YumeDiskSCSI` 负责系统可见磁盘和 SRB completion。
- ByteIO 只定义容量属性和 `read_at`/`write_at`/`fill_range`/`flush` 四操作；提供者管理实例与模块有效期，规范见 [byteio/SPEC.md](../byteio/SPEC.md)。
- 数据面命令与结构见 [command-set](./protocols/driver-app/command-set.md)。
- `mkfs` 是独立离线工具，格式化核心只消费 ByteIO，不参与运行期介质面。
