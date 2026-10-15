# network-media

`network-media` 是网络盘公共介质层文档入口。

它不定义协议，也不等于某个单独宿主，而是包含这些公共对象：

- `NetworkMedia`
- `DiskSession`
- `mux`
- `cache`
- `AtIo`

## 索引

- [结构说明](./structure.md)
- [结构图](./cache-structure.svg)

## 范围

- 协议字段、时序和失效事实进入 `protocols/network`
- `rust-cli`、`tauri-client`、`server` 各自的宿主策略进入各自子项目文档
- `network-media` 只负责公共介质视图与数据路径结构
