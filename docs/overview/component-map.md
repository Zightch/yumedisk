# 组件地图

本文只回答三件事：组件在哪、组件管什么、详细语义去哪看。两条架构主线（App-owned 与 ByteIO）的关系和提供方向见 [架构总览](./architecture.md)。

## 1. 驱动与数据面

- `YumeDiskKMDF`
  - App 可见控制入口
  - 单会话、watchdog
  - direct-I/O slot transport
  - miniport 代理
- `YumeDiskSCSI`
  - Storport miniport
  - 系统可见磁盘暴露
  - per-disk read/write queue
  - READ/WRITE SRB completion
  - 页路径 section pageable 视图、每单元 PASSIVE page worker 与每请求锁页
  - dense 盘 DIRECT ACK 的直通拷贝由 AppKernel 结算 ack 时执行，不归 SCSI（见 [architecture](../protocols/driver-app/architecture.md#介质直通)）
- `AppKernel`
  - 用户态数据面内核
  - per-disk workers、slot 预投
  - `READ_BATCH`、`WRITE_BATCH`（携带 ack 的唯一写 ACK 入口）
  - 不持有介质或暂存；宿主通过回调提供读取、写暂存、直通租约和事件

## 2. 客户端宿主与公共介质

- `BackendRust`（crate `backend_rust`）
  - Rust 宿主运行时，直接承接 `AppKernel`
  - 公开 `Session` / `Disk` / `DiskCallbacks` / `DiskAccess`，不定义或依赖应用层 `Media`
  - `create_disk` 接收互斥的 `Slot(Arc<dyn ByteIo>)` 或 `Page(Section)` 以及独立 `DiskCallbacks`
  - 管理盘生命周期、暂存、overlay 读视图、停止准备/裁决写回、删除/冷拔/关闭和诊断
- `host-media`
  - `Media: ByteIo + DiskCallbacks` 的唯一实现与 `attach_media` 适配
  - 内存盘（`DenseMemoryMedia` / `SparseMemoryMedia`）、`RawFileMedia`、`OtherFmtFileMedia`、`NetworkMedia`
  - Windows Section 页交付来自可写 RAW 文件映射和页交付稠密内存盘；其余介质走 Slot ByteIO
  - `NetworkMedia` 内部选择直通 `DiskSession` 或 `Cache<AlignedSession>`，并持有接管队列与缓存排空顺序闸门
  - 共享 `CompactCodec`：把应用持有的 `CompactSession` 适配为 `network-core` 编解码端口
- `host-runtime`
  - `rust-cli` 与 `tauri-client` 共享的 `SessionSlot`、建盘失败介质归还、`Compact` 协商、URI 解析与单实例通信
- `img-host`（crate `img_host`）
  - 桌面端与 CLI 共用的 `yumedisk-img.<format>` 格式插件注册表
  - 扫描可执行文件同目录插件、校验 ABI 2、匹配扩展名；打开后包装为 `OtherFmtFileMedia`
  - 不内置插件读写转发，默认不传 `SAFE_REPAIR`
- `tauri-client`
  - Windows 桌面客户端
  - 承接配置恢复、UI、创建/挂载/拔出/删除；系统弹出后保留 Media 完成接管同步
- `rust-cli`
  - 最小命令行验证入口
  - generic / tests / net-only 三个二进制，YDDR 诊断与联调宿主

## 3. 公共库

- `byteio`（根目录）
  - ByteIO 唯一行为规范 `SPEC.md`、C 头 `include/byteio.h`、Rust crate `rust/`、Go module `byteio`
  - ABI 1：64 位描述符 56 字节，四操作和容量属性；不含 `close`/`resize`/扇区/切片
  - `tests/` 提供 C / Rust / Go 回归用提供者与消费者，通过 `byteio_test_provider_create/destroy` 创建和销毁实例。独立开发包使用 [`tools/sdk/templates/byteio/examples/`](../../tools/sdk/templates/byteio/examples/host.c) 下的 `demo_*` 示例
- `network-core`
  - 跨平台 Rust crate，协议、端点代次、逻辑会话、租约、恢复、事件和只读诊断快照
  - `DiskSession` 实现标准 ByteIO：`size_bytes` 取 metadata，读写填走会话，只读拒写；无持久化屏障时 `flush` 返回 `UNSUPPORTED`
  - 由 `rust-cli` 与 `tauri-client` 共用，不调用平台专用网络或加密接口
- `cache`
  - Rust 块缓存 crate 与 C 组件入口 `yumedisk_cache_*`
  - 右侧依赖标准 `ByteIo`；`Cache` 本身实现 ByteIO，`flush` 先排空脏块再透传下层 `flush`
  - 由 `NetworkMedia` 使用；C 入口用整数 token 管理实例与销毁
- `compact`
  - Rust 与 Go 数据面压缩模块
  - wire format、版本选择与一致性测试向量；版本 0 的 raw/solid 由 `network-core` 本地处理

## 4. 服务端与离线工具

- `server`（Go）
  - `cmd/gateway`：client-facing 入口、storer 注册、路由/授权/会话映射
  - `cmd/storer`：`role=whole` 单机或 `role=storer` 主动注册到 gateway
  - `internal/backend`：`Prepare` 先解析配置、打开 RAM/RAW 文件/插件并输出唯一访问方式（有界内存区域或 Go ByteIO），失败不监听
  - `internal/storage`：统一访问层，校验单来源 `Access` 与容量，提供读写填充、范围/只读/context 和关闭排空
  - `internal/imgplugin`：纯 Go purego 加载 ABI 2 插件，直接消费嵌入 ByteIO，保持 `CGO_ENABLED=0`
- `mkfs`
  - 纯 C 离线镜像格式化工具 `yumedisk-mkfs` 与格式插件 `yumedisk-img.<format>.dll/.so`
  - `include/img/`：ABI 2 的 `img_instance`（88 字节，嵌入标准 ByteIO）、状态码和插件入口
  - `include/mkfs/`：独立公开 C 接口 `status.h`、`partition.h`、`filesystem.h`、`format.h`
  - `partition` 提供有界分区 ByteIO；`fs` 只消费分区 ByteIO；`format` 串联规划、校验、分区格式化、释放分区、写表、整盘 `flush`；三者不依赖 Media、CLI 或插件加载器
  - `loader` 只按可执行文件目录加载插件并保活模块

## 5. 诊断

- `yddr`：进程内诊断框架，负责 incident、日志、调用栈与快照
- `yddr-winapi.dll`：同进程 Windows API observer
- 只读数字快照：`BackendRust` / `network-core` / `cache` 导出无阻塞快照，不反向依赖 YDDR

## 6. 运行链

```text
tauri-client / rust-cli / 自定义宿主
  -> 应用持有 Media（ByteIo + DiskCallbacks）
  -> attach_media 提供 DiskAccess + DiskCallbacks
  -> BackendRust 消费 ByteIO 或 Page Section
  -> AppKernel
  -> YumeDiskKMDF
  -> YumeDiskSCSI
  -> Windows storage stack
```

工具链只消费 ByteIO：

```text
yumedisk-img.<format>.dll/.so
  -> img_instance.io（ByteIO）
  -> mkfs_partition_open → 分区 ByteIO
  -> mkfs_filesystem_format
  -> mkfs_partition_write_table → 整盘 flush
```

网络盘链路由提供方向串联：

```text
网络逻辑会话 DiskSession → Cache → BackendRust
```
