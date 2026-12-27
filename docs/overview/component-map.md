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
  - per-disk read/write queue
  - READ/WRITE SRB completion
  - 页路径 section pageable 视图、每单元 PASSIVE page worker 与每请求锁页
  - dense 盘 DIRECT ACK 的直通拷贝：由 AppKernel 结算 ack 时执行，不归 SCSI（见 [architecture](../protocols/driver-app/architecture.md#介质直通)）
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
  - 管理 `Media`、`DiskRuntime` 和会话事件队列
- `network-core`
  - 跨平台 Rust crate，位于仓库根 `network-core/`
  - 协议、端点代次、逻辑会话、租约、恢复、事件和只读诊断快照
  - 由 `rust-cli` 与 `tauri-client` 共用，不调用平台专用网络或加密接口
- `host-media`
  - `NetworkMedia`、`RawFileMedia`、`OtherFmtFileMedia`、`DenseMemoryMedia` 与 `SparseMemoryMedia` 的唯一实现
  - 共享 `CompactCodec`：把应用持有的 `compact::CompactSession` 适配为 `network-core` 编解码端口
  - cache 参数、网络会话和宿主诊断通过绑定参数或 `MediaDiagnostics` 类型参数注入
  - 由 `rust-cli` 与 `tauri-client` 共用
- `img-host`
  - 桌面端与 CLI 共用的 `yumedisk-img.<format>` 格式插件注册表
  - 扫描可执行文件同目录插件、校验 ABI、匹配扩展名并包装为 `OtherFmtFileMedia`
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
  - `BackendRust` / `network-core` / `cache` 只导出只读数字快照（有界 `try_lock` 或无阻塞原子读取），不反向依赖 YDDR

## 4. 共享组件与工具

- `compact`
  - Rust 与 Go 数据面压缩模块
  - wire format、版本选择、点对点基准座子
  - Rust 侧由应用持有 `CompactSession` 并适配后注入 `network-core` 编解码端口（版本 0 raw/solid 由 `network-core` 本地处理）；Go 侧由 `server` 直接依赖，二者共用版本 `0` / `1` / `2` / `3` 的 wire 约定，并用 `vectors/v1`、`vectors/v2` 做一致性校验
- `cache`
  - 网络盘块缓存 crate
  - 由 `rust-cli` 与 `tauri-client` 通过 `host-media` 的 `NetworkMedia` 使用
- `mkfs`
  - 纯 `C` 离线镜像格式化工具
  - 产出 `yumedisk-mkfs` 和 `yumedisk-img.<format>.dll/.so` 格式插件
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
