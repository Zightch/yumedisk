# 组件地图

## 1. 驱动与数据面

- `YumeDiskKMDF`
  - App 可见控制入口
  - 单会话
  - watchdog
  - direct-I/O slot transport
  - miniport 代理
- `YumeDiskSCSI`
  - Storport miniport
  - 系统可见磁盘暴露
  - per-target read/write queue
  - READ/WRITE SRB completion
  - per-target 媒体队列 + 每盘 PASSIVE_LEVEL media worker：可写文件盘按 SRB 锁页拷贝
  - dense 盘走 AppKernel 的 DIRECT ACK，由 ack 结算线程拷贝（见 [architecture](../protocols/driver-app/architecture.md) 的介质直通说明）
- `AppKernel`
  - 用户态数据面内核
  - per-disk workers
  - slot 预投
  - `READ_BATCH`
  - `WRITE_BATCH`（携带 ack 的唯一写 ACK 入口）

## 2. 宿主

- `BackendRust`
  - Rust 宿主运行时
  - 直接承接 `AppKernel`
  - 管理 `Media`、`DiskRuntime` 和事件轮询
- `network-core`
  - 连接、认证、会话、重连和 transport
  - 由 `rust-cli` 与 `tauri-client` 共用
- `host-media`
  - `NetworkMedia`、`RawFileMedia` 与 `DenseMemoryMedia` 的唯一实现
  - cache、网络会话和宿主诊断只通过构造参数注入
  - 由 `rust-cli` 与 `tauri-client` 共用
- `tauri-client`
  - 桌面客户端
  - 承接配置恢复、UI、创建/挂载/拔出/删除
- `rust-cli`
  - 最小命令行验证入口
  - YDDR 诊断 session 与旁置 WinAPI observer 联调宿主

## 3. 诊断

- `yddr`
  - 进程内诊断框架，负责 incident、日志、调用栈与快照；内部机制见 [YDDR 项目文档](../projects/yddr/README.md)
- `yddr-winapi.dll`
  - 同进程 Windows API observer
- 诊断快照
  - `BackendRust` / `network-core` / `cache` 只导出弱引用、`try_lock`、数字化的中立状态，不反向依赖 YDDR

## 4. 共享组件与工具

- `compact`
  - Rust 与 Go 数据面压缩模块
  - wire format、版本选择、点对点基准座子
  - `network-core` 与 `server` 已接入版本 `1` / `2` / `3` 的编解码
- `cache`
  - 网络盘块缓存 crate
  - 由 `rust-cli` 与 `tauri-client` 通过 `host-media` 的 `NetworkMedia` 使用
- `mkfs`
  - 纯 `C` 离线镜像格式化工具
  - 不参与运行期介质面

## 5. 运行链

```text
tauri-client
  -> BackendRust
  -> AppKernel
  -> YumeDiskKMDF
  -> YumeDiskSCSI
  -> Windows storage stack
```
