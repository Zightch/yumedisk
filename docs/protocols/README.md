# 协议文档

这里收录跨子项目共享的协议定义。

协议层只定义跨模块交互的字段、消息、时序、失效事实和兼容要求，不含宿主内部结构、UI、CLI、缓存策略或工具规则。

## 索引

- [驱动 / App 协议](./driver-app/README.md)
- [网络协议](./network/README.md)

## 分工

- `protocols/driver-app/` 定义 `AppKernel`、`YumeDiskKMDF`、`YumeDiskSCSI` 之间的交互
- `protocols/network/` 定义 `client <-> gateway <-> storer` 之间的交互
- 宿主实现策略进入 `docs/projects/`
- 公共介质结构进入 `docs/public/`
