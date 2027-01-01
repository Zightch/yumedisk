# network-media

`network-media` 是网络盘公共介质层文档入口。

它不定义线协议，也不等于某个单独宿主，而是包含这些公共对象：

- `NetworkMedia`：应用层 `Media`，实现 `ByteIo + DiskCallbacks`，负责容量/只读检查、路径选择和接管队列
- `DiskSession`（`network-core` 逻辑会话，实现标准 `ByteIo`）
- `AlignedSession`（`host-media` 内部适配器，实现标准 `ByteIo`）
- `CompactCodec`（`host_media` 提供的 compact 到 `PayloadCodec` 共享适配器）
- `PayloadCodec`（`network-core` 定义的编解码端口，随打开请求注入逻辑会话）
- `cache`（实现标准 `ByteIo` 的块缓存，C 入口为 `yumedisk_cache_*`）

## 索引

- [结构说明](./structure.md)
- [结构图（SVG 图源）](./cache-structure.svg)
- [结构图（导出 PNG）](./cache-structure.png)

## 范围

- 协议字段、时序和失效事实进入 `protocols/network`
- `rust-cli`、`tauri-client`、`server` 各自的宿主策略进入各自子项目文档
- `network-media` 只负责公共介质视图与数据路径结构；ByteIO 规范和绑定见 [`byteio/SPEC.md`](../../../byteio/SPEC.md) 与 [`docs/public/byteio-sdk.md`](../byteio-sdk.md)
