# network-media 结构

## 定位

`network-media` 是网络盘公共介质层。

它承接“挂载后的网络盘如何在本地形成一个统一介质视图”这件事，主要包括：

- `NetworkMedia`
- `DiskSession`
- `cache`
- `AtIo`

## 当前主结构

```text
BackendRust / host runtime
  -> NetworkMedia
     -> cache
     -> AtIo
     -> DiskSession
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

表示一条已打开的网络盘会话。

它负责：

- `SessionDescribe`
- `ReadAt`
- `WriteAt`
- 在发单次共享数据面请求前吸收 raw 数据拆片限制，见 [data-plane](../../protocols/network/data-plane.md)
- `Close`

### `cache`

负责：

- 触达块计算
- resident
- dirty
- flush（唯一脏数据层：TTL、容量、range 排队、合并、远端写）

### `AtIo`

负责向 `DiskSession` 提交任意 offset/length 的读写信封。

## 当前约定

- `rw` 走 `cache`
- `ro` 继续直通 `DiskSession`
- `DiskSession` 继续只是远端 I/O 通道，不感知上层缓存细节
- flush pending/inflight 只归 `cache` 管，保存在内存
- `NetworkMedia` 只在 `windows/host-media` 实现一份，由 `rust-cli` 与 `tauri-client` 共用。宿主差异只通过 `MediaDiagnostics` 注入，不在宿主内保留第二份 `Media` 实现
- `NetworkMedia` 持有系统弹出接管队列：接管记录进入独立缓冲，由每盘一个 worker 写回，`adopted_count()` 与 `cache_busy()` 分开统计
- cache 默认值、quiesce 超时和 readahead 上限只从 `cache` crate 的 `NetworkCacheDefaults`、`NETWORK_QUIESCE_TIMEOUT`、`MAX_READAHEAD_BYTES` 获取，两个宿主不再各写一套常量

## 结构图

![network-media 结构](./cache-structure.svg)
