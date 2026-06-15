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
- `AppKernel`
  - 用户态数据面内核
  - per-disk workers
  - slot 预投
  - `READ_ACK`
  - `WRITE_ACK_BATCH`

## 2. 宿主

- `BackendRust`
  - 正式 Rust 宿主运行时
  - 直接承接 `AppKernel`
  - 管理 `Media`、`DiskRuntime` 和事件轮询
- `tauri-client`
  - 正式桌面客户端
  - 承接配置恢复、UI、创建/挂载/拔出/删除
- `rust-cli`
  - 最小命令行验证入口

## 3. 工具

- `mkfs`
  - 纯 `C` 离线镜像格式化工具
  - 不参与运行期介质面

## 4. 运行链

```text
tauri-client
  -> BackendRust
  -> AppKernel
  -> YumeDiskKMDF
  -> YumeDiskSCSI
  -> Windows storage stack
```
