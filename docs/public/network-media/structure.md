# network-media 结构

## 定位

`network-media` 是网络盘公共介质层。

它承接“挂载后的网络盘如何在本地形成一个统一介质视图”这件事，主要包括：

- `NetworkMedia`
- `DiskSession`
- `CompactCodec`
- `PayloadCodec`
- `cache`
- `AtIo`

## 当前主结构

```text
BackendRust / host runtime
  -> NetworkMedia
     -> cache
     -> AtIo
     -> DiskSession（network-core 逻辑会话句柄）
  -> host_media::CompactCodec
     -> compact::CompactSession
     -> network_core::PayloadCodec 端口（经 NetworkSessionRequest 注入 DiskSession）
```

## 对象职责

### `NetworkMedia`

表示真正挂到 backend 的网络盘介质视图。

它负责：

- 实际容量范围判断
- 只读语义承载
- 选择直通路径或缓存路径
- 接受任意起始字节和任意长度，不做对齐、拼接、裁剪
- 持有 invalidation handler

它不负责：

- 认证
- 建连
- heartbeat
- 自动重连
- 宿主级 cleanup 编排

### `DiskSession`

表示一条由 `network-core` 持有的逻辑网络盘会话句柄。

它负责：

- 打开的会话身份、远端磁盘标识、元数据和状态
- 按协议上限拆片的 `ReadAt` / `WriteAt` 数据面，见 [data-plane](../../protocols/network/data-plane.md)
- 连接/重连状态查询、可用性检查（`ensure_usable` / `wait_until_available`）、compact 刷新的版本查询与刷新（`compact_version` / `refresh_compact`）、关闭和诊断快照
- 认证、打开、描述、心跳和重连协议由 `network-core` 内部持有，不在宿主侧复制

### `CompactCodec`

位于 `windows/host-media` 的共享适配器，把应用持有的 `compact::CompactSession` 适配为
`network_core::PayloadCodec`。它不持有策略、cache 状态或独立版本表；应用更新同一 compact
句柄后，由会话刷新触发新的版本广告和编解码。版本 0 的 raw/solid 由 `network-core` 本地处理，
版本大于 0 的编解码才调用这个适配器。

### `PayloadCodec`

`network-core` 定义的编解码端口 trait，提供 `advertised_versions`、`encode` 和 `decode`。
逻辑会话在打开请求中持有这个端口；广告版本表从端口读取，版本 0 的 raw/solid 由核心本地
处理，其余版本转发给注入的适配器。

### `cache`

负责：

- 触达块计算
- resident
- dirty
- flush（唯一脏数据层：TTL、容量、range 排队、合并、远端写）

### `AtIo`

负责向 `DiskSession` 提交任意 offset/length 的读写信封。

## 当前约定

- `rw` 默认走 `cache`；`cache=false` 时直通 `DiskSession`
- `ro` 默认继续直通 `DiskSession`；`rust-cli` 的开发者开关 `rocache=true` 可让只读盘进入缓存读路径，写入仍在介质入口按只读拒绝
- `DiskSession` 是 `network-core` 的逻辑会话公开面，不感知上层缓存细节
- `CompactSession` 持有编解码、上下文池和当前开关对应的广告版本表；`network-core` 不依赖 `compact` 或 `cache`
- flush pending/inflight 只归 `cache` 管，保存在内存
- `NetworkMedia` 只在 `windows/host-media` 实现一份，由 `rust-cli` 与 `tauri-client` 共用。宿主差异只通过 `MediaDiagnostics` 注入，不在宿主内保留第二份 `Media` 实现
- `NetworkMedia` 持有系统弹出接管队列：接管记录进入独立缓冲，由每盘一个 worker 写回，`adopted_count()` 与 `cache_busy()` 分开统计
- cache 默认值、quiesce 超时和 readahead 上限只从 `cache` crate 的 `NetworkCacheDefaults`、`NETWORK_QUIESCE_TIMEOUT`、`MAX_READAHEAD_BYTES` 获取，两个宿主不再各写一套常量

## 结构图

![network-media 结构](./cache-structure.svg)
