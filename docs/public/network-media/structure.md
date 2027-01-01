# network-media 结构

## 定位

`network-media` 是网络盘公共介质层。

它承接“挂载后的网络盘如何在本地形成一个统一介质视图”这件事，主要包括：

- `NetworkMedia`（实现应用层 `Media: ByteIo + DiskCallbacks`）
- `DiskSession`（`network-core` 逻辑会话，实现标准 `byteio::ByteIo`）
- `AlignedSession`（`host-media` 内部 ByteIO 适配器）
- `CompactCodec`
- `PayloadCodec`
- `cache`（实现标准 `byteio::ByteIo`，C 入口为 `yumedisk_cache_*`）

## 当前主结构

```text
应用 / BackendRust
  -> 消费 Media 的 ByteIO 四操作（Slot）与 DiskCallbacks
  -> NetworkMedia
     -> 路径选择
        -> Direct：DiskSession（ByteIo）
        -> CachedRw：Cache（实现 ByteIo）-> AlignedSession -> DiskSession
     -> 接管队列（Adopt）：先等 Cache clean，再按队列顺序直写远端
  -> host_media::CompactCodec
     -> compact::CompactSession
     -> network_core::PayloadCodec 端口（经 NetworkSessionRequest 注入 DiskSession）
```

箭头是调用与访问方向；提供方向是 `DiskSession → AlignedSession / Cache → NetworkMedia → BackendRust`。`NetworkMedia` 把缓存或直通路径统一暴露为标准 ByteIO 和独立生命周期回调。

## 对象职责

### `NetworkMedia`

表示真正挂到 backend 的网络盘介质视图，也是应用持有的单盘 `Media`。

它负责：

- 实际容量范围判断与只读语义承载
- 选择直通 `DiskSession` 或 `Cache<AlignedSession>` 路径
- `bind` 从传入的会话读取远端盘标识、容量和只读属性；应用只能追加只读限制。按真实容量检查请求后，整笔转发读写和填充，尾块适配只发生在缓存下层。
- 接受任意起始字节和任意长度，不做对齐、拼接、裁剪
- 实现标准 ByteIO 四操作（`read_at` / `write_at` / `fill_range` / `flush`）与 `DiskCallbacks`
- 持有系统弹出接管队列和 invalidation handler
- 在 `adopt_pending` 时缓存先排空、再按队列顺序直写远端；暴露 `adopted_count()` 与 `cache_busy()`

它不负责：

- 认证、建连、heartbeat、自动重连
- 宿主级 cleanup 编排
- 远端持久化承诺：网络会话没有持久化屏障，`flush` 不能确认远端落盘

### `DiskSession`

表示一条由 `network-core` 持有的逻辑网络盘会话句柄，并实现标准 ByteIO：

- `size_bytes` 取 `SessionDescribe` metadata 的 `disk_size_bytes`；`read_only` 约束非零写/填充
- 同一会话的克隆、原生读写和 ByteIO 共用范围锁，覆盖分帧、填充与重连等待。关闭与终态处理不获取范围锁。
- 按协议上限拆片的 `ReadAt` / `WriteAt` 数据面，见 [data-plane](../../protocols/network/data-plane.md)
- `flush` 在活跃会话返回 `UNSUPPORTED`（协议无持久化屏障），关闭或终态返回 `INVALID_STATE`
- 连接/重连状态查询、可用性检查（`ensure_usable` / `wait_until_available`）、compact 刷新（`compact_version` / `refresh_compact`）、关闭和诊断快照
- 认证、打开、描述、心跳和重连协议由 `network-core` 内部持有，不在宿主侧复制
- 描述符副本不延长会话寿命；`close()` 前停止调用并等待在途访问返回

### `AlignedSession`

`host-media` 的内部适配器，实现标准 `byteio::ByteIo`：把任意 offset/length 的请求交给 `DiskSession`，按 cache block 处理尾块（读只取实际前缀并在本地补零，写只推送实际前缀并丢弃超出 EOF 的尾部），在记录诊断后交由 `DiskSession::byteio_status` 映射错误。会话内部执行协议拆片，不要求 cache 按协议分片。

### `CompactCodec`

位于 `windows/host-media` 的共享适配器，把应用持有的 `compact::CompactSession` 适配为 `network_core::PayloadCodec`。它不持有策略、cache 状态或独立版本表；应用更新同一 compact 句柄后，由会话刷新触发新的版本广告和编解码。版本 0 的 raw/solid 由 `network-core` 本地处理，版本大于 0 的编解码才调用这个适配器。

### `PayloadCodec`

`network-core` 定义的编解码端口 trait，提供 `advertised_versions`、`encode` 和 `decode`。逻辑会话在打开请求中持有这个端口；广告版本表从端口读取，版本 0 的 raw/solid 由核心本地处理，其余版本转发给注入的适配器。

### `cache`

负责：

- 触达块计算
- resident（2Q）
- dirty
- flush（唯一脏数据层：TTL、容量、range 排队、合并、远端写）
- 实现标准 ByteIO；`flush` 先排空自身脏块到下层，再按下层 ByteIO 契约调用下层 `flush`，下层 `UNSUPPORTED`/失败不会被本地排空掩盖
- 写成功只表示本地缓存已接受，不表示远端确认或落盘

### `DiskCallbacks` 与接管队列

`NetworkMedia` 通过独立回调向 BackendRust 提供生命周期信息，不把回调混入 ByteIO 契约：

- `cache_busy()`：Cache 是否还有未排空脏数据
- `adopt_pending(writes)`：系统弹出裁决成功时接管写回记录；只校验并入队，不在回调里等待远端
- `adopted_count()`：接管队列中尚未写回的记录数，与 `cache_busy()` 分开计数
- `discard_pending()`：冷拔、删除或用户停止时丢弃队列与 cache
- `flush_page()`：默认无操作（网络盘不使用 Windows Section）

接管队列与 cache 共用顺序闸门：先确认 Cache clean，再逐条直写远端；Cache 失败时不写接管记录，单条直写失败放回队首按原顺序重试。宿主在 `adopted_count() == 0` 且 `cache_busy()` 为假后释放 Media；`stop`/Discard 丢弃剩余数据。

## 当前约定

- `rw` 默认走 cache；`cache=false` 时直通 `DiskSession`；`ro` 默认直通 `DiskSession`。`rust-cli` 的开发者开关 `rocache=true` 可让只读盘进入缓存读路径，写仍在介质入口按只读拒绝
- `DiskSession` 是 `network-core` 的逻辑会话公开面，不感知上层缓存细节
- `CompactSession` 持有编解码、上下文池和当前开关对应的广告版本表；`network-core` 不依赖 `compact` 或 `cache`
- flush pending/inflight 只归 `cache` 管，保存在内存，不提供跨掉电恢复
- `NetworkMedia` 只在 `windows/host-media` 实现一份，由 `rust-cli` 与 `tauri-client` 共用。宿主差异只通过 `MediaDiagnostics` 注入，不在宿主内保留第二份 `Media` 实现
- `CacheConfig` 统一维护缓存默认值和归一化规则；网络介质关闭等待预算由 `host-media` 统一维护

## 结构图

图源：[`cache-structure.svg`](./cache-structure.svg)

![network-media 结构（PNG）](./cache-structure.png)

![network-media 结构（SVG）](./cache-structure.svg)
