# 协议文档

这里收录跨子项目正式契约。

协议层只定义跨边界的字段、消息、时序、失效事实和兼容口径，不承接宿主内部结构、UI、CLI、缓存策略或工具规则。

## 索引

- [驱动 / App 协议](./driver-app/README.md)
- [网络协议](./network/README.md)

## 边界

- `protocols/driver-app/` 定义 `AppKernel`、`YumeDiskKMDF`、`YumeDiskSCSI` 的正式契约
- `protocols/network/` 定义 `client <-> gateway <-> storer` 的正式契约
- 宿主实现策略进入 `docs/projects/`
- 公共介质结构进入 `docs/public/`
